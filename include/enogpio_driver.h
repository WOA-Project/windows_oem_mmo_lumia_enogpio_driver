/*++

Module Name:

    enogpio_driver.h

Abstract:

    Device context and WDF callback declarations for the ENOSW GPIO driver.

    The device context mirrors the original ARM32 layout in field order. ARM32 offsets are given
    in the comments; pointer-sized fields widen on ARM64, so only the order and the shared prefix
    (polling flag and resource map) keep their original offsets. Fields after connection_target
    are recovery-only additions that support the safety deviations documented in recovery.md.

Environment:

    Kernel mode.

--*/

#ifndef ENOGPIO_DRIVER_H
#define ENOGPIO_DRIVER_H

#include <ntifs.h>
#include <wdf.h>
#include "resource_map.h"

//
// Persistent GPIO target slots. The slot also selects the open access (read for the read slot,
// write for the others) and the "target opened" trace record.
//

typedef enum _ENOGPIO_TARGET_SLOT
{
    EnogpioReadTarget = 0,
    EnogpioWriteTarget = 1,
    EnogpioPollingTarget = 2,
    EnogpioTargetSlotCount = 3
} ENOGPIO_TARGET_SLOT;

typedef struct _ENOGPIO_DRV_DEVICE_EXTENSION
{
    //
    // 0x000: nonzero while the polling worker should keep cycling.
    //

    volatile CHAR polling_active;
    UCHAR reserved_prefix[3];

    //
    // 0x004: GPIO and Serial-I2C connection IDs recorded by EvtDevicePrepareHardware.
    //

    ENOGPIO_RESOURCE_MAP resources;

    //
    // 0x1f0/0x1f4/0x1f8: persistent read, write and polling targets (ENOGPIO_TARGET_SLOT).
    //

    WDFIOTARGET resource_targets[EnogpioTargetSlotCount];

    //
    // 0x1fc: request reused by the polling worker; 0x200: referenced worker thread object.
    //

    WDFREQUEST polling_request;
    PVOID polling_thread_object;

    //
    // 0x204-0x21c: SoC identity. 0x20c is never accessed by the original, and nothing writes
    // 0x21c, so the revision control always returns the framework's zero fill.
    //

    ULONG soc_version;
    ULONG soc_major_version;
    ULONG soc_reserved;
    ULONG soc_part_id;
    ULONG soc_raw_part_id;
    ULONG soc_family_code;
    ULONG soc_revision_code;

    //
    // 0x220: Serial-I2C connection target, created on first query and then reused.
    //

    WDFIOTARGET connection_target;

    //
    // Recovery-only: thread-handle hand-off between the starter and the worker.
    //

    HANDLE polling_thread_handle;
    NTSTATUS polling_thread_close_status;
    KEVENT polling_handle_ready;
    KEVENT polling_thread_ready;
} ENOGPIO_DRV_DEVICE_EXTENSION, *PENOGPIO_DRV_DEVICE_EXTENSION;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(ENOGPIO_DRV_DEVICE_EXTENSION,
                                   EnogpioGetDeviceContext);

//
// Context of the work item that runs a deferred polling control (recovery-only).
//

typedef struct _ENOGPIO_POLLING_WORK_CONTEXT
{
    WDFQUEUE queue;
    WDFREQUEST request;
} ENOGPIO_POLLING_WORK_CONTEXT, *PENOGPIO_POLLING_WORK_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(ENOGPIO_POLLING_WORK_CONTEXT,
                                   EnogpioGetPollingWorkContext);

EVT_WDF_DRIVER_DEVICE_ADD EnogpioDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE EnogpioPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE EnogpioReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY EnogpioDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT EnogpioDeviceD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL EnogpioEvtIoDeviceControl;

#endif // ENOGPIO_DRIVER_H
