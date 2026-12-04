// Copyright 2026 Google LLC
//
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Tests for the persistent free-range index (system/ram-gap.c).

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

extern "C" {
#include "system/ram-gap.h"
}

namespace {

constexpr uint64_t kKiB = uint64_t{1} << 10;
constexpr uint64_t kMiB = uint64_t{1} << 20;
constexpr uint64_t kGiB = uint64_t{1} << 30;
// find_ram_offset() aligns block ends to BITS_PER_LONG << TARGET_PAGE_BITS.
constexpr uint64_t kAlign = 256 * kKiB;

struct FreeRange {
    uint64_t offset;
    uint64_t size;

    bool operator==(const FreeRange& other) const {
        return offset == other.offset && size == other.size;
    }
};

struct Span {
    uint64_t offset;
    uint64_t size;
    uint64_t span_end;
};

class ScopedRamGapIndex {
  public:
    explicit ScopedRamGapIndex(uint64_t align = kAlign) {
        ram_gap_index_init(&index_, align);
    }
    ~ScopedRamGapIndex() { ram_gap_index_destroy(&index_); }

    ScopedRamGapIndex(const ScopedRamGapIndex&) = delete;
    ScopedRamGapIndex& operator=(const ScopedRamGapIndex&) = delete;

    RamGapIndex* get() { return &index_; }

    std::vector<FreeRange> Ranges() {
        std::vector<FreeRange> out;
        ram_gap_foreach(&index_, &CollectRange, &out);
        return out;
    }

  private:
    static void CollectRange(void* opaque, uint64_t offset, uint64_t size) {
        static_cast<std::vector<FreeRange>*>(opaque)->push_back({offset, size});
    }

    RamGapIndex index_ = {};
};

uint64_t ReferenceSpanEnd(uint64_t offset, uint64_t size, uint64_t align) {
    const uint64_t mask = align - 1;
    const uint64_t end = offset + size;
    if (end > UINT64_MAX - mask) {
        return UINT64_MAX;
    }
    return (end + mask) & ~mask;
}

std::vector<FreeRange> ReferenceFreeRanges(const std::vector<Span>& live) {
    std::vector<Span> sorted = live;
    std::sort(sorted.begin(), sorted.end(),
              [](const Span& a, const Span& b) { return a.offset < b.offset; });
    std::vector<FreeRange> free_ranges;
    uint64_t cursor = 0;
    for (const Span& s : sorted) {
        if (s.offset > cursor) {
            free_ranges.push_back({cursor, s.offset - cursor});
        }
        cursor = s.span_end;
    }
    if (cursor < UINT64_MAX) {
        free_ranges.push_back({cursor, UINT64_MAX - cursor});
    }
    return free_ranges;
}

uint64_t ReferenceBestFit(const std::vector<Span>& live, uint64_t size) {
    const std::vector<FreeRange> free_ranges = ReferenceFreeRanges(live);
    uint64_t best_offset = UINT64_MAX;
    uint64_t best_size = UINT64_MAX;
    bool found = false;
    for (const FreeRange& r : free_ranges) {
        if (r.size >= size &&
            (!found || r.size < best_size ||
             (r.size == best_size && r.offset < best_offset))) {
            best_offset = r.offset;
            best_size = r.size;
            found = true;
        }
    }
    return found ? best_offset : UINT64_MAX;
}

uint64_t NextRandom(uint64_t* state) {
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state;
}

uint64_t RandomSize(uint64_t* state) {
    switch (NextRandom(state) % 4) {
        case 0:
            return kMiB;  // ASG ring
        case 1:
            return (64 * kKiB) << (NextRandom(state) % 8);
        case 2:
            return 4 * kKiB * (1 + NextRandom(state) % 1024);  // unaligned
        default:
            return 1 + NextRandom(state) % (16 * kMiB);
    }
}

TEST(RamGapIndexTest, InitialIndexCoversFullUsableSpace) {
    ScopedRamGapIndex idx;

    EXPECT_EQ(ram_gap_range_count(idx.get()), 1u);
    EXPECT_EQ(idx.Ranges(), (std::vector<FreeRange>{{0, UINT64_MAX}}));
    EXPECT_EQ(ram_gap_find(idx.get(), 4 * kGiB), 0u);
    EXPECT_EQ(ram_gap_alloc(idx.get(), 4 * kGiB), 0u);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 1u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{{4 * kGiB, UINT64_MAX - 4 * kGiB}}));
}

