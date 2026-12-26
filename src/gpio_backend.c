/*++

Module Name:

    gpio_backend.c

Abstract:

    GPIO and Serial-I2C backends for the private device controls: single-pin and masked reads
    through transient resource-hub targets, persistent read/write/polling targets, the polling
    worker thread and the Serial-I2C connection query.

    Original routine addresses are cited in each header. Deviations from the original are
    intentional safety changes and are listed in docs/recovery.md.

Environment:

    Kernel mode. The control backends run at PASSIVE_LEVEL from the sequential default queue (or
    from a system work item for polling controls), which the synchronous WDF sends require.

--*/

#include "enogpio_driver.h"
#include "enogpio_trace.h"
#include "control_internal.h"
#include "control_logic.h"

//
// GPIO class-extension controls sent to resource-hub targets (gpio.h). These are lower-target
// controls, not this driver's private IOCTLs.
//

#define ENOGPIO_GPIO_READ_PINS_IOCTL CTL_CODE(FILE_DEVICE_GPIO, 0, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define ENOGPIO_GPIO_WRITE_PINS_IOCTL                                                              \
    CTL_CODE(FILE_DEVICE_GPIO, 1, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define ENOGPIO_GPIO_CONTROLLER_SPECIFIC_IOCTL                                                     \
    CTL_CODE(FILE_DEVICE_GPIO, 2, METHOD_BUFFERED, FILE_ANY_ACCESS)

//
// PsCreateSystemThread access used by the original: GENERIC_ALL | STANDARD_RIGHTS_ALL.
//

#define ENOGPIO_THREAD_CREATE_ACCESS 0x101f0000UL

//
// Relative intervals in 100 ns units: 3 ms polling half-period, 1 s connection write timeout,
// 2 s connection read timeout, and 10 ms between retries of an unsignaled recovery-only wait.
//

#define ENOGPIO_POLL_INTERVAL_100NS (-30000LL)
#define ENOGPIO_CONNECTION_WRITE_TIMEOUT_100NS (-10000000LL)
#define ENOGPIO_CONNECTION_READ_TIMEOUT_100NS (-20000000LL)
#define ENOGPIO_WAIT_RETRY_INTERVAL_100NS (-100000LL)

//
// Pool tag 'ENO0' (bytes "0ONE" in memory), as in the original allocations.
//

#define ENOGPIO_POOL_TAG 0x454e4f30UL

//
// The masked read examines GPIO resources 1 through 5 (mask bits 0 through 4) and refuses to run
// unless six GPIO resources were recorded.
//

#define ENOGPIO_MASKED_PIN_COUNT 5U
#define ENOGPIO_MASKED_FIRST_RESOURCE 1U
#define ENOGPIO_MASKED_MIN_RESOURCES 6U

//
// Polling writes and the initial value written after opening the write target.
//

#define ENOGPIO_PIN_HIGH 1UL
#define ENOGPIO_PIN_LOW 0UL

//
// Serial-I2C response buffer read by the connection query.
//

#define ENOGPIO_CONNECTION_RESPONSE_LENGTH 100U

//
// Number of hexadecimal digits in a resource-hub path: one 64-bit connection ID.
//

#define ENOGPIO_RESOURCE_ID_DIGITS 16U

/*++

Routine Description:

    Create and open a device-parented GPIO resource target and store it in a persistent slot
    (original 0x0040296c).

    Unlike the original, a target that fails to open is deleted rather than retained, and a
    previously stored target is closed and deleted only after the replacement opened.

Arguments:

    Device - Supplies the device that owns the context and parents the target.

    ResourceIndex - Supplies the GPIO resource index from the caller's buffer.

    TargetSlot - Supplies the ENOGPIO_TARGET_SLOT to fill; it also selects the open access.

Return Value:

    STATUS_NO_SUCH_DEVICE for an out-of-range resource index, STATUS_INVALID_PARAMETER for an
    invalid slot, otherwise the WDF create or open status.

Environment:

    PASSIVE_LEVEL. Callers are serialized by the sequential queue.

--*/

static NTSTATUS
EnogpioCreateResourceTarget(
    _In_ WDFDEVICE Device,
    _In_ ULONG ResourceIndex,
    _In_ ULONG TargetSlot
    )
{
    static const WCHAR resource_hub_prefix[] = L"\\Device\\RESOURCE_HUB\\";
    static const WCHAR hexadecimal_digits[] = L"0123456789abcdef";
    WCHAR NameBuffer[RTL_NUMBER_OF(resource_hub_prefix) + ENOGPIO_RESOURCE_ID_DIGITS];
    UNICODE_STRING TargetName;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_IO_TARGET_OPEN_PARAMS OpenParams;
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    ENOGPIO_GPIO_RESOURCE *Resource;
    WDFIOTARGET Target;
    ULONGLONG ResourceId;
    ACCESS_MASK DesiredAccess;
    ULONG Index;
    NTSTATUS Status;

    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                  EnogpioGpioMsgTargetCreateBegin);

    Context = EnogpioGetDeviceContext(Device);
    if (ResourceIndex >= Context->resources.gpio_resource_count)
    {
        return STATUS_NO_SUCH_DEVICE;
    }

    //
    // The original checks the slot only after opening the target; every internal caller passes
    // a valid slot, so the check is made up front instead.
    //

    if (TargetSlot >= RTL_NUMBER_OF(Context->resource_targets))
    {
        return STATUS_INVALID_PARAMETER;
    }

    //
    // Build "\Device\RESOURCE_HUB\<16 lowercase hex digits>" from both ID halves, matching the
    // original "%0*I64x" formatting with a width of 16.
    //

    Resource = &Context->resources.gpio_resources[ResourceIndex];
    ResourceId = ((ULONGLONG)Resource->id_high << 32) | Resource->id_low;
    for (Index = 0; Index < RTL_NUMBER_OF(resource_hub_prefix) - 1; ++Index)
    {
        NameBuffer[Index] = resource_hub_prefix[Index];
    }

    for (Index = 0; Index < ENOGPIO_RESOURCE_ID_DIGITS; ++Index)
    {
        ULONG Shift = (15 - Index) * 4;
        NameBuffer[(RTL_NUMBER_OF(resource_hub_prefix) - 1) + Index] =
            hexadecimal_digits[(ResourceId >> Shift) & 0x0f];
    }

    NameBuffer[RTL_NUMBER_OF(NameBuffer) - 1] = L'\0';
    RtlInitUnicodeString(&TargetName, NameBuffer);

    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ExecutionLevel = WdfExecutionLevelInheritFromParent;
    Attributes.SynchronizationScope = WdfSynchronizationScopeInheritFromParent;
    Attributes.ParentObject = Device;
    Status = WdfIoTargetCreate(Device, &Attributes, &Target);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgTargetCreateFailed, (ULONG)Status);
        return Status;
    }

    DesiredAccess = (TargetSlot == EnogpioReadTarget) ? FILE_GENERIC_READ : FILE_GENERIC_WRITE;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&OpenParams, &TargetName, DesiredAccess);
    OpenParams.CreateDisposition = FILE_OPEN;
    OpenParams.CreateOptions = FILE_NON_DIRECTORY_FILE;
    Status = WdfIoTargetOpen(Target, &OpenParams);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgTargetOpenFailed, (ULONG)Status);
        WdfObjectDelete(Target);
        return Status;
    }

    //
    // Read, write and polling slots emit consecutive "opened" records.
    //

    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                  (USHORT)(EnogpioGpioMsgReadTargetOpened + TargetSlot));

    if (Context->resource_targets[TargetSlot] != NULL)
    {
        WdfIoTargetClose(Context->resource_targets[TargetSlot]);
        WdfObjectDelete(Context->resource_targets[TargetSlot]);
    }

    Context->resource_targets[TargetSlot] = Target;
    return Status;
}

