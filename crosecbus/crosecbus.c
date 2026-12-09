#define DESCRIPTOR_DEF
#include "driver.h"
#pragma warning(disable:4005)
#pragma warning(disable:4083)
#include <stdint.h>
#include "comm-host.h"
#include "userspaceQueue.h"

/* --- transport-neutral globals (declared extern in comm-host.h) --- */
/* Defined here so they exist on every architecture, independent of which
 * transport backend (LPC/MEC on x86, SPI on ARM) is compiled in. */
UINT32 ec_max_outsize, ec_max_insize;
int (*ec_command_proto)(UINT16 command, UINT8 version,
	const void* outdata, int outsize,
	void* indata, int insize);
int (*ec_readmem)(int offset, int bytes, void* dest);
volatile LONG ec_xfer_uncertain;

#define bool int
#define MS_IN_US 1000
#define CROSEC_MAX_EVENT_SUBSCRIBERS 16

typedef struct _CROSEC_EVENT_REGISTRATION {
	LIST_ENTRY Link;
	PCROSECBUS_CONTEXT Owner;
	WDFOBJECT Object;
	UINT64 EventMask;
	PCROSEC_EVENT_CALLBACK Callback;
	PVOID CallbackContext;
	EX_RUNDOWN_REF Rundown;
	BOOLEAN Linked;
} CROSEC_EVENT_REGISTRATION, *PCROSEC_EVENT_REGISTRATION;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(
	CROSEC_EVENT_REGISTRATION,
	GetCrosEcEventRegistration);

BOOLEAN OnInterruptIsr(
	WDFINTERRUPT Interrupt,
	ULONG MessageID);

VOID
CrosEcBusS0ixNotifyCallback(
	PCROSECBUS_CONTEXT pDevice,
	ULONG NotifyCode);

static ULONG CrosEcBusDebugLevel = 100;
static ULONG CrosEcBusDebugCatagories = DBG_INIT || DBG_PNP || DBG_IOCTL;

NTSTATUS comm_init_lpc(void);

NTSTATUS
DriverEntry(
__in PDRIVER_OBJECT  DriverObject,
__in PUNICODE_STRING RegistryPath
)
{
	NTSTATUS               status = STATUS_SUCCESS;
	WDF_DRIVER_CONFIG      config;
	WDF_OBJECT_ATTRIBUTES  attributes;

	CrosEcBusPrint(DEBUG_LEVEL_INFO, DBG_INIT,
		"Driver Entry\n");

	WDF_DRIVER_CONFIG_INIT(&config, CrosEcBusEvtDeviceAdd);

	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);

	//
	// Create a framework driver object to represent our driver.
	//

	status = WdfDriverCreate(DriverObject,
		RegistryPath,
		&attributes,
		&config,
		WDF_NO_HANDLE
		);

	if (!NT_SUCCESS(status))
	{
		CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_INIT,
			"WdfDriverCreate failed with status 0x%x\n", status);
	}

	return status;
}

static NTSTATUS CrosEcCmdXferStatus(
	IN      PCROSECBUS_CONTEXT pDevice,
	OUT     PCROSEC_COMMAND Msg
)
{
	if (!Msg) {
		return STATUS_INVALID_PARAMETER;
	}

	if (ec_command_proto) {
		if (Msg->InSize > ec_max_insize) {
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_IOCTL, "Clamping message receive buffer\n");
			Msg->InSize = ec_max_insize;
		}

		if (Msg->OutSize > ec_max_outsize) {
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_IOCTL, "request of size %u is too big (max: %u)\n", Msg->OutSize, ec_max_outsize);
			return STATUS_INVALID_PARAMETER_3;
		}

		InterlockedIncrement64(&pDevice->KernelAccessesWaiting);
		NTSTATUS lockStatus = CrosEcAcquireEcLock(pDevice);
		if (!NT_SUCCESS(lockStatus)) {
			InterlockedDecrement64(&pDevice->KernelAccessesWaiting);
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_IOCTL, "EC lock wait timed out (command 0x%x)\n", Msg->Command);
			return lockStatus;
		}

		int cmdstatus = ec_command_proto((UINT16)Msg->Command, (UINT8)Msg->Version, Msg->Data, Msg->OutSize, Msg->Data, Msg->InSize);

		InterlockedDecrement64(&pDevice->KernelAccessesWaiting);
		WdfWaitLockRelease(pDevice->EcLock);

		if (cmdstatus >= 0) {
			return STATUS_SUCCESS;
		}
		else if (cmdstatus == -EECRESULT - EC_RES_UNAVAILABLE) {
			return CROSEC_STATUS_UNAVAILABLE;   // e.g. GET_NEXT_EVENT: queue empty
		}
		else {
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_IOCTL, "EC Returned Error: %d\n", cmdstatus);
			return STATUS_INTERNAL_ERROR;
		}
	}
	else {
		return STATUS_NOINTERFACE;
	}
}

static BOOLEAN CrosEcCheckFeatures(
	IN PCROSECBUS_CONTEXT pDevice,
	IN INT Feature
) {
	if (pDevice->EcFeatures[0] == -1 && pDevice->EcFeatures[1] == -1)
		return false; //Failed to get features

	return !!(pDevice->EcFeatures[Feature / 32] & EC_FEATURE_MASK_0(Feature));
}