TEST(RamGapIndexTest, RoundsAllocationEndUpToAlignment) {
    ScopedRamGapIndex idx;

    EXPECT_EQ(ram_gap_alloc(idx.get(), 4 * kGiB + 4 * kKiB), 0u);
    EXPECT_EQ(ram_gap_find(idx.get(), kMiB), 4 * kGiB + kAlign);
    EXPECT_EQ(ram_gap_alloc(idx.get(), kMiB), 4 * kGiB + kAlign);
}

TEST(RamGapIndexTest, SplitAndExactFit) {
    ScopedRamGapIndex idx;

    const uint64_t a = ram_gap_alloc(idx.get(), kAlign);
    const uint64_t b = ram_gap_alloc(idx.get(), 3 * kAlign);
    const uint64_t c = ram_gap_alloc(idx.get(), kAlign);
    ASSERT_EQ(a, 0u);
    ASSERT_EQ(b, kAlign);
    ASSERT_EQ(c, 4 * kAlign);

    // Free b -> hole [kAlign, 4*kAlign) of size 3*kAlign.
    ram_gap_free(idx.get(), b, 3 * kAlign);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 2u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {kAlign, 3 * kAlign},
                  {5 * kAlign, UINT64_MAX - 5 * kAlign},
              }));

    // Split the 3*kAlign hole with a 1*kAlign allocation -> leaves 2*kAlign.
    EXPECT_EQ(ram_gap_alloc(idx.get(), kAlign), kAlign);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 2u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {2 * kAlign, 2 * kAlign},
                  {5 * kAlign, UINT64_MAX - 5 * kAlign},
              }));

    // Split with an unaligned 4 KiB request -> consumes 1*kAlign, leaves 1*kAlign.
    EXPECT_EQ(ram_gap_alloc(idx.get(), 4 * kKiB), 2 * kAlign);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 2u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {3 * kAlign, kAlign},
                  {5 * kAlign, UINT64_MAX - 5 * kAlign},
              }));

    // Exact fit on the remaining 1*kAlign hole (even via unaligned 4 KiB request).
    EXPECT_EQ(ram_gap_alloc(idx.get(), 4 * kKiB), 3 * kAlign);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 1u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{{5 * kAlign, UINT64_MAX - 5 * kAlign}}));
}

TEST(RamGapIndexTest, BestFitPicksSmallestGapAndBreaksTiesByLowestOffset) {
    ScopedRamGapIndex idx;

    // Layout: [0, 256K), [256K, 4M) free (3.75M), [4M, 4.25M),
    // [4.25M, 5M) free (768K), [5M, 5.25M), [5.25M, UINT64_MAX) free.
    ASSERT_TRUE(ram_gap_reserve(idx.get(), 0, kAlign));
    ASSERT_TRUE(ram_gap_reserve(idx.get(), 4 * kMiB, kAlign));
    ASSERT_TRUE(ram_gap_reserve(idx.get(), 5 * kMiB, kAlign));

    EXPECT_EQ(ram_gap_find(idx.get(), 512 * kKiB), 4 * kMiB + kAlign);
    EXPECT_EQ(ram_gap_find(idx.get(), 768 * kKiB), 4 * kMiB + kAlign);
    EXPECT_EQ(ram_gap_find(idx.get(), kMiB), kAlign);
    EXPECT_EQ(ram_gap_find(idx.get(), 8 * kMiB), 5 * kMiB + kAlign);

    // Equal-size ties: free higher-offset gap first, then lower-offset gap;
    // best-fit must still pick the lowest offset.
    ScopedRamGapIndex tie_idx;
    const uint64_t b0 = ram_gap_alloc(tie_idx.get(), kAlign);
    const uint64_t g1 = ram_gap_alloc(tie_idx.get(), 3 * kAlign);
    const uint64_t b1 = ram_gap_alloc(tie_idx.get(), kAlign);
    const uint64_t g2 = ram_gap_alloc(tie_idx.get(), 3 * kAlign);
    const uint64_t b2 = ram_gap_alloc(tie_idx.get(), kAlign);
    (void)b0;
    (void)b1;
    (void)b2;

    ram_gap_free(tie_idx.get(), g2, 3 * kAlign);
    ram_gap_free(tie_idx.get(), g1, 3 * kAlign);
    EXPECT_EQ(ram_gap_find(tie_idx.get(), 2 * kAlign), g1);
    EXPECT_EQ(ram_gap_alloc(tie_idx.get(), 3 * kAlign), g1);
    EXPECT_EQ(ram_gap_alloc(tie_idx.get(), 3 * kAlign), g2);
}

