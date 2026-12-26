/*++

Module Name:

    enogpio_trace.c

Abstract:

    Recovery-only reimplementation of the WPP kernel runtime linked into the original image
    (registration at 0x00409000/0x004092c8, WMI callback at 0x00409144, enable callback at
    0x00401580, message helpers at 0x004014e0, 0x00401500, 0x0040174c and 0x00401534).

    One control GUID is registered, through EtwRegisterClassicProvider when available (suite 4)
    or through IoWMIRegistrationControl otherwise (suite 2). Records are sent with
    WmiTraceMessage under the lifecycle or GPIO message GUID. The original has no rundown
    protection or state lock; both are recovery-only.

Environment:

    Kernel mode. Trace calls are safe at IRQL <= DISPATCH_LEVEL; initialization and cleanup run
    at PASSIVE_LEVEL.

--*/

#include "enogpio_trace.h"
#include <wmistr.h>

//
// Registration suites, as recorded in the original WPP globals.
//

#define ENOGPIO_TRACE_SUITE_NONE 0UL
#define ENOGPIO_TRACE_SUITE_WMI 2UL
#define ENOGPIO_TRACE_SUITE_ETW_CLASSIC 4UL

//
// WmiTraceMessage flags used by every original call site: TRACE_MESSAGE_SEQUENCE |
// TRACE_MESSAGE_GUID | TRACE_MESSAGE_TIMESTAMP | TRACE_MESSAGE_SYSTEMINFO.
//

#define ENOGPIO_TRACE_MESSAGE_FLAGS 0x2bUL

//
// IoWMIRegistrationControl action high bits used by the WPP runtime: 0x80000000 marks a
// trace control block passed in place of a device object, 0x00010000 requests trace
// registration information.
//

#define ENOGPIO_WMIREG_FLAG_CALLBACK 0x80000000UL
#define ENOGPIO_WMIREG_FLAG_TRACE_PROVIDER 0x00010000UL

//
// Maximum control blocks reported by IRP_MN_REGINFO, and the one-second unregister retry interval.
//

#define ENOGPIO_TRACE_MAX_CONTROL_GUIDS 63UL
#define ENOGPIO_TRACE_RETRY_INTERVAL_100NS (-10000000LL)

//
// WPP control block. On 64-bit builds the field offsets match the WDK WPP_TRACE_CONTROL_BLOCK
// layout consumed by IoWMIRegistrationControl.
//

typedef NTSTATUS (*ENOGPIO_WMI_CALLBACK)(UCHAR, PVOID, ULONG, PVOID, PVOID, PULONG);
typedef struct _ENOGPIO_WPP_CONTROL
{
    ENOGPIO_WMI_CALLBACK Callback;
    const GUID *ControlGuid;
    struct _ENOGPIO_WPP_CONTROL *Next;
    ULONGLONG Logger;
    PUNICODE_STRING RegistryPath;
    UCHAR FlagsLength;
    UCHAR Level;
    USHORT Reserved;
    ULONG Flags[1];
    ULONG ReservedFlags;
    REGHANDLE RegistrationHandle;
} ENOGPIO_WPP_CONTROL;

#if defined(_WIN64)
C_ASSERT(FIELD_OFFSET(ENOGPIO_WPP_CONTROL, Logger) == 24);
C_ASSERT(FIELD_OFFSET(ENOGPIO_WPP_CONTROL, RegistryPath) == 32);
C_ASSERT(FIELD_OFFSET(ENOGPIO_WPP_CONTROL, Flags) == 44);
C_ASSERT(FIELD_OFFSET(ENOGPIO_WPP_CONTROL, RegistrationHandle) == 56);
#endif

//
// Enable data passed to a classic ETW provider callback (TRACE_ENABLE_CONTEXT).
//

typedef struct _ENOGPIO_ENABLE_CONTEXT
{
    USHORT LoggerId;
    UCHAR Level;
    UCHAR InternalFlag;
    ULONG EnableFlags;
} ENOGPIO_ENABLE_CONTEXT;

typedef VOID (NTAPI *ENOGPIO_CLASSIC_CALLBACK)(const GUID *, UCHAR, PVOID, PVOID);
typedef NTSTATUS (NTAPI *ENOGPIO_REGISTER_CLASSIC)(
    const GUID *, ULONG, ENOGPIO_CLASSIC_CALLBACK, PVOID, PREGHANDLE);