static INT CrosEcReadMem(
	IN PCROSECBUS_CONTEXT pDevice,
	IN INT offset,
	IN INT bytes,
	OUT PVOID dest
)
{
	INT rv;

	// Serialize with every other EC transfer (the SPI transport keeps shared state).
	InterlockedIncrement64(&pDevice->KernelAccessesWaiting);
	if (!NT_SUCCESS(CrosEcAcquireEcLock(pDevice))) {
		InterlockedDecrement64(&pDevice->KernelAccessesWaiting);
		return -EC_RES_TIMEOUT;
	}
	rv = ec_readmem(offset, bytes, dest);
	InterlockedDecrement64(&pDevice->KernelAccessesWaiting);
	WdfWaitLockRelease(pDevice->EcLock);
	return rv;
}

static NTSTATUS CrosEcRegisterEventCallback(
	IN PVOID Context,
	IN UINT64 EventMask,
	IN PCROSEC_EVENT_CALLBACK Callback,
	IN PVOID CallbackContext,
	OUT PVOID* RegistrationHandle
)
{
	PCROSECBUS_CONTEXT pDevice = (PCROSECBUS_CONTEXT)Context;
	PCROSEC_EVENT_REGISTRATION registration;
	WDF_OBJECT_ATTRIBUTES attributes;
	WDFOBJECT registrationObject;
	NTSTATUS status;

	if (!pDevice || !Callback || !RegistrationHandle ||
		EventMask == 0 || (EventMask & ~CROSEC_EVENT_MASK_ALL) != 0) {
		return STATUS_INVALID_PARAMETER;
	}

	if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
		return STATUS_INVALID_DEVICE_STATE;
	}

	*RegistrationHandle = NULL;
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(
		&attributes,
		CROSEC_EVENT_REGISTRATION);
	attributes.ParentObject = pDevice->FxDevice;

	status = WdfObjectCreate(&attributes, &registrationObject);
	if (!NT_SUCCESS(status)) {
		return status;
	}

	registration = GetCrosEcEventRegistration(registrationObject);
	RtlZeroMemory(registration, sizeof(*registration));
	registration->Owner = pDevice;
	registration->Object = registrationObject;
	registration->EventMask = EventMask;
	registration->Callback = Callback;
	registration->CallbackContext = CallbackContext;
	registration->Linked = TRUE;
	ExInitializeRundownProtection(&registration->Rundown);

	WdfWaitLockAcquire(pDevice->EventRegistrationLock, NULL);
	if (pDevice->EventRegistrationCount >= CROSEC_MAX_EVENT_SUBSCRIBERS) {
		WdfWaitLockRelease(pDevice->EventRegistrationLock);
		WdfObjectDelete(registrationObject);
		return STATUS_INSUFFICIENT_RESOURCES;
	}
	InsertTailList(&pDevice->EventRegistrations, &registration->Link);
	pDevice->EventRegistrationCount++;
	WdfWaitLockRelease(pDevice->EventRegistrationLock);

	*RegistrationHandle = (PVOID)registrationObject;
	return STATUS_SUCCESS;
}

static VOID CrosEcUnregisterEventCallback(
	IN PVOID Context,
	IN PVOID RegistrationHandle
)
{
	PCROSECBUS_CONTEXT pDevice = (PCROSECBUS_CONTEXT)Context;
	WDFOBJECT registrationObject = (WDFOBJECT)RegistrationHandle;
	PCROSEC_EVENT_REGISTRATION registration;
	BOOLEAN removed = FALSE;

	if (!pDevice || !registrationObject || KeGetCurrentIrql() != PASSIVE_LEVEL) {
		return;
	}

	registration = GetCrosEcEventRegistration(registrationObject);
	if (registration->Owner != pDevice) {
		return;
	}

	WdfWaitLockAcquire(pDevice->EventRegistrationLock, NULL);
	if (registration->Linked) {
		RemoveEntryList(&registration->Link);
		registration->Linked = FALSE;
		pDevice->EventRegistrationCount--;
		removed = TRUE;
	}
	WdfWaitLockRelease(pDevice->EventRegistrationLock);

	if (removed) {
		/*
		 * Guarantees that no callback is running, or can start running,
		 * when UnregisterEventCallback returns. A client must not call
		 * unregister recursively from inside its own callback.
		 */
		ExWaitForRundownProtectionRelease(&registration->Rundown);
		WdfObjectDelete(registrationObject);
	}
}

static VOID CrosEcPublishEvent(
	IN PCROSECBUS_CONTEXT pDevice,
	IN const CROSEC_EVENT* Event
)
{
	WDFOBJECT subscribers[CROSEC_MAX_EVENT_SUBSCRIBERS];
	PLIST_ENTRY entry;
	ULONG count = 0;
	ULONG i;
	UINT64 eventMask;

	if (!pDevice || !Event || Event->Type >= CrosEcEventTypeCount) {
		return;
	}

	eventMask = CROSEC_EVENT_MASK(Event->Type);

	WdfWaitLockAcquire(pDevice->EventRegistrationLock, NULL);
	for (entry = pDevice->EventRegistrations.Flink;
		entry != &pDevice->EventRegistrations &&
			count < CROSEC_MAX_EVENT_SUBSCRIBERS;
		entry = entry->Flink) {
		PCROSEC_EVENT_REGISTRATION registration =
			CONTAINING_RECORD(entry, CROSEC_EVENT_REGISTRATION, Link);

		if ((registration->EventMask & eventMask) != 0 &&
			ExAcquireRundownProtection(&registration->Rundown)) {
			WdfObjectReference(registration->Object);
			subscribers[count++] = registration->Object;
		}
	}
	WdfWaitLockRelease(pDevice->EventRegistrationLock);

	for (i = 0; i < count; i++) {
		PCROSEC_EVENT_REGISTRATION registration =
			GetCrosEcEventRegistration(subscribers[i]);

		registration->Callback(registration->CallbackContext, Event);
		ExReleaseRundownProtection(&registration->Rundown);
		WdfObjectDereference(subscribers[i]);
	}
}

