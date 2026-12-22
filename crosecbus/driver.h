#if !defined(_CROSECBUS_H_)
#define _CROSECBUS_H_

#pragma warning(disable:4200)  // suppress nameless struct/union warning
#pragma warning(disable:4201)  // suppress nameless struct/union warning
#pragma warning(disable:4214)  // suppress bit field types other than int warning
#include <initguid.h>
#include <wdm.h>

#pragma warning(default:4200)
#pragma warning(default:4201)
#pragma warning(default:4214)
#include <wdf.h>
#include <wdmguid.h>

#pragma warning(disable:4201)  // suppress nameless struct/union warning
#pragma warning(disable:4214)  // suppress bit field types other than int warning
#include <hidport.h>

#include <acpiioct.h>

//
// String definitions
//

#define DRIVERNAME                 "crosecbus.sys: "

#define CROSECBUS_POOL_TAG            (ULONG) 'CREC'
#define CROSECBUS_HARDWARE_IDS        L"CoolStar\\GOOG0004\0\0"
#define CROSECBUS_HARDWARE_IDS_LENGTH sizeof(CROSECBUS_HARDWARE_IDS)

#define NTDEVICE_NAME_STRING       L"\\Device\\CrosEC"
#define SYMBOLIC_NAME_STRING       L"\\DosDevices\\GOOG0004"

#define true 1
#define false 0

typedef struct _CROSEC_COMMAND {
    UINT32 Version;
    UINT32 Command;
    UINT32 OutSize;
    UINT32 InSize;
    UINT32 Result;
#pragma warning(disable:4200)
    UINT8 Data[];
} CROSEC_COMMAND, *PCROSEC_COMMAND;

typedef
NTSTATUS
(*PCROSEC_CMD_XFER_STATUS)(
    IN      PVOID Context,
    OUT     PCROSEC_COMMAND Msg
    );

typedef
BOOLEAN
(*PCROSEC_CHECK_FEATURES)(
    IN PVOID Context,
    IN INT Feature
    );

typedef
INT
(*PCROSEC_READ_MEM) (
    IN PVOID Context,
    IN INT offset,
    IN INT bytes,
    OUT PVOID dest
    );

DEFINE_GUID(GUID_CROSEC_INTERFACE_STANDARD,
    0xd7062676, 0xe3a4, 0x11ec, 0xa6, 0xc4, 0x24, 0x4b, 0xfe, 0x99, 0x46, 0xd0);

DEFINE_GUID(GUID_CROSEC_INTERFACE_STANDARD_V2,
    0xad8649fa, 0x7c71, 0x11ed, 0xb6, 0x3c, 0x00, 0x15, 0x5d, 0xa4, 0x49, 0xad);

DEFINE_GUID(GUID_CROSEC_INTERFACE_STANDARD_V3,
    0xf3e02695, 0xfb64, 0x40cf, 0x91, 0x31, 0xd5, 0xe5, 0x27, 0xd5, 0x3b, 0xea);

typedef enum {
    CSVivaldiRequestUpdateButton = 0x101
} CSVivaldiRequest;

#include <pshpack1.h>
typedef struct CSVivaldiSettingsArg {
    UINT32 argSz;
    CSVivaldiRequest settingsRequest;
    union args {
        struct {
            UINT8 button;
        } button;
    } args;
} CSVivaldiSettingsArg, * PCSVivaldiSettingsArg;
#include <poppack.h>

#define CROSEC_EVENT_VERSION_1 1
// Max keyboard matrix columns delivered per event. 18 covers the widest cros
// keyboards (8x18 on v30 boards). MUST stay in sync with every consumer of the
// CROSEC_EVENT ABI (crosecevents, croskeyboard3-arm).
#define CROSEC_MATRIX_MAX 18

typedef enum _CROSEC_EVENT_TYPE {
    CrosEcEventKeyMatrix = 0,
    CrosEcEventButtons,
    CrosEcEventSwitches,
    CrosEcEventHostEvents,
    CrosEcEventTypeCount
} CROSEC_EVENT_TYPE;

