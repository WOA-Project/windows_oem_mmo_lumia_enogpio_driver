/*++

Module Name:

    soc_runtime.c

Abstract:

    Lazy SoC identity cache (original initializer 0x00403dac and its getters). The first getter
    call maps the SoC ID and version register windows, decodes them and caches the fields that
    EvtDevicePrepareHardware copies into the device context.

    Like the original, the mappings are never unmapped, and initialization is retried on the next
    getter call until model resolution succeeds.

Environment:

    Kernel mode, PASSIVE_LEVEL (MmMapIoSpace). Called only from prepare hardware, which PnP
    serializes, so the cache has no lock (as in the original).

--*/

#include "soc_runtime.h"

#include "soc_identity.h"

//
// Physical register windows read by the original. The ID register holds the major version in
// bits 31:28 and the raw part number in bits 27:12; the version register holds the minor and
// major version bytes in bits 7:0 and 15:8.
//

#define ENOGPIO_SOC_ID_PHYSICAL_ADDRESS 0xfd510000ULL
#define ENOGPIO_SOC_ID_REGION_LENGTH 0x2128U
#define ENOGPIO_SOC_ID_REGISTER_OFFSET 0x2028U
#define ENOGPIO_SOC_VERSION_PHYSICAL_ADDRESS 0xfd480000ULL
#define ENOGPIO_SOC_VERSION_REGION_LENGTH 0x28100U
#define ENOGPIO_SOC_VERSION_REGISTER_OFFSET 0x28000U

//
// Variant check applied to the ID register (bits 11:1 equal to 0x170); the cached flag is not
// consumed by any getter.
//

#define ENOGPIO_SOC_VARIANT_MASK 0x0ffeU
#define ENOGPIO_SOC_VARIANT_VALUE 0x02e0U

//
// Cached identity fields, in the original cache order.
//

typedef struct enogpio_soc_runtime_state
{
    ULONG version;
    ULONG major_version;
    ULONG part_id;
    ULONG raw_part_id;
    ULONG family_code;
    ULONG model_revision;
    ULONG variant_flag;
    CHAR model_name[16];
} ENOGPIO_SOC_RUNTIME_STATE;

static volatile ULONG *g_soc_id_register;
static volatile ULONG *g_soc_version_register;
static ULONG g_soc_initialized;
static ENOGPIO_SOC_RUNTIME_STATE g_soc_state;

/*++

Routine Description:

    Map both register windows (both mappings are attempted before either is checked), decode the
    SoC ID and version registers and resolve the model record.

Arguments:

    None.

Return Value:

    None. g_soc_initialized is set only after a complete, resolved decode.

--*/

