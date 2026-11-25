/*
 * Persistent free-range index for RAMBlock offset allocation
 * (find_ram_offset()).
 *
 * Copyright 2026 Google LLC
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "system/ram-gap.h"

typedef struct RamFreeRange {
    /*
     * Intrusive node in RamGapIndex.by_offset covering the inclusive
     * range [offset, offset + size - 1].
     */
    IntervalTreeNode node;
    /* Cached length (node.last - node.start + 1), always in [1, UINT64_MAX]. */
    uint64_t size;
} RamFreeRange;

typedef struct RamFreeSearchCtx {
    uint64_t size;
    RamFreeRange *best;
} RamFreeSearchCtx;

static gint ram_free_compare_by_size(gconstpointer a, gconstpointer b,
                                     gpointer user_data G_GNUC_UNUSED)
{
    const RamFreeRange *ra = a;
    const RamFreeRange *rb = b;

    if (ra->size != rb->size) {
        return ra->size < rb->size ? -1 : 1;
    }
    if (ra->node.start != rb->node.start) {
        return ra->node.start < rb->node.start ? -1 : 1;
    }
    return 0;
}

/*
 * Lower-bound search callback for g_tree_search(): finds the minimum key
 * (size, offset) with range->size >= ctx->size in O(log N).
 *
 * g_tree_search() calls this with (node_key, user_data) and descends left
 * on negative return values, right on positive return values. Whenever a
 * range fits, record it as the best candidate so far (strictly smaller in
 * (size, offset) order than any previous candidate) and continue left to
 * check for a tighter fit or lower offset.
 */
static gint ram_free_search_cb(gconstpointer key, gconstpointer user_data)
{
    const RamFreeRange *range = key;
    RamFreeSearchCtx *ctx = (RamFreeSearchCtx *)user_data;

    if (range->size < ctx->size) {
        return 1;
    }

    ctx->best = (RamFreeRange *)range;
    return -1;
}

/*
 * Computes the exclusive end of the aligned span occupied by a block
 * [offset, offset + size) inside [0, UINT64_MAX), rounding up to @align
 * and clamping at UINT64_MAX so the top remainder below 2^64 never wraps.
 */
static uint64_t ram_gap_span_end(uint64_t offset, uint64_t size, uint64_t align)
{
    uint64_t mask = align - 1;
    uint64_t end;

    assert(size != 0);
    assert((offset & mask) == 0);
    assert(offset <= UINT64_MAX - size);

    end = offset + size;
    if (end > UINT64_MAX - mask) {
        return UINT64_MAX;
    }
    return (end + mask) & ~mask;
}

static void ram_free_insert(RamGapIndex *index, RamFreeRange *range)
{
    assert(range->node.start <= range->node.last);
    assert(range->node.last < UINT64_MAX);
    assert(range->size == range->node.last - range->node.start + 1);

    g_tree_insert(index->by_size, range, range);
    interval_tree_insert(&range->node, &index->by_offset);
}

static void ram_free_remove(RamGapIndex *index, RamFreeRange *range)
{
    gboolean removed G_GNUC_UNUSED = g_tree_steal(index->by_size, range);

    assert(removed);
    interval_tree_remove(&range->node, &index->by_offset);
}

static RamFreeRange *ram_free_find_best(RamGapIndex *index, uint64_t size)
{
    RamFreeSearchCtx ctx = {
        .size = size,
        .best = NULL,
    };

    assert(index != NULL);
    assert(index->by_size != NULL);
    assert(size != 0);

    g_tree_search(index->by_size, ram_free_search_cb, &ctx);
    return ctx.best;
}

void ram_gap_index_init(RamGapIndex *index, uint64_t align)
{
    RamFreeRange *initial;

    assert(index != NULL);
    assert(index->by_size == NULL);
    assert(is_power_of_2(align));

    index->by_size = g_tree_new_full(ram_free_compare_by_size, NULL,
                                     g_free, NULL);
    memset(&index->by_offset, 0, sizeof(index->by_offset));
    index->align = align;

    initial = g_new(RamFreeRange, 1);
    initial->node.start = 0;
    initial->node.last = UINT64_MAX - 1;
    initial->size = UINT64_MAX;
    ram_free_insert(index, initial);
}

void ram_gap_index_destroy(RamGapIndex *index)
{
    assert(index != NULL);
    if (!index->by_size) {
        return;
    }

    memset(&index->by_offset, 0, sizeof(index->by_offset));
    g_tree_destroy(index->by_size);
    index->by_size = NULL;
    index->align = 0;
}

uint64_t ram_gap_find(RamGapIndex *index, uint64_t size)
{
    RamFreeRange *best = ram_free_find_best(index, size);

    return best ? best->node.start : UINT64_MAX;
}

uint64_t ram_gap_alloc(RamGapIndex *index, uint64_t size)
{
    RamFreeRange *best = ram_free_find_best(index, size);
    uint64_t offset;
    uint64_t range_end;
    uint64_t span_end;

    if (!best) {
        return UINT64_MAX;
    }

    offset = best->node.start;
    range_end = best->node.last + 1;
    span_end = ram_gap_span_end(offset, size, index->align);
    assert(span_end <= range_end);

    ram_free_remove(index, best);
    if (span_end == range_end) {
        g_free(best);
    } else {
        best->node.start = span_end;
        best->node.last = range_end - 1;
        best->size = range_end - span_end;
        ram_free_insert(index, best);
    }

    return offset;
}

