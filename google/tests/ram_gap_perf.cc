// Copyright 2026 Google LLC
//
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Benchmarks find_ram_offset() before and after replacing the per-call
// copy + qsort (ag/44047349) with a persistent free-range index (b/586072006):
//
//   BM_FindRamOffsetNestedWalk:
//       Pre-ag/44047349 O(N^2) nested list walk over ram_list.blocks.
//   BM_FindRamOffsetSortedSearch:
//       ag/44047349 O(N log N) stack-first copy and pointer qsort baseline.
//   BM_FindRamOffsetFreeRangeTrees:
//       Persistent GTree + IntervalTree free-range index read-only O(log N)
//       best-fit lookup via ram_gap_find() on the same pre-churned AVD list.
//   BM_FindRamOffsetCheckerboardSortedSearch /
//   BM_FindRamOffsetCheckerboardFreeRangeTrees:
//       Worst-case fragmentation with N live blocks and N+1 disjoint free
//       ranges (so both free-range trees hold N+1 entries; read-only lookup).
//   BM_AllocFreeFreeRangeTrees:
//       Steady-state O(log N) ram_gap_alloc() (best-fit + split/remove) +
//       ram_gap_free() (neighbor lookup + coalesce) round-trip with free-range
//       count held constant at N+1 across varied request sizes.
//   BM_ChurnSortedSearch / BM_ChurnFreeRangeTrees:
//       Full ram_list.mutex steady-state map/unmap churn on a fragmented AVD
//       list, symmetrically maintaining the size-sorted ram_list.blocks RCU
//       QLIST in both paths (b/577153308).

#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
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
// Stack buffer limit from ag/44047349's sorted search baseline.
constexpr size_t kSortedStackBlocks = 1024;

// struct RAMBlock with the fields find_ram_offset() reads at their real
// offsets (include/system/ramblock.h). The persistent free-range index does
// not add any fields to RAMBlock.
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

struct LegacyRamGapBlock {
    uint64_t offset;
    uint64_t max_length;
};

struct FreeDeleter {
    void operator()(void* ptr) const { std::free(ptr); }
};

int CompareLegacyOffsets(const void* a, const void* b) {
    const auto* const* x = static_cast<const LegacyRamGapBlock* const*>(a);
    const auto* const* y = static_cast<const LegacyRamGapBlock* const*>(b);
    return ((*x)->offset > (*y)->offset) - ((*x)->offset < (*y)->offset);
}

// ag/44047349 baseline: walk ram_list.blocks to copy (offset, max_length) into
// an uninitialized stack-first buffer (matching g_new()), qsort pointers by
// offset, then scan adjacent blocks.
uint64_t SortedSearch(const FakeRamBlock* head, uint64_t size) {
    LegacyRamGapBlock stack_blocks[kSortedStackBlocks];
    std::unique_ptr<LegacyRamGapBlock, FreeDeleter> heap_blocks;
    LegacyRamGapBlock* blocks = stack_blocks;
    size_t n = 0;
    for (const FakeRamBlock* b = head; b != nullptr; b = b->next) {
        n++;
    }
    if (n == 0) {
        return UINT64_MAX;
    }
    if (n > kSortedStackBlocks) {
        heap_blocks.reset(static_cast<LegacyRamGapBlock*>(
            std::malloc(n * sizeof(LegacyRamGapBlock))));
        blocks = heap_blocks.get();
    }
    n = 0;
    for (const FakeRamBlock* b = head; b != nullptr; b = b->next) {
        blocks[n++] = LegacyRamGapBlock{b->offset, b->max_length};
    }

    const LegacyRamGapBlock* stack_sorted[kSortedStackBlocks];
    std::unique_ptr<const LegacyRamGapBlock*, FreeDeleter> heap_sorted;
    const LegacyRamGapBlock** sorted = stack_sorted;
    if (n > kSortedStackBlocks) {
        heap_sorted.reset(static_cast<const LegacyRamGapBlock**>(
            std::malloc(n * sizeof(const LegacyRamGapBlock*))));
        sorted = heap_sorted.get();
    }
    for (size_t i = 0; i < n; i++) {
        sorted[i] = &blocks[i];
    }
    std::qsort(sorted, n, sizeof(*sorted), CompareLegacyOffsets);

    uint64_t offset = UINT64_MAX;
    uint64_t mingap = UINT64_MAX;
    size_t best = SIZE_MAX;
    for (size_t i = 0; i < n; i++) {
        const uint64_t end = sorted[i]->offset + sorted[i]->max_length;
        const uint64_t candidate = (end + kAlign - 1) & ~(kAlign - 1);
        size_t j = candidate <= sorted[i]->offset ? 0 : i + 1;
        uint64_t next = UINT64_MAX;
        for (; j < n; j++) {
            if (sorted[j]->offset >= candidate) {
                next = sorted[j]->offset;
                break;
            }
        }
        const uint64_t gap = next - candidate;
        const size_t index = static_cast<size_t>(sorted[i] - blocks);
        if (gap >= size &&
            (gap < mingap ||
             (gap == mingap && best != SIZE_MAX && index < best))) {
            offset = candidate;
            mingap = gap;
            best = index;
        }
    }
    return offset;
}