/*++

Routine Description:

    Open a transient resource-hub target, send one synchronous GPIO control with the staged word
    as both input and output buffer, then release the request and target (original 0x00401794).

    The target is opened for write only for IOCTL_GPIO_WRITE_PINS; the read and
    controller-specific controls open it for read.

Arguments:

    Device - Supplies the device that parents the transient target.

    Ioctl - Supplies the GPIO class-extension control to send.

    Resource - Supplies the GPIO connection ID.

    Value - Supplies the staged word. For a successful read that returned data it receives the
        normalized low bit; it is left unchanged otherwise.

Return Value:

    The transfer or WDF object status. A successful read that returns no data fails with
    STATUS_UNSUCCESSFUL.

Environment:

    PASSIVE_LEVEL.

--*/

static NTSTATUS
EnogpioSendPinIoctl(
    _In_ WDFDEVICE Device,
    _In_ ULONG Ioctl,
    _In_ ENOGPIO_GPIO_RESOURCE *Resource,
    _Inout_ PULONG Value
    )
{
    static const WCHAR resource_hub_prefix[] = L"\\Device\\RESOURCE_HUB\\";
    static const WCHAR hexadecimal_digits[] = L"0123456789abcdef";
    WCHAR NameBuffer[RTL_NUMBER_OF(resource_hub_prefix) + ENOGPIO_RESOURCE_ID_DIGITS];
    UNICODE_STRING TargetName;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_IO_TARGET_OPEN_PARAMS OpenParams;
    WDFIOTARGET Target;
    WDFREQUEST Request;
    WDF_MEMORY_DESCRIPTOR MemoryDescriptor;
    ULONGLONG ResourceId;
    ACCESS_MASK DesiredAccess;
    ULONG TransferValue;
    ULONG_PTR BytesReturned;
    ULONG Index;
    NTSTATUS Status;

    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE, EnogpioGpioMsgTransferBegin);

    ResourceId = ((ULONGLONG)Resource->id_high << 32) | Resource->id_low;
    for (Index = 0; Index < RTL_NUMBER_OF(resource_hub_prefix) - 1; ++Index)
    {
        NameBuffer[Index] = resource_hub_prefix[Index];
    }

    for (Index = 0; Index < ENOGPIO_RESOURCE_ID_DIGITS; ++Index)
    {
        ULONG Shift = (15 - Index) * 4;
        NameBuffer[(RTL_NUMBER_OF(resource_hub_prefix) - 1) + Index] =
            hexadecimal_digits[(ResourceId >> Shift) & 0x0f];
    }

    NameBuffer[RTL_NUMBER_OF(NameBuffer) - 1] = L'\0';
    RtlInitUnicodeString(&TargetName, NameBuffer);

    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ExecutionLevel = WdfExecutionLevelInheritFromParent;
    Attributes.SynchronizationScope = WdfSynchronizationScopeInheritFromParent;
    Attributes.ParentObject = Device;
    Status = WdfIoTargetCreate(Device, &Attributes, &Target);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgTransferTargetFailed, (ULONG)Status);
        return Status;
    }

    DesiredAccess =
        (Ioctl == ENOGPIO_GPIO_WRITE_PINS_IOCTL) ? FILE_GENERIC_WRITE : FILE_GENERIC_READ;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&OpenParams, &TargetName, DesiredAccess);
    OpenParams.CreateDisposition = FILE_OPEN;
    OpenParams.CreateOptions = FILE_NON_DIRECTORY_FILE;
    Status = WdfIoTargetOpen(Target, &OpenParams);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgTransferOpenFailed, (ULONG)Status);
        goto ReleaseTarget;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ExecutionLevel = WdfExecutionLevelInheritFromParent;
    Attributes.SynchronizationScope = WdfSynchronizationScopeInheritFromParent;
    Status = WdfRequestCreate(&Attributes, Target, &Request);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgTransferRequestFailed, (ULONG)Status);
        goto ReleaseTarget;
    }

    //
    // Stage the caller's word locally so that only a successful, non-empty read updates it.
    //

    TransferValue = *Value;
    BytesReturned = 0;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&MemoryDescriptor, &TransferValue, sizeof(TransferValue));
    Status = WdfIoTargetSendIoctlSynchronously(Target, Request, Ioctl, &MemoryDescriptor,
                                               &MemoryDescriptor, NULL, &BytesReturned);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgTransferSendFailed, (ULONG)Status);
    }
    else
    {
        Status = WdfRequestGetStatus(Request);
        if (NT_SUCCESS(Status) && Ioctl == ENOGPIO_GPIO_READ_PINS_IOCTL)
        {
            if (BytesReturned == 0)
            {
                Status = STATUS_UNSUCCESSFUL;
            }
            else
            {
                *Value = (TransferValue & 1U) != 0 ? 1U : 0U;
                EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                              *Value != 0 ? EnogpioGpioMsgTransferReadHigh
                                          : EnogpioGpioMsgTransferReadLow);
                EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                              EnogpioGpioMsgTransferReadDone);
            }
        }
    }

    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                  EnogpioGpioMsgTransferRequestDeleted);
    WdfObjectDelete(Request);

ReleaseTarget:
    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                  EnogpioGpioMsgTransferTargetReleased);
    WdfIoTargetClose(Target);
    WdfObjectDelete(Target);
    return Status;
}

/*++

Routine Description:

    Read the selected active-low pins of GPIO resources 1 through 5 (original 0x00401e24). Each
    selected pin is read through its own transient target opened for read.

Arguments:

    Device - Supplies the device whose resource map is read.

    Mask - Supplies the exclusion mask: a set bit skips the corresponding pin.

    ObservedState - Supplies the caller-initialized observation and receives one set bit per pin
        that returned data with a low level.

Return Value:

    STATUS_INVALID_PARAMETER when fewer than six GPIO resources exist (no request is sent). The
    first object-creation, open or send failure. Otherwise the request status of the last
    attempted pin: an earlier request-status failure skips that pin but does not stop the scan.

Environment:

    PASSIVE_LEVEL.

--*/

