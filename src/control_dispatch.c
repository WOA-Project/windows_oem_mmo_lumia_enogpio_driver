/*++

Module Name:

    control_dispatch.c

Abstract:

    EvtIoDeviceControl for the private control interface (original 0x00409694) and the
    recovery-only work item that runs the polling control outside the queue callback.

Environment:

    Kernel mode, PASSIVE_LEVEL. The default queue is sequential, so at most one control runs at a
    time; the polling control holds its request until the work item completes it.

--*/

#include "enogpio_driver.h"
#include "enogpio_trace.h"
#include "control_internal.h"
#include "control_logic.h"

//
// Offset of a private control code from the first one; the original switches on this value.
//

#define ENOGPIO_IOCTL_OFFSET(Code) ((Code) - ENOGPIO_IOCTL_SNAPSHOT)

static EVT_WDF_WORKITEM EnogpioPollingWorkItem;

/*++

Routine Description:

    Recovery-only work item: run the polling control on a system worker thread and complete the
    held request with no output bytes.

Arguments:

    WorkItem - Supplies the work item whose context holds the request and queue.

Return Value:

    None.

Environment:

    PASSIVE_LEVEL, system worker thread.

--*/

static VOID
EnogpioPollingWorkItem(
    _In_ WDFWORKITEM WorkItem
    )
{
    PENOGPIO_POLLING_WORK_CONTEXT Context = EnogpioGetPollingWorkContext(WorkItem);
    WDFREQUEST Request = Context->request;
    WDFQUEUE Queue = Context->queue;
    NTSTATUS Status = EnogpioControlStartStopPolling(Request, Queue);

    WdfObjectDelete(WorkItem);
    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE, EnogpioGpioMsgIoctlComplete);
    WdfRequestCompleteWithInformation(Request, Status, 0);
}

/*++

Routine Description:

    Queue the polling control to a device-parented work item. The original runs the control
    inline from the queue callback; the work item keeps the thread wait out of that context.

Arguments:

    Queue - Supplies the queue that delivered the request.

    Request - Supplies the polling request; on success it is owned by the work item.

Return Value:

    STATUS_SUCCESS if queued, STATUS_UNSUCCESSFUL without a device, or the work-item creation
    status. On failure the caller completes the request.

Environment:

    PASSIVE_LEVEL.

--*/

static NTSTATUS
EnogpioQueuePollingControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request
    )
{
    WDFDEVICE Device;
    WDF_WORKITEM_CONFIG Config;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDFWORKITEM WorkItem;
    PENOGPIO_POLLING_WORK_CONTEXT Context;
    NTSTATUS Status;

    Device = WdfIoQueueGetDevice(Queue);
    if (Device == NULL)
    {
        return STATUS_UNSUCCESSFUL;
    }

    WDF_WORKITEM_CONFIG_INIT(&Config, EnogpioPollingWorkItem);
    Config.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, ENOGPIO_POLLING_WORK_CONTEXT);
    Attributes.ParentObject = Device;
    Status = WdfWorkItemCreate(&Config, &Attributes, &WorkItem);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    Context = EnogpioGetPollingWorkContext(WorkItem);
    Context->queue = Queue;
    Context->request = Request;
    WdfWorkItemEnqueue(WorkItem);
    return STATUS_SUCCESS;
}

/*++

Routine Description:

    SoC field controls (offsets 0x24 and 0x28, original 0x00403474): copy the SoC version or the
    SoC revision word to the output buffer.

Arguments:

    ControlCode - Supplies ENOGPIO_IOCTL_SOC_VERSION or ENOGPIO_IOCTL_SOC_REVISION.

    Request - Supplies the buffered request.

    Queue - Supplies the queue whose device is used.

Return Value:

    STATUS_UNSUCCESSFUL (no device), or the output-memory or copy status. Any other control code
    returns STATUS_SUCCESS without copying, as in the original.

Environment:

    PASSIVE_LEVEL.

--*/

static NTSTATUS
EnogpioControlReadField(
    _In_ ULONG ControlCode,
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    )
{
    WDFDEVICE Device;
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    WDFMEMORY OutputMemory;
    PULONG Field;
    NTSTATUS Status;

    Status = WdfRequestRetrieveOutputMemory(Request, &OutputMemory);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioGpioMsgFieldMemoryFailed, (ULONG)Status);
        return Status;
    }

    Device = WdfIoQueueGetDevice(Queue);
    if (Device == NULL)
    {
        return STATUS_UNSUCCESSFUL;
    }

    Context = EnogpioGetDeviceContext(Device);
    if (ControlCode == ENOGPIO_IOCTL_SOC_VERSION)
    {
        Field = &Context->soc_version;
    }
    else if (ControlCode == ENOGPIO_IOCTL_SOC_REVISION)
    {
        Field = &Context->soc_revision_code;
    }
    else
    {
        return STATUS_SUCCESS;
    }

    Status = WdfMemoryCopyFromBuffer(OutputMemory, 0, Field, sizeof(*Field));
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_ERROR,
                          ControlCode == ENOGPIO_IOCTL_SOC_VERSION
                              ? EnogpioGpioMsgSocVersionCopyFailed
                              : EnogpioGpioMsgSocRevisionCopyFailed,
                          (ULONG)Status);
    }

    return Status;
}

