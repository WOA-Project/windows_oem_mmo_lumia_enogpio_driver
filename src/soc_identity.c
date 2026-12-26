/*++

Module Name:

    soc_identity.c

Abstract:

    Qualcomm SoC identification tables and lookups recovered from the original image. The table
    contents and order are verified against the binary by tools/verify_tables.py, which parses
    the three arrays below by name; keep their brace syntax intact.

Environment:

    Kernel mode or host test, any IRQL (read-only data).

--*/

#include "soc_identity.h"

//
// Raw part number (SoC ID register bits 27:12) to part ID (original table at 0x00407218).
//

typedef struct soc_part_map
{
    uint16_t raw_part_id;
    uint16_t part_id;
} SOC_PART_MAP;

//
// Part ID to model-record index (original table at 0x00407040).
//

typedef struct model_index_map
{
    uint16_t part_id;
    uint8_t model_index;
} MODEL_INDEX_MAP;

//
// Model name, family code and revision code (original records at 0x004050e0).
//

typedef struct model_record
{
    const char *name;
    uint32_t family_code;
    uint32_t revision_code;
} MODEL_RECORD;

//
// Part IDs above this value have no model family (original 0x00403d20 bound).
//

#define ENOGPIO_SOC_MAX_FAMILY_PART_ID 0x113U

static const SOC_PART_MAP soc_part_map[] = {
    {0x7b0, 0x007e}, {0x7f0, 0x0094}, {0x7f1, 0x0095}, {0x7f2, 0x0096}, {0x7f3, 0x0097},
    {0x7f4, 0x0086}, {0x7f5, 0x0098}, {0x800, 0x009e}, {0x801, 0x0091}, {0x802, 0x009f},
    {0x810, 0x00a1}, {0x811, 0x00a2}, {0x812, 0x0093}, {0x813, 0x00a3}, {0x814, 0x00a4},
    {0x815, 0x00a5}, {0x816, 0x00a6}, {0x7f7, 0x00af}, {0x7f1, 0x00b0}, {0x7f2, 0x00b1},
    {0x7b1, 0x00ba}, {0x7b2, 0x00b9}, {0x7b3, 0x00b8}, {0x900, 0x00b2}, {0x901, 0x00b2},
    {0x920, 0x00bb}, {0x7b4, 0x00c2}, {0x803, 0x00c6}, {0x804, 0x00c7}, {0x805, 0x00c8},
    {0x910, 0x00c3}, {0x911, 0x00c4}, {0x912, 0x00c5}, {0x806, 0x00cd}, {0x705, 0x00ce},
    {0x940, 0x00cf}, {0x7bf, 0x00d0}, {0x7bb, 0x00d1}, {0x7b7, 0x00d2}, {0x7be, 0x00d3},
    {0x7ba, 0x00d4}, {0x7b6, 0x00d5}, {0x7bd, 0x00d6}, {0x7b9, 0x00d7}, {0x7b5, 0x00d8},
    {0x7bc, 0x00d9}, {0x7b8, 0x00da}, {0x913, 0x00db}, {0x914, 0x00dc}, {0x915, 0x00dd},
    {0x916, 0x00de}, {0x917, 0x00df}, {0x918, 0x00e0}, {0x817, 0x00e1}, {0x818, 0x00e2},
    {0x969, 0x00fb}, {0x963, 0x00fc}, {0x972, 0x0108},
};