static NTSTATUS
EnogpioReadMaskedPins(
    _In_ WDFDEVICE Device,
    _In_ ULONG Mask,
    _Inout_ PULONG ObservedState
    )
{
    static const WCHAR resource_hub_prefix[] = L"\\Device\\RESOURCE_HUB\\";
    static const WCHAR hexadecimal_digits[] = L"0123456789abcdef";
    WCHAR NameBuffer[RTL_NUMBER_OF(resource_hub_prefix) + ENOGPIO_RESOURCE_ID_DIGITS];
    UNICODE_STRING TargetName;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_IO_TARGET_OPEN_PARAMS OpenParams;
    WDF_MEMORY_DESCRIPTOR OutputDescriptor;
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    ENOGPIO_GPIO_RESOURCE *Resource;
    WDFIOTARGET Target;
    WDFREQUEST Request;
    ULONGLONG ResourceId;
    ULONG PinValue;
    ULONG_PTR BytesReturned;
    ULONG Pin;
    ULONG Index;
    NTSTATUS Status;

    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                  EnogpioGpioMsgMaskedReadBegin);

    Context = EnogpioGetDeviceContext(Device);
    if (Context->resources.gpio_resource_count < ENOGPIO_MASKED_MIN_RESOURCES)
    {
        return STATUS_INVALID_PARAMETER;
    }

    Target = NULL;
    Request = NULL;
    Status = STATUS_SUCCESS;

    //
    // The original stages these once, before the loop; each send rewrites the length and any
    // returned data.
    //

    PinValue = 1;
    BytesReturned = 0;

    for (Pin = 0; Pin < ENOGPIO_MASKED_PIN_COUNT; ++Pin)
    {
        if (!enogpio_control_pin_is_selected(Mask, Pin))
        {
            continue;
        }

        Resource = &Context->resources.gpio_resources[Pin + ENOGPIO_MASKED_FIRST_RESOURCE];
        ResourceId = ((ULONGLONG)Resource->id_high << 32) | Resource->id_low;
        for (Index = 0; Index < RTL_NUMBER_OF(resource_hub_prefix) - 1; ++Index)
        {
            NameBuffer[Index] = resource_hub_prefix[Index];
        }

        for (Index = 0; Index < ENOGPIO_RESOURCE_ID_DIGITS; ++Index)
        {
            ULONG Shift = (15 - Index) * 4;
            NameBuffer[(RTL_NUMBER_OF(resource_hub_prefix) - 1) + Index] =
                hexadecimal_digits[(ResourceId >> Shift) & 0x0f];
        }

        NameBuffer[RTL_NUMBER_OF(NameBuffer) - 1] = L'\0';
        RtlInitUnicodeString(&TargetName, NameBuffer);

        WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
        Attributes.ExecutionLevel = WdfExecutionLevelInheritFromParent;
        Attributes.SynchronizationScope = WdfSynchronizationScopeInheritFromParent;
        Attributes.ParentObject = Device;
        Status = WdfIoTargetCreate(Device, &Attributes, &Target);
        if (!NT_SUCCESS(Status))
        {
            Target = NULL;
            EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                              EnogpioGpioMsgMaskedTargetFailed, (ULONG)Status);
            goto Exit;
        }

        WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&OpenParams, &TargetName, FILE_GENERIC_READ);
        OpenParams.CreateDisposition = FILE_OPEN;
        OpenParams.CreateOptions = FILE_NON_DIRECTORY_FILE;
        Status = WdfIoTargetOpen(Target, &OpenParams);
        if (!NT_SUCCESS(Status))
        {
            EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                              EnogpioGpioMsgMaskedOpenFailed, (ULONG)Status);
            goto Exit;
        }

        WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
        Attributes.ExecutionLevel = WdfExecutionLevelInheritFromParent;
        Attributes.SynchronizationScope = WdfSynchronizationScopeInheritFromParent;
        Status = WdfRequestCreate(&Attributes, Target, &Request);
        if (!NT_SUCCESS(Status))
        {
            Request = NULL;
            EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                              EnogpioGpioMsgMaskedRequestFailed, (ULONG)Status);
            goto Exit;
        }

        //
        // Read-only transfer: no input buffer, the pin word is the output buffer.
        //

        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&OutputDescriptor, &PinValue, sizeof(PinValue));
        Status = WdfIoTargetSendIoctlSynchronously(Target, Request, ENOGPIO_GPIO_READ_PINS_IOCTL,
                                                   NULL, &OutputDescriptor, NULL, &BytesReturned);
        if (!NT_SUCCESS(Status))
        {
            EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                              EnogpioGpioMsgMaskedSendFailed, (ULONG)Status);
            goto Exit;
        }

        //
        // An empty response is no observation; a low level sets the pin's bit.
        //

        Status = WdfRequestGetStatus(Request);
        if (NT_SUCCESS(Status))
        {
            EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioGpioMsgMaskedReadCompleted);

            if (BytesReturned != 0)
            {
                if ((PinValue & 1U) != 0)
                {
                    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                                  EnogpioGpioMsgMaskedPinHigh);
                }
                else
                {
                    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                                  EnogpioGpioMsgMaskedPinLow);
                    *ObservedState = enogpio_control_accumulate_pin_state(
                        *ObservedState, Pin, (uint32_t)BytesReturned, PinValue);
                }
            }
        }

        //
        // Release this pin's objects and continue, whatever the request status was.
        //

        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                      EnogpioGpioMsgMaskedPinReleased);
        WdfObjectDelete(Request);
        Request = NULL;
        WdfIoTargetClose(Target);
        WdfObjectDelete(Target);
        Target = NULL;
    }

    return Status;

Exit:
    if (Request != NULL)
    {
        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                      EnogpioGpioMsgMaskedRequestDeleted);
        WdfObjectDelete(Request);
    }

    if (Target != NULL)
    {
        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                      EnogpioGpioMsgMaskedTargetReleased);
        WdfIoTargetClose(Target);
        WdfObjectDelete(Target);
    }

    return Status;
}

/*++

Routine Description:

    Write a high level through the newly opened persistent write target (original 0x00402218).

    The original retains the request when the send fails; the recovery deletes it on every path.

Arguments:

    Device - Supplies the device whose write target is used.

Return Value:

    STATUS_UNSUCCESSFUL if no write target exists (recovery-only guard; unreachable after a
    successful open), otherwise the request-creation, send or request status.

Environment:

    PASSIVE_LEVEL.

--*/

static NTSTATUS
EnogpioSendInitialWrite(
    _In_ WDFDEVICE Device
    )
{
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDFREQUEST Request;
    WDF_MEMORY_DESCRIPTOR InputDescriptor;
    ULONG InputValue;
    ULONG_PTR BytesReturned;
    NTSTATUS Status;

    Context = EnogpioGetDeviceContext(Device);
    if (Context->resource_targets[EnogpioWriteTarget] == NULL)
    {
        return STATUS_UNSUCCESSFUL;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ExecutionLevel = WdfExecutionLevelInheritFromParent;
    Attributes.SynchronizationScope = WdfSynchronizationScopeInheritFromParent;
    Status = WdfRequestCreate(&Attributes, Context->resource_targets[EnogpioWriteTarget], &Request);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioGpioMsgInitialRequestFailed, (ULONG)Status);
        return Status;
    }

    InputValue = ENOGPIO_PIN_HIGH;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&InputDescriptor, &InputValue, sizeof(InputValue));
    Status = WdfIoTargetSendIoctlSynchronously(
        Context->resource_targets[EnogpioWriteTarget], Request, ENOGPIO_GPIO_WRITE_PINS_IOCTL,
        &InputDescriptor, NULL, NULL, &BytesReturned);
    if (NT_SUCCESS(Status))
    {
        Status = WdfRequestGetStatus(Request);
        if (NT_SUCCESS(Status))
        {
            EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioGpioMsgInitialWriteSucceeded);
        }

        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                      EnogpioGpioMsgInitialRequestDeleted);
    }
    else
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioGpioMsgInitialSendFailed, (ULONG)Status);
    }

    WdfObjectDelete(Request);
    return Status;
}