NTSTATUS
OnPrepareHardware(
_In_  WDFDEVICE     FxDevice,
_In_  WDFCMRESLIST  FxResourcesRaw,
_In_  WDFCMRESLIST  FxResourcesTranslated
)
/*++

Routine Description:

This routine caches the SPB resource connection ID.

Arguments:

FxDevice - a handle to the framework device object
FxResourcesRaw - list of translated hardware resources that
the PnP manager has assigned to the device
FxResourcesTranslated - list of raw hardware resources that
the PnP manager has assigned to the device

Return Value:

Status

--*/
{
	PCROSECBUS_CONTEXT pDevice = GetDeviceContext(FxDevice);
	NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
	WDF_INTERRUPT_CONFIG interruptConfig;
	LARGE_INTEGER spiConnId = { 0 };
	BOOLEAN foundSpi = FALSE;

	UNREFERENCED_PARAMETER(FxResourcesRaw);

	pDevice->FoundSyncGPIO = FALSE;

	//
	// Parse the peripheral's resources.
	//

	ULONG resourceCount = WdfCmResourceListGetCount(FxResourcesTranslated);

	for (ULONG i = 0; i < resourceCount; i++)
	{
		PCM_PARTIAL_RESOURCE_DESCRIPTOR pDescriptor, pDescriptorRaw;

		pDescriptor = WdfCmResourceListGetDescriptor(
			FxResourcesTranslated, i);
		pDescriptorRaw = WdfCmResourceListGetDescriptor(
			FxResourcesRaw, i);

		switch (pDescriptor->Type)
		{
		case CmResourceTypeInterrupt:
			//
			// Create an interrupt object for hardware notifications
			//
			WDF_INTERRUPT_CONFIG_INIT(
				&interruptConfig,
				OnInterruptIsr,
				NULL);
			interruptConfig.PassiveHandling = TRUE;
			interruptConfig.InterruptRaw = pDescriptorRaw;
			interruptConfig.InterruptTranslated = pDescriptor;

			status = WdfInterruptCreate(
				pDevice->FxDevice,
				&interruptConfig,
				WDF_NO_OBJECT_ATTRIBUTES,
				&pDevice->Interrupt);

			if (!NT_SUCCESS(status))
			{
				CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_PNP,
					"Error creating WDF interrupt object - %!STATUS!",
					status);
			}

			DbgPrint("Found Sync GPIO!\n");
			break;

		case CmResourceTypeConnection:
			//
			// An SPI serial-bus connection means the EC is on SPI (e.g. MT8192
			// on ARM). Capture the connection id; we open it as an SPB target.
			//
			if (pDescriptor->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
				pDescriptor->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_SPI)
			{
				spiConnId.LowPart = pDescriptor->u.Connection.IdLowPart;
				spiConnId.HighPart = pDescriptor->u.Connection.IdHighPart;
				foundSpi = TRUE;
			}
			break;

		default:
			//
			// Ignoring all other resource types.
			//
			break;
		}
	}

	status = WdfWaitLockCreate(
		WDF_NO_OBJECT_ATTRIBUTES,
		&pDevice->EcLock);
	if (!NT_SUCCESS(status))
	{
		CrosEcBusPrint(
			DEBUG_LEVEL_ERROR,
			DBG_IOCTL,
			"Error creating Waitlock - %x\n",
			status);
		return status;
	}

	//
	// Select the EC transport: SPI if the firmware gave us an SPI serial-bus
	// connection; otherwise fall back to LPC on x86, or fail on ARM (no LPC).
	//
	if (foundSpi) {
		status = comm_init_spi(FxDevice, spiConnId);
	}
	else {
#if defined(_AMD64_) || defined(_X86_)
		status = comm_init_lpc();
#else
		CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_INIT,
			"No SPI resources and LPC is unavailable on this architecture\n");
		status = STATUS_DEVICE_CONFIGURATION_ERROR;
#endif
	}
	if (!NT_SUCCESS(status)) {
		return status;
	}

	struct ec_response_get_version r = { 0 };
	int rv = ec_command_proto(EC_CMD_GET_VERSION, 0, NULL, 0, &r, sizeof(struct ec_response_get_version));
	if (rv >= 0) {
		/* Ensure versions are null-terminated before we print them */
		r.version_string_ro[sizeof(r.version_string_ro) - 1] = '\0';
		r.version_string_rw[sizeof(r.version_string_rw) - 1] = '\0';

		DbgPrint("EC RO Version: %s\n", r.version_string_ro);
		DbgPrint("EC RW Version: %s\n", r.version_string_rw);
	}
	else {
		DbgPrint("Error: Could not get version\n");
		return STATUS_DEVICE_CONFIGURATION_ERROR;
	}

	struct ec_response_get_features f = { 0 };

	rv = ec_command_proto(EC_CMD_GET_FEATURES, 0, NULL, 0, &f, sizeof(struct ec_response_get_features));
	if (rv >= 0) {
		pDevice->EcFeatures[0] = f.flags[0];
		pDevice->EcFeatures[1] = f.flags[1];

		DbgPrint("EC Features: %08x %08x\n", pDevice->EcFeatures[0], pDevice->EcFeatures[1]);
	}
	else {
		DbgPrint("Warning: Couldn't get device features\n");
		pDevice->EcFeatures[0] = (UINT32)-1;
		pDevice->EcFeatures[1] = (UINT32)-1;
	}

	pDevice->hostSleepV1 = FALSE;

	NTSTATUS acpiNotifyStatus = WdfFdoQueryForInterface(FxDevice,
		&GUID_ACPI_INTERFACE_STANDARD2,
		(PINTERFACE)&pDevice->S0ixNotifyAcpiInterface,
		sizeof(ACPI_INTERFACE_STANDARD2),
		1,
		NULL);

	if (NT_SUCCESS(acpiNotifyStatus)) {
		struct ec_params_get_cmd_versions_v1 req_v1 = { 0 };
		struct ec_response_get_cmd_versions resp = { 0 };
		req_v1.cmd = EC_CMD_HOST_SLEEP_EVENT;
		rv = ec_command_proto(EC_CMD_GET_CMD_VERSIONS, 1, &req_v1, sizeof(req_v1), &resp, sizeof(resp));
		if (rv >= 0) {
			pDevice->hostSleepV1 = (resp.version_mask & EC_VER_MASK(1)) != 0;
		}

		acpiNotifyStatus = pDevice->S0ixNotifyAcpiInterface.RegisterForDeviceNotifications(
			pDevice->S0ixNotifyAcpiInterface.Context,
			(PDEVICE_NOTIFY_CALLBACK2)CrosEcBusS0ixNotifyCallback,
			pDevice);
		if (!NT_SUCCESS(acpiNotifyStatus)) {
			DbgPrint("Warning: Failed to register notifications on ACPI device\n");
		}
	}
	else {
		DbgPrint("Warning: Failed to get ACPI device\n");
	}

	return status;
}