#define CROSEC_EVENT_MASK(EventType) (1ULL << (EventType))
#define CROSEC_EVENT_MASK_ALL \
    ((1ULL << CrosEcEventTypeCount) - 1ULL)

/*
 * Stable, naturally aligned event record delivered by interface V3. Event is
 * valid only for the duration of the callback. Callbacks run at PASSIVE_LEVEL
 * in the EC interrupt thread and must return promptly; clients that need EC
 * commands or ACPI evaluation should queue their own work item. A client must
 * not call UnregisterEventCallback recursively from its callback.
 */
typedef struct _CROSEC_EVENT {
    UINT32 Size;
    UINT16 Version;
    UINT16 Type; /* CROSEC_EVENT_TYPE */
    union {
        struct {
            UINT8 Length;
            UINT8 Matrix[CROSEC_MATRIX_MAX];
        } KeyMatrix;
        struct {
            UINT32 State;
        } Buttons;
        struct {
            UINT32 State;
        } Switches;
        struct {
            UINT64 Mask;
        } HostEvents;
    } Data;
} CROSEC_EVENT, *PCROSEC_EVENT;

typedef
VOID
(*PCROSEC_EVENT_CALLBACK) (
    IN PVOID CallbackContext,
    IN const CROSEC_EVENT* Event
    );

typedef
NTSTATUS
(*PCROSEC_REGISTER_EVENT_CALLBACK) (
    IN PVOID Context,
    IN UINT64 EventMask,
    IN PCROSEC_EVENT_CALLBACK Callback,
    IN PVOID CallbackContext,
    OUT PVOID* RegistrationHandle
    );

typedef
VOID
(*PCROSEC_UNREGISTER_EVENT_CALLBACK) (
    IN PVOID Context,
    IN PVOID RegistrationHandle
    );

//
// Interface for getting and setting power level etc.,
//
typedef struct _CROSEC_INTERFACE_STANDARD {
    INTERFACE                        InterfaceHeader;
    PCROSEC_CMD_XFER_STATUS          CmdXferStatus;
    PCROSEC_CHECK_FEATURES           CheckFeatures;
} CROSEC_INTERFACE_STANDARD, * PCROSEC_INTERFACE_STANDARD;

typedef struct _CROSEC_INTERFACE_STANDARD_V2 {
    INTERFACE                        InterfaceHeader;
    PCROSEC_CMD_XFER_STATUS          CmdXferStatus;
    PCROSEC_CHECK_FEATURES           CheckFeatures;
    PCROSEC_READ_MEM                 ReadEcMem;
} CROSEC_INTERFACE_STANDARD_V2, * PCROSEC_INTERFACE_STANDARD_V2;

typedef struct _CROSEC_INTERFACE_STANDARD_V3 {
    INTERFACE                        InterfaceHeader;
    PCROSEC_CMD_XFER_STATUS          CmdXferStatus;
    PCROSEC_CHECK_FEATURES           CheckFeatures;
    PCROSEC_READ_MEM                 ReadEcMem;
    PCROSEC_REGISTER_EVENT_CALLBACK  RegisterEventCallback;
    PCROSEC_UNREGISTER_EVENT_CALLBACK UnregisterEventCallback;
} CROSEC_INTERFACE_STANDARD_V3, * PCROSEC_INTERFACE_STANDARD_V3;

