/*++

Module Name:

    driver.c

Abstract:

    Driver entry, device creation, power callbacks and hardware preparation for the ENOSW GPIO
    driver (original GDR entry 0x0040a000, device add 0x0040934c, D0 entry 0x004015b0, D0 exit
    0x00401614, prepare hardware 0x004094f4).

Environment:

    Kernel mode, PASSIVE_LEVEL.

--*/

#include "enogpio_driver.h"
#include "enogpio_trace.h"
#include "soc_runtime.h"

//
// Compile-time layout checks. The resource map keeps its original ARM32 layout; the device
// context keeps the original field order with ARM64 pointer sizes (the ARM32 offsets are listed
// in enogpio_driver.h).
//

typedef char
    enogpio_resource_map_layout_must_match[(sizeof(ENOGPIO_RESOURCE_MAP) == 0x1ec) ? 1 : -1];
typedef char enogpio_resource_fields_must_match
    [(FIELD_OFFSET(ENOGPIO_RESOURCE_MAP, gpio_resources) == 0x0c &&
      FIELD_OFFSET(ENOGPIO_RESOURCE_MAP, serial_i2c_resources) == 0xfc)
         ? 1
         : -1];
typedef char enogpio_device_context_must_match
    [(FIELD_OFFSET(ENOGPIO_DRV_DEVICE_EXTENSION, resources) == 4 &&
      FIELD_OFFSET(ENOGPIO_DRV_DEVICE_EXTENSION, resource_targets) == 0x1f0 &&
      FIELD_OFFSET(ENOGPIO_DRV_DEVICE_EXTENSION, polling_request) == 0x208 &&
      FIELD_OFFSET(ENOGPIO_DRV_DEVICE_EXTENSION, polling_thread_object) == 0x210 &&
      FIELD_OFFSET(ENOGPIO_DRV_DEVICE_EXTENSION, soc_version) == 0x218 &&
      FIELD_OFFSET(ENOGPIO_DRV_DEVICE_EXTENSION, soc_revision_code) == 0x230 &&
      FIELD_OFFSET(ENOGPIO_DRV_DEVICE_EXTENSION, connection_target) == 0x238)
         ? 1
         : -1];

//
// Device interface registered by the original device-add routine.
//

static const GUID EnogpioDeviceInterfaceGuid = {
    0x0bdc01b4, 0xab2a, 0x4a2e, {0xb8, 0x76, 0xee, 0x3a, 0x55, 0x8f, 0x10, 0x67}};

static EVT_WDF_DRIVER_UNLOAD EnogpioDriverUnload;

/*++

Routine Description:

    EvtDriverUnload: unregister tracing. The original reaches its trace cleanup from the
    framework unload stub.

Arguments:

    Driver - Unused.

Return Value:

    None.

Environment:

    PASSIVE_LEVEL.

--*/

static VOID
EnogpioDriverUnload(
    _In_ WDFDRIVER Driver
    )
{
    UNREFERENCED_PARAMETER(Driver);
    EnogpioTraceCleanup();
}