NTSTATUS
OnSelfManagedIoInit(
	_In_
	WDFDEVICE FxDevice
) {
	PCROSECBUS_CONTEXT pDevice;
	pDevice = GetDeviceContext(FxDevice);

	NTSTATUS status = STATUS_SUCCESS;

	// CS Keyboard Callback

	UNICODE_STRING CSKeyboardSettingsCallbackAPI;
	RtlInitUnicodeString(&CSKeyboardSettingsCallbackAPI, L"\\CallBack\\CsKeyboardSettingsCallbackAPI");


	OBJECT_ATTRIBUTES attributes;
	InitializeObjectAttributes(&attributes,
		&CSKeyboardSettingsCallbackAPI,
		OBJ_KERNEL_HANDLE | OBJ_OPENIF | OBJ_CASE_INSENSITIVE | OBJ_PERMANENT,
		NULL,
		NULL
	);
	status = ExCreateCallback(&pDevice->CSButtonsCallback, &attributes, TRUE, TRUE);
	if (!NT_SUCCESS(status)) {

		return status;
	}

	return status;
}

NTSTATUS
OnReleaseHardware(
_In_  WDFDEVICE     FxDevice,
_In_  WDFCMRESLIST  FxResourcesTranslated
)
/*++

Routine Description:

Arguments:

FxDevice - a handle to the framework device object
FxResourcesTranslated - list of raw hardware resources that
the PnP manager has assigned to the device

Return Value:

Status

--*/
{
	NTSTATUS status = STATUS_SUCCESS;

	PCROSECBUS_CONTEXT pDevice = GetDeviceContext(FxDevice);
	UNREFERENCED_PARAMETER(FxResourcesTranslated);

	comm_release_spi(); // closes the SPB target if SPI transport was used (no-op otherwise)

	if (pDevice->S0ixNotifyAcpiInterface.Context) { //Used for S0ix notifications
		pDevice->S0ixNotifyAcpiInterface.UnregisterForDeviceNotifications(pDevice->S0ixNotifyAcpiInterface.Context);
	}

	if (pDevice->EcLock != NULL)
	{
		WdfObjectDelete(pDevice->EcLock);
	}

	if (pDevice->CSButtonsCallback) {
		ObfDereferenceObject(pDevice->CSButtonsCallback);
		pDevice->CSButtonsCallback = NULL;
	}

	return status;
}

static NTSTATUS send_ec_command(
	_In_ PCROSECBUS_CONTEXT pDevice,
	UINT32 cmd,
	UINT32 version,
	UINT8* out,
	size_t outSize,
	UINT8* in,
	size_t inSize)
{
	// Zeroed: the EC may return fewer than inSize bytes.
	PCROSEC_COMMAND msg = (PCROSEC_COMMAND)ExAllocatePoolZero(NonPagedPool, sizeof(CROSEC_COMMAND) + max(outSize, inSize), CROSECBUS_POOL_TAG);
	if (!msg) {
		return STATUS_NO_MEMORY;
	}
	msg->Version = version;
	msg->Command = cmd;
	msg->OutSize = (UINT32)outSize;
	msg->InSize = (UINT32)inSize;

	if (outSize)
		memcpy(msg->Data, out, outSize);

	NTSTATUS status = CrosEcCmdXferStatus(pDevice, msg);
	if (!NT_SUCCESS(status)) {
		goto exit;
	}

	if (in && inSize) {
		memcpy(in, msg->Data, inSize);
	}

exit:
	ExFreePoolWithTag(msg, CROSECBUS_POOL_TAG);
	return status;
}

