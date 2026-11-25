/*
 * Persistent free-range index for RAMBlock offset allocation
 * (find_ram_offset()).
 *
 * Copyright 2026 Google LLC
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef SYSTEM_RAM_GAP_H
#define SYSTEM_RAM_GAP_H

#include "qemu/interval-tree.h"

struct _GTree;

/*
 * Persistent index of free ranges in the [0, UINT64_MAX) ram_addr_t space,
 * protected by ram_list.mutex.
 *
 * Each free range [offset, offset + size - 1] is indexed in two balanced
 * trees:
 *  - @by_size: GTree ordered by (size, offset) for O(log N) best-fit lookup
 *    via g_tree_search(), breaking equal-size ties by lowest offset.
 *  - @by_offset: intrusive IntervalTreeRoot keyed by
 *    [offset, offset + size - 1] for O(log N) adjacent-range lookup and
 *    coalescing on free/rollback via interval_tree_iter_first().
 *
 * Allocated blocks reserve aligned spans [offset, span_end), where span_end
 * is ROUND_UP(offset + max_length, @align) clamped to UINT64_MAX. The top
 * sentinel UINT64_MAX (RAM_ADDR_MAX) is never allocated, so every free range
 * satisfies last < UINT64_MAX and size = last - start + 1 fits in uint64_t.
 */
typedef struct RamGapIndex {
    struct _GTree *by_size;
    IntervalTreeRoot by_offset;
    uint64_t align;
} RamGapIndex;

/* Callback invoked by ram_gap_foreach() in ascending offset order. */
typedef void RamGapRangeFn(void *opaque, uint64_t offset, uint64_t size);

/**
 * ram_gap_index_init:
 * @index: index to initialize (must be zero-initialized or destroyed)
 * @align: power-of-two alignment for all allocated block offsets
 *
 * Initializes @index with a single free range covering [0, UINT64_MAX).
 */
void ram_gap_index_init(RamGapIndex *index, uint64_t align);

/**
 * ram_gap_index_destroy:
 * @index: index to destroy (safe on a zero-initialized index)
 *
 * Releases all free-range entries and internal tree storage held by @index.
 * Only used in tests and benchmarks.
 */
void ram_gap_index_destroy(RamGapIndex *index);

/**
 * ram_gap_find:
 * @index: initialized free-range index
 * @size: non-zero byte size requested for the new block
 *
 * Returns the offset of the smallest free range of at least @size bytes
 * (breaking ties by lowest offset) in O(log N) without modifying @index,
 * or UINT64_MAX if none fits. Only used in tests and benchmarks.
 */
uint64_t ram_gap_find(RamGapIndex *index, uint64_t size);

/**
 * ram_gap_alloc:
 * @index: initialized free-range index
 * @size: non-zero byte size requested for the new block
 *
 * Allocates the smallest free range of at least @size bytes (breaking ties
 * by lowest offset), splitting off any trailing aligned remainder in O(log N).
 * Returns the allocated offset, or UINT64_MAX without modifying @index if
 * none fits.
 */
uint64_t ram_gap_alloc(RamGapIndex *index, uint64_t size);

/**
 * ram_gap_reserve:
 * @index: initialized free-range index
 * @offset: aligned start offset to reserve
 * @size: byte size to reserve
 *
 * Reserves the fixed aligned span [offset, span_end) if it lies completely
 * within an existing free range, splitting off any left and/or right
 * remainder in O(log N). Returns true on success, or false without modifying
 * @index if @size is zero, the span is misaligned, overflows UINT64_MAX, or
 * is not free. Only used in tests.
 */
bool ram_gap_reserve(RamGapIndex *index, uint64_t offset, uint64_t size);

/**
 * ram_gap_free:
 * @index: initialized free-range index
 * @offset: aligned block offset previously allocated or reserved
 * @size: non-zero byte size of the block being freed
 *
 * Returns the aligned span [offset, span_end) to @index in O(log N),
 * coalescing with any adjacent left and/or right free ranges before updating
 * both trees.
 */
void ram_gap_free(RamGapIndex *index, uint64_t offset, uint64_t size);

/**
 * ram_gap_range_count:
 * @index: free-range index
 *
 * Returns the number of disjoint free ranges currently tracked in @index.
 * Only used in tests.
 */
size_t ram_gap_range_count(RamGapIndex *index);

/**
 * ram_gap_foreach:
 * @index: free-range index
 * @fn: callback invoked with each free range's (offset, size)
 * @opaque: passed to @fn
 *
 * Visits all free ranges in @index in ascending offset order. Only used in
 * tests.
 */
void ram_gap_foreach(RamGapIndex *index, RamGapRangeFn *fn, void *opaque);

#endif /* SYSTEM_RAM_GAP_H */
