/*++

Module Name:

    control_logic.c

Abstract:

    Pure decision helpers shared by the GPIO control backends. They hold the original
    comparisons and bit manipulation in a form that host tests can exercise without WDF.

Environment:

    Kernel mode or host test, any IRQL (no side effects).

--*/

#include "control_logic.h"

/*++

Routine Description:

    The first-pin read control (original 0x00401bec) reads only when the caller's first output
    word is zero.

Arguments:

    existing_value - Supplies the caller's first output word.

Return Value:

    Nonzero if the pin read must be performed.

--*/

int
enogpio_control_default_read_required(
    uint32_t existing_value
    )
{
    return existing_value == 0;
}

/*++

Routine Description:

    Invert the low bit of an active-low pin reading.

Arguments:

    pin_value - Supplies the normalized pin reading.

Return Value:

    1 for a low level, 0 for a high level.

--*/

uint32_t
enogpio_control_active_low_value(
    uint32_t pin_value
    )
{
    return (pin_value & 1U) == 0 ? 1U : 0U;
}

/*++

Routine Description:

    Unsigned bounds check of a caller-supplied GPIO resource index.

Arguments:

    resource_index - Supplies the index from the request buffer.

    resource_count - Supplies the number of recorded GPIO resources.

Return Value:

    Nonzero if the index addresses a recorded resource.

--*/

int
enogpio_control_resource_index_valid(
    uint32_t resource_index,
    uint32_t resource_count
    )
{
    return resource_index < resource_count;
}

/*++

Routine Description:

    Masked-read pin selection: a cleared mask bit selects the corresponding pin.

Arguments:

    mask - Supplies the caller's exclusion mask.

    pin_index - Supplies the zero-based pin (mask bit) number.

Return Value:

    Nonzero if the pin is to be read.

--*/

int
enogpio_control_pin_is_selected(
    uint32_t mask,
    uint32_t pin_index
    )
{
    return pin_index < 32 && ((mask >> pin_index) & 1U) == 0;
}

/*++

Routine Description:

    Record a masked-read observation: a pin that returned data with a low level sets its bit.

Arguments:

    state - Supplies the observation accumulated so far.

    pin_index - Supplies the zero-based pin (mask bit) number.

    bytes_returned - Supplies the transfer length; zero means no observation.

    pin_value - Supplies the raw pin word.

Return Value:

    The updated observation.

--*/

uint32_t
enogpio_control_accumulate_pin_state(
    uint32_t state,
    uint32_t pin_index,
    uint32_t bytes_returned,
    uint32_t pin_value
    )
{
    if (pin_index < 32 && bytes_returned != 0 && (pin_value & 1U) == 0)
    {
        state |= 1U << pin_index;
    }

    return state;
}

/*++

Routine Description:

    Decode the optional snapshot baseline and mask. Each field is read only when the input
    length covers it and the field count in word 1 includes it.

Arguments:

    input_length - Supplies the request input length.

    fields - Supplies the caller's buffer words.

    baseline - Receives the baseline, or zero.

    mask - Receives the exclusion mask, or zero.

Return Value:

    None.

--*/

void
enogpio_control_decode_masked_read(
    uint32_t input_length,
    const uint32_t *fields,
    uint32_t *baseline,
    uint32_t *mask
    )
{
    *baseline = 0;
    *mask = 0;

    if (input_length >= ENOGPIO_SNAPSHOT_MASK_INPUT_LENGTH && fields[1] >= 2)
    {
        *baseline = fields[2];
        *mask = fields[3];
    }
    else if (input_length >= ENOGPIO_SNAPSHOT_BASELINE_INPUT_LENGTH && fields[1] >= 1)
    {
        *baseline = fields[2];
    }
}

/*++

Routine Description:

    Build the five-word snapshot record from the observation and baseline.

Arguments:

    observed_state - Supplies the masked-read observation.

    baseline - Supplies the caller's baseline.

    record - Receives { changed, 0, 3, 4, observed XOR baseline }.

Return Value:

    None.

--*/

void
enogpio_control_build_snapshot(
    uint32_t observed_state,
    uint32_t baseline,
    uint32_t record[ENOGPIO_SNAPSHOT_WORD_COUNT]
    )
{
    uint32_t difference = observed_state ^ baseline;

    record[0] = difference != 0 ? 1U : 0U;

    //
    // The original leaves this word uninitialized; the recovery zeroes it.
    //

    record[1] = 0;
    record[2] = ENOGPIO_SNAPSHOT_CONSTANT_WORD2;
    record[3] = ENOGPIO_SNAPSHOT_CONSTANT_WORD3;
    record[4] = difference;
}