TEST(RamGapIndexTest, MultiLevelAvlLowerBoundAndTieBreaking) {
    ScopedRamGapIndex idx;
    std::vector<uint64_t> small_holes;
    std::vector<uint64_t> medium_holes;
    std::vector<uint64_t> large_holes;

    // Interleave 64 small (1*kAlign), 64 medium (2*kAlign), and 64 large
    // (4*kAlign) holes separated by guard blocks, then free them in scrambled
    // order so the GTree AVL requires multi-level left/right zigzags.
    for (int i = 0; i < 64; i++) {
        ASSERT_NE(ram_gap_alloc(idx.get(), kAlign), UINT64_MAX);
        small_holes.push_back(ram_gap_alloc(idx.get(), kAlign));
        ASSERT_NE(ram_gap_alloc(idx.get(), kAlign), UINT64_MAX);
        medium_holes.push_back(ram_gap_alloc(idx.get(), 2 * kAlign));
        ASSERT_NE(ram_gap_alloc(idx.get(), kAlign), UINT64_MAX);
        large_holes.push_back(ram_gap_alloc(idx.get(), 4 * kAlign));
    }
    ASSERT_NE(ram_gap_alloc(idx.get(), kAlign), UINT64_MAX);

    // Free in reverse/interleaved order.
    for (int i = 63; i >= 0; i--) {
        ram_gap_free(idx.get(), large_holes[i], 4 * kAlign);
        ram_gap_free(idx.get(), small_holes[i], kAlign);
        ram_gap_free(idx.get(), medium_holes[i], 2 * kAlign);
    }

    // Exact size and size +/- 1 must always return the lowest-offset tie.
    EXPECT_EQ(ram_gap_find(idx.get(), kAlign - 1), small_holes[0]);
    EXPECT_EQ(ram_gap_find(idx.get(), kAlign), small_holes[0]);
    EXPECT_EQ(ram_gap_find(idx.get(), kAlign + 1), medium_holes[0]);
    EXPECT_EQ(ram_gap_find(idx.get(), 2 * kAlign), medium_holes[0]);
    EXPECT_EQ(ram_gap_find(idx.get(), 2 * kAlign + 1), large_holes[0]);

    // Exhaust all 64 medium holes in strictly ascending offset order.
    for (int i = 0; i < 64; i++) {
        ASSERT_EQ(ram_gap_alloc(idx.get(), 2 * kAlign), medium_holes[i]) << "i=" << i;
    }
    // Next 2*kAlign request must now fall through to the lowest large hole.
    EXPECT_EQ(ram_gap_find(idx.get(), 2 * kAlign), large_holes[0]);
}

TEST(RamGapIndexTest, CoalescesLeftRightAndBoth) {
    ScopedRamGapIndex idx;

    // Five contiguous blocks of size kAlign: b0..b4 at 0..4*kAlign.
    uint64_t b[5];
    for (int i = 0; i < 5; i++) {
        b[i] = ram_gap_alloc(idx.get(), kAlign);
        ASSERT_EQ(b[i], static_cast<uint64_t>(i) * kAlign);
    }
    EXPECT_EQ(ram_gap_range_count(idx.get()), 1u);

    // Free b1 (isolated hole, no coalescing).
    ram_gap_free(idx.get(), b[1], kAlign);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 2u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {kAlign, kAlign},
                  {5 * kAlign, UINT64_MAX - 5 * kAlign},
              }));

    // Free b3 (isolated hole, no coalescing).
    ram_gap_free(idx.get(), b[3], kAlign);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 3u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {kAlign, kAlign},
                  {3 * kAlign, kAlign},
                  {5 * kAlign, UINT64_MAX - 5 * kAlign},
              }));

    // Free b2 (sandwiched between b1 and b3 -> coalesces BOTH left and right).
    ram_gap_free(idx.get(), b[2], kAlign);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 2u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {kAlign, 3 * kAlign},
                  {5 * kAlign, UINT64_MAX - 5 * kAlign},
              }));
    EXPECT_EQ(ram_gap_find(idx.get(), 3 * kAlign), kAlign);

    // Free b0 (at offset 0, adjacent to [kAlign, 4*kAlign) -> RIGHT coalesce).
    ram_gap_free(idx.get(), b[0], kAlign);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 2u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {0, 4 * kAlign},
                  {5 * kAlign, UINT64_MAX - 5 * kAlign},
              }));

    // Free b4 (between [0, 4*kAlign) and tail -> BOTH coalesce to full space).
    ram_gap_free(idx.get(), b[4], kAlign);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 1u);
    EXPECT_EQ(idx.Ranges(), (std::vector<FreeRange>{{0, UINT64_MAX}}));

    // Also explicitly test LEFT-only coalesce: keep b0 and b3 allocated,
    // free b1 then b2 -> b2 merges left into b1.
    for (int i = 0; i < 4; i++) {
        ASSERT_EQ(ram_gap_alloc(idx.get(), kAlign), static_cast<uint64_t>(i) * kAlign);
    }
    ram_gap_free(idx.get(), kAlign, kAlign);
    ram_gap_free(idx.get(), 2 * kAlign, kAlign);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 2u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {kAlign, 2 * kAlign},
                  {4 * kAlign, UINT64_MAX - 4 * kAlign},
              }));
}

