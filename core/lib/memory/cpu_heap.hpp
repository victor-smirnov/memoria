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

#pragma once

// The inside of a CPU heap (docs/memory-design.md, "Layout").
//
// A CPU's range starts with its metadata, then its pages:
//
//   | CpuHeap | page map: uint32_t per page | span table: Span per page | pages ... |
//
// A span is a run of pages with one use: a small-object class, one large
// object, or free. Its descriptor is the span table entry of its first page
// (its head); the entries of its other pages are unused (state NONE). The
// page map gives, for a page, the head of its span. It is exact for every
// page of a small span (any block may be freed) and for the first and the
// last page of large and free spans (a large block is freed by its first
// page; coalescing looks at the neighbours' last and first pages). Other
// entries may be stale, so a lookup is checked against the span it finds.
//
// The pages from `wild` on have never been handed out. Pages below `mapped`
// are readable and writable; the rest of the range is PROT_NONE.
//
// Free spans are kept in two sets of lists, committed (charged to the heap,
// possibly dirty) and decommitted (returned to the kernel with
// MADV_DONTNEED, not charged), each by size: one list per size up to
// MAX_EXACT_PAGES and one list for larger spans. Neighbouring free spans of
// the same set are always merged; a committed span is not merged with a
// decommitted one, as tcmalloc's page heap does.
//
// Each class has a free list of its own, the CPU's free list of the class: a
// local free pushes the block there and an allocation pops it, without
// touching the block's span. Its blocks still count as used in their spans.
// When the list grows past its limit, half of it is flushed: the blocks go
// back to their spans.
//
// A small span has a free list of its blocks and a bump pointer to the blocks
// never handed out. When the class's list is empty, the class allocates from
// its current span; spans with free blocks wait in the class's partial list;
// full spans are in no list. A span that becomes empty goes back to the free
// spans, unless it is the class's current span.

#include <memoria/core/memory/heaps.hpp>

#include "remote_free.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory_resource>

#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define MEMORIA_HEAP_ASAN 1
#  endif
#endif
#if !defined(MEMORIA_HEAP_ASAN) && defined(__SANITIZE_ADDRESS__)
#  define MEMORIA_HEAP_ASAN 1
#endif

#ifdef MEMORIA_HEAP_ASAN
#  include <sanitizer/asan_interface.h>
#  define MEMORIA_HEAP_POISON(addr, size)   ASAN_POISON_MEMORY_REGION((addr), (size))
#  define MEMORIA_HEAP_UNPOISON(addr, size) ASAN_UNPOISON_MEMORY_REGION((addr), (size))
#else
#  define MEMORIA_HEAP_POISON(addr, size)   ((void)(addr), (void)(size))
#  define MEMORIA_HEAP_UNPOISON(addr, size) ((void)(addr), (void)(size))
#endif

namespace memoria::memory::detail {

inline constexpr uint32_t MAX_EXACT_PAGES = 128;

enum class SpanState: uint8_t {
    NONE  = 0,      // not the head of a span
    FREE  = 1,
    SMALL = 2,
    LARGE = 3,
};

enum class SpanList: uint8_t {
    NONE    = 0,
    FREE    = 1,    // a free span list
    PARTIAL = 2,    // a class's partial list
};

struct Span {
    void* free;         // SMALL: the first free block
    char* bump;         // SMALL: the first block never handed out
    char* end;          // SMALL: the end of the blocks
    Span* prev;         // the list the span is in
    Span* next;
    uint32_t npages;
    uint32_t used;      // SMALL: blocks handed out
    uint32_t capacity;  // SMALL: blocks in the span
    uint32_t block_size;// SMALL
    SpanState state;
    uint8_t committed;  // FREE: its pages are charged
    SpanList list;
    uint8_t size_class; // SMALL