// Pre-ag/44047349 baseline: for each block, walk the whole list for the closest
// block that starts after it.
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

uint64_t GapSizeAt(const FakeRamBlock* head, uint64_t candidate) {
    uint64_t next = UINT64_MAX;
    for (const FakeRamBlock* other = head; other != nullptr; other = other->next) {
        const uint64_t other_end =
            (other->offset + other->max_length + kAlign - 1) & ~(kAlign - 1);
        if (other->offset < candidate && other_end > candidate) {
            return UINT64_MAX;
        }
        if (other->offset >= candidate) {
            next = std::min(next, other->offset);
        }
    }
    return next - candidate;
}

// The RAMBlock list and persistent free-range index of an AVD with `blobs`
// mapped virtio-gpu blobs, pre-churned so heap addresses and free gaps are
// fragmented as in a live session.
class FakeRamList {
  public:
    enum class Mode {
        kAvdChurned,
        kCheckerboard,
    };

    explicit FakeRamList(int blobs, Mode mode = Mode::kAvdChurned) {
        ram_gap_index_init(&free_index_, kAlign);
        Add(4 * kGiB);  // pc.ram
        for (uint64_t size : {256 * kKiB, 128 * kKiB, 64 * kKiB, 64 * kKiB,
                              16 * kMiB, 64 * kKiB, 128 * kKiB, kMiB,
                              2 * kMiB, 4 * kKiB}) {
            Add(size);  // ROMs, VRAM, firmware
        }
        fixed_count_ = storage_.size();

        if (mode == Mode::kAvdChurned) {
            for (int i = 0; i < blobs; i++) {
                Add(NextBlobSize());
            }
            if (blobs > 1) {
                for (int i = 0; i < 2 * blobs; i++) {
                    const size_t victim =
                        fixed_count_ + (NextRng() % static_cast<size_t>(blobs));
                    RemoveAt(victim);
                    Add(NextBlobSize());
                }
            }
        } else {
            // Allocate 2*blobs blocks, then free every even one (keeping the
            // last block 2*blobs-1 allocated before the tail) to leave `blobs`
            // live blob blocks separated by `blobs` interior holes + 1 tail =
            // `blobs + 1` disjoint free ranges of varied sizes.
            std::vector<size_t> to_free;
            to_free.reserve(static_cast<size_t>(blobs));
            for (int i = 0; i < 2 * blobs; i++) {
                Add(NextBlobSize());
                if ((i & 1) == 0) {
                    to_free.push_back(storage_.size() - 1);
                }
            }
            for (auto it = to_free.rbegin(); it != to_free.rend(); ++it) {
                RemoveAt(*it);
            }
        }
    }

    ~FakeRamList() { ram_gap_index_destroy(&free_index_); }

    FakeRamList(const FakeRamList&) = delete;
    FakeRamList& operator=(const FakeRamList&) = delete;

    const FakeRamBlock* head() const { return head_; }
    RamGapIndex* free_index() { return &free_index_; }
    size_t free_range_count() { return ram_gap_range_count(&free_index_); }

    // Steady-state ram_list.mutex churn with persistent free-range trees:
    // unlink from ram_list.blocks, return span to free_index (coalescing),
    // allocate best-fit span (splitting), and relink into size-sorted QLIST.
    uint64_t ChurnWithFreeRangeTrees() {
        const size_t blobs = storage_.size() - fixed_count_;
        FakeRamBlock* block =
            storage_[fixed_count_ + (NextRng() % blobs)].get();
        UnlinkList(block);
        ram_gap_free(&free_index_, block->offset, block->max_length);
        const uint64_t size = NextBlobSize();
        const uint64_t offset = ram_gap_alloc(&free_index_, size);
        block->offset = offset;
        block->used_length = size;
        block->max_length = size;
        LinkListBySize(block);
        return offset;
    }