TEST(RamGapIndexTest, OffsetZeroBoundaryAndReuse) {
    ScopedRamGapIndex idx;

    const uint64_t first = ram_gap_alloc(idx.get(), 4 * kGiB);
    const uint64_t second = ram_gap_alloc(idx.get(), kMiB);
    ASSERT_EQ(first, 0u);
    ASSERT_EQ(second, 4 * kGiB);

    // Freeing offset == 0 with an allocated block immediately to its right
    // must not underflow offset - 1 or corrupt the index.
    ram_gap_free(idx.get(), first, 4 * kGiB);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 2u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {0, 4 * kGiB},
                  {4 * kGiB + kMiB, UINT64_MAX - (4 * kGiB + kMiB)},
              }));

    // Offset 0 is reusable by best-fit.
    EXPECT_EQ(ram_gap_alloc(idx.get(), kMiB), 0u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {kMiB, 4 * kGiB - kMiB},
                  {4 * kGiB + kMiB, UINT64_MAX - (4 * kGiB + kMiB)},
              }));

    // Free offset 0 again -> right-coalesces with [kMiB, 4*kGiB).
    ram_gap_free(idx.get(), 0, kMiB);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {0, 4 * kGiB},
                  {4 * kGiB + kMiB, UINT64_MAX - (4 * kGiB + kMiB)},
              }));
}

TEST(RamGapIndexTest, Uint64MaxBoundaryAndClamping) {
    ScopedRamGapIndex idx;

    // Reserve [0, UINT64_MAX - 512K): its rounded-up end is 2^64 - 512K,
    // leaving 512K - 1 bytes below the UINT64_MAX sentinel.
    const uint64_t base_size = UINT64_MAX - 512 * kKiB;
    const uint64_t top_start = ReferenceSpanEnd(0, base_size, kAlign);
    ASSERT_EQ(top_start, uint64_t{0} - 512 * kKiB);
    ASSERT_TRUE(ram_gap_reserve(idx.get(), 0, base_size));

    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{{top_start, 512 * kKiB - 1}}));

    // A 512K block does not fit in 512K - 1 bytes.
    EXPECT_EQ(ram_gap_find(idx.get(), 512 * kKiB), UINT64_MAX);
    EXPECT_EQ(ram_gap_alloc(idx.get(), 512 * kKiB), UINT64_MAX);

    // A 256K block fits at 2^64 - 512K, leaving [2^64 - 256K, 256K - 1].
    EXPECT_EQ(ram_gap_alloc(idx.get(), kAlign), top_start);
    const uint64_t last_slot = uint64_t{0} - kAlign;
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{{last_slot, kAlign - 1}}));

    // 256K no longer fits (would hit 2^64), but 4 KiB fits and clamps to
    // UINT64_MAX, emptying the index completely.
    EXPECT_EQ(ram_gap_alloc(idx.get(), kAlign), UINT64_MAX);
    EXPECT_EQ(ram_gap_alloc(idx.get(), 4 * kKiB), last_slot);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 0u);
    EXPECT_EQ(ram_gap_find(idx.get(), 1), UINT64_MAX);
    EXPECT_EQ(ram_gap_alloc(idx.get(), 1), UINT64_MAX);

    // Freeing the clamped top block must not overflow UINT64_MAX + 1.
    ram_gap_free(idx.get(), last_slot, 4 * kKiB);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 1u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{{last_slot, kAlign - 1}}));

    // Freeing the two lower blocks coalesces back to [0, UINT64_MAX).
    ram_gap_free(idx.get(), top_start, kAlign);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{{top_start, 512 * kKiB - 1}}));
    ram_gap_free(idx.get(), 0, base_size);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 1u);
    EXPECT_EQ(idx.Ranges(), (std::vector<FreeRange>{{0, UINT64_MAX}}));

    // Also test left-coalescing when span_end == UINT64_MAX: free lower
    // block first so [top_start, last_slot) is free, then free last_slot.
    ASSERT_TRUE(ram_gap_reserve(idx.get(), 0, base_size));
    ASSERT_EQ(ram_gap_alloc(idx.get(), kAlign), top_start);
    ASSERT_EQ(ram_gap_alloc(idx.get(), 4 * kKiB), last_slot);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 0u);

    ram_gap_free(idx.get(), top_start, kAlign);
    EXPECT_EQ(idx.Ranges(), (std::vector<FreeRange>{{top_start, kAlign}}));
    ram_gap_free(idx.get(), last_slot, 4 * kKiB);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{{top_start, 512 * kKiB - 1}}));
    ram_gap_free(idx.get(), 0, base_size);
    EXPECT_EQ(idx.Ranges(), (std::vector<FreeRange>{{0, UINT64_MAX}}));
}