    bool exhausted() const noexcept {
        return free == nullptr && bump == end;
    }
};

static_assert(sizeof(Span) == 64);

// Doubly linked list of spans, through Span::prev / next.
struct SpanQueue {
    Span* head{};
    size_t length{};

    void push(Span* span) noexcept {
        span->prev = nullptr;
        span->next = head;
        if (head) {
            head->prev = span;
        }
        head = span;
        length++;
    }

    void remove(Span* span) noexcept {
        if (span->prev) {
            span->prev->next = span->next;
        }
        else {
            head = span->next;
        }
        if (span->next) {
            span->next->prev = span->prev;
        }
        span->prev = span->next = nullptr;
        length--;
    }
};

// One set of free span lists (committed or decommitted).
struct FreeSpans {
    SpanQueue exact[MAX_EXACT_PAGES + 1];   // [n]: spans of n pages; [0] unused
    SpanQueue big;                          // spans of more than MAX_EXACT_PAGES
    uint64_t nonempty[(MAX_EXACT_PAGES + 64) / 64];   // bit n: exact[n] is not empty
    size_t pages{};
    size_t spans{};
};

// One cache line per class; the free list fields come first.
struct alignas(64) SizeClassState {
    void* free{};       // the class's free list
    uint32_t count{};   // blocks in it
    uint32_t max{};     // a free past this flushes half of the list
    uint64_t used{};    // blocks handed out to the program
    Span* current{};
    SpanQueue partial;
    uint64_t spans{};
};

// The limit of a class's free list: two spans' worth of blocks, at least 16.
constexpr uint32_t class_list_max(unsigned cls) noexcept {
    uint32_t blocks = size_class_info(cls).blocks * 2;
    return blocks < 16 ? 16 : blocks;
}

class CpuHeap;

class CpuResource final: public std::pmr::memory_resource {
    CpuHeap* heap_;
public:
    explicit CpuResource(CpuHeap* heap) noexcept: heap_(heap) {}
protected:
    void* do_allocate(size_t bytes, size_t alignment) override;
    void do_deallocate(void* ptr, size_t bytes, size_t alignment) override;
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }
};

// The process-wide part, set by start_heaps().
struct HeapsLayout {
    uintptr_t base;         // CPU 0's range
    size_t range_size;      // a power of two
    uint32_t range_shift;
    uint32_t cpus;
    size_t data_offset;     // from a range's start to its first page
    uint32_t pages;         // pages per range
    size_t budget_batch;
};

extern constinit HeapsLayout heaps_layout;

inline constexpr uint32_t HOLDER_FREE    = 0;
inline constexpr uint32_t HOLDER_BOUND   = 1;
inline constexpr uint32_t HOLDER_ADOPTED = 2;

class CpuHeap {
public:
    uint32_t cpu;
    char* data;             // page 0
    uint32_t* page_map;
    Span* spans;
    uint32_t pages;         // pages in the range
    uint32_t wild{};        // pages from here on were never handed out
    uint32_t mapped{};      // pages below this are accessible

    size_t committed{};     // pages
    size_t high_water{};    // pages
    size_t limit{};         // pages
    size_t budget{};        // bytes of the process limit held
    size_t decommit_target{};   // pages

    size_t small_spans{};
    size_t small_pages{};
    size_t large_spans{};
    size_t large_pages{};

    uint64_t decommits{};
    uint64_t decommitted_pages{};

    uint64_t remote_drained{};  // blocks freed from the remote queue and from batches
    uint64_t remote_adopted{};  // blocks freed by a thread that took the heap
    uint64_t remote_batches{};  // batches freed (free_remote_batch())
    uint64_t batched_freed{};   // blocks of batches freed, by the holder

    // Blocks other threads handed to a batch sender for this heap; with
    // batched_freed, the blocks in batches on their way. Written by the
    // senders, so on a line of its own.
    alignas(64) std::atomic<uint64_t> batched_sent{0};

