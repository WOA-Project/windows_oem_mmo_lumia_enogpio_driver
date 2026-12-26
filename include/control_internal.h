/*++

Module Name:

    control_internal.h

Abstract:

    Private device-control codes and the backend routines that implement them. The original
    dispatcher (0x00409694) switches on the offset of the control code from 0x83203e84; the
    decoded CTL_CODE fields below produce exactly those values. The names are descriptive
    inventions: no private symbols are available for these controls.

    Every backend retrieves its arguments from the WDF *output* buffer, as the original does,
    even when a word is only used as input.

Environment:

    Kernel mode.

--*/

#ifndef ENOGPIO_CONTROL_INTERNAL_H
#define ENOGPIO_CONTROL_INTERNAL_H

#include "enogpio_driver.h"

//
// Private buffered, any-access controls. Function 0xfa2 (offset 0x04) is not dispatched.
//

#define ENOGPIO_IOCTL_DEVICE_TYPE 0x8320
#define ENOGPIO_IOCTL(Function) \
    CTL_CODE(ENOGPIO_IOCTL_DEVICE_TYPE, (Function), METHOD_BUFFERED, FILE_ANY_ACCESS)

#define ENOGPIO_IOCTL_SNAPSHOT ENOGPIO_IOCTL(0xfa1)                  // 0x83203e84
#define ENOGPIO_IOCTL_FIRST_PIN_SPECIFIC_FUNCTION ENOGPIO_IOCTL(0xfa3) // 0x83203e8c
#define ENOGPIO_IOCTL_READ_FIRST_PIN ENOGPIO_IOCTL(0xfa4)            // 0x83203e90
#define ENOGPIO_IOCTL_READ_PIN_BY_INDEX ENOGPIO_IOCTL(0xfa5)         // 0x83203e94
#define ENOGPIO_IOCTL_WRITE_PIN_BY_INDEX ENOGPIO_IOCTL(0xfa6)        // 0x83203e98
#define ENOGPIO_IOCTL_OPEN_READ_TARGET ENOGPIO_IOCTL(0xfa7)          // 0x83203e9c
#define ENOGPIO_IOCTL_OPEN_WRITE_TARGET ENOGPIO_IOCTL(0xfa8)         // 0x83203ea0
#define ENOGPIO_IOCTL_START_STOP_POLLING ENOGPIO_IOCTL(0xfa9)        // 0x83203ea4
#define ENOGPIO_IOCTL_SOC_VERSION ENOGPIO_IOCTL(0xfaa)               // 0x83203ea8
#define ENOGPIO_IOCTL_SOC_REVISION ENOGPIO_IOCTL(0xfab)              // 0x83203eac
#define ENOGPIO_IOCTL_CONNECTION_QUERY ENOGPIO_IOCTL(0xfac)          // 0x83203eb0

//
// Buffer contracts shared by the dispatcher and the backends.
//

#define ENOGPIO_ONE_WORD_BUFFER_LENGTH sizeof(ULONG)
#define ENOGPIO_TWO_WORD_BUFFER_LENGTH (2 * sizeof(ULONG))

//
// Second word of the polling control buffer.
//

#define ENOGPIO_POLLING_ACTION_START 0UL
#define ENOGPIO_POLLING_ACTION_STOP 1UL

NTSTATUS
EnogpioControlReadSnapshot(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue,
    _In_ size_t InputBufferLength,
    _Out_ PULONG_PTR Information
    );

NTSTATUS
EnogpioControlReadFirstPin(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    );

NTSTATUS
EnogpioControlReadPinByIndex(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    );

NTSTATUS
EnogpioControlQueryConnection(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    );

NTSTATUS
EnogpioControlFirstPinSpecificFunction(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    );

NTSTATUS
EnogpioControlWritePinByIndex(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    );

NTSTATUS
EnogpioControlOpenReadTarget(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    );

NTSTATUS
EnogpioControlOpenWriteTarget(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    );

NTSTATUS
EnogpioControlStartStopPolling(
    _In_ WDFREQUEST Request,
    _In_ WDFQUEUE Queue
    );

#endif // ENOGPIO_CONTROL_INTERNAL_H