NTSTATUS
OnD0Entry(
	_In_  WDFDEVICE               FxDevice,
	_In_  WDF_POWER_DEVICE_STATE  FxPreviousState
)
/*++

Routine Description:

This routine allocates objects needed by the driver.

Arguments:

FxDevice - a handle to the framework device object
FxPreviousState - previous power state

Return Value:

Status

--*/
{
	UNREFERENCED_PARAMETER(FxPreviousState);
	NTSTATUS status = STATUS_SUCCESS;

	PCROSECBUS_CONTEXT pDevice = GetDeviceContext(FxDevice);

	struct ec_params_motion_sense params = { 0 };
	struct ec_response_motion_sense resp;

	params.cmd = MOTIONSENSE_CMD_FIFO_INT_ENABLE;
	params.fifo_int_enable.enable = 0;

	send_ec_command(pDevice, EC_CMD_MOTION_SENSE_CMD, 1, (UINT8*)&params, sizeof(params), (UINT8*)&resp, sizeof(resp)); //Ignore response as device may not have sensors

	// Learn the keyboard matrix width and pick the widest GET_NEXT_EVENT the EC
	// supports. The legacy v0 event carries only 13 columns; v1 carries 16, enough
	// to reach Ctrl/Alt (cols 13-14) on the 8x18 v30 matrix. The KEY_MATRIX handler
	// forwards min(width, event-capacity) columns.
	struct ec_params_mkbp_info kbInfoParams = { 0 };
	struct ec_response_mkbp_info kbInfo = { 0 };
	kbInfoParams.info_type = EC_MKBP_INFO_KBD;
	pDevice->KeyboardCols = 13;   // legacy default if the EC exposes no keyboard
	if (NT_SUCCESS(send_ec_command(pDevice, EC_CMD_MKBP_INFO, 0,
			(UINT8*)&kbInfoParams, sizeof(kbInfoParams),
			(UINT8*)&kbInfo, sizeof(kbInfo))) &&
		kbInfo.cols > 0 && kbInfo.cols <= CROSEC_MATRIX_MAX) {
		pDevice->KeyboardCols = (UINT8)kbInfo.cols;
	}

	// Only use GET_NEXT_EVENT v1 if the EC advertises it; otherwise stay on v0 so
	// we never break event delivery on an EC that lacks the newer event.
	struct ec_params_get_cmd_versions_v1 evReq = { 0 };
	struct ec_response_get_cmd_versions evResp = { 0 };
	evReq.cmd = EC_CMD_GET_NEXT_EVENT;
	pDevice->EventVersion = 0;
	if (NT_SUCCESS(send_ec_command(pDevice, EC_CMD_GET_CMD_VERSIONS, 1,
			(UINT8*)&evReq, sizeof(evReq),
			(UINT8*)&evResp, sizeof(evResp))) &&
		(evResp.version_mask & EC_VER_MASK(1))) {
		pDevice->EventVersion = 1;
	}

	return status;
}

NTSTATUS
OnD0Exit(
	_In_  WDFDEVICE               FxDevice,
	_In_  WDF_POWER_DEVICE_STATE  FxTargetState
)
/*++

Routine Description:

This routine destroys objects needed by the driver.

Arguments:

FxDevice - a handle to the framework device object
FxTargetState - target power state

Return Value:

Status

--*/
{
	UNREFERENCED_PARAMETER(FxTargetState);

	NTSTATUS status = STATUS_SUCCESS;
	PCROSECBUS_CONTEXT pDevice = GetDeviceContext(FxDevice);

	return status;
}

/*
 * Publish the live key matrix (MKBP_INFO CURRENT) as a KEY_MATRIX event, for
 * when a GET_NEXT_EVENT response may have been lost.
 */
static VOID CrosEcResyncKeyMatrix(
	IN PCROSECBUS_CONTEXT pDevice
)
{
	struct ec_params_mkbp_info params = { 0 };
	UINT8 matrix[CROSEC_MATRIX_MAX] = { 0 };
	CROSEC_EVENT notification;
	UINT8 readCols = pDevice->KeyboardCols;   // the EC returns the full matrix
	// Publish the same width as the GET_NEXT_EVENT path, so it never changes.
	UINT8 maxCols = pDevice->EventVersion >= 1 ?
		(UINT8)RTL_FIELD_SIZE(struct ec_response_get_next_event_v1, data.key_matrix) : 13;
	UINT8 cols = min(readCols, maxCols);

	if (readCols == 0 || readCols > CROSEC_MATRIX_MAX)
		return;

	params.info_type = EC_MKBP_INFO_CURRENT;
	params.event_type = EC_MKBP_EVENT_KEY_MATRIX;
	if (!NT_SUCCESS(send_ec_command(pDevice, EC_CMD_MKBP_INFO, 0,
			(UINT8*)&params, sizeof(params), matrix, readCols)))
		return;

	RtlZeroMemory(&notification, sizeof(notification));
	notification.Size = sizeof(notification);
	notification.Version = CROSEC_EVENT_VERSION_1;
	notification.Type = CrosEcEventKeyMatrix;
	notification.Data.KeyMatrix.Length = cols;
	RtlCopyMemory(notification.Data.KeyMatrix.Matrix, matrix, cols);
	CrosEcPublishEvent(pDevice, &notification);
}