/*++

Routine Description:

    Snapshot control (offset 0x00, original 0x004023c0): decode the optional baseline and mask,
    read the masked pins and return the five-word result record.

    The original leaves the record's second word uninitialized; the recovery zeroes it.

Arguments:

    Request - Supplies the buffered request. The output buffer must be at least as long as the
        input buffer; its first word must be zero, its second word counts the optional baseline
        and mask words that follow.

    Queue - Supplies the queue whose device is used.

    InputBufferLength - Supplies the input length that gates the optional fields.

    Information - Receives the record size before the final copy, as in the original.

Return Value:

    STATUS_NO_MEMORY, STATUS_NOT_SUPPORTED (no device or nonzero first word), or the buffer,
    masked-read or copy status.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
EnogpioControlReadSnapshot(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue,
    _In_ size_t InputBufferLength,
    _Out_ PULONG_PTR Information
    )
{
    WDFDEVICE Device;
    WDFMEMORY OutputMemory;
    uint32_t *OutputBuffer;
    PULONG Record;
    ULONG RequestedMask;
    ULONG BaselineState;
    ULONG ObservedState;
    uint32_t LogicBaseline;
    uint32_t LogicMask;
    NTSTATUS Status;

    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE, EnogpioGpioMsgSnapshotBegin);

    Record = (PULONG)ExAllocatePoolWithTag(NonPagedPoolNx,
                                           ENOGPIO_SNAPSHOT_WORD_COUNT * sizeof(*Record),
                                           ENOGPIO_POOL_TAG);
    if (Record == NULL)
    {
        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                      EnogpioGpioMsgSnapshotNoMemory);
        return STATUS_NO_MEMORY;
    }

    Status = STATUS_NOT_SUPPORTED;
    Device = WdfIoQueueGetDevice(Queue);
    if (Device == NULL)
    {
        goto Exit;
    }

    //
    // The original requires the output buffer to cover the input length.
    //

    Status =
        WdfRequestRetrieveOutputBuffer(Request, InputBufferLength, (PVOID *)&OutputBuffer, NULL);
    if (!NT_SUCCESS(Status))
    {
        goto Exit;
    }

    Status = WdfRequestRetrieveOutputMemory(Request, &OutputMemory);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgSnapshotMemoryFailed, (ULONG)Status);
        goto Exit;
    }

    if (OutputBuffer[0] != 0)
    {
        Status = STATUS_NOT_SUPPORTED;
        goto Exit;
    }

    //
    // Optional fields are read only after their input-length and field-count gates.
    //

    enogpio_control_decode_masked_read((ULONG)InputBufferLength, OutputBuffer,
                                       &LogicBaseline, &LogicMask);
    BaselineState = (ULONG)LogicBaseline;
    RequestedMask = (ULONG)LogicMask;
    if (InputBufferLength >= ENOGPIO_SNAPSHOT_MASK_INPUT_LENGTH && OutputBuffer[1] >= 2)
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioGpioMsgSnapshotBaseline, BaselineState);
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioGpioMsgSnapshotMask, RequestedMask);
    }
    else if (InputBufferLength >= ENOGPIO_SNAPSHOT_BASELINE_INPUT_LENGTH && OutputBuffer[1] >= 1)
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioGpioMsgSnapshotBaselineOnly, BaselineState);
    }
    else
    {
        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                      EnogpioGpioMsgSnapshotNoFields);
    }

    ObservedState = 0;
    Status = EnogpioReadMaskedPins(Device, RequestedMask, &ObservedState);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgSnapshotReadFailed, (ULONG)Status);
        goto Exit;
    }

    enogpio_control_build_snapshot(ObservedState, BaselineState, (uint32_t *)Record);
    *Information = ENOGPIO_SNAPSHOT_WORD_COUNT * sizeof(*Record);
    Status = WdfMemoryCopyFromBuffer(OutputMemory, 0, Record,
                                     ENOGPIO_SNAPSHOT_WORD_COUNT * sizeof(*Record));
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgSnapshotCopyFailed, (ULONG)Status);
    }

Exit:
    ExFreePoolWithTag(Record, ENOGPIO_POOL_TAG);
    return Status;
}

/*++

Routine Description:

    First-pin read control (offset 0x0c, original 0x00401bec): read GPIO resource 0 only when the
    caller's first output word is zero, then return the inverted (active-low) bit.

Arguments:

    Request - Supplies the buffered request; one output word is required.

    Queue - Supplies the queue whose device is used.

Return Value:

    STATUS_NO_MEMORY, STATUS_NOT_SUPPORTED (no device or nonzero first word), or the buffer,
    transfer or copy status.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
EnogpioControlReadFirstPin(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    )
{
    WDFDEVICE Device;
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    WDFMEMORY OutputMemory;
    PULONG ExistingValue;
    PULONG CopiedValue;
    ULONG PinValue;
    NTSTATUS Status;

    CopiedValue =
        (PULONG)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*CopiedValue), ENOGPIO_POOL_TAG);
    if (CopiedValue == NULL)
    {
        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                      EnogpioGpioMsgReadFirstNoMemory);
        return STATUS_NO_MEMORY;
    }

    Status = STATUS_NOT_SUPPORTED;
    Device = WdfIoQueueGetDevice(Queue);
    if (Device == NULL)
    {
        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                      EnogpioGpioMsgReadFirstNoDevice);
        goto Exit;
    }

    Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*ExistingValue),
                                            (PVOID *)&ExistingValue, NULL);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgReadFirstBufferFailed, (ULONG)Status);
        goto Exit;
    }

    Status = WdfRequestRetrieveOutputMemory(Request, &OutputMemory);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgReadFirstMemoryFailed, (ULONG)Status);
        goto Exit;
    }

    Context = EnogpioGetDeviceContext(Device);
    if (!enogpio_control_default_read_required(*ExistingValue))
    {
        Status = STATUS_NOT_SUPPORTED;
        goto Exit;
    }

    PinValue = 0;
    Status = EnogpioSendPinIoctl(Device, ENOGPIO_GPIO_READ_PINS_IOCTL,
                                 &Context->resources.gpio_resources[0], &PinValue);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgReadFirstTransferFailed, (ULONG)Status);
        goto Exit;
    }

    *CopiedValue = enogpio_control_active_low_value(PinValue);
    Status = WdfMemoryCopyFromBuffer(OutputMemory, 0, CopiedValue, sizeof(*CopiedValue));
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgReadFirstCopyFailed, (ULONG)Status);
    }

Exit:
    ExFreePoolWithTag(CopiedValue, ENOGPIO_POOL_TAG);
    return Status;
}

/*++

Routine Description:

    Indexed read control (offset 0x10, original 0x00402764): interpret the first output word as
    a GPIO resource index and replace it with that pin's normalized low bit.

Arguments:

    Request - Supplies the buffered request; two output words are required, although only the
        first is used.

    Queue - Supplies the queue whose device is used.

Return Value:

    STATUS_NO_MEMORY, STATUS_NOT_SUPPORTED (no device), STATUS_NO_SUCH_DEVICE (index out of
    range), or the buffer, transfer or copy status.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
EnogpioControlReadPinByIndex(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    )
{
    WDFDEVICE Device;
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    WDFMEMORY OutputMemory;
    PULONG ResourceIndex;
    PULONG CopiedValue;
    ULONG PinValue;
    NTSTATUS Status;

    CopiedValue =
        (PULONG)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*CopiedValue), ENOGPIO_POOL_TAG);
    if (CopiedValue == NULL)
    {
        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                      EnogpioGpioMsgReadIndexNoMemory);
        return STATUS_NO_MEMORY;
    }

    Status = STATUS_NOT_SUPPORTED;
    Device = WdfIoQueueGetDevice(Queue);
    if (Device == NULL)
    {
        goto Exit;
    }

    Status = WdfRequestRetrieveOutputBuffer(Request, ENOGPIO_TWO_WORD_BUFFER_LENGTH,
                                            (PVOID *)&ResourceIndex, NULL);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgReadIndexBufferFailed, (ULONG)Status);
        goto Exit;
    }

    Status = WdfRequestRetrieveOutputMemory(Request, &OutputMemory);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgReadIndexMemoryFailed, (ULONG)Status);
        goto Exit;
    }

    Context = EnogpioGetDeviceContext(Device);
    if (!enogpio_control_resource_index_valid(*ResourceIndex,
                                              Context->resources.gpio_resource_count))
    {
        Status = STATUS_NO_SUCH_DEVICE;
        goto Exit;
    }

    PinValue = 0;
    Status = EnogpioSendPinIoctl(Device, ENOGPIO_GPIO_READ_PINS_IOCTL,
                                 &Context->resources.gpio_resources[*ResourceIndex], &PinValue);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgReadIndexTransferFailed, (ULONG)Status);
        goto Exit;
    }

    *CopiedValue = PinValue;
    Status = WdfMemoryCopyFromBuffer(OutputMemory, 0, CopiedValue, sizeof(*CopiedValue));
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgReadIndexCopyFailed, (ULONG)Status);
    }

Exit:
    ExFreePoolWithTag(CopiedValue, ENOGPIO_POOL_TAG);
    return Status;
}

/*++

Routine Description:

    Write one byte to the Serial-I2C connection target with a one-second timeout (original
    0x004035d8). The byte is carried in a one-byte framework memory object.

Arguments:

    Target - Supplies the opened connection target.

    MemoryCount - Supplies the byte to write (the low byte of the caller's second word).

Return Value:

    The memory-creation or write status.

Environment:

    PASSIVE_LEVEL.

--*/

