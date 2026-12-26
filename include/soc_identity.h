/*++

Module Name:

    soc_identity.h

Abstract:

    Portable Qualcomm SoC identification tables recovered from the original image (part-ID
    table at 0x00407218, model-index table at 0x00407040, model records at 0x004050e0).

--*/

#ifndef ENOGPIO_SOC_IDENTITY_H
#define ENOGPIO_SOC_IDENTITY_H

#include <stdint.h>

//
// Part ID substituted when the SoC ID register value is not in the part table.
//

#define ENOGPIO_SOC_FALLBACK_PART_ID 0x7eU      // MSM8974

typedef struct enogpio_soc_model
{
    uint32_t part_id;
    uint32_t model_index;
    uint32_t family_code;
    uint32_t revision_code;
    const char *name;
} ENOGPIO_SOC_MODEL;

uint32_t
enogpio_soc_part_id(
    uint32_t soc_version
    );

uint32_t
enogpio_soc_family_code(
    uint32_t soc_version
    );

int
enogpio_soc_resolve_model(
    uint32_t soc_version,
    ENOGPIO_SOC_MODEL *model
    );

#endif // ENOGPIO_SOC_IDENTITY_H
