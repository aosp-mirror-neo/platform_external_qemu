/*
 * Gap search for RAMBlock offset allocation (find_ram_offset()).
 *
 * Copyright 2026 Google LLC
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef SYSTEM_RAM_GAP_H
#define SYSTEM_RAM_GAP_H

/*
 * find_ram_offset() and ram_gap_find() handle up to this many blocks without
 * a heap allocation. Normal sessions have fewer than 100 blocks.
 */
#define RAM_GAP_STACK_BLOCKS 1024

/* A RAMBlock as seen by ram_gap_find(): where it starts and how big it is. */
typedef struct RamGapBlock {
    uint64_t offset;
    uint64_t max_length;
} RamGapBlock;

/* Receives the values find_ram_offset() traces for each block it visits. */
typedef void RamGapTraceFn(void *opaque, uint64_t candidate, uint64_t offset,
                           uint64_t next, uint64_t mingap);

/**
 * ram_gap_find:
 * @blocks: the RAMBlocks, in RAMBLOCK_FOREACH() order; none may have a
 *          zero max_length (ram_block_add() never creates one)
 * @n: number of entries in @blocks
 * @size: size of the new block, non-zero
 * @align: power of two that each block end is rounded up to
 * @trace: called once per block, may be NULL
 * @opaque: passed to @trace
 *
 * Returns the start of the smallest gap of at least @size bytes that begins
 * at the end of a block rounded up to @align, or UINT64_MAX if none fits
 * (including when there are no blocks). Ties go to the block that comes first
 * in @blocks. @trace sees the blocks in offset order.
 *
 * find_ram_offset() used to find each block's closest following block by
 * walking all blocks, O(N^2) per call, which held the BQL for seconds when
 * thousands of blobs were mapped. Sorting the blocks by offset once makes it
 * the next block in that order, so this returns the same offset in
 * O(N log N).
 */
uint64_t ram_gap_find(const RamGapBlock *blocks, size_t n, uint64_t size,
                      uint64_t align, RamGapTraceFn *trace, void *opaque);

#endif /* SYSTEM_RAM_GAP_H */