    // Full O(log N) alloc + free round-trip at constant N+1 free ranges:
    // allocates a varied blob size (splitting or exact-fitting across the
    // GTree + IntervalTree) and frees it right back (coalescing or
    // reinserting) so the tree size stays pinned at N+1 across all iterations.
    uint64_t AllocFreeRoundTrip() {
        const uint64_t size = NextBlobSize();
        const uint64_t offset = ram_gap_alloc(&free_index_, size);
        ram_gap_free(&free_index_, offset, size);
        return offset;
    }

    // Same steady-state ram_list.mutex churn with ag/44047349's SortedSearch().
    uint64_t ChurnWithSortedSearch() {
        const size_t blobs = storage_.size() - fixed_count_;
        FakeRamBlock* block =
            storage_[fixed_count_ + (NextRng() % blobs)].get();
        UnlinkList(block);
        const uint64_t size = NextBlobSize();
        const uint64_t offset = SortedSearch(head_, size);
        block->offset = offset;
        block->used_length = size;
        block->max_length = size;
        LinkListBySize(block);
        return offset;
    }

  private:
    uint64_t NextRng() {
        rng_ ^= rng_ << 13;
        rng_ ^= rng_ >> 7;
        rng_ ^= rng_ << 17;
        return rng_;
    }

    uint64_t NextBlobSize() {
        const uint64_t r = NextRng();
        // Half ASG rings, half 64 KiB..8 MiB Vulkan allocations.
        return (r & 1) != 0 ? kMiB : (64 * kKiB) << ((r >> 1) % 8);
    }

    void LinkListBySize(FakeRamBlock* block) {
        FakeRamBlock** link = &head_;
        while (*link != nullptr && (*link)->max_length >= block->max_length) {
            link = &(*link)->next;
        }
        block->next = *link;
        block->prev = link;
        if (*link != nullptr) {
            (*link)->prev = &block->next;
        }
        *link = block;
    }

    void UnlinkList(FakeRamBlock* block) {
        if (block->next != nullptr) {
            block->next->prev = block->prev;
        }
        *block->prev = block->next;
        block->next = nullptr;
        block->prev = nullptr;
    }

    void Add(uint64_t size) {
        auto block = std::make_unique<FakeRamBlock>();
        block->max_length = size;
        block->used_length = size;
        block->offset = ram_gap_alloc(&free_index_, size);
        LinkListBySize(block.get());
        storage_.push_back(std::move(block));
    }

    void RemoveAt(size_t index) {
        FakeRamBlock* block = storage_[index].get();
        UnlinkList(block);
        ram_gap_free(&free_index_, block->offset, block->max_length);
        if (index + 1 < storage_.size()) {
            storage_[index] = std::move(storage_.back());
        }
        storage_.pop_back();
    }

    uint64_t rng_ = 0x9E3779B97F4A7C15ULL;
    size_t fixed_count_ = 0;
    std::vector<std::unique_ptr<FakeRamBlock>> storage_;
    FakeRamBlock* head_ = nullptr;
    RamGapIndex free_index_ = {};
};

#define REGISTER_BLOB_BENCHMARK(fn) \
    BENCHMARK(fn)                   \
        ->Arg(16)                   \
        ->Arg(64)                   \
        ->Arg(256)                  \
        ->Arg(512)                  \
        ->Arg(1024)                 \
        ->Arg(2048)                 \
        ->Arg(4096)                 \
        ->Complexity()

void BM_FindRamOffsetNestedWalk(benchmark::State& state) {
    const FakeRamList list(static_cast<int>(state.range(0)));
    for (auto _ : state) {
        benchmark::DoNotOptimize(NestedWalk(list.head(), kRequestSize));
    }
    state.SetComplexityN(state.range(0));
}
REGISTER_BLOB_BENCHMARK(BM_FindRamOffsetNestedWalk);