/*++

Routine Description:

    Driver entry (original 0x0040a000): register tracing, emit the build-date record, and create
    the WDF driver with its device-add callback.

Arguments:

    DriverObject - Supplies the driver object.

    RegistryPath - Supplies the driver's service key.

Return Value:

    The WDF driver creation status. A trace registration failure is reported but not fatal.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG Config;
    WDFDRIVER Driver;
    NTSTATUS Status;

    Status = EnogpioTraceInitialize();
    if (!NT_SUCCESS(Status))
    {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "enogpio: trace registration failed: 0x%08lx\n", Status);
    }

    EnogpioTraceStartup();
    WDF_DRIVER_CONFIG_INIT(&Config, EnogpioDeviceAdd);
    Config.EvtDriverUnload = EnogpioDriverUnload;
    Status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, &Driver);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioLifecycleMsgDriverCreateFailed, (ULONG)Status);
        EnogpioTraceCleanup();
    }

    return Status;
}

/*++

Routine Description:

    EvtDriverDeviceAdd (original 0x0040934c): register PnP/power callbacks, create the device with
    its context, register the device interface and create the sequential default queue.

    The original queue uses default (NULL) attributes. The recovery requests passive execution
    and queue synchronization scope because the controls send synchronous I/O, and it adds a
    release-hardware callback for rundown.

Arguments:

    Driver - Unused.

    DeviceInit - Supplies the device initialization structure.

Return Value:

    The first failing WDF status, or STATUS_SUCCESS.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
EnogpioDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS Callbacks;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES QueueAttributes;
    WDF_IO_QUEUE_CONFIG QueueConfig;
    WDFDEVICE Device;
    WDFQUEUE Queue;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);

    EnogpioTrace0(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_VERBOSE,
                  EnogpioLifecycleMsgDeviceAdd);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Callbacks);
    Callbacks.EvtDeviceD0Entry = EnogpioDeviceD0Entry;
    Callbacks.EvtDeviceD0Exit = EnogpioDeviceD0Exit;
    Callbacks.EvtDevicePrepareHardware = EnogpioPrepareHardware;
    Callbacks.EvtDeviceReleaseHardware = EnogpioReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &Callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, ENOGPIO_DRV_DEVICE_EXTENSION);
    Attributes.ExecutionLevel = WdfExecutionLevelInheritFromParent;
    Attributes.SynchronizationScope = WdfSynchronizationScopeInheritFromParent;
    Status = WdfDeviceCreate(&DeviceInit, &Attributes, &Device);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioLifecycleMsgDeviceCreateFailed, (ULONG)Status);
        return Status;
    }

    Status = WdfDeviceCreateDeviceInterface(Device, &EnogpioDeviceInterfaceGuid, NULL);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioLifecycleMsgInterfaceFailed, (ULONG)Status);
        return Status;
    }

    //
    // Sequential dispatch, as in the original: a deferred polling request must finish before
    // another control can touch its targets.
    //

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&QueueConfig, WdfIoQueueDispatchSequential);
    QueueConfig.EvtIoDeviceControl = EnogpioEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&QueueAttributes);
    QueueAttributes.ExecutionLevel = WdfExecutionLevelPassive;
    QueueAttributes.SynchronizationScope = WdfSynchronizationScopeQueue;
    Status = WdfIoQueueCreate(Device, &QueueConfig, &QueueAttributes, &Queue);
    if (!NT_SUCCESS(Status))
    {
        EnogpioTraceUlong(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_ERROR,
                          EnogpioLifecycleMsgQueueCreateFailed, (ULONG)Status);
    }

    return Status;
}

/*++

Routine Description:

    EvtDeviceD0Entry (original 0x004015b0): emit the entry and exit records only.

Arguments:

    Device - Unused.

    PreviousState - Unused.

Return Value:

    STATUS_SUCCESS.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
EnogpioDeviceD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
    )
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(PreviousState);

    EnogpioTrace0(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_VERBOSE,
                  EnogpioLifecycleMsgD0EntryBegin);
    EnogpioTrace0(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_VERBOSE,
                  EnogpioLifecycleMsgD0EntryEnd);
    return STATUS_SUCCESS;
}

/*++

Routine Description:

    EvtDeviceD0Exit (original 0x00401614): emit the target power state and an exit record.

Arguments:

    Device - Unused.

    TargetState - Supplies the target power state, which is traced.

Return Value:

    STATUS_SUCCESS.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
EnogpioDeviceD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState
    )
{
    UNREFERENCED_PARAMETER(Device);

    EnogpioTraceUlong(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_VERBOSE,
                      EnogpioLifecycleMsgD0ExitBegin, (ULONG)TargetState);
    EnogpioTrace0(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_VERBOSE,
                  EnogpioLifecycleMsgD0ExitEnd);
    return STATUS_SUCCESS;
}

/*++

Routine Description:

    EvtDevicePrepareHardware (original 0x004094f4): record the translated GPIO and Serial-I2C
    connection IDs, then query the SoC identity. Type-3 memory resources are ignored; each
    connection list keeps its 30-entry guard.

    The NULL-descriptor check is a recovery-only safety addition.

Arguments:

    Device - Supplies the device whose context receives the resources.

    RawResources - Unused.

    TranslatedResources - Supplies the translated resource list.

Return Value:

    STATUS_DEVICE_CONFIGURATION_ERROR (NULL descriptor), STATUS_INSUFFICIENT_RESOURCES (a list is
    full), STATUS_UNSUCCESSFUL (an unsupported connection was seen; enumeration continues), or
    STATUS_SUCCESS.

Environment:

    PASSIVE_LEVEL.

--*/

NTSTATUS
EnogpioPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST RawResources,
    _In_ WDFCMRESLIST TranslatedResources
    )
{
    PENOGPIO_DRV_DEVICE_EXTENSION Context;
    ULONG Count;
    ULONG Index;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(RawResources);

    EnogpioTrace0(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_VERBOSE,
                  EnogpioLifecycleMsgPrepareHardware);

    Context = EnogpioGetDeviceContext(Device);
    Status = STATUS_SUCCESS;
    Context->resources.gpio_resource_count = 0;
    Context->resources.serial_i2c_resource_count = 0;
    Count = WdfCmResourceListGetCount(TranslatedResources);

    for (Index = 0; Index < Count; ++Index)
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor;
        ENOGPIO_RESOURCE_VIEW View;
        ENOGPIO_RESOURCE_RESULT Result;

        Descriptor = WdfCmResourceListGetDescriptor(TranslatedResources, Index);
        if (Descriptor == NULL)
        {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }

        View.type = Descriptor->Type;
        View.connection_class = 0;
        View.connection_type = 0;
        View.value_low = 0;
        View.value_high = 0;

        if (Descriptor->Type == ENOGPIO_CM_RESOURCE_TYPE_CONNECTION)
        {
            EnogpioTrace0(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_VERBOSE,
                          EnogpioLifecycleMsgConnectionResource);
            View.connection_class = Descriptor->u.Connection.Class;
            View.connection_type = Descriptor->u.Connection.Type;
            View.value_low = Descriptor->u.Connection.IdLowPart;
            View.value_high = Descriptor->u.Connection.IdHighPart;
        }

        Result = enogpio_resource_map_add(&Context->resources, &View);
        if (Result == EnogpioResourceCapacityExceeded)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        if (View.type == ENOGPIO_CM_RESOURCE_TYPE_CONNECTION && Result == EnogpioResourceIgnored)
        {
            Status = STATUS_UNSUCCESSFUL;
            EnogpioTraceUlong(ENOGPIO_TRACE_LIFECYCLE, ENOGPIO_TRACE_LEVEL_ERROR,
                              EnogpioLifecycleMsgUnsupportedConnection, (ULONG)Status);
        }
    }

    //
    // Same query order as the original.
    //

    EnogpioSocGetMajorVersion(&Context->soc_major_version);
    EnogpioSocGetRawPartId(&Context->soc_raw_part_id);
    EnogpioSocGetVersion(&Context->soc_version);
    EnogpioSocGetPartId(&Context->soc_part_id);
    EnogpioSocGetFamilyCode(&Context->soc_family_code);

    return Status;
}