TEST(RamGapIndexTest, PrefersClampedTopRemainderOverLargerInteriorHole) {
    ScopedRamGapIndex idx;

    // Create an interior hole [kAlign, 2*kAlign) of size kAlign (256K) and
    // a clamped top remainder [2^64 - kAlign, UINT64_MAX) of size kAlign - 1.
    const uint64_t last_slot = uint64_t{0} - kAlign;
    ASSERT_TRUE(ram_gap_reserve(idx.get(), 0, kAlign));
    ASSERT_TRUE(ram_gap_reserve(idx.get(), 2 * kAlign, last_slot - 2 * kAlign));
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {kAlign, kAlign},
                  {last_slot, kAlign - 1},
              }));

    // Best-fit prefers the strictly smaller (kAlign - 1) top remainder for 4K.
    EXPECT_EQ(ram_gap_alloc(idx.get(), 4 * kKiB), last_slot);
    EXPECT_EQ(idx.Ranges(), (std::vector<FreeRange>{{kAlign, kAlign}}));

    // Freeing the middle block then the top block coalesces to [kAlign, UINT64_MAX).
    ram_gap_free(idx.get(), 2 * kAlign, last_slot - 2 * kAlign);
    ram_gap_free(idx.get(), last_slot, 4 * kKiB);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{{kAlign, UINT64_MAX - kAlign}}));
}

TEST(RamGapIndexTest, FullAddressSpaceSingleAllocationAndFree) {
    for (uint64_t align : {uint64_t{1}, kAlign}) {
        ScopedRamGapIndex idx(align);

        EXPECT_EQ(ram_gap_alloc(idx.get(), UINT64_MAX), 0u);
        EXPECT_EQ(ram_gap_range_count(idx.get()), 0u);
        EXPECT_EQ(ram_gap_alloc(idx.get(), 1), UINT64_MAX);

        ram_gap_free(idx.get(), 0, UINT64_MAX);
        EXPECT_EQ(ram_gap_range_count(idx.get()), 1u);
        EXPECT_EQ(idx.Ranges(), (std::vector<FreeRange>{{0, UINT64_MAX}}));
    }
}