static NTSTATUS
EnogpioWriteConnectionByte(
    _In_ WDFIOTARGET Target,
    _In_ UCHAR MemoryCount
    )
{
    WDFMEMORY Memory;
    WDF_MEMORY_DESCRIPTOR Descriptor;
    WDF_REQUEST_SEND_OPTIONS SendOptions;
    PUCHAR Buffer;
    ULONG_PTR BytesWritten;
    NTSTATUS Status;

    Memory = NULL;
    Buffer = NULL;
    Status = WdfMemoryCreate(WDF_NO_OBJECT_ATTRIBUTES, NonPagedPoolNx, ENOGPIO_POOL_TAG,
                             sizeof(*Buffer), &Memory, (PVOID *)&Buffer);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgConnWriteMemoryFailed, (ULONG)Status);
        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE, EnogpioGpioMsgConnWriteEnd);
        return Status;
    }

    *Buffer = MemoryCount;
    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE, EnogpioGpioMsgConnWriteBegin);
    EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE, EnogpioGpioMsgConnWriteByte,
                      MemoryCount);
    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE, EnogpioGpioMsgConnWriteSend);

    WDF_MEMORY_DESCRIPTOR_INIT_HANDLE(&Descriptor, Memory, 0);
    WDF_REQUEST_SEND_OPTIONS_INIT(&SendOptions, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    SendOptions.Timeout = ENOGPIO_CONNECTION_WRITE_TIMEOUT_100NS;
    BytesWritten = 0;
    Status = WdfIoTargetSendWriteSynchronously(Target, NULL, &Descriptor, NULL, &SendOptions,
                                               &BytesWritten);

    EnogpioTraceUlong2(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                       EnogpioGpioMsgConnWriteResult, (ULONG)BytesWritten, 1);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgConnWriteFailed, (ULONG)Status);
    }

    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE, EnogpioGpioMsgConnWriteEnd);
    WdfObjectDelete(Memory);
    return Status;
}

/*++

Routine Description:

    Create and open the device-parented connection target for the first Serial-I2C resource, once
    (part of original 0x004037dc). An existing target is reused even if its open failed: like the
    original, an open failure leaves the created target in the context.

Arguments:

    Device - Supplies the device that parents the target.

    Context - Supplies the device context holding the connection list and target.

Return Value:

    STATUS_NO_SUCH_DEVICE with no Serial-I2C resource, STATUS_SUCCESS if a target already
    exists, otherwise the WDF create or open status.

Environment:

    PASSIVE_LEVEL.

--*/

static NTSTATUS
EnogpioCreateConnectionTarget(
    _In_ WDFDEVICE Device,
    _Inout_ PENOGPIO_DRV_DEVICE_EXTENSION Context
    )
{
    static const WCHAR resource_hub_prefix[] = L"\\Device\\RESOURCE_HUB\\";
    static const WCHAR hexadecimal_digits[] = L"0123456789abcdef";
    WCHAR NameBuffer[RTL_NUMBER_OF(resource_hub_prefix) + ENOGPIO_RESOURCE_ID_DIGITS];
    UNICODE_STRING TargetName;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_IO_TARGET_OPEN_PARAMS OpenParams;
    ENOGPIO_SERIAL_I2C_RESOURCE *Connection;
    ULONGLONG ResourceId;
    ULONG Index;
    NTSTATUS Status;

    if (Context->resources.serial_i2c_resource_count == 0)
    {
        return STATUS_NO_SUCH_DEVICE;
    }

    if (Context->connection_target != NULL)
    {
        return STATUS_SUCCESS;
    }

    Connection = &Context->resources.serial_i2c_resources[0];
    ResourceId = ((ULONGLONG)Connection->id_high << 32) | Connection->id_low;
    for (Index = 0; Index < RTL_NUMBER_OF(resource_hub_prefix) - 1; ++Index)
    {
        NameBuffer[Index] = resource_hub_prefix[Index];
    }

    for (Index = 0; Index < ENOGPIO_RESOURCE_ID_DIGITS; ++Index)
    {
        ULONG Shift = (15 - Index) * 4;
        NameBuffer[(RTL_NUMBER_OF(resource_hub_prefix) - 1) + Index] =
            hexadecimal_digits[(ResourceId >> Shift) & 0x0f];
    }

    NameBuffer[RTL_NUMBER_OF(NameBuffer) - 1] = L'\0';
    RtlInitUnicodeString(&TargetName, NameBuffer);

    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ExecutionLevel = WdfExecutionLevelInheritFromParent;
    Attributes.SynchronizationScope = WdfSynchronizationScopeInheritFromParent;
    Attributes.ParentObject = Device;
    Status = WdfIoTargetCreate(Device, &Attributes, &Context->connection_target);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgQueryTargetFailed, (ULONG)Status);
        return Status;
    }

    //
    // Exclusive, full-access open of the controller connection.
    //

    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&OpenParams, &TargetName, FILE_ALL_ACCESS);
    OpenParams.ShareAccess = 0;
    OpenParams.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    OpenParams.CreateDisposition = FILE_OPEN;
    OpenParams.CreateOptions = FILE_NON_DIRECTORY_FILE;
    Status = WdfIoTargetOpen(Context->connection_target, &OpenParams);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgQueryOpenFailed, (ULONG)Status);
    }

    return Status;
}

/*++

Routine Description:

    Connection query control (offset 0x2c, original 0x004037dc): write the low byte of the
    caller's second word to the Serial-I2C connection, read up to 100 response bytes with a
    two-second timeout and return the first byte as a word.

    The original retains the target request when the write or read fails; the recovery deletes
    it on every path.

Arguments:

    Request - Supplies the buffered request; two output words are required.

    Queue - Supplies the queue whose device is used.

Return Value:

    STATUS_UNSUCCESSFUL (no device), STATUS_NO_SUCH_DEVICE (no Serial-I2C resource; nothing is
    copied), or the buffer, target, write, read or copy status.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
EnogpioControlQueryConnection(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    )
{
    WDFDEVICE Device;
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDFMEMORY OutputMemory;
    WDFREQUEST TargetRequest;
    WDF_MEMORY_DESCRIPTOR OutputDescriptor;
    WDF_REQUEST_SEND_OPTIONS SendOptions;
    PVOID OutputBuffer;
    ULONG OutputValue;
    ULONG Index;
    UCHAR Response[ENOGPIO_CONNECTION_RESPONSE_LENGTH];
    ULONG_PTR BytesRead;
    NTSTATUS Status;

    Device = WdfIoQueueGetDevice(Queue);
    if (Device == NULL)
    {
        return STATUS_UNSUCCESSFUL;
    }

    //
    // A pointer-sized receiver keeps ARM64 from overwriting the stack (the original used a
    // four-byte slot, which is pointer-sized on ARM32).
    //

    Status = WdfRequestRetrieveOutputBuffer(Request, ENOGPIO_TWO_WORD_BUFFER_LENGTH, &OutputBuffer,
                                            NULL);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgQueryBufferFailed, (ULONG)Status);
        return Status;
    }

    Status = WdfRequestRetrieveOutputMemory(Request, &OutputMemory);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgQueryMemoryFailed, (ULONG)Status);
        return Status;
    }

    Context = EnogpioGetDeviceContext(Device);
    OutputValue = 0;
    if (Context->resources.serial_i2c_resource_count != 0)
    {
        Status = EnogpioCreateConnectionTarget(Device, Context);
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }

        WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
        Attributes.ExecutionLevel = WdfExecutionLevelInheritFromParent;
        Attributes.SynchronizationScope = WdfSynchronizationScopeInheritFromParent;
        Status = WdfRequestCreate(&Attributes, Context->connection_target, &TargetRequest);
        if (!NT_SUCCESS(Status))
        {
            EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                              EnogpioGpioMsgQueryRequestFailed, (ULONG)Status);
            return Status;
        }

        Status = EnogpioWriteConnectionByte(Context->connection_target,
                                            (UCHAR)((PULONG)OutputBuffer)[1]);
        if (!NT_SUCCESS(Status))
        {
            EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                              EnogpioGpioMsgQueryWriteFailed, (ULONG)Status);
            WdfObjectDelete(TargetRequest);
            return Status;
        }

        RtlZeroMemory(Response, sizeof(Response));
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&OutputDescriptor, Response, sizeof(Response));
        WDF_REQUEST_SEND_OPTIONS_INIT(&SendOptions, WDF_REQUEST_SEND_OPTION_TIMEOUT);
        SendOptions.Timeout = ENOGPIO_CONNECTION_READ_TIMEOUT_100NS;
        BytesRead = 0;
        Status =
            WdfIoTargetSendReadSynchronously(Context->connection_target, TargetRequest,
                                             &OutputDescriptor, NULL, &SendOptions, &BytesRead);
        if (!NT_SUCCESS(Status))
        {
            EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                              EnogpioGpioMsgQueryReadFailed, (ULONG)Status);
            WdfObjectDelete(TargetRequest);
            return Status;
        }

        //
        // The original traces the full response buffer, not just the bytes read.
        //

        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioGpioMsgQueryBytesRead, (ULONG)BytesRead);
        for (Index = 0; Index < RTL_NUMBER_OF(Response); ++Index)
        {
            EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                              EnogpioGpioMsgQueryResponseByte, Response[Index]);
        }

        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                      EnogpioGpioMsgQueryRequestDeleted);
        WdfObjectDelete(TargetRequest);
        OutputValue = Response[0];
    }
    else
    {
        return STATUS_NO_SUCH_DEVICE;
    }

    Status = WdfMemoryCopyFromBuffer(OutputMemory, 0, &OutputValue, sizeof(OutputValue));
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgQueryCopyFailed, (ULONG)Status);
    }

    return Status;
}

static VOID
EnogpioWaitForPollingObject(
    _In_ PVOID Object,
    _In_ BOOLEAN TraceStop
    );

/*++

Routine Description:

    Recovery-only worker start-up hand-off: reference and publish the worker's own thread object,
    then close the creation handle in system-thread context once the starter has stored it.

Arguments:

    Context - Supplies the device context that receives the thread object and close status.

Return Value:

    None. The close status is published in polling_thread_close_status.

Environment:

    PASSIVE_LEVEL, on the polling system thread.

--*/