typedef NTSTATUS (NTAPI *ENOGPIO_UNREGISTER_CLASSIC)(REGHANDLE);
typedef BOOLEAN (NTAPI *ENOGPIO_GET_VERSION)(PULONG, PULONG, PULONG, PUNICODE_STRING);
typedef NTSTATUS (NTAPI *ENOGPIO_QUERY_TRACE)(
    TRACE_INFORMATION_CLASS, PVOID, ULONG, PULONG, PVOID);
typedef NTSTATUS (*ENOGPIO_TRACE_MESSAGE)(ULONGLONG, ULONG, const GUID *, USHORT, ...);

//
// Control GUID and the two message GUIDs recovered from the original image.
//

static const GUID EnogpioControlGuid =
    {0xd8938e93, 0x78cb, 0x4c4f, {0xa4, 0x65, 0x9b, 0x59, 0x88, 0x2a, 0xd6, 0xbb}};
static const GUID EnogpioLifecycleGuid =
    {0xf30d4f2c, 0x44e5, 0x895f, {0xce, 0xdf, 0x8f, 0xe3, 0xf0, 0x6c, 0x7d, 0x2a}};
static const GUID EnogpioGpioGuid =
    {0x1d3c0225, 0x3c9a, 0x033f, {0x69, 0xc4, 0x7d, 0xf3, 0x6b, 0xaf, 0x95, 0x54}};

static ENOGPIO_WPP_CONTROL EnogpioControl;
static EX_RUNDOWN_REF EnogpioRundown;
static KSPIN_LOCK EnogpioTraceLock;
static ENOGPIO_TRACE_MESSAGE EnogpioMessage;
static ENOGPIO_QUERY_TRACE EnogpioQuery;
static ENOGPIO_UNREGISTER_CLASSIC EnogpioUnregister;
static ULONG EnogpioSuite;
static BOOLEAN EnogpioRegistered;

/*++

Routine Description:

    Update the logger handle, level and flags of a control block under the state lock.

Arguments:

    Control - Supplies the control block.

    Logger - Supplies the logger handle (zero to disable).

    Level - Supplies the enabled level.

    Flags - Supplies the enabled flags.

Return Value:

    None.

Environment:

    IRQL <= DISPATCH_LEVEL.

--*/

static VOID
EnogpioSetState(
    _Inout_ ENOGPIO_WPP_CONTROL *Control,
    _In_ ULONGLONG Logger,
    _In_ UCHAR Level,
    _In_ ULONG Flags
    )
{
    KIRQL Irql;

    KeAcquireSpinLock(&EnogpioTraceLock, &Irql);
    Control->Logger = Logger;
    Control->Level = Level;
    Control->Flags[0] = Flags;
    KeReleaseSpinLock(&EnogpioTraceLock, Irql);
}

/*++

Routine Description:

    Classic ETW enable callback (original 0x00401580): code 0 disables, code 1 enables with the
    logger handle rebuilt from the enable context.

Arguments:

    Guid - Unused.

    Code - Supplies the control code.

    Enable - Supplies the ENOGPIO_ENABLE_CONTEXT for an enable.

    Context - Supplies the control block.

Return Value:

    None.

Environment:

    IRQL <= DISPATCH_LEVEL.

--*/

static VOID NTAPI
EnogpioClassicCallback(
    _In_ const GUID *Guid,
    _In_ UCHAR Code,
    _In_opt_ PVOID Enable,
    _In_opt_ PVOID Context
    )
{
    ENOGPIO_WPP_CONTROL *Control = (ENOGPIO_WPP_CONTROL *)Context;
    ENOGPIO_ENABLE_CONTEXT *Data = (ENOGPIO_ENABLE_CONTEXT *)Enable;
    ULONGLONG Logger;

    UNREFERENCED_PARAMETER(Guid);

    if (Control == NULL || !ExAcquireRundownProtection(&EnogpioRundown))
    {
        return;
    }

    if (Code == 0)
    {
        EnogpioSetState(Control, 0, 0, 0);
    }
    else if (Code == 1 && Data != NULL)
    {
        Logger = (ULONGLONG)Data->LoggerId | ((ULONGLONG)Data->Level << 16) |
                 ((ULONGLONG)Data->InternalFlag << 24) | ((ULONGLONG)Data->EnableFlags << 32);
        EnogpioSetState(Control, Logger, Data->Level, Data->EnableFlags);
    }

    ExReleaseRundownProtection(&EnogpioRundown);
}