TEST(RamGapIndexTest, ErrorPathRollbackRestoresExactState) {
    ScopedRamGapIndex idx;

    // 1. Rollback of the very first allocation at offset 0.
    const std::vector<FreeRange> initial = idx.Ranges();
    uint64_t off = ram_gap_alloc(idx.get(), 4 * kGiB + 4 * kKiB);
    ASSERT_EQ(off, 0u);
    ram_gap_free(idx.get(), off, 4 * kGiB + 4 * kKiB);
    EXPECT_EQ(idx.Ranges(), initial);

    // Build interior holes: [kAlign, 3*kAlign) (size 2*kAlign) and tail.
    ASSERT_EQ(ram_gap_alloc(idx.get(), kAlign), 0u);
    const uint64_t hole = ram_gap_alloc(idx.get(), 2 * kAlign);
    ASSERT_EQ(ram_gap_alloc(idx.get(), kAlign), 3 * kAlign);
    ram_gap_free(idx.get(), hole, 2 * kAlign);
    const std::vector<FreeRange> with_hole = idx.Ranges();

    // 2. Rollback of an exact-fit interior allocation.
    off = ram_gap_alloc(idx.get(), 2 * kAlign);
    ASSERT_EQ(off, hole);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 1u);
    ram_gap_free(idx.get(), off, 2 * kAlign);
    EXPECT_EQ(idx.Ranges(), with_hole);

    // 3. Rollback of a split interior allocation (coalesces right).
    off = ram_gap_alloc(idx.get(), 4 * kKiB);
    ASSERT_EQ(off, hole);
    ram_gap_free(idx.get(), off, 4 * kKiB);
    EXPECT_EQ(idx.Ranges(), with_hole);

    // 4. Rollback of a clamped top-of-address-space allocation.
    ScopedRamGapIndex top_idx;
    const uint64_t base_size = UINT64_MAX - kAlign;
    ASSERT_TRUE(ram_gap_reserve(top_idx.get(), 0, base_size));
    const std::vector<FreeRange> top_before = top_idx.Ranges();
    off = ram_gap_alloc(top_idx.get(), 4 * kKiB);
    ASSERT_EQ(off, uint64_t{0} - kAlign);
    EXPECT_EQ(ram_gap_range_count(top_idx.get()), 0u);
    ram_gap_free(top_idx.get(), off, 4 * kKiB);
    EXPECT_EQ(top_idx.Ranges(), top_before);
}

TEST(RamGapIndexTest, FixedOffsetReserveSplitsAndRejectsInvalid) {
    ScopedRamGapIndex idx;

    // Middle split: [2*kAlign, 4*kAlign) splits [0, UINT64_MAX) into 2 ranges.
    EXPECT_TRUE(ram_gap_reserve(idx.get(), 2 * kAlign, 2 * kAlign));
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {0, 2 * kAlign},
                  {4 * kAlign, UINT64_MAX - 4 * kAlign},
              }));

    // Suffix split on [0, 2*kAlign): reserve [kAlign, 2*kAlign).
    EXPECT_TRUE(ram_gap_reserve(idx.get(), kAlign, kAlign));
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{
                  {0, kAlign},
                  {4 * kAlign, UINT64_MAX - 4 * kAlign},
              }));

    // Exact reserve on [0, kAlign).
    EXPECT_TRUE(ram_gap_reserve(idx.get(), 0, kAlign));
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{{4 * kAlign, UINT64_MAX - 4 * kAlign}}));

    // Prefix split on tail: reserve [4*kAlign, 5*kAlign).
    EXPECT_TRUE(ram_gap_reserve(idx.get(), 4 * kAlign, 4 * kKiB));
    const std::vector<FreeRange> snapshot = idx.Ranges();
    EXPECT_EQ(snapshot,
              (std::vector<FreeRange>{{5 * kAlign, UINT64_MAX - 5 * kAlign}}));

    // Rejections must leave the index untouched.
    EXPECT_FALSE(ram_gap_reserve(idx.get(), 5 * kAlign, 0));                  // zero size
    EXPECT_FALSE(ram_gap_reserve(idx.get(), 5 * kAlign + 4 * kKiB, kAlign));  // misaligned
    EXPECT_FALSE(ram_gap_reserve(idx.get(), 0, kAlign));                      // already reserved
    EXPECT_FALSE(ram_gap_reserve(idx.get(), 4 * kAlign, 2 * kAlign));         // node->start > offset
    EXPECT_FALSE(ram_gap_reserve(idx.get(), uint64_t{0} - kAlign, kAlign));   // overflows 2^64
    EXPECT_EQ(idx.Ranges(), snapshot);

    // Also test node->last < last (starts inside a free range and runs into
    // an allocated block, or spans across an allocated block into another).
    ram_gap_free(idx.get(), kAlign, kAlign);
    const std::vector<FreeRange> with_interior = idx.Ranges();
    EXPECT_FALSE(ram_gap_reserve(idx.get(), kAlign, 2 * kAlign));
    EXPECT_FALSE(ram_gap_reserve(idx.get(), kAlign, 5 * kAlign));
    EXPECT_EQ(idx.Ranges(), with_interior);

    // Valid clamped top-of-space suffix split and exact UINT64_MAX bound,
    // plus rejection when completely full (0 free ranges).
    const uint64_t last_slot = uint64_t{0} - kAlign;
    EXPECT_TRUE(ram_gap_reserve(idx.get(), last_slot, kAlign - 1));
    EXPECT_FALSE(ram_gap_reserve(idx.get(), last_slot, 1));
    ram_gap_free(idx.get(), last_slot, kAlign - 1);
    EXPECT_TRUE(ram_gap_reserve(idx.get(), last_slot, 4 * kKiB));
    ram_gap_free(idx.get(), last_slot, 4 * kKiB);
    EXPECT_EQ(idx.Ranges(), with_interior);

    ScopedRamGapIndex full_idx;
    ASSERT_TRUE(ram_gap_reserve(full_idx.get(), 0, UINT64_MAX));
    EXPECT_EQ(ram_gap_range_count(full_idx.get()), 0u);
    EXPECT_TRUE(full_idx.Ranges().empty());
    EXPECT_FALSE(ram_gap_reserve(full_idx.get(), 0, kAlign));

    // Free everything in scrambled order and verify complete coalescing.
    ram_gap_free(idx.get(), 4 * kAlign, 4 * kKiB);
    ram_gap_free(idx.get(), 0, kAlign);
    ram_gap_free(idx.get(), 2 * kAlign, 2 * kAlign);
    EXPECT_EQ(idx.Ranges(), (std::vector<FreeRange>{{0, UINT64_MAX}}));
}