static VOID
EnogpioPublishPollingThread(
    _Inout_ PENOGPIO_DRV_DEVICE_EXTENSION Context
    )
{
    PVOID Thread = PsGetCurrentThread();

    ObReferenceObject(Thread);
    Context->polling_thread_object = Thread;
    EnogpioWaitForPollingObject(&Context->polling_handle_ready, FALSE);
    Context->polling_thread_close_status = ZwClose(Context->polling_thread_handle);
    if (NT_SUCCESS(Context->polling_thread_close_status))
    {
        Context->polling_thread_handle = NULL;
    }

    KeSetEvent(&Context->polling_thread_ready, IO_NO_INCREMENT, FALSE);
}

/*++

Routine Description:

    Polling worker (original 0x00402d74): while the active flag is set, write high, delay 3 ms,
    write low, delay 3 ms. The low write is checked only after its delay, as in the original.

    Unlike the original, the active flag is set by the starter before thread creation, and the
    worker publishes its own referenced thread object before polling.

Arguments:

    StartContext - Supplies the device context, its polling target and its reusable request.

Return Value:

    None. The thread terminates with the final transfer status.

Environment:

    PASSIVE_LEVEL, system thread.

--*/

static VOID NTAPI
EnogpioPollingThread(
    _In_ PVOID StartContext
    )
{
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    WDF_MEMORY_DESCRIPTOR InputDescriptor;
    LARGE_INTEGER Interval;
    ULONG HighValue;
    ULONG LowValue;
    ULONG_PTR BytesReturned;
    NTSTATUS Status;

    Context = (PENOGPIO_DRV_DEVICE_EXTENSION)StartContext;
    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                  EnogpioGpioMsgPollingWorkerStarted);

    EnogpioPublishPollingThread(Context);
    if (!NT_SUCCESS(Context->polling_thread_close_status))
    {
        PsTerminateSystemThread(Context->polling_thread_close_status);
        return;
    }

    //
    // Separate high and low words, as in the original (stack slots 0x14 and 0x18).
    //

    Status = STATUS_UNSUCCESSFUL;
    HighValue = ENOGPIO_PIN_HIGH;
    LowValue = ENOGPIO_PIN_LOW;
    while (ReadAcquire8(&Context->polling_active) == 1)
    {
        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE, EnogpioGpioMsgPollingCycle);

        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&InputDescriptor, &HighValue, sizeof(HighValue));
        Status = WdfIoTargetSendIoctlSynchronously(
            Context->resource_targets[EnogpioPollingTarget], Context->polling_request,
            ENOGPIO_GPIO_WRITE_PINS_IOCTL,
            &InputDescriptor, NULL, NULL, &BytesReturned);
        if (!NT_SUCCESS(Status))
        {
            EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                              EnogpioGpioMsgPollingHighSendFailed, (ULONG)Status);
            goto Exit;
        }

        Status = WdfRequestGetStatus(Context->polling_request);
        if (!NT_SUCCESS(Status))
        {
            EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgPollingHighStatusFailed);
            goto Exit;
        }

        Interval.QuadPart = ENOGPIO_POLL_INTERVAL_100NS;
        (void)KeDelayExecutionThread(KernelMode, TRUE, &Interval);

        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&InputDescriptor, &LowValue, sizeof(LowValue));
        Status = WdfIoTargetSendIoctlSynchronously(
            Context->resource_targets[EnogpioPollingTarget], Context->polling_request,
            ENOGPIO_GPIO_WRITE_PINS_IOCTL,
            &InputDescriptor, NULL, NULL, &BytesReturned);
        Interval.QuadPart = ENOGPIO_POLL_INTERVAL_100NS;
        (void)KeDelayExecutionThread(KernelMode, TRUE, &Interval);
        if (!NT_SUCCESS(Status))
        {
            EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                              EnogpioGpioMsgPollingLowSendFailed, (ULONG)Status);
            goto Exit;
        }

        Status = WdfRequestGetStatus(Context->polling_request);
        if (!NT_SUCCESS(Status))
        {
            EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgPollingLowStatusFailed);
            goto Exit;
        }
    }

Exit:
    if (!NT_SUCCESS(Status) && ReadAcquire8(&Context->polling_active) == 1)
    {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "enogpio: polling worker stopped after an I/O failure\n");
    }

    PsTerminateSystemThread(Status);
}

/*++

Routine Description:

    Recovery-only nonalertable, untimed wait that retries until the object is signaled. Only
    STATUS_SUCCESS permits progress, so objects owned by a running worker are never released.

Arguments:

    Object - Supplies the dispatcher object (thread or event) to wait for.

    TraceStop - Supplies TRUE to emit the original stop-wait failure record on a failure status.

Return Value:

    None.

Environment:

    PASSIVE_LEVEL. May wait indefinitely if a lower driver never completes the worker's request.

--*/

static VOID
EnogpioWaitForPollingObject(
    _In_ PVOID Object,
    _In_ BOOLEAN TraceStop
    )
{
    LARGE_INTEGER Interval;
    NTSTATUS Status;

    for (;;)
    {
        Status = KeWaitForSingleObject(Object, Executive, KernelMode, FALSE, NULL);
        if (Status == STATUS_SUCCESS)
        {
            return;
        }

        if (TraceStop && !NT_SUCCESS(Status))
        {
            EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                              EnogpioGpioMsgStopWaitFailed, (ULONG)Status);
        }

        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "enogpio: polling wait did not signal: 0x%08lx\n", (ULONG)Status);
        Interval.QuadPart = ENOGPIO_WAIT_RETRY_INTERVAL_100NS;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &Interval);
    }
}