static VOID
EnogpioSocInitialize(
    VOID
    )
{
    PHYSICAL_ADDRESS physical_address;
    PVOID id_mapping;
    PVOID version_mapping;
    ULONG soc_version;
    ULONG soc_version_word;
    ENOGPIO_SOC_MODEL model;
    SIZE_T name_length;

    physical_address.QuadPart = ENOGPIO_SOC_ID_PHYSICAL_ADDRESS;
    id_mapping = MmMapIoSpace(physical_address, ENOGPIO_SOC_ID_REGION_LENGTH, MmNonCached);
    physical_address.QuadPart = ENOGPIO_SOC_VERSION_PHYSICAL_ADDRESS;
    version_mapping = MmMapIoSpace(physical_address, ENOGPIO_SOC_VERSION_REGION_LENGTH,
                                   MmNonCached);
    if (id_mapping != NULL)
    {
        g_soc_id_register =
            (volatile ULONG *)((PUCHAR)id_mapping + ENOGPIO_SOC_ID_REGISTER_OFFSET);
    }

    if (g_soc_id_register == NULL)
    {
        g_soc_state.version = 0;
        g_soc_state.major_version = 0;
        g_soc_state.part_id = 0;
        g_soc_state.raw_part_id = 0;
        g_soc_state.family_code = 0;
        g_soc_state.variant_flag = 0;
        return;
    }

    soc_version = *g_soc_id_register;
    if (version_mapping != NULL)
    {
        g_soc_version_register =
            (volatile ULONG *)((PUCHAR)version_mapping + ENOGPIO_SOC_VERSION_REGISTER_OFFSET);
    }

    if (g_soc_version_register == NULL)
    {
        g_soc_state.version = 0;
        return;
    }

    soc_version_word = *g_soc_version_register;
    //
    // Spread the two version bytes into a 0x00MM00mm word.
    //

    g_soc_state.version = (soc_version_word & 0xffU) | ((soc_version_word & 0xff00U) << 8);
    g_soc_state.major_version = soc_version >> 28;
    g_soc_state.part_id = enogpio_soc_part_id(soc_version);
    g_soc_state.raw_part_id = (soc_version & 0x0fffffffU) >> 12;
    g_soc_state.variant_flag =
        ((soc_version & ENOGPIO_SOC_VARIANT_MASK) == ENOGPIO_SOC_VARIANT_VALUE) ? 1U : 0U;

    if (!enogpio_soc_resolve_model(soc_version, &model))
    {
        g_soc_state.family_code = 0;
        g_soc_state.model_revision = 0;
        g_soc_state.model_name[0] = '\0';
        return;
    }

    g_soc_state.part_id = model.part_id;
    g_soc_state.family_code = model.family_code;
    g_soc_state.model_revision = model.revision_code;
    for (name_length = 0;
         name_length < sizeof(g_soc_state.model_name) - 1 && model.name[name_length] != '\0';
         ++name_length)
    {
        g_soc_state.model_name[name_length] = model.name[name_length];
    }

    g_soc_state.model_name[name_length] = '\0';
    g_soc_initialized = 1;
}

/*++

Routine Description:

    Run the initializer until it completes; failed mappings or model resolution leave
    initialization retryable.

--*/

static VOID
EnogpioSocEnsureInitialized(
    VOID
    )
{
    if (g_soc_initialized == 0)
    {
        EnogpioSocInitialize();
    }
}

/*++

Routine Description:

    Return the cached SoC version word (0x00MM00mm), initializing the cache first if needed.

Arguments:

    Value - Receives the field (zero if initialization has not completed).

--*/

VOID
EnogpioSocGetVersion(
    _Out_ PULONG Value
    )
{
    EnogpioSocEnsureInitialized();
    *Value = g_soc_state.version;
}

/*++

Routine Description:

    Return the cached major version, ID register bits 31:28, initializing the cache first if needed.

Arguments:

    Value - Receives the field (zero if initialization has not completed).

--*/

VOID
EnogpioSocGetMajorVersion(
    _Out_ PULONG Value
    )
{
    EnogpioSocEnsureInitialized();
    *Value = g_soc_state.major_version;
}

/*++

Routine Description:

    Return the cached resolved part ID, initializing the cache first if needed.

Arguments:

    Value - Receives the field (zero if initialization has not completed).

--*/

VOID
EnogpioSocGetPartId(
    _Out_ PULONG Value
    )
{
    EnogpioSocEnsureInitialized();
    *Value = g_soc_state.part_id;
}

/*++

Routine Description:

    Return the cached raw part number, ID register bits 27:12, initializing the cache first if needed.

Arguments:

    Value - Receives the field (zero if initialization has not completed).

--*/

VOID
EnogpioSocGetRawPartId(
    _Out_ PULONG Value
    )
{
    EnogpioSocEnsureInitialized();
    *Value = g_soc_state.raw_part_id;
}

/*++

Routine Description:

    Return the cached model family code, initializing the cache first if needed.

Arguments:

    Value - Receives the field (zero if initialization has not completed).

--*/

VOID
EnogpioSocGetFamilyCode(
    _Out_ PULONG Value
    )
{
    EnogpioSocEnsureInitialized();
    *Value = g_soc_state.family_code;
}
