/*++

Module Name:

    enogpio_trace.h

Abstract:

    WPP-compatible diagnostic interface. The original image registers one control GUID and emits
    lifecycle records under one message GUID and GPIO records under another. Message numbers are
    recovered from the original call sites; the enumerator names are descriptive inventions
    because no TMF or private PDB is available.

Environment:

    Kernel mode.

--*/

#ifndef ENOGPIO_TRACE_H
#define ENOGPIO_TRACE_H

#include <ntifs.h>

//
// Enable-flag categories (WPP flag bits). Each category also selects its message GUID.
//

#define ENOGPIO_TRACE_LIFECYCLE 1u
#define ENOGPIO_TRACE_GPIO 2u

//
// Per-call-site level thresholds. The original compares the enabled level against 2 for failure
// records and 5 for progress records (TRACE_LEVEL_ERROR and TRACE_LEVEL_VERBOSE).
//

#define ENOGPIO_TRACE_LEVEL_ERROR 2
#define ENOGPIO_TRACE_LEVEL_VERBOSE 5

//
// Lifecycle message numbers ({f30d4f2c-44e5-895f-cedf-8fe3f06c7d2a}).
//

typedef enum _ENOGPIO_LIFECYCLE_MESSAGE
{
    EnogpioLifecycleMsgDriverEntry = 0x0a,          // payload: build date string
    EnogpioLifecycleMsgDriverCreateFailed = 0x0b,   // payload: status
    EnogpioLifecycleMsgDeviceAdd = 0x0c,
    EnogpioLifecycleMsgDeviceCreateFailed = 0x0d,   // payload: status
    EnogpioLifecycleMsgInterfaceFailed = 0x0e,      // payload: status
    EnogpioLifecycleMsgQueueCreateFailed = 0x0f,    // payload: status
    EnogpioLifecycleMsgD0EntryBegin = 0x10,
    EnogpioLifecycleMsgD0EntryEnd = 0x11,
    EnogpioLifecycleMsgD0ExitBegin = 0x12,          // payload: target power state
    EnogpioLifecycleMsgD0ExitEnd = 0x13,
    EnogpioLifecycleMsgPrepareHardware = 0x1a,
    EnogpioLifecycleMsgConnectionResource = 0x1b,
    EnogpioLifecycleMsgUnsupportedConnection = 0x1c // payload: status
} ENOGPIO_LIFECYCLE_MESSAGE;

//
// GPIO message numbers ({1d3c0225-3c9a-033f-69c4-7df36baf9554}).
//

