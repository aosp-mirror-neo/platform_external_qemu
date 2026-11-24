/*
 * Gap search for RAMBlock offset allocation (find_ram_offset()).
 *
 * Copyright 2026 Google LLC
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "system/ram-gap.h"

static int compare_offsets(const void *a, const void *b)
{
    const RamGapBlock *const *x = a;
    const RamGapBlock *const *y = b;

    return ((*x)->offset > (*y)->offset) - ((*x)->offset < (*y)->offset);
}

/*
 * Returns the offset of the first of @sorted[@i..@n) that starts at or after
 * @candidate, or UINT64_MAX if none does. Blocks are aligned and don't
 * overlap, so this is normally @sorted[@i].
 */
static uint64_t next_offset(const RamGapBlock **sorted, size_t n, size_t i,
                            uint64_t candidate)
{
    for (; i < n; i++) {
        if (sorted[i]->offset >= candidate) {
            return sorted[i]->offset;
        }
    }
    return UINT64_MAX;
}

uint64_t ram_gap_find(const RamGapBlock *blocks, size_t n, uint64_t size,
                      uint64_t align, RamGapTraceFn *trace, void *opaque)
{
    /* 8 KiB on 64-bit hosts. */
    const RamGapBlock *stack_sorted[RAM_GAP_STACK_BLOCKS];
    g_autofree const RamGapBlock **heap_sorted = NULL;
    const RamGapBlock **sorted = stack_sorted;
    uint64_t offset = UINT64_MAX;
    uint64_t mingap = UINT64_MAX;
    size_t best = SIZE_MAX;
    size_t i;

    if (n == 0) {
        return UINT64_MAX;
    }
    if (n > ARRAY_SIZE(stack_sorted)) {
        heap_sorted = g_new(const RamGapBlock *, n);
        sorted = heap_sorted;
    }
    for (i = 0; i < n; i++) {
        assert(blocks[i].max_length != 0);
        sorted[i] = &blocks[i];
    }
    qsort(sorted, n, sizeof(*sorted), compare_offsets);

    for (i = 0; i < n; i++) {
        uint64_t end = sorted[i]->offset + sorted[i]->max_length;
        uint64_t candidate = ROUND_UP(end, align);
        /* Search all blocks only if the end wrapped around UINT64_MAX. */
        size_t from = candidate <= sorted[i]->offset ? 0 : i + 1;
        uint64_t next = next_offset(sorted, n, from, candidate);
        uint64_t gap = next - candidate;
        size_t index = sorted[i] - blocks;

        /*
         * Keep the smallest gap that fits, to avoid fragmentation. Ties go
         * to the block that comes first in @blocks.
         */
        if (gap >= size &&
            (gap < mingap || (gap == mingap && best != SIZE_MAX &&
                              index < best))) {
            offset = candidate;
            mingap = gap;
            best = index;
        }
        if (trace) {
            trace(opaque, candidate, offset, next, mingap);
        }
    }
    return offset;
}