TEST(RamGapIndexTest, DestroyReinitAndEmptyForeach) {
    auto noop_cb = [](void*, uint64_t, uint64_t) {
        ADD_FAILURE() << "unexpected free range visited";
    };

    RamGapIndex zero_idx = {};
    EXPECT_EQ(ram_gap_range_count(&zero_idx), 0u);
    ram_gap_foreach(&zero_idx, noop_cb, nullptr);
    ram_gap_index_destroy(&zero_idx);

    RamGapIndex idx = {};
    for (int round = 0; round < 2; round++) {
        ram_gap_index_init(&idx, kAlign);
        for (int i = 0; i < 64; i++) {
            ASSERT_NE(ram_gap_alloc(&idx, kAlign), UINT64_MAX);
        }
        for (int i = 0; i < 64; i += 2) {
            ram_gap_free(&idx, static_cast<uint64_t>(i) * kAlign, kAlign);
        }
        EXPECT_GT(ram_gap_range_count(&idx), 1u);
        ram_gap_index_destroy(&idx);
        EXPECT_EQ(ram_gap_range_count(&idx), 0u);
        ram_gap_foreach(&idx, noop_cb, nullptr);
        ram_gap_index_destroy(&idx);
    }
}

TEST(RamGapIndexTest, ExtremePowerOfTwoAlignment) {
    constexpr uint64_t kHalfSpace = uint64_t{1} << 63;
    ScopedRamGapIndex idx(kHalfSpace);

    EXPECT_EQ(ram_gap_alloc(idx.get(), 4 * kKiB), 0u);
    EXPECT_EQ(idx.Ranges(),
              (std::vector<FreeRange>{{kHalfSpace, kHalfSpace - 1}}));

    EXPECT_EQ(ram_gap_alloc(idx.get(), kHalfSpace), UINT64_MAX);
    EXPECT_EQ(ram_gap_alloc(idx.get(), kHalfSpace - 1), kHalfSpace);
    EXPECT_EQ(ram_gap_range_count(idx.get()), 0u);

    ram_gap_free(idx.get(), 0, 4 * kKiB);
    ram_gap_free(idx.get(), kHalfSpace, kHalfSpace - 1);
    EXPECT_EQ(idx.Ranges(), (std::vector<FreeRange>{{0, UINT64_MAX}}));
}