/*++

Routine Description:

    Stop polling (original 0x00402fec): clear the active flag, join the worker, then release the
    polling request and, unless kept, close and delete the write and polling targets in that
    order.

    Deviations: the wait is retried rather than abandoned; the released thread and request
    pointers are cleared; failed startup and removal rundown may purge the polling target first.
    The original stop records are emitted only for a normal (non-purging) stop.

Arguments:

    Context - Supplies the device context that owns the polling objects.

    KeepTargets - Supplies TRUE to leave the targets for the caller to release.

    PurgeTarget - Supplies TRUE for failed startup or removal rundown, to cancel the worker's
        outstanding I/O before waiting. Normal stop lets an in-flight high/low cycle finish.

Return Value:

    STATUS_SUCCESS.

Environment:

    PASSIVE_LEVEL. Callers are serialized by the queue or by PnP.

--*/

static NTSTATUS
EnogpioStopPolling(
    _Inout_ PENOGPIO_DRV_DEVICE_EXTENSION Context,
    _In_ BOOLEAN KeepTargets,
    _In_ BOOLEAN PurgeTarget
    )
{
    WriteRelease8(&Context->polling_active, 0);
    if (PurgeTarget && Context->polling_thread_object != NULL &&
        Context->resource_targets[EnogpioPollingTarget] != NULL)
    {
        WdfIoTargetPurge(Context->resource_targets[EnogpioPollingTarget], WdfIoTargetPurgeIo);
    }

    if (Context->polling_thread_object == NULL)
    {
        if (!PurgeTarget)
        {
            EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioGpioMsgStopNoThread);
        }

        return STATUS_SUCCESS;
    }

    EnogpioWaitForPollingObject(Context->polling_thread_object, !PurgeTarget);
    ObfDereferenceObject(Context->polling_thread_object);
    Context->polling_thread_object = NULL;

    if (Context->polling_request != NULL)
    {
        if (!PurgeTarget)
        {
            EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioGpioMsgStopRequestDeleted);
        }

        WdfObjectDelete(Context->polling_request);
        Context->polling_request = NULL;
    }

    if (KeepTargets)
    {
        return STATUS_SUCCESS;
    }

    if (Context->resource_targets[EnogpioWriteTarget] != NULL)
    {
        if (!PurgeTarget)
        {
            EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioGpioMsgStopWriteTargetReleased);
        }

        WdfIoTargetClose(Context->resource_targets[EnogpioWriteTarget]);
        WdfObjectDelete(Context->resource_targets[EnogpioWriteTarget]);
    }

    if (Context->resource_targets[EnogpioPollingTarget] != NULL)
    {
        if (!PurgeTarget)
        {
            EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioGpioMsgStopPollingTargetReleased);
        }

        WdfIoTargetClose(Context->resource_targets[EnogpioPollingTarget]);
        WdfObjectDelete(Context->resource_targets[EnogpioPollingTarget]);
    }

    Context->resource_targets[EnogpioWriteTarget] = NULL;
    Context->resource_targets[EnogpioPollingTarget] = NULL;
    return STATUS_SUCCESS;
}

/*++

Routine Description:

    Create the polling request and system thread (start half of original 0x00403194), then wait
    for the worker to publish its thread object and close the creation handle.

    Deviations: the active flag is set before thread creation and cleared if creation fails; the
    request is deleted on failure; the thread object is referenced by the worker itself.

Arguments:

    Context - Supplies the device context whose polling target is already open.

Return Value:

    The request-creation, thread-creation or handle-close status.

Environment:

    PASSIVE_LEVEL.

--*/

static NTSTATUS
EnogpioStartPollingThread(
    _Inout_ PENOGPIO_DRV_DEVICE_EXTENSION Context
    )
{
    WDF_OBJECT_ATTRIBUTES Attributes;
    HANDLE ThreadHandle;
    NTSTATUS Status;

    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ExecutionLevel = WdfExecutionLevelInheritFromParent;
    Attributes.SynchronizationScope = WdfSynchronizationScopeInheritFromParent;
    Status = WdfRequestCreate(&Attributes, Context->resource_targets[EnogpioPollingTarget],
                              &Context->polling_request);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgPollingRequestFailed, (ULONG)Status);
        return Status;
    }

    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                  EnogpioGpioMsgPollingThreadCreating);

    ThreadHandle = NULL;
    KeInitializeEvent(&Context->polling_handle_ready, NotificationEvent, FALSE);
    KeInitializeEvent(&Context->polling_thread_ready, NotificationEvent, FALSE);

    //
    // Setting the flag before creation keeps a stop that runs before the worker from being
    // undone by a late worker entry.
    //

    WriteRelease8(&Context->polling_active, 1);
    Status = PsCreateSystemThread(&ThreadHandle, ENOGPIO_THREAD_CREATE_ACCESS, NULL, NULL, NULL,
                                  EnogpioPollingThread, Context);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgPollingThreadFailed, (ULONG)Status);
        WriteRelease8(&Context->polling_active, 0);
        WdfObjectDelete(Context->polling_request);
        Context->polling_request = NULL;
        return Status;
    }

    //
    // The original emits this record at the error threshold even on success.
    //

    EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                      EnogpioGpioMsgPollingThreadCreated, (ULONG)Status);

    //
    // Close the kernel handle on the system thread, not in an arbitrary request context.
    //

    Context->polling_thread_handle = ThreadHandle;
    KeSetEvent(&Context->polling_handle_ready, IO_NO_INCREMENT, FALSE);
    EnogpioWaitForPollingObject(&Context->polling_thread_ready, FALSE);
    Status = Context->polling_thread_close_status;
    if (!NT_SUCCESS(Status))
    {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "enogpio: failed to close polling thread handle: 0x%08lx\n", (ULONG)Status);
        (void)EnogpioStopPolling(Context, TRUE, TRUE);
        return Status;
    }

    return STATUS_SUCCESS;
}

/*++

Routine Description:

    Recovery-only EvtDeviceReleaseHardware: purge and join the polling worker, then delete every
    retained resource and connection target. The original registers no release callback.

Arguments:

    Device - Supplies the device being released.

    TranslatedResources - Unused.

Return Value:

    STATUS_SUCCESS.

Environment:

    PASSIVE_LEVEL, after the device left D0.

--*/

NTSTATUS
EnogpioReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST TranslatedResources
    )
{
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    ULONG Index;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(TranslatedResources);

    Context = EnogpioGetDeviceContext(Device);
    Status = EnogpioStopPolling(Context, FALSE, TRUE);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    for (Index = 0; Index < RTL_NUMBER_OF(Context->resource_targets); ++Index)
    {
        if (Context->resource_targets[Index] != NULL)
        {
            WdfObjectDelete(Context->resource_targets[Index]);
            Context->resource_targets[Index] = NULL;
        }
    }

    if (Context->connection_target != NULL)
    {
        WdfObjectDelete(Context->connection_target);
        Context->connection_target = NULL;
    }

    return STATUS_SUCCESS;
}