BOOLEAN OnInterruptIsr(
	WDFINTERRUPT Interrupt,
	ULONG MessageID) {
	UNREFERENCED_PARAMETER(MessageID);

	WDFDEVICE Device = WdfInterruptGetDevice(Interrupt);
	PCROSECBUS_CONTEXT pDevice = GetDeviceContext(Device);
	BOOLEAN handled = FALSE;
	struct ec_response_host_event_mask r = { 0 };
	NTSTATUS status;
	int drained;
	LONG uncertainBefore;
	BOOLEAN queueEmpty = FALSE;

	/*
	 * On this board the GpioInt is the EC's host-event line (level, active-low):
	 * the EC holds it asserted while any pending host event remains in its "B"
	 * (SCI/wake) copy. Acknowledge by reading that mask and clearing exactly the
	 * bits that are set. This is what deasserts the line.
	 *
	 * The previous handler only cleared the single EC_HOST_EVENT_MKBP bit, and
	 * only when that bit was set. The real pending events here are AC/BATTERY/
	 * PD_MCU/USB_MUX/etc. (no MKBP bit), so it cleared nothing and the level line
	 * stormed. (On x86 these host events are serviced by the EC's SCI -> ACPI
	 * _Qxx path, not this GPIO, which is why LPC never saw it.)
	 */
	status = send_ec_command(pDevice, EC_CMD_HOST_EVENT_GET_B, 0, NULL, 0,
		(UINT8*)&r, sizeof(r));
	if (NT_SUCCESS(status) && r.mask != 0 &&
		!(r.mask & EC_HOST_EVENT_MASK(EC_HOST_EVENT_INVALID))) {
		CROSEC_EVENT notification;
		struct ec_params_host_event_mask p;

		RtlZeroMemory(&notification, sizeof(notification));
		notification.Size = sizeof(notification);
		notification.Version = CROSEC_EVENT_VERSION_1;
		notification.Type = CrosEcEventHostEvents;
		notification.Data.HostEvents.Mask = r.mask;
		CrosEcPublishEvent(pDevice, &notification);

		p.mask = r.mask;                 /* clear exactly the bits we observed */
		send_ec_command(pDevice, EC_CMD_HOST_EVENT_CLEAR_B, 0,
			(UINT8*)&p, sizeof(p), NULL, 0);
		handled = TRUE;
	}

	/*
	 * Also drain the MKBP event queue (buttons, switches) on ECs that use it.
	 * Each GET_NEXT_EVENT dequeues one event; the EC sets EC_MKBP_HAS_MORE_EVENTS
	 * in event_type while more remain. Stop as soon as that bit is clear so we do
	 * NOT issue an extra GET_NEXT_EVENT that returns EC_RES_UNAVAILABLE -- the EC
	 * logs that empty poll as "HC 0x67 err 9" on its console. (Matches Linux
	 * cros_ec, which loops on the has-more bit rather than polling until empty.)
	 * Bounded so a misbehaving EC can't wedge the ISR.
	 */
	uncertainBefore = ec_xfer_uncertain;
	for (drained = 0; drained < 64; drained++) {
		// Read into the v1 layout (key_matrix[16]) but request whichever version the
		// EC actually supports (see OnD0Entry). v1 delivers the high columns --
		// Ctrl/Alt at cols 13-14 on the 8x18 v30 matrix -- that the 13-column v0
		// event dropped; on a v0-only EC the EC just fills the first 13.
		struct ec_response_get_next_event_v1 event = { 0 };
		UINT8 type;
		status = send_ec_command(pDevice, EC_CMD_GET_NEXT_EVENT,
			pDevice->EventVersion, NULL, 0, (UINT8*)&event, sizeof(event));
		if (!NT_SUCCESS(status)) {
			if (status == CROSEC_STATUS_UNAVAILABLE)
				queueEmpty = TRUE;
			break;
		}

		handled = TRUE;
		type = event.event_type & EC_MKBP_EVENT_TYPE_MASK;
		if (type == EC_MKBP_EVENT_BUTTON) {
			CROSEC_EVENT notification;
			UINT32 buttonState;

			RtlCopyMemory(&buttonState, &event.data.buttons,
				sizeof(buttonState));
			RtlZeroMemory(&notification, sizeof(notification));
			notification.Size = sizeof(notification);
			notification.Version = CROSEC_EVENT_VERSION_1;
			notification.Type = CrosEcEventButtons;
			notification.Data.Buttons.State = buttonState;
			CrosEcPublishEvent(pDevice, &notification);

			/* Preserve the existing keyboard callback ABI for buttons. */
			if (pDevice->CSButtonsCallback) {
				CSVivaldiSettingsArg newArg;
				RtlZeroMemory(&newArg, sizeof(CSVivaldiSettingsArg));
				newArg.argSz = sizeof(CSVivaldiSettingsArg);
				newArg.settingsRequest = CSVivaldiRequestUpdateButton;
				newArg.args.button.button = (UINT8)buttonState;
				ExNotifyCallback(pDevice->CSButtonsCallback, &newArg, NULL);
			}
		}
		else if (type == EC_MKBP_EVENT_KEY_MATRIX) {
			CROSEC_EVENT notification;

			// Forward as many columns as the keyboard has, capped at what the
			// negotiated event carries (v1 => 16, v0 => 13). The EC fills only the
			// real columns, so clamping here keeps stale tail bytes out of range.
			UINT8 maxCols = pDevice->EventVersion >= 1 ?
				(UINT8)sizeof(event.data.key_matrix) : 13;
			UINT8 cols = pDevice->KeyboardCols;
			if (cols == 0 || cols > maxCols)
				cols = maxCols;

			RtlZeroMemory(&notification, sizeof(notification));
			notification.Size = sizeof(notification);
			notification.Version = CROSEC_EVENT_VERSION_1;
			notification.Type = CrosEcEventKeyMatrix;
			notification.Data.KeyMatrix.Length = cols;
			RtlCopyMemory(notification.Data.KeyMatrix.Matrix,
				event.data.key_matrix, cols);
			CrosEcPublishEvent(pDevice, &notification);
		}
		else if (type == EC_MKBP_EVENT_SWITCH) {
			CROSEC_EVENT notification;
			UINT32 switchState;

			RtlCopyMemory(&switchState, &event.data.switches,
				sizeof(switchState));
			RtlZeroMemory(&notification, sizeof(notification));
			notification.Size = sizeof(notification);
			notification.Version = CROSEC_EVENT_VERSION_1;
			notification.Type = CrosEcEventSwitches;
			notification.Data.Switches.State = switchState;
			CrosEcPublishEvent(pDevice, &notification);
		}
		else if (type == EC_MKBP_EVENT_HOST_EVENT ||
			type == EC_MKBP_EVENT_HOST_EVENT64) {
			CROSEC_EVENT notification;
			UINT64 hostEvents = 0;

			if (type == EC_MKBP_EVENT_HOST_EVENT) {
				UINT32 hostEvents32;
				RtlCopyMemory(&hostEvents32, &event.data.host_event,
					sizeof(hostEvents32));
				hostEvents = hostEvents32;
			}
			else {
				RtlCopyMemory(&hostEvents, &event.data.host_event64,
					sizeof(hostEvents));
			}

			/*
			 * Bit 32 is an invalid-read sentinel rather than an event. If it
			 * appears, none of the bits in this payload are trustworthy.
			 */
			if ((hostEvents &
				EC_HOST_EVENT_MASK(EC_HOST_EVENT_INVALID)) == 0) {
				RtlZeroMemory(&notification, sizeof(notification));
				notification.Size = sizeof(notification);
				notification.Version = CROSEC_EVENT_VERSION_1;
				notification.Type = CrosEcEventHostEvents;
				notification.Data.HostEvents.Mask = hostEvents;
				CrosEcPublishEvent(pDevice, &notification);
			}
		}

		/* No EC_MKBP_HAS_MORE_EVENTS -> that was the last queued event. */
		if (!(event.event_type & EC_MKBP_HAS_MORE_EVENTS)) {
			queueEmpty = TRUE;
			break;
		}
	}

	/*
	 * A key event may have been lost during the drain: resync the matrix, but
	 * only once the EC's queue is known to be empty. Publishing the live state
	 * while older events are still queued re-orders them (keys pressed twice).
	 */
	if (queueEmpty && ec_xfer_uncertain != uncertainBefore)
		CrosEcResyncKeyMatrix(pDevice);

	return handled;
}