static const MODEL_INDEX_MAP model_index_map[] = {
    {0x0000, 0},  {0x007e, 1},  {0x0094, 2},  {0x0095, 3},  {0x0096, 4},  {0x0097, 5},
    {0x0086, 6},  {0x0098, 7},  {0x009e, 8},  {0x0091, 9},  {0x009f, 10}, {0x0092, 11},
    {0x0093, 12}, {0x00a1, 13}, {0x00a2, 14}, {0x00a3, 15}, {0x00a4, 16}, {0x00a5, 17},
    {0x00a6, 18}, {0x00af, 19}, {0x00b0, 20}, {0x00b1, 21}, {0x00ba, 22}, {0x00b9, 23},
    {0x00b8, 24}, {0x00b2, 25}, {0x00bb, 26}, {0x00c2, 27}, {0x00c6, 28}, {0x00c7, 29},
    {0x00c8, 30}, {0x00c3, 31}, {0x00c4, 32}, {0x00c5, 33}, {0x00cd, 34}, {0x00d0, 35},
    {0x00d1, 36}, {0x00d2, 37}, {0x00d3, 38}, {0x00d4, 39}, {0x00d5, 40}, {0x00d6, 41},
    {0x00d7, 42}, {0x00d8, 43}, {0x00d9, 44}, {0x00da, 45}, {0x00ce, 46}, {0x00cf, 47},
    {0x00db, 48}, {0x00dc, 49}, {0x00dd, 50}, {0x00de, 51}, {0x00df, 52}, {0x00e0, 53},
    {0x00e1, 54}, {0x00e2, 55}, {0x00fb, 56}, {0x00fc, 57}, {0x0108, 58},
};

static const MODEL_RECORD model_records[] = {
    {"UNKNOWN", 0x00, 0x00},    {"MSM8974", 0x20, 0xff},     {"MDM8225", 0x23, 0xff},
    {"MDM9225", 0x23, 0xff},    {"MDM9225M", 0x23, 0xff},    {"MDM8225M", 0x23, 0xff},
    {"MDM9625", 0x23, 0xff},    {"MDM9625M", 0x23, 0xff},    {"MSM8226", 0x28, 0xff},
    {"MSM8626", 0x28, 0xff},    {"MSM8526", 0x28, 0xff},     {"MPQ8092", 0x27, 0xff},
    {"MSM8610", 0x26, 0xff},    {"MSM8110", 0x26, 0xff},     {"MSM8210", 0x26, 0xff},
    {"MSM8810", 0x26, 0xff},    {"MSM8212", 0x26, 0xff},     {"MSM8612", 0x26, 0xff},
    {"MSM8112", 0x26, 0xff},    {"MDM9320", 0x23, 0xff},     {"MDM9225_1", 0x23, 0xff},
    {"MDM9225M_1", 0x23, 0xff}, {"MSM8674", 0x20, 0xff},     {"MSM8274", 0x20, 0xff},
    {"APQ8074", 0x20, 0x00},    {"APQ8084", 0x2b, 0x00},     {"MDM9635", 0x2d, 0xff},
    {"MSM8974PRO", 0x2e, 0xff}, {"MSM8126", 0x28, 0xff},     {"APQ8026", 0x28, 0x00},
    {"MSM8926", 0x31, 0xff},    {"MSM8962", 0x30, 0xff},     {"MSM8262", 0x30, 0xff},
    {"APQ8062", 0x30, 0x00},    {"MSM8326", 0x31, 0xff},     {"APQ8074_AA", 0x2e, 0x00},
    {"APQ8074_AB", 0x2e, 0x00}, {"APQ8074_PRO", 0x2e, 0x00}, {"MSM8274_AA", 0x2e, 0xff},
    {"MSM8274_AB", 0x2e, 0xff}, {"MSM8274_PRO", 0x2e, 0xff}, {"MSM8674_AA", 0x2e, 0xff},
    {"MSM8674_AB", 0x2e, 0xff}, {"MSM8674_PRO", 0x2e, 0xff}, {"MSM8974_AA", 0x2e, 0xff},
    {"MSM8974_AB", 0x2e, 0xff}, {"MSM8916", 0x34, 0xff},     {"MSM8994", 0x32, 0xff},
    {"APQ8028", 0x28, 0x00},    {"MSM8128", 0x28, 0xff},     {"MSM8228", 0x28, 0xff},
    {"MSM8528", 0x28, 0xff},    {"MSM8628", 0x28, 0xff},     {"MSM8928", 0x31, 0xff},
    {"MSM8510", 0x26, 0xff},    {"MSM8512", 0x26, 0xff},     {"MSM8992", 0x39, 0x7f},
    {"APQ8092", 0x39, 0x00},    {"MSM8952", 0x3c, 0xff},
};