/*++

Routine Description:

    WMI trace callback for the suite-2 registration (original 0x00409144): handles event
    enable/disable, collection enable/disable and registration-information requests.

Arguments:

    Minor - Supplies the IRP_MN_* WMI minor code.

    DataPath - Unused.

    Length - Supplies the buffer length.

    Buffer - Supplies the WNODE_HEADER or the WMIREGINFOW buffer.

    Context - Supplies the first control block.

    Size - Receives the number of bytes returned.

Return Value:

    STATUS_SUCCESS, STATUS_INVALID_PARAMETER, STATUS_WMI_GUID_NOT_FOUND,
    STATUS_BUFFER_TOO_SMALL or STATUS_INVALID_DEVICE_REQUEST.

Environment:

    PASSIVE_LEVEL.

--*/

static NTSTATUS
EnogpioWmiCallback(
    _In_ UCHAR Minor,
    _In_opt_ PVOID DataPath,
    _In_ ULONG Length,
    _Inout_opt_ PVOID Buffer,
    _In_opt_ PVOID Context,
    _Out_ PULONG Size
    )
{
    ENOGPIO_WPP_CONTROL *Control = (ENOGPIO_WPP_CONTROL *)Context;
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;

    UNREFERENCED_PARAMETER(DataPath);

    if (Size == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    *Size = 0;
    if (!ExAcquireRundownProtection(&EnogpioRundown))
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    switch (Minor)
    {
    case IRP_MN_ENABLE_EVENTS:
    case IRP_MN_DISABLE_EVENTS:
        if (Control == NULL)
        {
            Status = STATUS_WMI_GUID_NOT_FOUND;
        }
        else if (Length < sizeof(WNODE_HEADER) || Buffer == NULL)
        {
            Status = STATUS_INVALID_PARAMETER;
        }
        else
        {
            PWNODE_HEADER Wnode = (PWNODE_HEADER)Buffer;

            while (Control != NULL &&
                   RtlCompareMemory(Control->ControlGuid, &Wnode->Guid, sizeof(GUID)) !=
                       sizeof(GUID))
            {
                Control = Control->Next;
            }

            if (Control == NULL)
            {
                Status = STATUS_WMI_GUID_NOT_FOUND;
            }
            else if (Minor == IRP_MN_DISABLE_EVENTS)
            {
                EnogpioSetState(Control, 0, 0, 0);
                Status = STATUS_SUCCESS;
            }
            else if (EnogpioSuite == ENOGPIO_TRACE_SUITE_WMI)
            {
                ULONG Level = 0;
                ULONG Flags = 0;
                ULONG Returned;
                NTSTATUS LevelStatus;

                LevelStatus = EnogpioQuery(TraceEnableLevelClass, &Level, sizeof(Level),
                                           &Returned, Wnode);
                Status = EnogpioQuery(TraceEnableFlagsClass, &Flags, sizeof(Flags), &Returned,
                                      Wnode);
                if (!NT_SUCCESS(LevelStatus))
                {
                    Level = 0;
                }

                if (!NT_SUCCESS(Status))
                {
                    Flags = 0;
                }

                EnogpioSetState(Control, Wnode->HistoricalContext, (UCHAR)Level, Flags);
            }
            else
            {
                //
                // The logger handle encodes the level in bits 23:16 and the flags in bits 63:32.
                //

                ULONGLONG Logger = Wnode->HistoricalContext;

                EnogpioSetState(Control, Logger, (UCHAR)(Logger >> 16), (ULONG)(Logger >> 32));
                Status = STATUS_SUCCESS;
            }
        }

        break;

    case IRP_MN_ENABLE_COLLECTION:
    case IRP_MN_DISABLE_COLLECTION:
        Status = STATUS_SUCCESS;
        break;

    case IRP_MN_REGINFO:
        if (Control == NULL)
        {
            Status = STATUS_WMI_GUID_NOT_FOUND;
        }
        else
        {
            ENOGPIO_WPP_CONTROL *Current = Control;
            PUNICODE_STRING Path = Control->RegistryPath;
            ULONG Count = 0;
            ULONG Required;
            ULONG PathOffset;
            ULONG Index;
            PWMIREGINFOW Info = (PWMIREGINFOW)Buffer;

            do
            {
                ++Count;
                Current = Current->Next;
            } while (Current != NULL && Count <= ENOGPIO_TRACE_MAX_CONTROL_GUIDS);

            if (Count > ENOGPIO_TRACE_MAX_CONTROL_GUIDS)
            {
                Status = STATUS_INVALID_PARAMETER;
                break;
            }

            //
            // WMIREGINFOW, one WMIREGGUIDW per control block, then the counted registry path.
            //

            Required = (ULONG)FIELD_OFFSET(WMIREGINFOW, WmiRegGuid) +
                       Count * (ULONG)sizeof(WMIREGGUIDW);
            PathOffset = Path != NULL ? Required : 0;
            if (Path != NULL)
            {
                Required += Path->Length + sizeof(USHORT);
            }

            if (Length < Required || Buffer == NULL)
            {
                if (Buffer != NULL && Length >= sizeof(ULONG))
                {
                    *(PULONG)Buffer = Required;
                    *Size = sizeof(ULONG);
                }

                Status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            RtlZeroMemory(Buffer, Required);
            Info->BufferSize = Required;
            Info->RegistryPath = PathOffset;
            Info->GuidCount = Count;
            if (Path != NULL)
            {
                PUCHAR Destination = (PUCHAR)Buffer + PathOffset;

                *(USHORT UNALIGNED *)Destination = Path->Length;
                RtlCopyMemory(Destination + sizeof(USHORT), Path->Buffer, Path->Length);
            }

            for (Index = 0; Index < Count; ++Index)
            {
                RtlCopyMemory(&Info->WmiRegGuid[Index].Guid, Control->ControlGuid, sizeof(GUID));
                Info->WmiRegGuid[Index].Flags =
                    WMIREG_FLAG_TRACE_CONTROL_GUID | WMIREG_FLAG_TRACED_GUID;
                EnogpioSetState(Control, 0, 0, 0);
                Control = Control->Next;
            }

            *Size = Required;
            Status = STATUS_SUCCESS;
        }

        break;
    }

    ExReleaseRundownProtection(&EnogpioRundown);
    return Status;
}

/*++

Routine Description:

    Resolve an exported kernel routine by name.

Arguments:

    Name - Supplies the routine name.

Return Value:

    The routine address, or NULL if it is not exported.

Environment:

    PASSIVE_LEVEL.

--*/

static PVOID
EnogpioResolve(
    _In_ PCWSTR Name
    )
{
    UNICODE_STRING String;

    RtlInitUnicodeString(&String, Name);
    return (PVOID)MmGetSystemRoutineAddress(&String);
}

/*++

Routine Description:

    Register the trace provider (original 0x00409000 and 0x004092c8). Suite 4 is used when
    EtwRegisterClassicProvider and EtwUnregister resolve on an NT 6+ kernel, suite 2 otherwise.

Arguments:

    None.

Return Value:

    STATUS_PROCEDURE_NOT_FOUND if no usable trace routines exist, otherwise the registration
    status. The caller treats failure as non-fatal.

Environment:

    PASSIVE_LEVEL, from DriverEntry.

--*/

NTSTATUS
EnogpioTraceInitialize(
    VOID
    )
{
    ENOGPIO_GET_VERSION GetVersion;
    ENOGPIO_REGISTER_CLASSIC RegisterClassic;
    ULONG MajorVersion = 0;
    NTSTATUS Status;

    ExInitializeRundownProtection(&EnogpioRundown);
    KeInitializeSpinLock(&EnogpioTraceLock);
    RtlZeroMemory(&EnogpioControl, sizeof(EnogpioControl));
    EnogpioControl.ControlGuid = &EnogpioControlGuid;
    EnogpioControl.FlagsLength = 1;
    EnogpioRegistered = FALSE;
    EnogpioSuite = ENOGPIO_TRACE_SUITE_NONE;
    EnogpioMessage = (ENOGPIO_TRACE_MESSAGE)(INT_PTR)EnogpioResolve(L"WmiTraceMessage");
    EnogpioQuery = (ENOGPIO_QUERY_TRACE)(INT_PTR)EnogpioResolve(L"WmiQueryTraceInformation");
    GetVersion = (ENOGPIO_GET_VERSION)(INT_PTR)EnogpioResolve(L"PsGetVersion");
    if (GetVersion != NULL)
    {
        GetVersion(&MajorVersion, NULL, NULL, NULL);
    }

    RegisterClassic = NULL;
    EnogpioUnregister = NULL;
    if (MajorVersion >= 6)
    {
        RegisterClassic =
            (ENOGPIO_REGISTER_CLASSIC)(INT_PTR)EnogpioResolve(L"EtwRegisterClassicProvider");
        EnogpioUnregister = (ENOGPIO_UNREGISTER_CLASSIC)(INT_PTR)EnogpioResolve(L"EtwUnregister");
    }

    if (EnogpioMessage == NULL)
    {
        return STATUS_PROCEDURE_NOT_FOUND;
    }

    if (RegisterClassic != NULL && EnogpioUnregister != NULL)
    {
        EnogpioSuite = ENOGPIO_TRACE_SUITE_ETW_CLASSIC;
        Status = RegisterClassic(&EnogpioControlGuid, 0, EnogpioClassicCallback, &EnogpioControl,
                                 &EnogpioControl.RegistrationHandle);
    }
    else if (EnogpioQuery != NULL)
    {
        EnogpioSuite = ENOGPIO_TRACE_SUITE_WMI;
        EnogpioControl.Callback = EnogpioWmiCallback;
        Status = IoWMIRegistrationControl(
            (PDEVICE_OBJECT)&EnogpioControl,
            ENOGPIO_WMIREG_FLAG_CALLBACK | ENOGPIO_WMIREG_FLAG_TRACE_PROVIDER |
                WMIREG_ACTION_REGISTER);
    }
    else
    {
        return STATUS_PROCEDURE_NOT_FOUND;
    }

    if (NT_SUCCESS(Status))
    {
        EnogpioRegistered = TRUE;
    }
    else
    {
        EnogpioSetState(&EnogpioControl, 0, 0, 0);
    }

    return Status;
}

/*++

Routine Description:

    Wait for in-flight trace calls, then unregister the provider, retrying every second until
    unregistration succeeds.

Arguments:

    None.

Return Value:

    None.

Environment:

    PASSIVE_LEVEL, from unload or a failed DriverEntry.

--*/

VOID
EnogpioTraceCleanup(
    VOID
    )
{
    NTSTATUS Status;
    LARGE_INTEGER Delay;

    ExWaitForRundownProtectionRelease(&EnogpioRundown);
    if (EnogpioRegistered)
    {
        Delay.QuadPart = ENOGPIO_TRACE_RETRY_INTERVAL_100NS;
        do
        {
            if (EnogpioSuite == ENOGPIO_TRACE_SUITE_ETW_CLASSIC)
            {
                Status = EnogpioUnregister(EnogpioControl.RegistrationHandle);
            }
            else
            {
                Status = IoWMIRegistrationControl(
                    (PDEVICE_OBJECT)&EnogpioControl,
                    ENOGPIO_WMIREG_FLAG_CALLBACK | WMIREG_ACTION_DEREGISTER);
            }

            if (NT_SUCCESS(Status))
            {
                break;
            }

            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "enogpio: trace unregister failed: 0x%08lx\n", Status);
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
        } while (TRUE);

        EnogpioRegistered = FALSE;
    }
}

/*++

Routine Description:

    Decide whether a record is enabled and, if so, enter rundown protection and select the
    message GUID. The original compares the enabled flags with the category bit and the enabled
    level with the call-site level.

Arguments:

    Category - Supplies ENOGPIO_TRACE_LIFECYCLE or ENOGPIO_TRACE_GPIO.

    Level - Supplies the call-site level threshold.

    Logger - Receives the logger handle.

    Guid - Receives the message GUID.

Return Value:

    TRUE if the record must be sent; the caller then releases rundown protection.

Environment:

    IRQL <= DISPATCH_LEVEL.

--*/

static BOOLEAN
EnogpioTraceBegin(
    _In_ ULONG Category,
    _In_ UCHAR Level,
    _Out_ ULONGLONG *Logger,
    _Out_ const GUID **Guid
    )
{
    KIRQL Irql;
    BOOLEAN Enabled;

    if ((Category != ENOGPIO_TRACE_LIFECYCLE && Category != ENOGPIO_TRACE_GPIO) ||
        !ExAcquireRundownProtection(&EnogpioRundown))
    {
        return FALSE;
    }

    KeAcquireSpinLock(&EnogpioTraceLock, &Irql);
    Enabled = EnogpioMessage != NULL && (EnogpioControl.Flags[0] & Category) != 0 &&
              EnogpioControl.Level >= Level;
    *Logger = EnogpioControl.Logger;
    KeReleaseSpinLock(&EnogpioTraceLock, Irql);
    if (!Enabled)
    {
        ExReleaseRundownProtection(&EnogpioRundown);
        return FALSE;
    }

    *Guid = Category == ENOGPIO_TRACE_GPIO ? &EnogpioGpioGuid : &EnogpioLifecycleGuid;
    return TRUE;
}

/*++

Routine Description:

    Send a record without payload (original helper 0x004014e0).

Arguments:

    Category - Supplies the trace category.

    Level - Supplies the call-site level threshold.

    Number - Supplies the message number.

Return Value:

    None.

--*/

VOID
EnogpioTrace0(
    _In_ ULONG Category,
    _In_ UCHAR Level,
    _In_ USHORT Number
    )
{
    ULONGLONG Logger;
    const GUID *Guid;

    if (EnogpioTraceBegin(Category, Level, &Logger, &Guid))
    {
        EnogpioMessage(Logger, ENOGPIO_TRACE_MESSAGE_FLAGS, Guid, Number, NULL);
        ExReleaseRundownProtection(&EnogpioRundown);
    }
}

/*++

Routine Description:

    Send a record with one ULONG payload (original helpers 0x00401500 and 0x00401710).

Arguments:

    Category - Supplies the trace category.

    Level - Supplies the call-site level threshold.

    Number - Supplies the message number.

    Value - Supplies the payload.

Return Value:

    None.

--*/

VOID
EnogpioTraceUlong(
    _In_ ULONG Category,
    _In_ UCHAR Level,
    _In_ USHORT Number,
    _In_ ULONG Value
    )
{
    ULONGLONG Logger;
    const GUID *Guid;

    if (EnogpioTraceBegin(Category, Level, &Logger, &Guid))
    {
        EnogpioMessage(Logger, ENOGPIO_TRACE_MESSAGE_FLAGS, Guid, Number, &Value, sizeof(Value),
                       NULL);
        ExReleaseRundownProtection(&EnogpioRundown);
    }
}

/*++

Routine Description:

    Send a record with two ULONG payloads (original helper 0x0040174c).

Arguments:

    Category - Supplies the trace category.

    Level - Supplies the call-site level threshold.

    Number - Supplies the message number.

    First - Supplies the first payload.

    Second - Supplies the second payload.

Return Value:

    None.

--*/

VOID
EnogpioTraceUlong2(
    _In_ ULONG Category,
    _In_ UCHAR Level,
    _In_ USHORT Number,
    _In_ ULONG First,
    _In_ ULONG Second
    )
{
    ULONGLONG Logger;
    const GUID *Guid;

    if (EnogpioTraceBegin(Category, Level, &Logger, &Guid))
    {
        EnogpioMessage(Logger, ENOGPIO_TRACE_MESSAGE_FLAGS, Guid, Number, &First, sizeof(First),
                       &Second, sizeof(Second), NULL);
        ExReleaseRundownProtection(&EnogpioRundown);
    }
}

/*++

Routine Description:

    Send the driver-entry record with the original build-date string (original helper
    0x00401534, lifecycle message 10).

Arguments:

    None.

Return Value:

    None.

--*/

VOID
EnogpioTraceStartup(
    VOID
    )
{
    static const char BuildDate[] = "06-02-2013";
    ULONGLONG Logger;
    const GUID *Guid;

    if (EnogpioTraceBegin(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_VERBOSE, &Logger, &Guid))
    {
        EnogpioMessage(Logger, ENOGPIO_TRACE_MESSAGE_FLAGS, Guid, EnogpioLifecycleMsgDriverEntry,
                       BuildDate, sizeof(BuildDate), NULL);
        ExReleaseRundownProtection(&EnogpioRundown);
    }
}
