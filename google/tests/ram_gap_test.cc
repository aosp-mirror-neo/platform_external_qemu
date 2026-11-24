// Copyright 2026 Google LLC
//
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Tests for ram_gap_find() (system/ram-gap.c).
//
// ReferenceFind() is the nested walk that find_ram_offset() did before
// ram_gap_find(), run over the same blocks in the same order. The tests check
// that both return the same offset, including how ties are broken, and that
// the per-block trace values match for blocks given in offset order, which is
// the order ram_gap_find() traces them.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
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

struct TraceStep {
    uint64_t candidate;
    uint64_t offset;
    uint64_t next;
    uint64_t mingap;

    bool operator==(const TraceStep& other) const {
        return candidate == other.candidate && offset == other.offset && next == other.next &&
               mingap == other.mingap;
    }
};

// The pre-ram_gap_find() search, O(N^2), rounding like QEMU's ROUND_UP().
uint64_t ReferenceFind(const std::vector<RamGapBlock>& blocks, uint64_t size, uint64_t align,
                       std::vector<TraceStep>* trace = nullptr) {
    uint64_t offset = UINT64_MAX;
    uint64_t mingap = UINT64_MAX;
    for (const RamGapBlock& block : blocks) {
        uint64_t candidate = block.offset + block.max_length;
        candidate = (candidate + align - 1) & ~(align - 1);
        uint64_t next = UINT64_MAX;
        for (const RamGapBlock& other : blocks) {
            if (other.offset >= candidate) {
                next = std::min(next, other.offset);
            }
        }
        if (next - candidate >= size && next - candidate < mingap) {
            offset = candidate;
            mingap = next - candidate;
        }
        if (trace != nullptr) {
            trace->push_back({candidate, offset, next, mingap});
        }
    }
    return offset;
}

uint64_t Find(const std::vector<RamGapBlock>& blocks, uint64_t size, uint64_t align = kAlign) {
    return ram_gap_find(blocks.data(), blocks.size(), size, align, nullptr, nullptr);
}

void RecordStep(void* opaque, uint64_t candidate, uint64_t offset, uint64_t next,
                uint64_t mingap) {
    static_cast<std::vector<TraceStep>*>(opaque)->push_back({candidate, offset, next, mingap});
}

TEST(RamGapFindTest, ReturnsMaxForEmptyBlocks) {
    EXPECT_EQ(Find({}, kMiB), UINT64_MAX);
}

TEST(RamGapFindTest, PlacesBlockAfterOnlyBlock) {
    EXPECT_EQ(Find({{0, 4 * kGiB}}, kMiB), 4 * kGiB);
}

TEST(RamGapFindTest, RoundsBlockEndUp) {
    EXPECT_EQ(Find({{0, 4 * kGiB + 4 * kKiB}}, kMiB), 4 * kGiB + kAlign);
}

TEST(RamGapFindTest, PicksSmallestGapThatFits) {
    // Gaps: [256K, 4M) is 3.75M, [4.25M, 5M) is 768K, then unbounded.
    const std::vector<RamGapBlock> blocks = {{0, kAlign}, {4 * kMiB, kAlign}, {5 * kMiB, kAlign}};

    EXPECT_EQ(Find(blocks, 512 * kKiB), 4 * kMiB + kAlign);
    // Too big for the 768K gap: the 3.75M gap is the smallest that fits.
    EXPECT_EQ(Find(blocks, kMiB), kAlign);
    // Too big for both: after the last block.
    EXPECT_EQ(Find(blocks, 8 * kMiB), 5 * kMiB + kAlign);
}

TEST(RamGapFindTest, AcceptsExactFit) {
    // The gap after the first block is exactly 768K.
    EXPECT_EQ(Find({{0, kAlign}, {kMiB, kAlign}}, 768 * kKiB), kAlign);
}

TEST(RamGapFindTest, BreaksTiesByListOrder) {
    // Both gaps are 768K: [256K, 1M) after a and [1.25M, 2M) after b.
    const RamGapBlock a = {0, kAlign};
    const RamGapBlock b = {kMiB, kAlign};
    const RamGapBlock c = {2 * kMiB, kAlign};

    EXPECT_EQ(Find({a, b, c}, 512 * kKiB), kAlign);
    EXPECT_EQ(Find({b, a, c}, 512 * kKiB), kMiB + kAlign);
    EXPECT_EQ(ReferenceFind({b, a, c}, 512 * kKiB, kAlign), kMiB + kAlign);
}

TEST(RamGapFindTest, ReturnsMaxWhenNothingFits) {
    // The only block ends 512K - 1 bytes below the top of the address space.
    const std::vector<RamGapBlock> blocks = {{0, UINT64_MAX - 512 * kKiB}};

    EXPECT_EQ(Find(blocks, 512 * kKiB), UINT64_MAX);
    EXPECT_EQ(ReferenceFind(blocks, 512 * kKiB, kAlign), UINT64_MAX);
}

TEST(RamGapFindTest, DoesNotOverlapOnWraparound) {
    // The second block's end rounds up past UINT64_MAX to 0.
    const std::vector<RamGapBlock> blocks = {{0, kAlign}, {kMiB, UINT64_MAX - kMiB - 100}};

    EXPECT_EQ(Find(blocks, kMiB), UINT64_MAX);
    EXPECT_EQ(ReferenceFind(blocks, kMiB, kAlign), UINT64_MAX);
}