NTSTATUS CrosEcBusSleepEvent(
	PCROSECBUS_CONTEXT pDevice,
	UINT8 sleepEvent
) {
	if (!pDevice->hostSleepV1) {
		DbgPrint("Warning: EC does not support S0ix!\n");
		return STATUS_NOT_SUPPORTED;
	}

	struct ec_params_host_sleep_event_v1 req1 = { 0 };
	struct ec_response_host_sleep_event_v1 resp1 = { 0 };

	req1.sleep_event = sleepEvent;
	req1.suspend_params.sleep_timeout_ms = EC_HOST_SLEEP_TIMEOUT_DEFAULT;

	return send_ec_command(pDevice, EC_CMD_HOST_SLEEP_EVENT, 1, (UINT8 *)&req1, sizeof(req1), (UINT8 *)&resp1, sizeof(resp1));
}

VOID
CrosEcBusS0ixNotifyCallback(
	PCROSECBUS_CONTEXT pDevice,
	ULONG NotifyCode) {
	if (NotifyCode == 2 && pDevice->isInS0ix) {
		if (NT_SUCCESS(CrosEcBusSleepEvent(pDevice, HOST_SLEEP_EVENT_S0IX_RESUME))) {
			pDevice->isInS0ix = FALSE;
		}
	}
	else if (NotifyCode == 1 && !pDevice->isInS0ix) {
		if (NT_SUCCESS(CrosEcBusSleepEvent(pDevice, HOST_SLEEP_EVENT_S0IX_SUSPEND))) {
			pDevice->isInS0ix = TRUE;
		}
	}
}

