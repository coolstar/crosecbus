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

static BOOLEAN
CrosEcBusS0ixResume(
	PCROSECBUS_CONTEXT pDevice);

static VOID
CrosEcBusS0ixRearmTimerFunc(
	WDFTIMER Timer);

/*
 * Host events that mean a person woke the machine from Modern Standby: after
 * one of these Windows exits standby (LPS0 exit), so the EC should stay out of
 * S0ix. Anything else (AC, battery, USB-C...) gets the EC put back into S0ix.
 */
#define CROSEC_S0IX_USER_WAKE_EVENTS ( \
	EC_HOST_EVENT_MASK(EC_HOST_EVENT_LID_OPEN) | \
	EC_HOST_EVENT_MASK(EC_HOST_EVENT_POWER_BUTTON) | \
	EC_HOST_EVENT_MASK(EC_HOST_EVENT_KEY_PRESSED) | \
	EC_HOST_EVENT_MASK(EC_HOST_EVENT_MODE_CHANGE))

/* Delay before re-entering S0ix on the EC after a non-user wake. */
#define CROSEC_S0IX_REARM_DELAY_MS 2000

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

/*
 * Run one EC command. On success *Received (optional) is the number of
 * response bytes the EC actually returned, which may be less than InSize.
 */
static NTSTATUS CrosEcCmdXfer(
	IN      PCROSECBUS_CONTEXT pDevice,
	OUT     PCROSEC_COMMAND Msg,
	OUT     PULONG Received
)
{
	if (Received) {
		*Received = 0;
	}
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
			if (Received) {
				*Received = (ULONG)cmdstatus;
			}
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

static NTSTATUS CrosEcCmdXferStatus(
	IN      PCROSECBUS_CONTEXT pDevice,
	OUT     PCROSEC_COMMAND Msg
)
{
	return CrosEcCmdXfer(pDevice, Msg, NULL);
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
	PCROSEC_EVENT_REGISTRATION registration = NULL;
	PLIST_ENTRY entry;
	BOOLEAN removed = FALSE;

	if (!pDevice || !registrationObject || KeGetCurrentIrql() != PASSIVE_LEVEL) {
		return;
	}

	/*
	 * Don't dereference the handle until it's found in this device's list: after
	 * a previous unregister the object has been deleted, so a repeated call (or
	 * a stale handle) must be rejected without touching it.
	 */
	WdfWaitLockAcquire(pDevice->EventRegistrationLock, NULL);
	for (entry = pDevice->EventRegistrations.Flink;
		entry != &pDevice->EventRegistrations;
		entry = entry->Flink) {
		PCROSEC_EVENT_REGISTRATION candidate =
			CONTAINING_RECORD(entry, CROSEC_EVENT_REGISTRATION, Link);

		if (candidate->Object == registrationObject) {
			registration = candidate;
			break;
		}
	}
	if (registration && registration->Linked) {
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
			// ExclusiveAndWake in _CRS: let the interrupt bring the device
			// back to D0 (and run the ISR) when it fires in Modern Standby.
			if (pDescriptor->Flags & CM_RESOURCE_INTERRUPT_WAKE_HINT)
				interruptConfig.CanWakeDevice = TRUE;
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
	pDevice->S0ixNotifyRegistered = FALSE;
	InterlockedExchange(&pDevice->isInS0ix, 0);
	InterlockedExchange(&pDevice->lps0Active, 0);
	InterlockedExchange(&pDevice->s0ixSuspending, 0);
	InterlockedExchange(&pDevice->s0ixWakeDuringSuspend, 0);
	RtlZeroMemory(&pDevice->S0ixNotifyAcpiInterface, sizeof(pDevice->S0ixNotifyAcpiInterface));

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
		if (NT_SUCCESS(acpiNotifyStatus)) {
			pDevice->S0ixNotifyRegistered = TRUE;
		}
		else {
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

	/*
	 * Stop everything that can issue EC commands before the transport goes
	 * away: ACPI S0ix notifies first, then the S0ix re-arm timer. (WDF has
	 * already disconnected the interrupt by the time this runs.)
	 */
	if (pDevice->S0ixNotifyRegistered) {
		pDevice->S0ixNotifyAcpiInterface.UnregisterForDeviceNotifications(pDevice->S0ixNotifyAcpiInterface.Context);
		pDevice->S0ixNotifyRegistered = FALSE;
	}
	if (pDevice->S0ixNotifyAcpiInterface.InterfaceDereference) {
		pDevice->S0ixNotifyAcpiInterface.InterfaceDereference(pDevice->S0ixNotifyAcpiInterface.Context);
	}
	RtlZeroMemory(&pDevice->S0ixNotifyAcpiInterface, sizeof(pDevice->S0ixNotifyAcpiInterface));

	if (pDevice->S0ixRearmTimer != NULL) {
		WdfTimerStop(pDevice->S0ixRearmTimer, TRUE);
	}
	InterlockedExchange(&pDevice->isInS0ix, 0);
	InterlockedExchange(&pDevice->lps0Active, 0);
	InterlockedExchange(&pDevice->s0ixSuspending, 0);
	InterlockedExchange(&pDevice->s0ixWakeDuringSuspend, 0);

	comm_release_spi(); // closes the SPB target if SPI transport was used (no-op otherwise)

	if (pDevice->EcLock != NULL)
	{
		WdfObjectDelete(pDevice->EcLock);
		pDevice->EcLock = NULL;
	}

	if (pDevice->CSButtonsCallback) {
		ObfDereferenceObject(pDevice->CSButtonsCallback);
		pDevice->CSButtonsCallback = NULL;
	}

	return status;
}

/*
 * As send_ec_command, and also reports how many response bytes the EC really
 * returned (the rest of 'in' is zero-filled).
 */
static NTSTATUS send_ec_command_len(
	_In_ PCROSECBUS_CONTEXT pDevice,
	UINT32 cmd,
	UINT32 version,
	UINT8* out,
	size_t outSize,
	UINT8* in,
	size_t inSize,
	_Out_opt_ PULONG received)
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

	NTSTATUS status = CrosEcCmdXfer(pDevice, msg, received);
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

static NTSTATUS send_ec_command(
	_In_ PCROSECBUS_CONTEXT pDevice,
	UINT32 cmd,
	UINT32 version,
	UINT8* out,
	size_t outSize,
	UINT8* in,
	size_t inSize)
{
	return send_ec_command_len(pDevice, cmd, version, out, outSize,
		in, inSize, NULL);
}

/* Wire sizes from the EC: the EC rejects a v3 request whose buffer is smaller. */
C_ASSERT(sizeof(struct ec_response_get_next_event) == 14);
C_ASSERT(sizeof(struct ec_response_get_next_event_v1) == 17);
C_ASSERT(sizeof(struct ec_response_get_next_event_v3) == 19);
C_ASSERT(CROSEC_MATRIX_MAX >= RTL_FIELD_SIZE(union ec_response_get_next_data_v3, key_matrix));

/*
 * Key-matrix columns the negotiated GET_NEXT_EVENT version carries (v0 13,
 * v1/v2 16, v3 18), capped at the keyboard's real width. Both the event path
 * and the MKBP_INFO resync publish exactly this many, so the width a client
 * sees never changes.
 */
static UINT8 CrosEcPublishedCols(
	IN PCROSECBUS_CONTEXT pDevice
)
{
	UINT8 maxCols;
	UINT8 cols = pDevice->KeyboardCols;

	if (pDevice->EventVersion >= 3)
		maxCols = (UINT8)RTL_FIELD_SIZE(union ec_response_get_next_data_v3, key_matrix);
	else if (pDevice->EventVersion >= 1)
		maxCols = (UINT8)RTL_FIELD_SIZE(union ec_response_get_next_data_v1, key_matrix);
	else
		maxCols = (UINT8)RTL_FIELD_SIZE(union ec_response_get_next_data, key_matrix);

	if (cols == 0 || cols > maxCols)
		cols = maxCols;
	return cols;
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
	// to reach Ctrl/Alt (cols 13-14) on the 8x18 v30 matrix; v3 carries 18, which
	// boards with Fn at column 16 (e.g. Navi) need. The KEY_MATRIX handler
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

	// Use the newest GET_NEXT_EVENT the EC advertises: v3 (18 columns), else v2
	// or v1 (16), else v0 (13), so event delivery never breaks on an older EC.
	// v2 has v1's layout and adds EC_MKBP_HAS_MORE_EVENTS (v3 sets it too),
	// which lets the ISR drain a burst of events in one interrupt.
	struct ec_params_get_cmd_versions_v1 evReq = { 0 };
	struct ec_response_get_cmd_versions evResp = { 0 };
	evReq.cmd = EC_CMD_GET_NEXT_EVENT;
	pDevice->EventVersion = 0;
	if (NT_SUCCESS(send_ec_command(pDevice, EC_CMD_GET_CMD_VERSIONS, 1,
			(UINT8*)&evReq, sizeof(evReq),
			(UINT8*)&evResp, sizeof(evResp))) &&
		evResp.version_mask != 0) {
		if (evResp.version_mask & EC_VER_MASK(3))
			pDevice->EventVersion = 3;
		else if (evResp.version_mask & EC_VER_MASK(2))
			pDevice->EventVersion = 2;
		else if (evResp.version_mask & EC_VER_MASK(1))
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

static VOID CrosEcPublishButtons(
	IN PCROSECBUS_CONTEXT pDevice,
	IN UINT32 buttonState
)
{
	CROSEC_EVENT notification;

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

static VOID CrosEcPublishSwitches(
	IN PCROSECBUS_CONTEXT pDevice,
	IN UINT32 switchState
)
{
	CROSEC_EVENT notification;

	RtlZeroMemory(&notification, sizeof(notification));
	notification.Size = sizeof(notification);
	notification.Version = CROSEC_EVENT_VERSION_1;
	notification.Type = CrosEcEventSwitches;
	notification.Data.Switches.State = switchState;
	CrosEcPublishEvent(pDevice, &notification);
}

/*
 * Publish the live button and switch state (MKBP_INFO CURRENT), for when a
 * BUTTON or SWITCH event may have been lost. Both are absolute state, so a
 * duplicate publish is harmless. ECs without these MKBP sources reject the
 * query, which is skipped.
 */
static VOID CrosEcResyncButtonsSwitches(
	IN PCROSECBUS_CONTEXT pDevice
)
{
	struct ec_params_mkbp_info params = { 0 };
	UINT32 state;
	ULONG received;

	params.info_type = EC_MKBP_INFO_CURRENT;

	// Publish only a full 4-byte state: a short or empty reply would otherwise
	// be published as 0 (e.g. "lid closed" while it's open).
	params.event_type = EC_MKBP_EVENT_BUTTON;
	state = 0;
	received = 0;
	if (NT_SUCCESS(send_ec_command_len(pDevice, EC_CMD_MKBP_INFO, 0,
			(UINT8*)&params, sizeof(params), (UINT8*)&state, sizeof(state),
			&received)) && received >= sizeof(state))
		CrosEcPublishButtons(pDevice, state);

	params.event_type = EC_MKBP_EVENT_SWITCH;
	state = 0;
	received = 0;
	if (NT_SUCCESS(send_ec_command_len(pDevice, EC_CMD_MKBP_INFO, 0,
			(UINT8*)&params, sizeof(params), (UINT8*)&state, sizeof(state),
			&received)) && received >= sizeof(state))
		CrosEcPublishSwitches(pDevice, state);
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
	UINT8 cols = CrosEcPublishedCols(pDevice);
	ULONG received = 0;

	if (readCols == 0 || readCols > CROSEC_MATRIX_MAX)
		return;

	params.info_type = EC_MKBP_INFO_CURRENT;
	params.event_type = EC_MKBP_EVENT_KEY_MATRIX;
	if (!NT_SUCCESS(send_ec_command_len(pDevice, EC_CMD_MKBP_INFO, 0,
			(UINT8*)&params, sizeof(params), matrix, readCols, &received)))
		return;
	// A short reply (an EC build that returns fewer columns than the event
	// path publishes) would read as the missing columns being released, e.g.
	// dropping a held Fn at column 16. Publish nothing rather than that.
	if (received < cols)
		return;

	RtlZeroMemory(&notification, sizeof(notification));
	notification.Size = sizeof(notification);
	notification.Version = CROSEC_EVENT_VERSION_1;
	notification.Type = CrosEcEventKeyMatrix;
	notification.Data.KeyMatrix.Length = cols;
	RtlCopyMemory(notification.Data.KeyMatrix.Matrix, matrix, cols);
	CrosEcPublishEvent(pDevice, &notification);
}

static VOID CrosEcResyncMkbpState(
	IN PCROSECBUS_CONTEXT pDevice
)
{
	CrosEcResyncKeyMatrix(pDevice);
	CrosEcResyncButtonsSwitches(pDevice);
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
	BOOLEAN resumedEc = FALSE;   // this interrupt took the EC out of S0ix
	BOOLEAN userWake = FALSE;    // ...because of user input (lid, keys, buttons)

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
	/*
	 * On x86 ChromeEC the same line is the EC's host-event wake pin while the
	 * host is in S0ix. If it fires while the EC still thinks we're in S0ix,
	 * the platform has been woken (e.g. lid open): tell the EC we've resumed so
	 * it restores the SCI mask and the pending event reaches ACPI. This also
	 * resets the EC's wake mask, which releases the line.
	 */
	if (InterlockedCompareExchange(&pDevice->isInS0ix, 0, 0) != 0) {
		resumedEc = CrosEcBusS0ixResume(pDevice);
		handled = TRUE;
	}

	status = send_ec_command(pDevice, EC_CMD_HOST_EVENT_GET_B, 0, NULL, 0,
		(UINT8*)&r, sizeof(r));
	if (NT_SUCCESS(status) && r.mask != 0 &&
		!(r.mask & EC_HOST_EVENT_MASK(EC_HOST_EVENT_INVALID))) {
		CROSEC_EVENT notification;
		struct ec_params_host_event_mask p;

		if (r.mask & CROSEC_S0IX_USER_WAKE_EVENTS)
			userWake = TRUE;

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
		// Read into the v3 layout (key_matrix[18]) but request whichever version the
		// EC actually supports (see OnD0Entry). v1 delivers Ctrl/Alt at cols 13-14
		// on the 8x18 v30 matrix, v3 also cols 16-17 (Fn on Navi). Older versions
		// fill only the start. The buffer must be at least
		// sizeof(ec_response_get_next_event_v3) for a v3 request, or the EC
		// rejects it with RESPONSE_TOO_BIG.
		struct ec_response_get_next_event_v3 event = { 0 };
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
			UINT32 buttonState;

			userWake = TRUE;
			RtlCopyMemory(&buttonState, &event.data.buttons,
				sizeof(buttonState));
			CrosEcPublishButtons(pDevice, buttonState);
		}
		else if (type == EC_MKBP_EVENT_KEY_MATRIX) {
			CROSEC_EVENT notification;

			userWake = TRUE;

			// Forward as many columns as the keyboard has, capped at what the
			// negotiated event carries (v3 => 18, v1 => 16, v0 => 13). The EC fills
			// only the real columns, so clamping here keeps stale tail bytes out.
			UINT8 cols = CrosEcPublishedCols(pDevice);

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
			UINT32 switchState;

			userWake = TRUE;
			RtlCopyMemory(&switchState, &event.data.switches,
				sizeof(switchState));
			CrosEcPublishSwitches(pDevice, switchState);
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
				if (hostEvents & CROSEC_S0IX_USER_WAKE_EVENTS)
					userWake = TRUE;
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
	 * An event may have been lost during the drain (a dropped response, or a
	 * real reply discarded by the SPI stale-reply filter): resync the key
	 * matrix, buttons and switches, but only once the EC's queue is known to be
	 * empty. Publishing the live state while older events are still queued
	 * re-orders them (keys pressed twice).
	 */
	if (queueEmpty && ec_xfer_uncertain != uncertainBefore)
		CrosEcResyncMkbpState(pDevice);

	/*
	 * We took the EC out of S0ix but nothing here is user input (e.g. an AC or
	 * battery event): Windows will most likely stay in standby, so put the EC
	 * back into S0ix shortly unless Windows sends LPS0 exit or entry first.
	 */
	/*
	 * User input that arrived while S0IX_SUSPEND was in flight: the check at the
	 * top saw isInS0ix 0 and didn't resume. If the suspend is still in flight,
	 * leave a note for CrosEcBusS0ixSuspend to undo it; if it has finished,
	 * isInS0ix is set and we resume here. (Resume only acts once.)
	 */
	if (userWake && !resumedEc) {
		if (InterlockedCompareExchange(&pDevice->s0ixSuspending, 0, 0) != 0)
			InterlockedExchange(&pDevice->s0ixWakeDuringSuspend, 1);
		if (InterlockedCompareExchange(&pDevice->isInS0ix, 0, 0) != 0)
			CrosEcBusS0ixResume(pDevice);
	}

	if (resumedEc && !userWake && pDevice->S0ixRearmTimer &&
		InterlockedCompareExchange(&pDevice->lps0Active, 0, 0) != 0) {
		WdfTimerStart(pDevice->S0ixRearmTimer,
			WDF_REL_TIMEOUT_IN_MS(CROSEC_S0IX_REARM_DELAY_MS));
	}

	return handled;
}

NTSTATUS CrosEcBusSleepEvent(
	PCROSECBUS_CONTEXT pDevice,
	UINT8 sleepEvent,
	UINT16 sleepTimeoutMs
) {
	if (!pDevice->hostSleepV1) {
		DbgPrint("Warning: EC does not support S0ix!\n");
		return STATUS_NOT_SUPPORTED;
	}

	struct ec_params_host_sleep_event_v1 req1 = { 0 };
	struct ec_response_host_sleep_event_v1 resp1 = { 0 };

	req1.sleep_event = sleepEvent;
	req1.suspend_params.sleep_timeout_ms = sleepTimeoutMs;

	return send_ec_command(pDevice, EC_CMD_HOST_SLEEP_EVENT, 1, (UINT8 *)&req1, sizeof(req1), (UINT8 *)&resp1, sizeof(resp1));
}

/*
 * Tell the EC the host is entering S0ix, if it doesn't already think so. The
 * flag is set only once the EC has accepted the command, so an EC interrupt
 * racing with it doesn't resume the EC straight away.
 *
 * Two things can happen while the command is in flight, and both are undone
 * right after it succeeds:
 *  - Windows leaves standby (LPS0 exit). Its resume found isInS0ix still 0 and
 *    did nothing, and WdfTimerStop(FALSE) doesn't wait for a re-arm timer
 *    callback that is already running. Re-checking lps0Active catches it.
 *  - The EC interrupt reports user input (e.g. lid open). It saw isInS0ix 0 too,
 *    so it set s0ixWakeDuringSuspend instead of resuming.
 * Every flag is Interlocked (a full barrier), and isInS0ix is set before
 * s0ixSuspending is cleared, so one side always sees the other: the interrupt
 * either finds the suspend still in flight, or finds isInS0ix set and resumes.
 */
static VOID
CrosEcBusS0ixSuspend(
	PCROSECBUS_CONTEXT pDevice,
	UINT16 sleepTimeoutMs
) {
	if (InterlockedCompareExchange(&pDevice->isInS0ix, 0, 0) != 0)
		return;

	InterlockedExchange(&pDevice->s0ixWakeDuringSuspend, 0);
	InterlockedExchange(&pDevice->s0ixSuspending, 1);

	if (NT_SUCCESS(CrosEcBusSleepEvent(pDevice, HOST_SLEEP_EVENT_S0IX_SUSPEND,
			sleepTimeoutMs))) {
		InterlockedExchange(&pDevice->isInS0ix, 1);
		InterlockedExchange(&pDevice->s0ixSuspending, 0);

		if (InterlockedExchange(&pDevice->s0ixWakeDuringSuspend, 0) != 0 ||
			InterlockedCompareExchange(&pDevice->lps0Active, 0, 0) == 0)
			CrosEcBusS0ixResume(pDevice);
	}
	else {
		InterlockedExchange(&pDevice->s0ixSuspending, 0);
	}
}

/*
 * Tell the EC the host left S0ix, if it still thinks the host is in S0ix.
 *
 * The EC zeroes its SCI/SMI masks when SLP_S0 asserts and restores them only on
 * HOST_SLEEP_EVENT S0IX_RESUME. A hardware wake (e.g. lid open raising the EC
 * wake line) ends S0ix without Windows calling LPS0 exit, so without this the
 * pending host event never reaches ACPI (_Qxx) and Windows stays in standby.
 * Called from both the LPS0 exit notify and the EC interrupt: only the first
 * caller sends the command.
 */
static BOOLEAN
CrosEcBusS0ixResume(
	PCROSECBUS_CONTEXT pDevice
) {
	if (InterlockedCompareExchange(&pDevice->isInS0ix, 0, 1) != 1)
		return FALSE;

	if (!NT_SUCCESS(CrosEcBusSleepEvent(pDevice, HOST_SLEEP_EVENT_S0IX_RESUME,
			EC_HOST_SLEEP_TIMEOUT_DEFAULT))) {
		// Leave the flag set so a later LPS0 exit notify can retry.
		InterlockedExchange(&pDevice->isInS0ix, 1);
		return FALSE;
	}
	return TRUE;
}

/*
 * The EC interrupt resumed the EC for a non-user wake (AC, battery...) and
 * Windows is still in Modern Standby. Windows can drop back into deep idle
 * without another LPS0 entry notify, so put the EC back into S0ix ourselves;
 * otherwise it stays in S0 mode (SCIs unmasked, no S0ix) for the rest of the
 * standby session. Runs at PASSIVE_LEVEL.
 *
 * No EC sleep timeout here: Windows may stay busy in standby for a while before
 * SLP_S0 asserts again, and the EC would report that as a sleep hang.
 */
static VOID
CrosEcBusS0ixRearmTimerFunc(
	WDFTIMER Timer
) {
	PCROSECBUS_CONTEXT pDevice = GetDeviceContext(WdfTimerGetParentObject(Timer));

	if (InterlockedCompareExchange(&pDevice->lps0Active, 0, 0) != 0)
		CrosEcBusS0ixSuspend(pDevice, EC_HOST_SLEEP_TIMEOUT_INFINITE);
}

VOID
CrosEcBusS0ixNotifyCallback(
	PCROSECBUS_CONTEXT pDevice,
	ULONG NotifyCode) {
	// Firmware signals S0ix entry/exit from the LPS0 _DSM path. Older
	// firmware uses Notify 1/2; newer firmware uses the device-specific
	// 0x81/0x82 range instead, since ACPI reserves 1 and 2 (Device Check,
	// Device Wake). Accept both.
	BOOLEAN s0ixExit = (NotifyCode == 2 || NotifyCode == 0x82);
	BOOLEAN s0ixEntry = (NotifyCode == 1 || NotifyCode == 0x81);

	if (s0ixExit) {
		InterlockedExchange(&pDevice->lps0Active, 0);
		if (pDevice->S0ixRearmTimer)
			WdfTimerStop(pDevice->S0ixRearmTimer, FALSE);
		// No-op if the EC interrupt already sent the resume.
		CrosEcBusS0ixResume(pDevice);
	}
	else if (s0ixEntry) {
		InterlockedExchange(&pDevice->lps0Active, 1);
		if (pDevice->S0ixRearmTimer)
			WdfTimerStop(pDevice->S0ixRearmTimer, FALSE);
		CrosEcBusS0ixSuspend(pDevice, EC_HOST_SLEEP_TIMEOUT_DEFAULT);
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
		// One-shot, PASSIVE_LEVEL: its callback sends an EC command.
		WDF_TIMER_CONFIG timerConfig;
		WDF_OBJECT_ATTRIBUTES timerAttributes;
		PCROSECBUS_CONTEXT ctx = GetDeviceContext(device);

		WDF_TIMER_CONFIG_INIT(&timerConfig, CrosEcBusS0ixRearmTimerFunc);
		timerConfig.AutomaticSerialization = FALSE;
		WDF_OBJECT_ATTRIBUTES_INIT(&timerAttributes);
		timerAttributes.ParentObject = device;
		timerAttributes.ExecutionLevel = WdfExecutionLevelPassive;

		ctx->S0ixRearmTimer = NULL;
		status = WdfTimerCreate(&timerConfig, &timerAttributes, &ctx->S0ixRearmTimer);
		if (!NT_SUCCESS(status)) {
			// Not fatal: without it the EC just stays out of S0ix after a
			// non-user wake until Windows' next LPS0 entry.
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_PNP,
				"WdfTimerCreate for S0ix re-arm failed %x\n", status);
			ctx->S0ixRearmTimer = NULL;
			status = STATUS_SUCCESS;
		}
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