TEST(RamGapFindTest, DoesNotOverlapWhenEndWrapsToOwnOffset) {
    // The first block's end wraps around and rounds up to its own offset, so
    // the gap after it is empty.
    const std::vector<RamGapBlock> blocks = {{kMiB, UINT64_MAX - 99}, {4 * kMiB, kAlign}};

    EXPECT_EQ(Find(blocks, kMiB), 4 * kMiB + kAlign);
    EXPECT_EQ(ReferenceFind(blocks, kMiB, kAlign), 4 * kMiB + kAlign);
}

TEST(RamGapFindTest, DoesNotMatchSentinelMaxGap) {
    // The only gap is UINT64_MAX bytes long, from 0 to the UINT64_MAX sentinel.
    const std::vector<RamGapBlock> blocks = {{UINT64_MAX, 1}};

    EXPECT_EQ(Find(blocks, kMiB), UINT64_MAX);
    EXPECT_EQ(ReferenceFind(blocks, kMiB, kAlign), UINT64_MAX);
}

TEST(RamGapFindTest, TracesSameValuesAsReference) {
    // In offset order, which is the order ram_gap_find() traces the blocks.
    const std::vector<RamGapBlock> blocks = {
        {0, kAlign}, {kMiB, 3 * kKiB}, {2 * kMiB, kAlign}, {8 * kMiB, 64 * kKiB}};
    std::vector<TraceStep> got;
    std::vector<TraceStep> want;

    EXPECT_EQ(ram_gap_find(blocks.data(), blocks.size(), 512 * kKiB, kAlign, RecordStep, &got),
              ReferenceFind(blocks, 512 * kKiB, kAlign, &want));
    EXPECT_EQ(got, want);
}

// Deterministic xorshift64, so failures reproduce.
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
            return 4 * kKiB * (1 + NextRandom(state) % 1024);  // not 256K aligned
        default:
            return 1 + NextRandom(state) % (16 * kMiB);
    }
}

// Offsets and lengths near the edges: aligned and small, just below 2^64,
// or anything.
uint64_t RandomEdgeValue(uint64_t* state) {
    switch (NextRandom(state) % 4) {
        case 0:
            return (NextRandom(state) % 64) * 64 * kKiB;
        case 1:
            return UINT64_MAX - NextRandom(state) % (4 * kMiB);
        case 2:
            return 1 + NextRandom(state) % (8 * kMiB);
        default:
            return NextRandom(state);
    }
}

TEST(RamGapFindTest, MatchesReferenceOnArbitraryBlocks) {
    // Unaligned, overlapping and wrapping blocks never happen in QEMU, but
    // the result should still match the old loop.
    uint64_t state = 0x2545F4914F6CDD1DULL;
    for (int trial = 0; trial < 5000; trial++) {
        std::vector<RamGapBlock> blocks(NextRandom(&state) % 9);
        for (RamGapBlock& block : blocks) {
            block.offset = RandomEdgeValue(&state);
            block.max_length = std::max<uint64_t>(1, RandomEdgeValue(&state));
        }
        const uint64_t align = (4 * kKiB) << (NextRandom(&state) % 7);
        const uint64_t size = 1 + NextRandom(&state) % (4 * kMiB);
        ASSERT_EQ(Find(blocks, size, align), ReferenceFind(blocks, size, align))
                << "trial " << trial;
    }
}

// Inserts like ram_block_add(): biggest max_length first, after equals.
void InsertBySize(std::vector<RamGapBlock>* list, RamGapBlock block) {
    auto it = std::find_if(list->begin(), list->end(), [&](const RamGapBlock& b) {
        return b.max_length < block.max_length;
    });
    list->insert(it, block);
}

TEST(RamGapFindTest, MatchesReferenceWhileBlobsAreMappedAndUnmapped) {
    uint64_t state = 0x9E3779B97F4A7C15ULL;
    for (uint64_t align : {64 * kKiB, 128 * kKiB, kAlign}) {
        std::vector<RamGapBlock> list = {{0, 4 * kGiB}};
        for (int step = 0; step < 1500; step++) {
            const uint64_t size = RandomSize(&state);
            const uint64_t want = ReferenceFind(list, size, align);
            ASSERT_EQ(Find(list, size, align), want)
                    << "align " << align << ", step " << step << ", size " << size;

            // Map a blob there, and unmap one now and then.
            if (list.size() > 2 && NextRandom(&state) % 3 == 0) {
                list.erase(list.begin() + 1 + NextRandom(&state) % (list.size() - 1));
            } else {
                InsertBySize(&list, {want, size});
            }
        }
    }
}

TEST(RamGapFindTest, MatchesReferenceAboveStackLimit) {
    // More blocks than ram_gap_find() sorts on the stack, so it allocates.
    // Every other 256K slot is free, and equal gaps test the tie-breaking.
    std::vector<RamGapBlock> blocks;
    for (uint64_t i = 0; i < 1500; i++) {
        InsertBySize(&blocks, {(1499 - i) * 2 * kAlign, kAlign});
    }
    blocks.erase(blocks.begin() + 700);

    for (uint64_t size : {kAlign, 2 * kAlign, 3 * kAlign}) {
        EXPECT_EQ(Find(blocks, size), ReferenceFind(blocks, size, kAlign)) << "size " << size;
    }
}

}  // namespace