    // Who holds the heap: nobody, a thread bound to it, or a thread that took
    // it for a moment to free blocks while no thread was bound. Only the
    // holder runs the heap's code.
    std::atomic<uint32_t> holder{HOLDER_FREE};

    RemoteFreeQueue remote;

    FreeSpans free_spans[2];    // [0]: decommitted, [1]: committed

    SizeClassState classes[SIZE_CLASSES];

    CpuResource resource;

    CpuHeap(uint32_t cpu, char* data, uint32_t* page_map, Span* spans, uint32_t pages,
            size_t limit_pages, size_t decommit_target_pages) noexcept;

    uint32_t page_of(const void* ptr) const noexcept {
        return static_cast<uint32_t>((static_cast<const char*>(ptr) - data) >> HEAP_PAGE_SHIFT);
    }

    char* page_addr(uint32_t page) const noexcept {
        return data + (static_cast<size_t>(page) << HEAP_PAGE_SHIFT);
    }

    uint32_t head_of(const Span* span) const noexcept {
        return static_cast<uint32_t>(span - spans);
    }

    void* allocate(size_t size, size_t align);

    [[gnu::always_inline]] void* allocate_small(unsigned cls)
    {
        SizeClassState& state = classes[cls];
        if (void* block = state.free) [[likely]] {
            MEMORIA_HEAP_UNPOISON(block, size_class_size(cls));
            state.free = *static_cast<void**>(block);
            state.count--;
            state.used++;
            return block;
        }

        Span* span = state.current;
        if (span) [[likely]] {
            void* block = span->free;
            if (block) [[likely]] {
                MEMORIA_HEAP_UNPOISON(block, span->block_size);
                span->free = *static_cast<void**>(block);
                span->used++;
                state.used++;
                return block;
            }
            if (span->bump != span->end) {
                block = span->bump;
                span->bump += span->block_size;
                MEMORIA_HEAP_UNPOISON(block, span->block_size);
                span->used++;
                state.used++;
                return block;
            }
        }
        return allocate_small_slow(cls);
    }

    // A local free. The fast path takes a small block that passes the
    // checks (in a small span below its bump pointer, at a block boundary,
    // not the head of the class's list) and pushes it onto its class's free
    // list; free_slow() takes large blocks and reports bad pointers.
    [[gnu::always_inline]] void free(void* ptr)
    {
        const char* block = static_cast<const char*>(ptr);
        const uint32_t page = page_of(block);
        if (page < wild) [[likely]] {
            const uint32_t head = page_map[page];
            Span* span = &spans[head];
            if (span->state == SpanState::SMALL && page - head < span->npages) [[likely]] {
                const unsigned cls = span->size_class;
                const SizeClassInfo& info = size_class_info(cls);
                const uint32_t offset = static_cast<uint32_t>(block - page_addr(head));
                const uint32_t index = static_cast<uint32_t>((static_cast<uint64_t>(offset) * info.reciprocal) >> 32);
                SizeClassState& state = classes[cls];
                if (index * info.size == offset && block < span->bump && ptr != state.free) [[likely]] {
                    *static_cast<void**>(ptr) = state.free;
                    state.free = ptr;
                    MEMORIA_HEAP_POISON(ptr, info.size);
                    state.used--;
                    if (++state.count > state.max) [[unlikely]] {
                        flush_class_list(cls, state.max / 2);
                    }
                    return;
                }
            }
        }
        free_slow(ptr);
    }

    size_t usable_size(const void* block) const;

    // Frees the blocks of the remote queue; the caller holds the heap.
    // Returns how many it freed.
    size_t drain_remote() {
        if (remote.empty()) [[likely]] {
            return 0;
        }
        size_t drained = remote.drain([this](void* block) { free(block); });
        remote_drained += drained;
        return drained;
    }

    // The span that holds `ptr`, a block start for a small span and a span
    // start for a large one; terminates on a pointer that is not a live
    // block of this heap.
    Span* span_of_block(const void* ptr) const;

