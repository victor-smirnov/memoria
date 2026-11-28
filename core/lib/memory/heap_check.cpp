// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Statistics and the consistency check of the CPU heaps.

#include "cpu_heap.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <bitset>
#include <memory_resource>
#include <unordered_set>
#include <utility>

namespace memoria::memory {

namespace {

using namespace detail;

constexpr uint32_t max_blocks_per_span()
{
    uint32_t max = 0;
    for (unsigned cls = 0; cls < SIZE_CLASSES; cls++) {
        max = std::max(max, size_class_info(cls).blocks);
    }
    return max;
}

constexpr uint32_t MAX_BLOCKS = max_blocks_per_span();

CpuHeap* checked_heap(int cpu)
{
    if (!heaps_started() || cpu < 0 || static_cast<uint32_t>(cpu) >= heaps_layout.cpus) {
        panic("there is no heap of CPU {} ({} CPU heaps)", cpu, heaps_layout.cpus);
    }
    return heap_of_cpu(static_cast<uint32_t>(cpu));
}

// A free block's link, read under ASan without unpoisoning the block.
void* read_link(void* block) noexcept
{
    MEMORIA_HEAP_UNPOISON(block, sizeof(void*));
    void* link = *static_cast<void**>(block);
    MEMORIA_HEAP_POISON(block, sizeof(void*));
    return link;
}

#define HEAP_CORRUPT(format, ...) \
    make_error(ErrorCode::CORRUPT_DATA, "heap of CPU {}: " format, cpu __VA_OPT__(,) __VA_ARGS__)

}


HeapStats heap_stats(int cpu)
{
    CpuHeap* heap = checked_heap(cpu);

    HeapStats stats;
    stats.cpu         = cpu;
    stats.reserved    = heaps_layout.range_size;
    stats.capacity    = static_cast<size_t>(heap->pages) << HEAP_PAGE_SHIFT;
    stats.metadata    = static_cast<size_t>(heap->wild) * (sizeof(uint32_t) + sizeof(Span));
    stats.mapped      = static_cast<size_t>(heap->mapped) << HEAP_PAGE_SHIFT;
    stats.committed   = heap->committed << HEAP_PAGE_SHIFT;
    stats.high_water  = heap->high_water << HEAP_PAGE_SHIFT;
    stats.limit       = heap->limit << HEAP_PAGE_SHIFT;
    stats.budget      = heap->budget;
    stats.small_spans = heap->small_spans;
    stats.small_pages = heap->small_pages;
    stats.large_spans = heap->large_spans;
    stats.large_pages = heap->large_pages;
    stats.free_spans  = heap->free_spans[0].spans + heap->free_spans[1].spans;
    stats.free_committed_pages   = heap->free_spans[1].pages;
    stats.free_decommitted_pages = heap->free_spans[0].pages;
    stats.decommits         = heap->decommits;
    stats.decommitted_pages = heap->decommitted_pages;
    stats.remote_drained    = heap->remote_drained;
    stats.remote_adopted    = heap->remote_adopted;
    stats.remote_batches    = heap->remote_batches;
    stats.remote_batched    = heap->batched_freed;
    // Bounded: format_heap_stats() reads other CPUs' heaps as they change.
    stats.remote_queued     = heap->remote.for_each([](const void*) {}, size_t{1} << 24);
    // Blocks in batches on their way: handed to a sender, not yet freed.
    const uint64_t batched_sent = heap->batched_sent.load(std::memory_order_relaxed);
    if (batched_sent > heap->batched_freed) {
        stats.remote_in_batches = batched_sent - heap->batched_freed;
    }
    stats.remote_pending    = stats.remote_queued + stats.remote_in_batches;

    for (unsigned cls = 0; cls < SIZE_CLASSES; cls++) {
        const SizeClassState& state = heap->classes[cls];
        const SizeClassInfo& info = size_class_info(cls);
        SizeClassStats& out = stats.classes[cls];
        out.size        = info.size;
        out.blocks_used = state.used;
        out.blocks_listed = state.count;
        out.spans       = state.spans;
        out.blocks_free = state.spans * info.blocks - state.used;
        stats.small_used += state.used * info.size;
    }

    return stats;
}


std::string format_heap_stats()
{
    ProcessHeapStats process = process_heap_stats();

    std::string out = fmt::format(
        "memory: {} CPU heaps, process limit {}, charged {} (CPU heaps {}, global heap {})\n",
        process.cpus,
        process.process_limit == UNLIMITED ? std::string{"none"} : std::to_string(process.process_limit),
        process.process_charged, process.cpu_budgets, process.global_bytes
    );

    // Called on the way to termination too, from any thread: the numbers of
    // other CPUs' heaps are read as they are.
    for (uint32_t cpu = 0; cpu < process.cpus; cpu++) {
        HeapStats s = heap_stats(static_cast<int>(cpu));
        fmt::format_to(std::back_inserter(out),
            "  CPU {}: committed {} of limit {} (high water {}, budget {}), mapped {}, reserved {}; "
            "small {} spans / {} pages / {} bytes used; large {} spans / {} pages; "
            "free {} spans, {} committed and {} decommitted pages; {} decommits; "
            "remote frees {} drained ({} in {} batches), {} adopted, {} pending\n",
            cpu, s.committed, s.limit, s.high_water, s.budget, s.mapped, s.reserved,
            s.small_spans, s.small_pages, s.small_used, s.large_spans, s.large_pages,
            s.free_spans, s.free_committed_pages, s.free_decommitted_pages, s.decommits,
            s.remote_drained, s.remote_batched, s.remote_batches, s.remote_adopted, s.remote_pending
        );
    }

    return out;
}


Expected<void> check_heap(int cpu)
{
    CpuHeap* heap = checked_heap(cpu);

    const uint32_t wild = heap->wild;
    if (wild > heap->pages || heap->mapped < wild || heap->mapped > heap->pages) {
        return HEAP_CORRUPT("wild page {}, mapped {} of {} pages", wild, heap->mapped, heap->pages);
    }

    auto span_index = [&](const Span* span) -> int64_t {
        if (span < heap->spans || span >= heap->spans + wild) {
            return -1;
        }
        return span - heap->spans;
    };

    const char* used_end = heap->page_addr(wild);

    // The blocks of the classes' free lists. The check's own memory comes
    // from the global heap, not from the heap it walks.
    std::pmr::unordered_set<const void*> class_blocks(global_resource());
    for (unsigned cls = 0; cls < SIZE_CLASSES; cls++) {
        const SizeClassState& state = heap->classes[cls];
        uint32_t length = 0;
        for (void* block = state.free; block; block = read_link(block)) {
            if (static_cast<const char*>(block) < heap->data || static_cast<const char*>(block) >= used_end) {
                return HEAP_CORRUPT("the free list of class {} holds {}, which is outside the pages in use",
                                    size_class_size(cls), block);
            }
            if (!class_blocks.insert(block).second) {
                return HEAP_CORRUPT("the free list of class {} holds block {} twice", size_class_size(cls), block);
            }
            if (++length > state.count) {
                break;
            }
        }
        if (length != state.count) {
            return HEAP_CORRUPT("the free list of class {} has {} blocks but counts {}",
                                size_class_size(cls), length > state.count ? "more" : std::to_string(length),
                                state.count);
        }
    }

    size_t free_pages[2]{};
    size_t free_count[2]{};
    size_t small_spans = 0, small_pages = 0, large_spans = 0, large_pages = 0;
    uint64_t class_used[SIZE_CLASSES]{};
    uint64_t class_spans[SIZE_CLASSES]{};
    uint64_t class_partial[SIZE_CLASSES]{};

    bool prev_free = false;
    uint8_t prev_committed = 0;

    // The spans tile pages [0, wild).
    for (uint32_t page = 0; page < wild;) {
        const Span& span = heap->spans[page];
        if (span.state == SpanState::NONE) {
            return HEAP_CORRUPT("page {} is in no span", page);
        }

        const uint32_t npages = span.npages;
        if (npages == 0 || npages > wild - page) {
            return HEAP_CORRUPT("the span at page {} has {} pages, past the wild page {}", page, npages, wild);
        }
        if (heap->page_map[page] != page || heap->page_map[page + npages - 1] != page) {
            return HEAP_CORRUPT("the page map does not point the ends of the span at page {} ({} pages) to it: {} and {}",
                                page, npages, heap->page_map[page], heap->page_map[page + npages - 1]);
        }
        for (uint32_t p = page + 1; p < page + npages; p++) {
            if (heap->spans[p].state != SpanState::NONE) {
                return HEAP_CORRUPT("page {} of the span at page {} is the head of another span", p, page);
            }
        }

        switch (span.state) {
        case SpanState::FREE: {
            if (span.list != SpanList::FREE) {
                return HEAP_CORRUPT("the free span at page {} is not in a free span list", page);
            }
            if (span.committed > 1) {
                return HEAP_CORRUPT("the free span at page {} has commit state {}", page, span.committed);
            }
            if (prev_free && prev_committed == span.committed) {
                return HEAP_CORRUPT("the free span at page {} is not merged with the free span before it", page);
            }
            free_pages[span.committed] += npages;
            free_count[span.committed]++;
            break;
        }
        case SpanState::LARGE: {
            if (span.list != SpanList::NONE) {
                return HEAP_CORRUPT("the large span at page {} is in a list", page);
            }
            large_spans++;
            large_pages += npages;
            break;
        }
        case SpanState::SMALL: {
            const unsigned cls = span.size_class;
            if (cls >= SIZE_CLASSES) {
                return HEAP_CORRUPT("the small span at page {} has size class {}", page, cls);
            }
            const SizeClassInfo& info = size_class_info(cls);
            if (npages != info.pages || span.capacity != info.blocks || span.block_size != info.size) {
                return HEAP_CORRUPT("the small span at page {} of class {} has {} pages, {} blocks of {} bytes; "
                                    "the class has {}, {} of {}",
                                    page, cls, npages, span.capacity, span.block_size,
                                    info.pages, info.blocks, info.size);
            }
            for (uint32_t p = page; p < page + npages; p++) {
                if (heap->page_map[p] != page) {
                    return HEAP_CORRUPT("the page map points page {} of the small span at page {} to {}",
                                        p, page, heap->page_map[p]);
                }
            }

            char* start = heap->page_addr(page);
            char* end = start + static_cast<size_t>(info.blocks) * info.size;
            if (span.end != end || span.bump < start || span.bump > end ||
                (span.bump - start) % info.size != 0)
            {
                return HEAP_CORRUPT("the small span at page {} has bump {} and end {} outside its blocks [{}, {})",
                                    page, static_cast<void*>(span.bump), static_cast<void*>(span.end),
                                    static_cast<void*>(start), static_cast<void*>(end));
            }

            std::bitset<MAX_BLOCKS> seen;
            uint32_t free_blocks = 0;
            for (void* block = span.free; block; block = read_link(block)) {
                char* b = static_cast<char*>(block);
                if (b < start || b >= span.bump) {
                    return HEAP_CORRUPT("the free list of the small span at page {} (class {}) holds {}, "
                                        "which is not a block of it", page, info.size, block);
                }
                size_t offset = static_cast<size_t>(b - start);
                if (offset % info.size != 0) {
                    return HEAP_CORRUPT("the free list of the small span at page {} (class {}) holds {}, "
                                        "which is not at a block boundary", page, info.size, block);
                }
                size_t index = offset / info.size;
                if (seen.test(index)) {
                    return HEAP_CORRUPT("the free list of the small span at page {} holds block {} twice",
                                        page, block);
                }
                if (class_blocks.contains(block)) {
                    return HEAP_CORRUPT("block {} is both in the free list of class {} and in its span's",
                                        block, info.size);
                }
                seen.set(index);
                free_blocks++;
            }

            const uint32_t untouched = static_cast<uint32_t>((end - span.bump) / info.size);
            if (span.used + free_blocks + untouched != info.blocks) {
                return HEAP_CORRUPT("the small span at page {} (class {}) has {} used, {} free and {} untouched "
                                    "blocks of {}", page, info.size, span.used, free_blocks, untouched, info.blocks);
            }

            const SizeClassState& state = heap->classes[cls];
            const bool is_current = state.current == &span;
            const bool full = free_blocks == 0 && untouched == 0;
            if (is_current || full) {
                if (span.list != SpanList::NONE) {
                    return HEAP_CORRUPT("the {} small span at page {} is in a list",
                                        is_current ? "current" : "full", page);
                }
            }
            else if (span.used == 0) {
                return HEAP_CORRUPT("the small span at page {} is empty but not released", page);
            }
            else if (span.list != SpanList::PARTIAL) {
                return HEAP_CORRUPT("the small span at page {} has free blocks but is not in its partial list", page);
            }
            else {
                class_partial[cls]++;
            }

            class_used[cls] += span.used;
            class_spans[cls]++;
            small_spans++;
            small_pages += npages;
            break;
        }
        default:
            return HEAP_CORRUPT("the span at page {} has state {}", page, static_cast<int>(span.state));
        }

        prev_free = span.state == SpanState::FREE;
        prev_committed = span.committed;
        page += npages;
    }

    // The free span lists hold the free spans of the walk, each in the list
    // of its size and commit state.
    for (int committed = 0; committed < 2; committed++) {
        const FreeSpans& set = heap->free_spans[committed];
        size_t listed = 0, listed_pages = 0;

        auto check_queue = [&](const SpanQueue& queue, uint32_t exact) -> Expected<void> {
            size_t length = 0;
            const Span* prev = nullptr;
            for (const Span* span = queue.head; span; span = span->next) {
                int64_t index = span_index(span);
                if (index < 0) {
                    return HEAP_CORRUPT("a free span list holds {}, which is not a span of the heap",
                                        static_cast<const void*>(span));
                }
                if (span->state != SpanState::FREE || span->list != SpanList::FREE || span->committed != committed) {
                    return HEAP_CORRUPT("the {} free span list holds the span at page {}, which is not a {} free span",
                                        committed ? "committed" : "decommitted", index,
                                        committed ? "committed" : "decommitted");
                }
                if (exact ? span->npages != exact : span->npages <= MAX_EXACT_PAGES) {
                    return HEAP_CORRUPT("the free span list for {} pages holds the span at page {} of {} pages",
                                        exact ? std::to_string(exact) : std::string{"more than 128"},
                                        index, span->npages);
                }
                if (span->prev != prev) {
                    return HEAP_CORRUPT("the free span list link before the span at page {} is broken", index);
                }
                if (++length > free_count[committed]) {
                    return HEAP_CORRUPT("a {} free span list is longer than the {} free spans of the heap",
                                        committed ? "committed" : "decommitted", free_count[committed]);
                }
                listed_pages += span->npages;
                prev = span;
            }
            if (length != queue.length) {
                return HEAP_CORRUPT("a free span list has {} spans but counts {}", length, queue.length);
            }
            listed += length;
            return {};
        };

        for (uint32_t n = 1; n <= MAX_EXACT_PAGES; n++) {
            LOGOS_TRY_VOID(check_queue(set.exact[n], n));
            bool bit = (set.nonempty[n >> 6] >> (n & 63)) & 1;
            if (bit != (set.exact[n].head != nullptr)) {
                return HEAP_CORRUPT("the non-empty bit of the free span list for {} pages is {}", n, bit);
            }
        }
        LOGOS_TRY_VOID(check_queue(set.big, 0));

        if (listed != free_count[committed] || listed_pages != free_pages[committed] ||
            set.spans != free_count[committed] || set.pages != free_pages[committed])
        {
            return HEAP_CORRUPT("the {} free span lists hold {} spans of {} pages and count {} of {}; "
                                "the heap has {} of {}",
                                committed ? "committed" : "decommitted", listed, listed_pages, set.spans,
                                set.pages, free_count[committed], free_pages[committed]);
        }
    }

    // Each class's current span and partial list.
    for (unsigned cls = 0; cls < SIZE_CLASSES; cls++) {
        const SizeClassState& state = heap->classes[cls];
        if (state.current) {
            int64_t index = span_index(state.current);
            if (index < 0 || state.current->state != SpanState::SMALL || state.current->size_class != cls) {
                return HEAP_CORRUPT("the current span of class {} is not a small span of that class",
                                    size_class_size(cls));
            }
        }

        size_t length = 0;
        const Span* prev = nullptr;
        for (const Span* span = state.partial.head; span; span = span->next) {
            int64_t index = span_index(span);
            if (index < 0 || span->state != SpanState::SMALL || span->size_class != cls ||
                span->list != SpanList::PARTIAL || span == state.current || span->prev != prev)
            {
                return HEAP_CORRUPT("the partial list of class {} holds {}, which is not a partial span of the class",
                                    size_class_size(cls), static_cast<const void*>(span));
            }
            if (++length > class_partial[cls]) {
                break;
            }
            prev = span;
        }
        if (length != class_partial[cls] || length != state.partial.length) {
            return HEAP_CORRUPT("the partial list of class {} has {} spans and counts {}; the heap has {}",
                                size_class_size(cls), length, state.partial.length, class_partial[cls]);
        }

        // The class's free list holds blocks of its spans that the spans
        // count as used.
        const SizeClassInfo& info = size_class_info(cls);
        for (void* block = state.free; block; block = read_link(block)) {
            const char* b = static_cast<const char*>(block);
            uint32_t page = heap->page_of(b);
            uint32_t head = heap->page_map[page];
            const Span* span = &heap->spans[head];
            if (head >= wild || span->state != SpanState::SMALL || span->size_class != cls ||
                page >= head + span->npages)
            {
                return HEAP_CORRUPT("the free list of class {} holds {}, which is not in a span of the class",
                                    info.size, block);
            }
            size_t offset = static_cast<size_t>(b - heap->page_addr(head));
            if (offset % info.size != 0 || b >= span->bump) {
                return HEAP_CORRUPT("the free list of class {} holds {}, which is not a block of its span",
                                    info.size, block);
            }
        }

        if (class_used[cls] != state.used + state.count || class_spans[cls] != state.spans) {
            return HEAP_CORRUPT("class {} counts {} used and {} listed blocks in {} spans; its spans hold {} in {}",
                                size_class_size(cls), state.used, state.count, state.spans,
                                class_used[cls], class_spans[cls]);
        }
        if (state.count > state.max) {
            return HEAP_CORRUPT("the free list of class {} has {} blocks, over its limit of {}",
                                info.size, state.count, state.max);
        }
    }

    if (small_spans != heap->small_spans || small_pages != heap->small_pages ||
        large_spans != heap->large_spans || large_pages != heap->large_pages)
    {
        return HEAP_CORRUPT("the heap counts {} small spans of {} pages and {} large of {}; "
                            "the walk found {} of {} and {} of {}",
                            heap->small_spans, heap->small_pages, heap->large_spans, heap->large_pages,
                            small_spans, small_pages, large_spans, large_pages);
    }

    const size_t committed = small_pages + large_pages + free_pages[1];
    if (heap->committed != committed) {
        return HEAP_CORRUPT("the heap counts {} committed pages; its spans in use and free committed spans have {}",
                            heap->committed, committed);
    }
    if (heap->committed > heap->limit || heap->high_water < heap->committed ||
        heap->budget < (heap->committed << HEAP_PAGE_SHIFT))
    {
        return HEAP_CORRUPT("{} committed pages, limit {}, high water {}, budget {} bytes",
                            heap->committed, heap->limit, heap->high_water, heap->budget);
    }

    // The remote queue holds blocks in use, each once.
    uint64_t in_use = large_spans;
    for (unsigned cls = 0; cls < SIZE_CLASSES; cls++) {
        in_use += heap->classes[cls].used;
    }

    // Blocks in batches on their way are in use, and no more of them were
    // freed than were sent. (The senders may add to the count meanwhile.)
    const uint64_t batched_sent = heap->batched_sent.load(std::memory_order_acquire);
    if (heap->batched_freed > batched_sent || batched_sent - heap->batched_freed > in_use) {
        return HEAP_CORRUPT("{} blocks were sent to the heap in batches and {} freed from them, with {} blocks in use",
                            batched_sent, heap->batched_freed, in_use);
    }
    if (heap->batched_freed > heap->remote_drained + heap->remote_adopted || heap->remote_batches > heap->batched_freed) {
        return HEAP_CORRUPT("{} batches with {} blocks freed, but {} remote frees drained and {} adopted",
                            heap->remote_batches, heap->batched_freed, heap->remote_drained, heap->remote_adopted);
    }
    std::pmr::unordered_set<const void*> queued(global_resource());
    const char* bad = nullptr;
    const char* why = nullptr;
    heap->remote.for_each([&](const void* block) {
        if (bad) {
            return;
        }
        const char* b = static_cast<const char*>(block);
        if (queued.size() > in_use) {
            bad = b, why = "is past more blocks than the heap has in use";
            return;
        }
        if (!queued.insert(block).second) {
            bad = b, why = "is queued twice";
            return;
        }
        if (b < heap->data || b >= used_end) {
            bad = b, why = "is outside the pages in use";
            return;
        }
        uint32_t page = heap->page_of(b);
        uint32_t head = heap->page_map[page];
        const Span* span = &heap->spans[head];
        if (head < wild && span->state == SpanState::SMALL && page < head + span->npages) {
            size_t offset = static_cast<size_t>(b - heap->page_addr(head));
            if (offset % span->block_size != 0 || b >= span->bump) {
                bad = b, why = "is not a block of its span";
            }
            else if (class_blocks.contains(block)) {
                bad = b, why = "is in the free list of its class";
            }
        }
        else if (!(head == page && head < wild && span->state == SpanState::LARGE && b == heap->page_addr(head))) {
            bad = b, why = "is not a block in use";
        }
    });
    if (bad) {
        return HEAP_CORRUPT("the remote queue holds {}, which {}", static_cast<const void*>(bad), why);
    }

    return {};
}


namespace testing {

void poke_free_link(void* free_block, void* link)
{
    MEMORIA_HEAP_UNPOISON(free_block, sizeof(void*));
    *static_cast<void**>(free_block) = link;
    MEMORIA_HEAP_POISON(free_block, sizeof(void*));
}

void poke_class_used(int cpu, unsigned cls, int64_t delta) {
    checked_heap(cpu)->classes[cls].used += static_cast<uint64_t>(delta);
}

uint32_t poke_page_map(int cpu, const void* page_addr, uint32_t value)
{
    CpuHeap* heap = checked_heap(cpu);
    uint32_t& entry = heap->page_map[heap->page_of(page_addr)];
    return std::exchange(entry, value);
}

}

}