/*++

Routine Description:

    EvtIoDeviceControl (original 0x00409694): dispatch a private control and complete the request
    with the byte count the original reports.

    Snapshot requires at least a full record of output; one-word controls require one word. The
    SoC-field and connection controls report four bytes even when their copy fails.

Arguments:

    Queue - Supplies the default queue.

    Request - Supplies the buffered request.

    OutputBufferLength - Supplies the output length used by the size gates.

    InputBufferLength - Supplies the input length passed to the snapshot control.

    ControlCode - Supplies the private control code.

Return Value:

    None. The request is completed here, except a polling request handed to the work item.

Environment:

    PASSIVE_LEVEL (queue execution level).

--*/

VOID
EnogpioEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG ControlCode
    )
{
    ULONG Operation = ControlCode - ENOGPIO_IOCTL_SNAPSHOT;
    ULONG_PTR Information = 0;
    NTSTATUS Status;

    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE, EnogpioGpioMsgIoctlBegin);
    switch (Operation)
    {
    case ENOGPIO_IOCTL_OFFSET(ENOGPIO_IOCTL_SNAPSHOT):
        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                      EnogpioGpioMsgIoctlSnapshot);
        Status = OutputBufferLength >= ENOGPIO_SNAPSHOT_RECORD_SIZE
                     ? EnogpioControlReadSnapshot(Request, Queue, InputBufferLength, &Information)
                     : STATUS_BUFFER_TOO_SMALL;
        break;

    case ENOGPIO_IOCTL_OFFSET(ENOGPIO_IOCTL_FIRST_PIN_SPECIFIC_FUNCTION):
        Status = EnogpioControlFirstPinSpecificFunction(Request, Queue);
        break;

    case ENOGPIO_IOCTL_OFFSET(ENOGPIO_IOCTL_READ_FIRST_PIN):
        if (OutputBufferLength >= ENOGPIO_ONE_WORD_BUFFER_LENGTH)
        {
            Status = EnogpioControlReadFirstPin(Request, Queue);
            if (NT_SUCCESS(Status))
            {
                Information = ENOGPIO_ONE_WORD_BUFFER_LENGTH;
            }
        }
        else
        {
            Status = STATUS_BUFFER_TOO_SMALL;
        }

        break;

    case ENOGPIO_IOCTL_OFFSET(ENOGPIO_IOCTL_READ_PIN_BY_INDEX):
        if (OutputBufferLength >= ENOGPIO_ONE_WORD_BUFFER_LENGTH)
        {
            Status = EnogpioControlReadPinByIndex(Request, Queue);
            if (NT_SUCCESS(Status))
            {
                Information = ENOGPIO_ONE_WORD_BUFFER_LENGTH;
            }
        }
        else
        {
            Status = STATUS_BUFFER_TOO_SMALL;
        }

        break;

    case ENOGPIO_IOCTL_OFFSET(ENOGPIO_IOCTL_WRITE_PIN_BY_INDEX):
        Status = EnogpioControlWritePinByIndex(Request, Queue);
        break;

    case ENOGPIO_IOCTL_OFFSET(ENOGPIO_IOCTL_OPEN_READ_TARGET):
        Status = EnogpioControlOpenReadTarget(Request, Queue);
        break;

    case ENOGPIO_IOCTL_OFFSET(ENOGPIO_IOCTL_OPEN_WRITE_TARGET):
        Status = EnogpioControlOpenWriteTarget(Request, Queue);
        break;

    case ENOGPIO_IOCTL_OFFSET(ENOGPIO_IOCTL_START_STOP_POLLING):
        Status = EnogpioQueuePollingControl(Queue, Request);
        if (NT_SUCCESS(Status))
        {
            return;
        }

        break;

    case ENOGPIO_IOCTL_OFFSET(ENOGPIO_IOCTL_SOC_VERSION):
    case ENOGPIO_IOCTL_OFFSET(ENOGPIO_IOCTL_SOC_REVISION):
        if (OutputBufferLength >= ENOGPIO_ONE_WORD_BUFFER_LENGTH)
        {
            Status = EnogpioControlReadField(ControlCode, Request, Queue);

            //
            // The original reports four bytes even when copying the field fails.
            //

            Information = ENOGPIO_ONE_WORD_BUFFER_LENGTH;
        }
        else
        {
            Status = STATUS_BUFFER_TOO_SMALL;
        }

        break;

    case ENOGPIO_IOCTL_OFFSET(ENOGPIO_IOCTL_CONNECTION_QUERY):
        if (OutputBufferLength >= ENOGPIO_ONE_WORD_BUFFER_LENGTH)
        {
            Status = EnogpioControlQueryConnection(Request, Queue);
            Information = ENOGPIO_ONE_WORD_BUFFER_LENGTH;
        }
        else
        {
            Status = STATUS_BUFFER_TOO_SMALL;
        }

        break;

    default:
        EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE,
                      EnogpioGpioMsgIoctlUnsupported);
        Status = STATUS_NOT_SUPPORTED;
        break;
    }

    EnogpioTrace0(ENOGPIO_TRACE_GPIO, ENOGPIO_TRACE_LEVEL_VERBOSE, EnogpioGpioMsgIoctlComplete);
    WdfRequestCompleteWithInformation(Request, Status, Information);
}
