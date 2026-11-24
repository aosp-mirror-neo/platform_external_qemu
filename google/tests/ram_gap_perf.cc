// Copyright 2026 Google LLC
//
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Benchmarks find_ram_offset() before and after ram_gap_find() (b/586072006).
//
// Every virtio-gpu MAP_BLOB adds a RAMBlock, and find_ram_offset() runs under
// the BQL for each one. The blocks live in an RCU list of 456-byte RAMBlocks
// sorted by size, so the list here keeps the real field offsets and order:
//
//   BM_FindRamOffsetNestedWalk:   the old search, one list walk per block.
//   BM_FindRamOffsetSortedSearch: the new one, one walk to collect the blocks
//                                 and then ram_gap_find().
//
// The argument is the number of mapped blobs on top of an x86 AVD's RAM, ROM
// and VRAM blocks.

#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include "system/ram-gap.h"
}

namespace {

constexpr uint64_t kKiB = uint64_t{1} << 10;
constexpr uint64_t kMiB = uint64_t{1} << 20;
constexpr uint64_t kGiB = uint64_t{1} << 30;
// BITS_PER_LONG << TARGET_PAGE_BITS on x86_64 Linux and macOS hosts.
constexpr uint64_t kAlign = 64 * 4 * kKiB;
// An ASG ring, the most common blob.
constexpr uint64_t kRequestSize = kMiB;

// struct RAMBlock with the fields find_ram_offset() reads at their real
// offsets (include/system/ramblock.h).
struct FakeRamBlock {
    char head[40];  // rcu, mr, host, colo_cache
    uint64_t offset;
    uint64_t used_length;
    uint64_t max_length;
    FakeRamBlock* next;  // QLIST_ENTRY(RAMBlock) next
    FakeRamBlock** prev;
    char tail[456 - 80];
};
static_assert(offsetof(FakeRamBlock, offset) == 40, "RAMBlock layout");
static_assert(offsetof(FakeRamBlock, max_length) == 56, "RAMBlock layout");
static_assert(offsetof(FakeRamBlock, next) == 64, "RAMBlock layout");
static_assert(sizeof(FakeRamBlock) == 456, "RAMBlock layout");

// find_ram_offset() as it is now: copy the blocks, on the stack for up to
// RAM_GAP_STACK_BLOCKS of them, then ram_gap_find().
uint64_t SortedSearch(const FakeRamBlock* head, uint64_t size) {
    RamGapBlock stack_blocks[RAM_GAP_STACK_BLOCKS];
    std::vector<RamGapBlock> heap_blocks;
    RamGapBlock* blocks = stack_blocks;
    size_t n = 0;
    for (const FakeRamBlock* b = head; b != nullptr; b = b->next) {
        n++;
    }
    if (n > RAM_GAP_STACK_BLOCKS) {
        heap_blocks.resize(n);
        blocks = heap_blocks.data();
    }
    n = 0;
    for (const FakeRamBlock* b = head; b != nullptr; b = b->next) {
        blocks[n++] = RamGapBlock{b->offset, b->max_length};
    }
    return ram_gap_find(blocks, n, size, kAlign, nullptr, nullptr);
}

// find_ram_offset() before ram_gap_find(): for each block, walk the whole
// list for the closest block that starts after it.
uint64_t NestedWalk(const FakeRamBlock* head, uint64_t size) {
    uint64_t offset = UINT64_MAX;
    uint64_t mingap = UINT64_MAX;
    for (const FakeRamBlock* block = head; block != nullptr; block = block->next) {
        const uint64_t end = block->offset + block->max_length;
        const uint64_t candidate = (end + kAlign - 1) & ~(kAlign - 1);
        uint64_t next = UINT64_MAX;
        for (const FakeRamBlock* other = head; other != nullptr; other = other->next) {
            if (other->offset >= candidate) {
                next = std::min(next, other->offset);
            }
        }
        if (next - candidate >= size && next - candidate < mingap) {
            offset = candidate;
            mingap = next - candidate;
        }
    }
    return offset;
}

// The RAMBlock list of an AVD with `blobs` mapped virtio-gpu blobs.
class FakeRamList {
  public:
    explicit FakeRamList(int blobs) {
        Add(4 * kGiB);  // pc.ram
        for (uint64_t size : {256 * kKiB, 128 * kKiB, 64 * kKiB, 64 * kKiB, 16 * kMiB, 64 * kKiB,
                              128 * kKiB, kMiB, 2 * kMiB, 4 * kKiB}) {
            Add(size);  // ROMs, VRAM, firmware
        }
        uint64_t rng = 0x9E3779B97F4A7C15ULL;
        for (int i = 0; i < blobs; i++) {
            rng ^= rng << 13;
            rng ^= rng >> 7;
            rng ^= rng << 17;
            // Half ASG rings, half 64 KiB..8 MiB Vulkan allocations.
            Add((rng & 1) != 0 ? kMiB : (64 * kKiB) << ((rng >> 1) % 8));
        }
    }

    const FakeRamBlock* head() const { return head_; }

  private:
    // Like ram_block_add(): place the block, then keep the list sorted from
    // biggest to smallest.
    void Add(uint64_t size) {
        auto block = std::make_unique<FakeRamBlock>();
        block->max_length = size;
        block->used_length = size;
        block->offset = head_ != nullptr ? SortedSearch(head_, size) : 0;

        FakeRamBlock** link = &head_;
        while (*link != nullptr && (*link)->max_length >= size) {
            link = &(*link)->next;
        }
        block->next = *link;
        block->prev = link;
        if (*link != nullptr) {
            (*link)->prev = &block->next;
        }
        *link = block.get();
        storage_.push_back(std::move(block));
    }

    std::vector<std::unique_ptr<FakeRamBlock>> storage_;
    FakeRamBlock* head_ = nullptr;
};

// Up to 1024 blobs ram_gap_find() sorts on the stack; 2048 and 4096 take the
// heap path.
void BlobCounts(benchmark::internal::Benchmark* b) {
    for (int blobs : {16, 64, 256, 512, 1024, 2048, 4096}) {
        b->Arg(blobs);
    }
}

void BM_FindRamOffsetNestedWalk(benchmark::State& state) {
    const FakeRamList list(static_cast<int>(state.range(0)));
    for (auto _ : state) {
        benchmark::DoNotOptimize(NestedWalk(list.head(), kRequestSize));
    }
    state.SetComplexityN(state.range(0));
}
BENCHMARK(BM_FindRamOffsetNestedWalk)->Apply(BlobCounts)->Complexity();

void BM_FindRamOffsetSortedSearch(benchmark::State& state) {
    const FakeRamList list(static_cast<int>(state.range(0)));
    const uint64_t sorted = SortedSearch(list.head(), kRequestSize);
    const uint64_t nested = NestedWalk(list.head(), kRequestSize);
    if (sorted != nested) {
        state.SkipWithError("ram_gap_find() returned " + std::to_string(sorted) +
                            " but the nested walk returned " + std::to_string(nested) +
                            " with " + std::to_string(state.range(0)) + " blobs");
        return;
    }
    for (auto _ : state) {
        benchmark::DoNotOptimize(SortedSearch(list.head(), kRequestSize));
    }
    state.SetComplexityN(state.range(0));
}
BENCHMARK(BM_FindRamOffsetSortedSearch)->Apply(BlobCounts)->Complexity();

}  // namespace

BENCHMARK_MAIN();