bool ram_gap_reserve(RamGapIndex *index, uint64_t offset, uint64_t size)
{
    uint64_t span_end;
    uint64_t last;
    uint64_t range_start;
    uint64_t range_end;
    IntervalTreeNode *node;
    RamFreeRange *range;

    assert(index != NULL);
    assert(index->by_size != NULL);

    if (size == 0 || (offset & (index->align - 1)) != 0 ||
        offset > UINT64_MAX - size) {
        return false;
    }

    span_end = ram_gap_span_end(offset, size, index->align);
    last = span_end - 1;

    node = interval_tree_iter_first(&index->by_offset, offset, last);
    if (!node || node->start > offset || node->last < last) {
        return false;
    }

    range = container_of(node, RamFreeRange, node);
    range_start = range->node.start;
    range_end = range->node.last + 1;
    ram_free_remove(index, range);

    if (range_start == offset && range_end == span_end) {
        g_free(range);
    } else if (range_start == offset) {
        range->node.start = span_end;
        range->node.last = range_end - 1;
        range->size = range_end - span_end;
        ram_free_insert(index, range);
    } else if (range_end == span_end) {
        range->node.start = range_start;
        range->node.last = offset - 1;
        range->size = offset - range_start;
        ram_free_insert(index, range);
    } else {
        RamFreeRange *right = g_new(RamFreeRange, 1);

        range->node.start = range_start;
        range->node.last = offset - 1;
        range->size = offset - range_start;
        ram_free_insert(index, range);

        right->node.start = span_end;
        right->node.last = range_end - 1;
        right->size = range_end - span_end;
        ram_free_insert(index, right);
    }

    return true;
}

void ram_gap_free(RamGapIndex *index, uint64_t offset, uint64_t size)
{
    uint64_t span_end;
    uint64_t last;
    uint64_t q_start;
    uint64_t q_last;
    IntervalTreeNode *it;
    RamFreeRange *left = NULL;
    RamFreeRange *right = NULL;

    assert(index != NULL);
    assert(index->by_size != NULL);
    assert(size != 0);
    assert((offset & (index->align - 1)) == 0);
    assert(offset <= UINT64_MAX - size);

    span_end = ram_gap_span_end(offset, size, index->align);
    last = span_end - 1;

    /*
     * Query [offset - 1, span_end] clamped to [0, UINT64_MAX - 1] in a
     * single O(log N) search. Because live free ranges are disjoint and
     * must not overlap [offset, last], at most two nodes can match: an
     * adjacent left neighbor ending at offset - 1 and/or an adjacent right
     * neighbor starting at span_end.
     */
    q_start = offset > 0 ? offset - 1 : 0;
    q_last = span_end < UINT64_MAX ? span_end : UINT64_MAX - 1;

    for (it = interval_tree_iter_first(&index->by_offset, q_start, q_last);
         it != NULL;
         it = interval_tree_iter_next(it, q_start, q_last)) {
        if (offset > 0 && it->last == offset - 1) {
            assert(left == NULL);
            left = container_of(it, RamFreeRange, node);
        } else if (span_end < UINT64_MAX && it->start == span_end) {
            assert(right == NULL);
            right = container_of(it, RamFreeRange, node);
        } else {
            /* Freed span overlaps an already-free range. */
            g_assert_not_reached();
        }
    }

    if (left && right) {
        uint64_t new_start = left->node.start;
        uint64_t new_last = right->node.last;

        ram_free_remove(index, left);
        ram_free_remove(index, right);
        g_free(right);

        left->node.start = new_start;
        left->node.last = new_last;
        left->size = new_last - new_start + 1;
        ram_free_insert(index, left);
    } else if (left) {
        uint64_t new_start = left->node.start;

        ram_free_remove(index, left);
        left->node.last = last;
        left->size = last - new_start + 1;
        ram_free_insert(index, left);
    } else if (right) {
        uint64_t new_last = right->node.last;

        ram_free_remove(index, right);
        right->node.start = offset;
        right->size = new_last - offset + 1;
        ram_free_insert(index, right);
    } else {
        RamFreeRange *range = g_new(RamFreeRange, 1);

        range->node.start = offset;
        range->node.last = last;
        range->size = span_end - offset;
        ram_free_insert(index, range);
    }
}

size_t ram_gap_range_count(RamGapIndex *index)
{
    assert(index != NULL);
    return index->by_size ? (size_t)g_tree_nnodes(index->by_size) : 0;
}

void ram_gap_foreach(RamGapIndex *index, RamGapRangeFn *fn, void *opaque)
{
    IntervalTreeNode *it;

    assert(index != NULL);
    assert(fn != NULL);

    if (!index->by_size) {
        return;
    }

    for (it = interval_tree_iter_first(&index->by_offset, 0, UINT64_MAX);
         it != NULL;
         it = interval_tree_iter_next(it, 0, UINT64_MAX)) {
        RamFreeRange *range = container_of(it, RamFreeRange, node);

        fn(opaque, range->node.start, range->size);
    }
}