NTSTATUS
CrosEcBusEvtDeviceAdd(
IN WDFDRIVER       Driver,
IN PWDFDEVICE_INIT DeviceInit
)
{
	NTSTATUS                      status = STATUS_SUCCESS;
	WDF_OBJECT_ATTRIBUTES         attributes;
	WDFDEVICE                     device;
	PCROSECBUS_CONTEXT               devContext;
	WDF_QUERY_INTERFACE_CONFIG  qiConfig;

	UNREFERENCED_PARAMETER(Driver);

	PAGED_CODE();

	CrosEcBusPrint(DEBUG_LEVEL_INFO, DBG_PNP,
		"CrosEcBusEvtDeviceAdd called\n");

	{
		WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
		WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);

		pnpCallbacks.EvtDevicePrepareHardware = OnPrepareHardware;
		pnpCallbacks.EvtDeviceReleaseHardware = OnReleaseHardware;
		pnpCallbacks.EvtDeviceSelfManagedIoInit = OnSelfManagedIoInit;
		pnpCallbacks.EvtDeviceD0Entry = OnD0Entry;
		pnpCallbacks.EvtDeviceD0Exit = OnD0Exit;

		WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);
	}

	{
		DECLARE_CONST_UNICODE_STRING(Name, NTDEVICE_NAME_STRING);
		status = WdfDeviceInitAssignName(DeviceInit,
			&Name
		);
		if (!NT_SUCCESS(status)) {
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_PNP,
				"WdfDeviceInitAssignName failed 0x%x\n", status);
			return status;
		}
	}

	//
	// Setup the device context
	//

	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CROSECBUS_CONTEXT);

	// Set DeviceType
	WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_CONTROLLER);

	//
	// Create a framework device object.This call will in turn create
	// a WDM device object, attach to the lower stack, and set the
	// appropriate flags and attributes.
	//

	status = WdfDeviceCreate(&DeviceInit, &attributes, &device);

	if (!NT_SUCCESS(status))
	{
		CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_PNP,
			"WdfDeviceCreate failed with status code 0x%x\n", status);

		return status;
	}

	{
		WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS IdleSettings;

		WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&IdleSettings, IdleCanWakeFromS0);
		IdleSettings.IdleTimeoutType = SystemManagedIdleTimeoutWithHint;
		IdleSettings.IdleTimeout = 1000;
		IdleSettings.UserControlOfIdleSettings = IdleDoNotAllowUserControl;

		WdfDeviceAssignS0IdleSettings(device, &IdleSettings);
	}

	{
		WDF_DEVICE_STATE deviceState;
		WDF_DEVICE_STATE_INIT(&deviceState);

		deviceState.NotDisableable = WdfFalse;
		WdfDeviceSetDeviceState(device, &deviceState);
	}

	status = CrosECQueueInitialize(device);
	if (!NT_SUCCESS(status)) {
		CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_PNP,
			"CrosECQueueInitialize failed 0x%x\n", status);
		return status;
	}

	devContext = GetDeviceContext(device);
	devContext->FxDevice = device;
	InitializeListHead(&devContext->EventRegistrations);
	devContext->EventRegistrationCount = 0;

	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
	attributes.ParentObject = device;
	status = WdfWaitLockCreate(&attributes, &devContext->EventRegistrationLock);
	if (!NT_SUCCESS(status)) {
		CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_PNP,
			"Event registration lock creation failed 0x%x\n", status);
		return status;
	}

	DECLARE_CONST_UNICODE_STRING(dosDeviceName, SYMBOLIC_NAME_STRING);

	status = WdfDeviceCreateSymbolicLink(device,
		&dosDeviceName
	);
	if (!NT_SUCCESS(status)) {
		CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_PNP,
			"WdfDeviceCreateSymbolicLink failed 0x%x\n", status);
		return status;
	}

	{ // V1
		CROSEC_INTERFACE_STANDARD CrosEcInterface;
		RtlZeroMemory(&CrosEcInterface, sizeof(CrosEcInterface));

		CrosEcInterface.InterfaceHeader.Size = sizeof(CrosEcInterface);
		CrosEcInterface.InterfaceHeader.Version = 1;
		CrosEcInterface.InterfaceHeader.Context = (PVOID)devContext;

		//
		// Let the framework handle reference counting.
		//
		CrosEcInterface.InterfaceHeader.InterfaceReference = WdfDeviceInterfaceReferenceNoOp;
		CrosEcInterface.InterfaceHeader.InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp;

		CrosEcInterface.CheckFeatures = CrosEcCheckFeatures;
		CrosEcInterface.CmdXferStatus = CrosEcCmdXferStatus;

		WDF_QUERY_INTERFACE_CONFIG_INIT(&qiConfig,
			(PINTERFACE)&CrosEcInterface,
			&GUID_CROSEC_INTERFACE_STANDARD,
			NULL);

		status = WdfDeviceAddQueryInterface(device, &qiConfig);
		if (!NT_SUCCESS(status)) {
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_PNP,
				"WdfDeviceAddQueryInterface failed 0x%x\n", status);

			return status;
		}
	}

	{ // V2
		CROSEC_INTERFACE_STANDARD_V2 CrosEcInterface;
		RtlZeroMemory(&CrosEcInterface, sizeof(CrosEcInterface));

		CrosEcInterface.InterfaceHeader.Size = sizeof(CrosEcInterface);
		CrosEcInterface.InterfaceHeader.Version = 2;
		CrosEcInterface.InterfaceHeader.Context = (PVOID)devContext;

		//
		// Let the framework handle reference counting.
		//
		CrosEcInterface.InterfaceHeader.InterfaceReference = WdfDeviceInterfaceReferenceNoOp;
		CrosEcInterface.InterfaceHeader.InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp;

		CrosEcInterface.CheckFeatures = CrosEcCheckFeatures;
		CrosEcInterface.CmdXferStatus = CrosEcCmdXferStatus;
		CrosEcInterface.ReadEcMem = CrosEcReadMem;

		WDF_QUERY_INTERFACE_CONFIG_INIT(&qiConfig,
			(PINTERFACE)&CrosEcInterface,
			&GUID_CROSEC_INTERFACE_STANDARD_V2,
			NULL);

		status = WdfDeviceAddQueryInterface(device, &qiConfig);
		if (!NT_SUCCESS(status)) {
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_PNP,
				"WdfDeviceAddQueryInterface failed 0x%x\n", status);

			return status;
		}
	}

	{ // V3
		CROSEC_INTERFACE_STANDARD_V3 CrosEcInterface;
		RtlZeroMemory(&CrosEcInterface, sizeof(CrosEcInterface));

		CrosEcInterface.InterfaceHeader.Size = sizeof(CrosEcInterface);
		CrosEcInterface.InterfaceHeader.Version = 3;
		CrosEcInterface.InterfaceHeader.Context = (PVOID)devContext;
		CrosEcInterface.InterfaceHeader.InterfaceReference =
			WdfDeviceInterfaceReferenceNoOp;
		CrosEcInterface.InterfaceHeader.InterfaceDereference =
			WdfDeviceInterfaceDereferenceNoOp;

		CrosEcInterface.CmdXferStatus = CrosEcCmdXferStatus;
		CrosEcInterface.CheckFeatures = CrosEcCheckFeatures;
		CrosEcInterface.ReadEcMem = CrosEcReadMem;
		CrosEcInterface.RegisterEventCallback = CrosEcRegisterEventCallback;
		CrosEcInterface.UnregisterEventCallback = CrosEcUnregisterEventCallback;

		WDF_QUERY_INTERFACE_CONFIG_INIT(&qiConfig,
			(PINTERFACE)&CrosEcInterface,
			&GUID_CROSEC_INTERFACE_STANDARD_V3,
			NULL);

		status = WdfDeviceAddQueryInterface(device, &qiConfig);
		if (!NT_SUCCESS(status)) {
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_PNP,
				"WdfDeviceAddQueryInterface V3 failed 0x%x\n", status);
			return status;
		}
	}

	devContext->KernelAccessesWaiting = 0;

	return status;
}