void BM_FindRamOffsetSortedSearch(benchmark::State& state) {
    const FakeRamList list(static_cast<int>(state.range(0)));
    const uint64_t sorted = SortedSearch(list.head(), kRequestSize);
    const uint64_t nested = NestedWalk(list.head(), kRequestSize);
    if (sorted != nested) {
        state.SkipWithError("SortedSearch() returned " + std::to_string(sorted) +
                            " but NestedWalk() returned " +
                            std::to_string(nested));
        return;
    }
    for (auto _ : state) {
        benchmark::DoNotOptimize(SortedSearch(list.head(), kRequestSize));
    }
    state.SetComplexityN(state.range(0));
}
REGISTER_BLOB_BENCHMARK(BM_FindRamOffsetSortedSearch);

void BM_FindRamOffsetFreeRangeTrees(benchmark::State& state) {
    FakeRamList list(static_cast<int>(state.range(0)));
    const uint64_t got = ram_gap_find(list.free_index(), kRequestSize);
    const uint64_t sorted = SortedSearch(list.head(), kRequestSize);
    if (GapSizeAt(list.head(), got) != GapSizeAt(list.head(), sorted)) {
        state.SkipWithError("ram_gap_find() gap mismatch at " +
                            std::to_string(got) + " vs " +
                            std::to_string(sorted));
        return;
    }
    state.counters["free_ranges"] =
        static_cast<double>(list.free_range_count());
    for (auto _ : state) {
        benchmark::DoNotOptimize(
            ram_gap_find(list.free_index(), kRequestSize));
    }
    state.SetComplexityN(state.range(0));
}
REGISTER_BLOB_BENCHMARK(BM_FindRamOffsetFreeRangeTrees);

void BM_FindRamOffsetCheckerboardSortedSearch(benchmark::State& state) {
    const FakeRamList list(static_cast<int>(state.range(0)),
                           FakeRamList::Mode::kCheckerboard);
    for (auto _ : state) {
        benchmark::DoNotOptimize(SortedSearch(list.head(), kRequestSize));
    }
    state.SetComplexityN(state.range(0));
}
REGISTER_BLOB_BENCHMARK(BM_FindRamOffsetCheckerboardSortedSearch);

void BM_FindRamOffsetCheckerboardFreeRangeTrees(benchmark::State& state) {
    FakeRamList list(static_cast<int>(state.range(0)),
                     FakeRamList::Mode::kCheckerboard);
    const uint64_t got = ram_gap_find(list.free_index(), kRequestSize);
    const uint64_t sorted = SortedSearch(list.head(), kRequestSize);
    if (GapSizeAt(list.head(), got) != GapSizeAt(list.head(), sorted)) {
        state.SkipWithError("checkerboard ram_gap_find() gap mismatch at " +
                            std::to_string(got) + " vs " +
                            std::to_string(sorted));
        return;
    }
    state.counters["free_ranges"] =
        static_cast<double>(list.free_range_count());
    for (auto _ : state) {
        benchmark::DoNotOptimize(
            ram_gap_find(list.free_index(), kRequestSize));
    }
    state.SetComplexityN(state.range(0));
}
REGISTER_BLOB_BENCHMARK(BM_FindRamOffsetCheckerboardFreeRangeTrees);

void BM_AllocFreeFreeRangeTrees(benchmark::State& state) {
    FakeRamList list(static_cast<int>(state.range(0)),
                     FakeRamList::Mode::kCheckerboard);
    for (auto _ : state) {
        benchmark::DoNotOptimize(list.AllocFreeRoundTrip());
    }
    state.counters["free_ranges"] =
        static_cast<double>(list.free_range_count());
    state.SetComplexityN(state.range(0));
}
REGISTER_BLOB_BENCHMARK(BM_AllocFreeFreeRangeTrees);

void BM_ChurnSortedSearch(benchmark::State& state) {
    FakeRamList list(static_cast<int>(state.range(0)));
    for (auto _ : state) {
        benchmark::DoNotOptimize(list.ChurnWithSortedSearch());
    }
    state.SetComplexityN(state.range(0));
}
REGISTER_BLOB_BENCHMARK(BM_ChurnSortedSearch);

void BM_ChurnFreeRangeTrees(benchmark::State& state) {
    FakeRamList list(static_cast<int>(state.range(0)));
    for (auto _ : state) {
        benchmark::DoNotOptimize(list.ChurnWithFreeRangeTrees());
    }
    state.counters["free_ranges"] =
        static_cast<double>(list.free_range_count());
    state.SetComplexityN(state.range(0));
}
REGISTER_BLOB_BENCHMARK(BM_ChurnFreeRangeTrees);

}  // namespace

BENCHMARK_MAIN();