typedef enum _ENOGPIO_GPIO_MESSAGE
{
    //
    // Single-pin transfer helper (original 0x00401794).
    //

    EnogpioGpioMsgTransferBegin = 0x0a,
    EnogpioGpioMsgTransferTargetFailed = 0x0b,      // payload: status
    EnogpioGpioMsgTransferOpenFailed = 0x0c,        // payload: status
    EnogpioGpioMsgTransferRequestFailed = 0x0d,     // payload: status
    EnogpioGpioMsgTransferSendFailed = 0x0e,        // payload: status
    EnogpioGpioMsgTransferReadHigh = 0x0f,
    EnogpioGpioMsgTransferReadLow = 0x10,
    EnogpioGpioMsgTransferReadDone = 0x11,
    EnogpioGpioMsgTransferRequestDeleted = 0x12,
    EnogpioGpioMsgTransferTargetReleased = 0x13,

    //
    // First-pin read control (original 0x00401bec).
    //

    EnogpioGpioMsgReadFirstNoMemory = 0x14,
    EnogpioGpioMsgReadFirstNoDevice = 0x15,
    EnogpioGpioMsgReadFirstBufferFailed = 0x16,     // payload: status
    EnogpioGpioMsgReadFirstMemoryFailed = 0x17,     // payload: status
    EnogpioGpioMsgReadFirstTransferFailed = 0x18,   // payload: status
    EnogpioGpioMsgReadFirstCopyFailed = 0x19,       // payload: status

    //
    // Masked multi-pin read (original 0x00401e24).
    //

    EnogpioGpioMsgMaskedReadBegin = 0x1a,
    EnogpioGpioMsgMaskedTargetFailed = 0x1b,        // payload: status
    EnogpioGpioMsgMaskedOpenFailed = 0x1c,          // payload: status
    EnogpioGpioMsgMaskedRequestFailed = 0x1d,       // payload: status
    EnogpioGpioMsgMaskedSendFailed = 0x1e,          // payload: status
    EnogpioGpioMsgMaskedReadCompleted = 0x1f,
    EnogpioGpioMsgMaskedPinHigh = 0x20,
    EnogpioGpioMsgMaskedPinLow = 0x21,
    EnogpioGpioMsgMaskedPinReleased = 0x22,
    EnogpioGpioMsgMaskedRequestDeleted = 0x23,
    EnogpioGpioMsgMaskedTargetReleased = 0x24,

    //
    // Initial write after opening the write target (original 0x00402218).
    //

    EnogpioGpioMsgInitialRequestFailed = 0x25,      // payload: status
    EnogpioGpioMsgInitialSendFailed = 0x26,         // payload: status
    EnogpioGpioMsgInitialWriteSucceeded = 0x27,
    EnogpioGpioMsgInitialRequestDeleted = 0x28,

    //
    // Snapshot control (original 0x004023c0).
    //

    EnogpioGpioMsgSnapshotBegin = 0x29,
    EnogpioGpioMsgSnapshotNoMemory = 0x2a,
    EnogpioGpioMsgSnapshotMemoryFailed = 0x2b,      // payload: status
    EnogpioGpioMsgSnapshotBaseline = 0x2c,          // payload: baseline
    EnogpioGpioMsgSnapshotMask = 0x2d,              // payload: mask
    EnogpioGpioMsgSnapshotBaselineOnly = 0x2e,      // payload: baseline
    EnogpioGpioMsgSnapshotNoFields = 0x2f,
    EnogpioGpioMsgSnapshotReadFailed = 0x30,        // payload: status
    EnogpioGpioMsgSnapshotCopyFailed = 0x31,        // payload: status

    //
    // Indexed write and read controls (original 0x00402684 and 0x00402764).
    //

    EnogpioGpioMsgWriteIndexBufferFailed = 0x32,    // payload: status
    EnogpioGpioMsgReadIndexNoMemory = 0x33,
    EnogpioGpioMsgReadIndexBufferFailed = 0x34,     // payload: status
    EnogpioGpioMsgReadIndexMemoryFailed = 0x35,     // payload: status
    EnogpioGpioMsgReadIndexTransferFailed = 0x36,   // payload: status
    EnogpioGpioMsgReadIndexCopyFailed = 0x37,       // payload: status

    //
    // Persistent target creation and the open-target controls (original 0x0040296c, 0x00402c00,
    // 0x00402c98). The three "opened" records are selected by target slot.
    //

    EnogpioGpioMsgTargetCreateBegin = 0x38,
    EnogpioGpioMsgTargetCreateFailed = 0x39,        // payload: status
    EnogpioGpioMsgTargetOpenFailed = 0x3a,          // payload: status
    EnogpioGpioMsgReadTargetOpened = 0x3b,
    EnogpioGpioMsgWriteTargetOpened = 0x3c,
    EnogpioGpioMsgPollingTargetOpened = 0x3d,
    EnogpioGpioMsgOpenReadBufferFailed = 0x3e,      // payload: status
    EnogpioGpioMsgOpenWriteBufferFailed = 0x3f,     // payload: status
    EnogpioGpioMsgOpenWriteTargetFailed = 0x40,     // payload: status

    //
    // Polling worker (original 0x00402d74).
    //

    EnogpioGpioMsgPollingWorkerStarted = 0x41,
    EnogpioGpioMsgPollingCycle = 0x42,
    EnogpioGpioMsgPollingHighSendFailed = 0x43,     // payload: status
    EnogpioGpioMsgPollingHighStatusFailed = 0x44,
    EnogpioGpioMsgPollingLowSendFailed = 0x45,      // payload: status
    EnogpioGpioMsgPollingLowStatusFailed = 0x46,

    //
    // Polling stop (original 0x00402fec).
    //

    EnogpioGpioMsgStopNoThread = 0x47,
    EnogpioGpioMsgStopWaitFailed = 0x48,            // payload: status
    EnogpioGpioMsgStopRequestDeleted = 0x49,
    EnogpioGpioMsgStopWriteTargetReleased = 0x4a,
    EnogpioGpioMsgStopPollingTargetReleased = 0x4b,

    //
    // Polling control (original 0x00403194).
    //

    EnogpioGpioMsgPollingBufferFailed = 0x4c,       // payload: status
    EnogpioGpioMsgPollingNoWriteTarget = 0x4d,
    EnogpioGpioMsgPollingTargetFailed = 0x4e,       // payload: status
    EnogpioGpioMsgPollingRequestFailed = 0x4f,      // payload: status
    EnogpioGpioMsgPollingThreadCreating = 0x50,
    EnogpioGpioMsgPollingThreadFailed = 0x51,       // payload: status
    EnogpioGpioMsgPollingThreadCreated = 0x52,      // payload: status

    //
    // SoC field controls (original 0x00403474).
    //

    EnogpioGpioMsgFieldMemoryFailed = 0x53,         // payload: status
    EnogpioGpioMsgSocVersionCopyFailed = 0x54,      // payload: status
    EnogpioGpioMsgSocRevisionCopyFailed = 0x55,     // payload: status

    //
    // Connection byte write (original 0x004035d8).
    //

    EnogpioGpioMsgConnWriteMemoryFailed = 0x56,     // payload: status
    EnogpioGpioMsgConnWriteBegin = 0x57,
    EnogpioGpioMsgConnWriteByte = 0x58,             // payload: byte value
    EnogpioGpioMsgConnWriteSend = 0x59,
    EnogpioGpioMsgConnWriteResult = 0x5a,           // payload: bytes written, 1
    EnogpioGpioMsgConnWriteFailed = 0x5b,           // payload: status
    EnogpioGpioMsgConnWriteEnd = 0x5c,

    //
    // Connection query control (original 0x004037dc).
    //

    EnogpioGpioMsgQueryBufferFailed = 0x5d,         // payload: status
    EnogpioGpioMsgQueryMemoryFailed = 0x5e,         // payload: status
    EnogpioGpioMsgQueryTargetFailed = 0x5f,         // payload: status
    EnogpioGpioMsgQueryOpenFailed = 0x60,           // payload: status
    EnogpioGpioMsgQueryRequestFailed = 0x61,        // payload: status
    EnogpioGpioMsgQueryWriteFailed = 0x62,          // payload: status
    EnogpioGpioMsgQueryReadFailed = 0x63,           // payload: status
    EnogpioGpioMsgQueryBytesRead = 0x64,            // payload: byte count
    EnogpioGpioMsgQueryResponseByte = 0x65,         // payload: byte value
    EnogpioGpioMsgQueryRequestDeleted = 0x66,
    EnogpioGpioMsgQueryCopyFailed = 0x67,           // payload: status

    //
    // Device-control dispatcher (original 0x00409694).
    //

    EnogpioGpioMsgIoctlBegin = 0x68,
    EnogpioGpioMsgIoctlSnapshot = 0x69,
    EnogpioGpioMsgIoctlUnsupported = 0x6a,
    EnogpioGpioMsgIoctlComplete = 0x6b
} ENOGPIO_GPIO_MESSAGE;

NTSTATUS
EnogpioTraceInitialize(
    VOID
    );

VOID
EnogpioTraceCleanup(
    VOID
    );

VOID
EnogpioTraceStartup(
    VOID
    );

VOID
EnogpioTrace0(
    _In_ ULONG Category,
    _In_ UCHAR Level,
    _In_ USHORT Number
    );

VOID
EnogpioTraceUlong(
    _In_ ULONG Category,
    _In_ UCHAR Level,
    _In_ USHORT Number,
    _In_ ULONG Value
    );

VOID
EnogpioTraceUlong2(
    _In_ ULONG Category,
    _In_ UCHAR Level,
    _In_ USHORT Number,
    _In_ ULONG First,
    _In_ ULONG Second
    );

#endif // ENOGPIO_TRACE_H