/*++

Routine Description:

    Open-read-target control (offset 0x18, original 0x00402c00): open the indexed GPIO resource
    in the persistent read slot.

Arguments:

    Request - Supplies the buffered request; two output words are required, the first is the
        GPIO resource index.

    Queue - Supplies the queue whose device is used.

Return Value:

    STATUS_UNSUCCESSFUL (no device), or the buffer or target-creation status.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
EnogpioControlOpenReadTarget(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    )
{
    WDFDEVICE Device;
    PULONG Input;
    NTSTATUS Status;

    Device = WdfIoQueueGetDevice(Queue);
    if (Device == NULL)
    {
        return STATUS_UNSUCCESSFUL;
    }

    Status = WdfRequestRetrieveOutputBuffer(Request, ENOGPIO_TWO_WORD_BUFFER_LENGTH,
                                            (PVOID *)&Input, NULL);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgOpenReadBufferFailed, (ULONG)Status);
        return Status;
    }

    return EnogpioCreateResourceTarget(Device, Input[0], EnogpioReadTarget);
}

/*++

Routine Description:

    First-pin specific-function control (offset 0x08, original 0x00401b54). The caller's first
    output word must be zero or one, but it is only validated: the original then sends
    IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION to GPIO resource 0 with a zero word, through a target
    opened for read.

Arguments:

    Request - Supplies the buffered request; one output word is required.

    Queue - Supplies the queue whose device is used.

Return Value:

    STATUS_NOT_SUPPORTED (no device), STATUS_INVALID_PARAMETER (word other than zero or one), or
    the buffer or transfer status.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
EnogpioControlFirstPinSpecificFunction(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    )
{
    WDFDEVICE Device;
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    PULONG Input;
    ULONG SpecificValue;
    NTSTATUS Status;

    Device = WdfIoQueueGetDevice(Queue);
    if (Device == NULL)
    {
        return STATUS_NOT_SUPPORTED;
    }

    Status = WdfRequestRetrieveOutputBuffer(Request, ENOGPIO_ONE_WORD_BUFFER_LENGTH,
                                            (PVOID *)&Input, NULL);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    if (Input[0] != 0 && Input[0] != 1)
    {
        return STATUS_INVALID_PARAMETER;
    }

    Context = EnogpioGetDeviceContext(Device);
    SpecificValue = 0;
    return EnogpioSendPinIoctl(Device, ENOGPIO_GPIO_CONTROLLER_SPECIFIC_IOCTL,
                               &Context->resources.gpio_resources[0], &SpecificValue);
}

/*++

Routine Description:

    Indexed write control (offset 0x14, original 0x00402684): write the indexed GPIO resource,
    mapping any nonzero value to one.

Arguments:

    Request - Supplies the buffered request; two output words are required: the GPIO resource
        index and the value.

    Queue - Supplies the queue whose device is used.

Return Value:

    STATUS_NOT_SUPPORTED (no device), STATUS_NO_SUCH_DEVICE (index out of range), or the buffer
    or transfer status.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
EnogpioControlWritePinByIndex(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    )
{
    WDFDEVICE Device;
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    PULONG Input;
    ULONG Value;
    NTSTATUS Status;

    Device = WdfIoQueueGetDevice(Queue);
    if (Device == NULL)
    {
        return STATUS_NOT_SUPPORTED;
    }

    Status = WdfRequestRetrieveOutputBuffer(Request, ENOGPIO_TWO_WORD_BUFFER_LENGTH,
                                            (PVOID *)&Input, NULL);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgWriteIndexBufferFailed, (ULONG)Status);
        return Status;
    }

    Context = EnogpioGetDeviceContext(Device);
    if (!enogpio_control_resource_index_valid(Input[0], Context->resources.gpio_resource_count))
    {
        return STATUS_NO_SUCH_DEVICE;
    }

    Value = Input[1] != 0 ? 1U : 0U;
    return EnogpioSendPinIoctl(Device, ENOGPIO_GPIO_WRITE_PINS_IOCTL,
                               &Context->resources.gpio_resources[Input[0]], &Value);
}

/*++

Routine Description:

    Open-write-target control (offset 0x1c, original 0x00402c98): open the indexed GPIO resource
    in the persistent write slot and write an initial high level.

    The recovery refuses to replace the write target while polling objects are owned.

Arguments:

    Request - Supplies the buffered request; two output words are required, the first is the
        GPIO resource index.

    Queue - Supplies the queue whose device is used.

Return Value:

    STATUS_UNSUCCESSFUL (no device), STATUS_DEVICE_BUSY (polling owned), or the buffer,
    target-creation or initial-write status.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
EnogpioControlOpenWriteTarget(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    )
{
    WDFDEVICE Device;
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    PULONG Input;
    NTSTATUS Status;

    Device = WdfIoQueueGetDevice(Queue);
    if (Device == NULL)
    {
        return STATUS_UNSUCCESSFUL;
    }

    Status = WdfRequestRetrieveOutputBuffer(Request, ENOGPIO_TWO_WORD_BUFFER_LENGTH,
                                            (PVOID *)&Input, NULL);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgOpenWriteBufferFailed, (ULONG)Status);
        return Status;
    }

    Context = EnogpioGetDeviceContext(Device);
    if (Context->polling_request != NULL || Context->polling_thread_object != NULL ||
        Context->resource_targets[EnogpioPollingTarget] != NULL)
    {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "enogpio: write target cannot be replaced while polling is active\n");
        return STATUS_DEVICE_BUSY;
    }

    Status = EnogpioCreateResourceTarget(Device, Input[0], EnogpioWriteTarget);
    if (NT_SUCCESS(Status))
    {
        Status = EnogpioSendInitialWrite(Device);
    }
    else
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgOpenWriteTargetFailed, (ULONG)Status);
    }

    return Status;
}

/*++

Routine Description:

    Polling control (offset 0x20, original 0x00403194): start or stop the polling worker. A
    start opens the requested GPIO in the polling slot and creates the request and thread; a stop
    joins the thread before releasing its dependent objects.

    Like the original, the control is a successful no-op without a write target. The recovery
    additionally rejects a second start and releases a half-built start.

Arguments:

    Request - Supplies the buffered request; two output words are required: the GPIO resource
        index and the action (ENOGPIO_POLLING_ACTION_START or ENOGPIO_POLLING_ACTION_STOP).

    Queue - Supplies the queue whose device is used.

Return Value:

    STATUS_UNSUCCESSFUL (no device), STATUS_INVALID_PARAMETER (unknown action),
    STATUS_DEVICE_BUSY (already started), or the buffer, setup or stop status.

Environment:

    PASSIVE_LEVEL, from the polling work item. Waits for the worker thread.

--*/

NTSTATUS
EnogpioControlStartStopPolling(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    )
{
    WDFDEVICE Device;
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    PULONG Input;
    NTSTATUS Status;

    Device = WdfIoQueueGetDevice(Queue);
    if (Device == NULL)
    {
        return STATUS_UNSUCCESSFUL;
    }

    Status = WdfRequestRetrieveOutputBuffer(Request, ENOGPIO_TWO_WORD_BUFFER_LENGTH,
                                            (PVOID *)&Input, NULL);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgPollingBufferFailed, (ULONG)Status);
        return Status;
    }

    //
    // Without a write target the original returns the (successful) buffer-retrieval status.
    //

    Context = EnogpioGetDeviceContext(Device);
    if (Context->resource_targets[EnogpioWriteTarget] == NULL)
    {
        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                      EnogpioGpioMsgPollingNoWriteTarget);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "enogpio: polling control called without a write target\n");
        return Status;
    }

    if (Input[1] == ENOGPIO_POLLING_ACTION_STOP)
    {
        return EnogpioStopPolling(Context, FALSE, FALSE);
    }

    if (Input[1] != ENOGPIO_POLLING_ACTION_START)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (Context->polling_request != NULL || Context->polling_thread_object != NULL ||
        Context->resource_targets[EnogpioPollingTarget] != NULL)
    {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "enogpio: polling is already active\n");
        return STATUS_DEVICE_BUSY;
    }

    Status = EnogpioCreateResourceTarget(Device, Input[0], EnogpioPollingTarget);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgPollingTargetFailed, (ULONG)Status);
        return Status;
    }

    Status = EnogpioStartPollingThread(Context);
    if (!NT_SUCCESS(Status))
    {
        WdfIoTargetClose(Context->resource_targets[EnogpioPollingTarget]);
        WdfObjectDelete(Context->resource_targets[EnogpioPollingTarget]);
        Context->resource_targets[EnogpioPollingTarget] = NULL;
    }

    return Status;
}
