/*++

Module Name:

    soc_runtime.h

Abstract:

    Lazily initialized SoC identity getters called by EvtDevicePrepareHardware. Each getter
    performs the one-time register mapping on first use (original 0x00403dac) and then copies one
    cached field.

Environment:

    Kernel mode, PASSIVE_LEVEL (MmMapIoSpace).

--*/

#ifndef ENOGPIO_SOC_RUNTIME_H
#define ENOGPIO_SOC_RUNTIME_H

#include <ntddk.h>

VOID
EnogpioSocGetVersion(
    _Out_ PULONG Value
    );

VOID
EnogpioSocGetMajorVersion(
    _Out_ PULONG Value
    );

VOID
EnogpioSocGetPartId(
    _Out_ PULONG Value
    );

VOID
EnogpioSocGetRawPartId(
    _Out_ PULONG Value
    );

VOID
EnogpioSocGetFamilyCode(
    _Out_ PULONG Value
    );

#endif // ENOGPIO_SOC_RUNTIME_H