typedef struct _CROSECBUS_CONTEXT
{

	//
	// Handle back to the WDFDEVICE
	//

	WDFDEVICE FxDevice;

    UINT32 EcFeatures[2];

    LONG64 KernelAccessesWaiting;
    WDFWAITLOCK EcLock;

    WDFINTERRUPT Interrupt;
    BOOLEAN FoundSyncGPIO;
    UINT8 KeyboardCols;   // EC keyboard matrix column count (MKBP_INFO), 0 until known
    UINT8 EventVersion;   // EC_CMD_GET_NEXT_EVENT version in use (0-3)
    PCALLBACK_OBJECT CSButtonsCallback;

    WDFWAITLOCK EventRegistrationLock;
    LIST_ENTRY EventRegistrations;
    ULONG EventRegistrationCount;

    //S0IX Notify
    ACPI_INTERFACE_STANDARD2 S0ixNotifyAcpiInterface;
    BOOLEAN S0ixNotifyRegistered;   // RegisterForDeviceNotifications succeeded
    // 1 while the EC has been told the host is in S0ix. Touched from the ACPI
    // notify callback, the EC interrupt and the re-arm timer: use Interlocked*.
    volatile LONG isInS0ix;
    // 1 between Windows' LPS0 entry (0x81/1) and exit (0x82/2) notifies, i.e.
    // while Windows itself is in Modern Standby. Interlocked* as above.
    volatile LONG lps0Active;
    // 1 while S0IX_SUSPEND is being sent; an EC interrupt reporting user input
    // in that window sets s0ixWakeDuringSuspend, so the suspend is undone.
    volatile LONG s0ixSuspending;
    volatile LONG s0ixWakeDuringSuspend;
    // Re-sends S0IX_SUSPEND after the EC interrupt resumed the EC for a
    // non-user wake (AC, battery...) while Windows stays in standby.
    WDFTIMER S0ixRearmTimer;
    BOOLEAN hostSleepV1;

} CROSECBUS_CONTEXT, *PCROSECBUS_CONTEXT;

//
// Every EC command is serialized under EcLock. A transfer that never
// completes (a stuck SPB request) would otherwise hold it forever and block
// every EC client -- MKBP, Type-C, and drivers that switch rails through the
// EC, so a stuck transfer during a power transition could hang the system.
// Waiters give up after CROSEC_ECLOCK_TIMEOUT_MS; the SPB requests
// themselves are bounded in comm-spi.c.
//
#define CROSEC_ECLOCK_TIMEOUT_MS 5000

static __inline NTSTATUS CrosEcAcquireEcLock(PCROSECBUS_CONTEXT pDevice)
{
    LONGLONG timeout = -(LONGLONG)CROSEC_ECLOCK_TIMEOUT_MS * 10000;   // relative, 100 ns
    NTSTATUS status;

    // Released (between OnReleaseHardware and the next OnPrepareHardware).
    if (pDevice->EcLock == NULL)
        return STATUS_DEVICE_NOT_READY;

    status = WdfWaitLockAcquire(pDevice->EcLock, &timeout);

    // STATUS_TIMEOUT is a success code; callers test NT_SUCCESS.
    return (status == STATUS_TIMEOUT) ? STATUS_IO_TIMEOUT : status;
}

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CROSECBUS_CONTEXT, GetDeviceContext)

//
// Function definitions
//

DRIVER_INITIALIZE DriverEntry;

EVT_WDF_DRIVER_UNLOAD CrosEcBusDriverUnload;

EVT_WDF_DRIVER_DEVICE_ADD CrosEcBusEvtDeviceAdd;

EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL CrosEcBusEvtInternalDeviceControl;

//
// Helper macros
//

#define DEBUG_LEVEL_ERROR   1
#define DEBUG_LEVEL_INFO    2
#define DEBUG_LEVEL_VERBOSE 3

#define DBG_INIT  1
#define DBG_PNP   2
#define DBG_IOCTL 4

#if 0
#define CrosEcBusPrint(dbglevel, dbgcatagory, fmt, ...) {          \
    if (CrosEcBusDebugLevel >= dbglevel &&                         \
        (CrosEcBusDebugCatagories && dbgcatagory))                 \
		    {                                                           \
        DbgPrint(DRIVERNAME);                                   \
        DbgPrint(fmt, __VA_ARGS__);                             \
		    }                                                           \
}
#else
#define CrosEcBusPrint(dbglevel, fmt, ...) {                       \
}
#endif
#endif