TEST(RamGapIndexTest, MatchesReferenceOracleUnderRandomChurn) {
    uint64_t state = 0x9E3779B97F4A7C15ULL;

    for (uint64_t align : {uint64_t{1}, 64 * kKiB, 128 * kKiB, kAlign}) {
        ScopedRamGapIndex idx(align);
        std::vector<Span> live;

        // Initial pc.ram-like block at offset 0.
        const uint64_t first = ram_gap_alloc(idx.get(), 4 * kGiB);
        ASSERT_EQ(first, 0u);
        live.push_back({0, 4 * kGiB, ReferenceSpanEnd(0, 4 * kGiB, align)});

        for (int step = 0; step < 1500; step++) {
            const uint64_t action = NextRandom(&state) % 10;
            if (!live.empty() && action < 3) {
                // Free any block (including occasionally offset 0).
                const size_t victim = NextRandom(&state) % live.size();
                ram_gap_free(idx.get(), live[victim].offset, live[victim].size);
                live.erase(live.begin() + static_cast<ptrdiff_t>(victim));
            } else if (action == 3) {
                // Simulate ram_block_add() error-path rollback.
                const uint64_t size = RandomSize(&state);
                const uint64_t want = ReferenceBestFit(live, size);
                const uint64_t got = ram_gap_alloc(idx.get(), size);
                ASSERT_EQ(got, want) << "align " << align << ", rollback step " << step;
                if (got != UINT64_MAX) {
                    ram_gap_free(idx.get(), got, size);
                }
            } else if (action == 4) {
                // Mix in fixed-offset ram_gap_reserve() calls on random free ranges.
                const std::vector<FreeRange> free_ranges = ReferenceFreeRanges(live);
                if (!free_ranges.empty()) {
                    const FreeRange& r =
                        free_ranges[NextRandom(&state) % free_ranges.size()];
                    const uint64_t size = std::min(r.size, RandomSize(&state));
                    const uint64_t span_end = ReferenceSpanEnd(r.offset, size, align);
                    if (span_end <= r.offset + r.size) {
                        ASSERT_TRUE(ram_gap_reserve(idx.get(), r.offset, size))
                                << "align " << align << ", reserve step " << step;
                        live.push_back({r.offset, size, span_end});
                    }
                }
            } else {
                const uint64_t size = RandomSize(&state);
                const uint64_t want = ReferenceBestFit(live, size);
                ASSERT_EQ(ram_gap_find(idx.get(), size), want)
                        << "align " << align << ", find step " << step;
                const uint64_t got = ram_gap_alloc(idx.get(), size);
                ASSERT_EQ(got, want) << "align " << align << ", alloc step " << step;
                if (got != UINT64_MAX) {
                    live.push_back({got, size, ReferenceSpanEnd(got, size, align)});
                }
            }

            if (step % 50 == 0) {
                const std::vector<FreeRange> expected = ReferenceFreeRanges(live);
                ASSERT_EQ(idx.Ranges(), expected)
                        << "align " << align << ", tree state mismatch at step " << step;
                ASSERT_EQ(ram_gap_range_count(idx.get()), expected.size());
            }
        }

        // Free every remaining live block in random order; must coalesce back to 1 range.
        while (!live.empty()) {
            const size_t victim = NextRandom(&state) % live.size();
            ram_gap_free(idx.get(), live[victim].offset, live[victim].size);
            live.erase(live.begin() + static_cast<ptrdiff_t>(victim));
        }
        EXPECT_EQ(ram_gap_range_count(idx.get()), 1u);
        EXPECT_EQ(idx.Ranges(), (std::vector<FreeRange>{{0, UINT64_MAX}}));
    }
}

TEST(RamGapIndexTest, ScalesAboveLegacyStackLimit) {
    ScopedRamGapIndex idx;
    std::vector<Span> live;

    // 2048 blocks, well above ag/44047349's 1024-entry stack buffer.
    for (int i = 0; i < 2048; i++) {
        const uint64_t size = (i % 3 == 0) ? 2 * kAlign : kAlign;
        const uint64_t off = ram_gap_alloc(idx.get(), size);
        ASSERT_NE(off, UINT64_MAX);
        live.push_back({off, size, ReferenceSpanEnd(off, size, kAlign)});
    }

    // Free every other block to create 1024 disjoint interior free ranges.
    std::vector<Span> remaining;
    for (size_t i = 0; i < live.size(); i++) {
        if (i % 2 == 0) {
            ram_gap_free(idx.get(), live[i].offset, live[i].size);
        } else {
            remaining.push_back(live[i]);
        }
    }
    EXPECT_EQ(ram_gap_range_count(idx.get()), 1025u);

    for (uint64_t size : {kAlign, 2 * kAlign, 3 * kAlign}) {
        EXPECT_EQ(ram_gap_find(idx.get(), size), ReferenceBestFit(remaining, size))
                << "size " << size;
    }

    for (const Span& s : remaining) {
        ram_gap_free(idx.get(), s.offset, s.size);
    }
    EXPECT_EQ(ram_gap_range_count(idx.get()), 1u);
    EXPECT_EQ(idx.Ranges(), (std::vector<FreeRange>{{0, UINT64_MAX}}));
}

}  // namespace