/*++

Routine Description:

    Extract the raw part number, bits 27:12 of the SoC ID register.

Arguments:

    soc_version - Supplies the SoC ID register value.

Return Value:

    The raw part number used as the part-table key.

--*/

static uint32_t
soc_raw_part_id(
    uint32_t soc_version
    )
{
    return (soc_version & 0x0fffffffU) >> 12;
}

/*++

Routine Description:

    Look up the model-record index of a part ID.

Arguments:

    part_id - Supplies the part ID.

Return Value:

    The model-record index, or 0 (the UNKNOWN record) if the part ID is not listed.

--*/

static uint32_t
model_index_for_part(
    uint32_t part_id
    )
{
    uint32_t i;

    for (i = 0; i < (uint32_t)(sizeof(model_index_map) / sizeof(model_index_map[0])); ++i)
    {
        if (model_index_map[i].part_id == part_id)
        {
            return model_index_map[i].model_index;
        }
    }

    return 0;
}

/*++

Routine Description:

    Map an SoC ID register value to its part ID (original 0x00403ce4).

Arguments:

    soc_version - Supplies the SoC ID register value.

Return Value:

    The part ID of the first matching table entry, or 0 if none matches.

--*/

uint32_t
enogpio_soc_part_id(
    uint32_t soc_version
    )
{
    uint32_t raw_part_id = soc_raw_part_id(soc_version);
    uint32_t i;

    //
    // Duplicate keys are intentional: the first matching entry wins.
    //

    for (i = 0; i < (uint32_t)(sizeof(soc_part_map) / sizeof(soc_part_map[0])); ++i)
    {
        if (soc_part_map[i].raw_part_id == raw_part_id)
        {
            return soc_part_map[i].part_id;
        }
    }

    return 0;
}

/*++

Routine Description:

    Map an SoC ID register value to its model family code (original 0x00403d20).

Arguments:

    soc_version - Supplies the SoC ID register value.

Return Value:

    The family code of the matching model record (the UNKNOWN record for unlisted parts), or 0
    for a part ID above ENOGPIO_SOC_MAX_FAMILY_PART_ID (unreachable with the recovered tables).

--*/

uint32_t
enogpio_soc_family_code(
    uint32_t soc_version
    )
{
    uint32_t part_id = enogpio_soc_part_id(soc_version);
    uint32_t model_index = model_index_for_part(part_id);

    if (part_id > ENOGPIO_SOC_MAX_FAMILY_PART_ID)
    {
        return 0;
    }

    return model_records[model_index].family_code;
}

/*++

Routine Description:

    Resolve the full model description used by SoC initialization. An unlisted SoC falls back
    to ENOGPIO_SOC_FALLBACK_PART_ID (MSM8974), as in the original initialization.

Arguments:

    soc_version - Supplies the SoC ID register value.

    model - Receives the part ID, model index, family code, revision code and name.

Return Value:

    1 on success, 0 if model is NULL.

--*/

int
enogpio_soc_resolve_model(
    uint32_t soc_version,
    ENOGPIO_SOC_MODEL *model
    )
{
    uint32_t part_id;
    uint32_t model_index;

    if (model == 0)
    {
        return 0;
    }

    part_id = enogpio_soc_part_id(soc_version);
    if (part_id == 0)
    {
        part_id = ENOGPIO_SOC_FALLBACK_PART_ID;
    }

    model_index = model_index_for_part(part_id);
    model->part_id = part_id;
    model->model_index = model_index;
    model->family_code = model_records[model_index].family_code;
    model->revision_code = model_records[model_index].revision_code;
    model->name = model_records[model_index].name;
    return 1;
}