    // Returns blocks of the class's free list to their spans until `keep`
    // are left.
    void flush_class_list(unsigned cls, uint32_t keep);

private:
    [[gnu::noinline]] void free_slow(void* ptr);
    void* allocate_small_slow(unsigned cls);
    void free_to_span(Span* span, void* block);
    void* allocate_aligned_small(size_t size, size_t align);
    void* allocate_large(size_t size, size_t align);

    void release_small_span(Span* span, bool was_full);

    // Takes `npages` pages starting at a multiple of `align` bytes, from the
    // free spans or the wild pages, and charges them. nullptr when a limit is
    // exceeded under the test hook.
    Span* allocate_span(uint32_t npages, size_t align, size_t request);

    void release_span(Span* span);

    Span* find_free(uint32_t npages, int committed) noexcept;
    void insert_free(Span* span) noexcept;
    void remove_free(Span* span) noexcept;
    Span* coalesce(Span* span) noexcept;
    Span* make_span(uint32_t head, uint32_t npages, SpanState state) noexcept;
    void set_free_ends(uint32_t head, uint32_t npages) noexcept;

    bool charge(size_t npages, size_t request);
    void uncharge(size_t npages) noexcept;
    void return_budget() noexcept;

    void ensure_mapped(uint32_t end_page);
    void decommit_excess();
};

inline CpuHeap* heap_of_cpu(uint32_t cpu) noexcept {
    return reinterpret_cast<CpuHeap*>(heaps_layout.base + (static_cast<uintptr_t>(cpu) << heaps_layout.range_shift));
}

// Reports a limit overrun: calls the test hook and returns, or terminates
// with the heaps' statistics.
void report_overrun(testing::OverrunKind kind, int cpu, size_t requested, size_t used, size_t limit);

// Bytes of the process limit not yet charged, taken in one step; false if
// they would exceed it.
bool take_process_budget(size_t bytes) noexcept;
void return_process_budget(size_t bytes) noexcept;


// The calling thread's heap: the one it frees locally into and takes
// local_allocate() from, and the one malloc uses (Routing::MALLOC; null
// otherwise).
//
// The thread-locals have the default TLS model: a program's link relaxes
// their accesses to local-exec, and libmsql.so, which a process loads with
// dlopen (docs/sql-capi-design.md, F1), can have no initial-exec TLS (glibc
// keeps little static TLS for dlopen).
extern constinit thread_local CpuHeap* tls_heap;
extern constinit thread_local CpuHeap* tls_malloc_heap;

// Set while the calling thread reports a limit overrun: the allocations of
// the report itself are not held to the limits.
extern constinit thread_local bool tls_reporting;

inline constexpr uint32_t NO_OWNER = ~uint32_t{};

// The CPU whose range holds `ptr`, or NO_OWNER. `cpus` is read first and
// written last by start_heaps(), so a thread that sees the heaps started
// sees their layout.
inline uint32_t range_owner(const void* ptr) noexcept
{
    uint32_t cpus = std::atomic_ref<uint32_t>(heaps_layout.cpus).load(std::memory_order_acquire);
    uintptr_t owner = (reinterpret_cast<uintptr_t>(ptr) - heaps_layout.base) >> heaps_layout.range_shift;
    return owner < cpus ? static_cast<uint32_t>(owner) : NO_OWNER;
}

// The global heap's path to the system allocator, counted against the
// process limit. With the replacement built in it calls glibc's
// __libc_malloc family, which the replacement does not interpose; without
// it, malloc itself, so that the sanitizers see the calls.
//
// A failure of the system allocator returns nullptr; a limit overrun
// terminates, or returns nullptr under the test hook.
void* system_allocate(size_t size, size_t align, bool zero) noexcept;
void* system_reallocate(void* block, size_t size) noexcept;
void system_free(void* block) noexcept;
size_t system_usable_size(const void* block) noexcept;

}
