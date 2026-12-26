/*++

Module Name:

    control_logic.h

Abstract:

    Portable decision helpers used by the GPIO control paths. They contain no kernel calls so
    that host tests can exercise the exact buffer and bit rules recovered from the original.

--*/

#ifndef ENOGPIO_CONTROL_LOGIC_H
#define ENOGPIO_CONTROL_LOGIC_H

#include <stdint.h>

//
// Snapshot result record: { changed, zero, 3, 4, observed XOR baseline }. The meaning of the two
// constant words was not recovered; only their values are.
//

#define ENOGPIO_SNAPSHOT_WORD_COUNT 5U
#define ENOGPIO_SNAPSHOT_RECORD_SIZE (ENOGPIO_SNAPSHOT_WORD_COUNT * sizeof(uint32_t))
#define ENOGPIO_SNAPSHOT_CONSTANT_WORD2 3U
#define ENOGPIO_SNAPSHOT_CONSTANT_WORD3 4U

//
// Snapshot input decoding: word 1 counts the optional fields that follow, word 2 is the baseline
// and word 3 the mask. Each optional field also requires the input length to cover it.
//

#define ENOGPIO_SNAPSHOT_BASELINE_INPUT_LENGTH 12U
#define ENOGPIO_SNAPSHOT_MASK_INPUT_LENGTH 16U

int
enogpio_control_default_read_required(
    uint32_t existing_value
    );

uint32_t
enogpio_control_active_low_value(
    uint32_t pin_value
    );

int
enogpio_control_resource_index_valid(
    uint32_t resource_index,
    uint32_t resource_count
    );

int
enogpio_control_pin_is_selected(
    uint32_t mask,
    uint32_t pin_index
    );

uint32_t
enogpio_control_accumulate_pin_state(
    uint32_t state,
    uint32_t pin_index,
    uint32_t bytes_returned,
    uint32_t pin_value
    );

void
enogpio_control_decode_masked_read(
    uint32_t input_length,
    const uint32_t *fields,
    uint32_t *baseline,
    uint32_t *mask
    );

void
enogpio_control_build_snapshot(
    uint32_t observed_state,
    uint32_t baseline,
    uint32_t record[ENOGPIO_SNAPSHOT_WORD_COUNT]
    );

#endif // ENOGPIO_CONTROL_LOGIC_H
