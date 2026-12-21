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

// The CPU heaps and the global heap (docs/memory-design.md, step 1). The
// layout of a heap is described in cpu_heap.hpp.

#include "cpu_heap.hpp"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <new>

#include <dlfcn.h>
#include <malloc.h>
#include <sys/mman.h>
#include <unistd.h>

namespace memoria::memory {

namespace detail {
constinit HeapsLayout heaps_layout{};
constinit thread_local CpuHeap* tls_heap = nullptr;
constinit thread_local CpuHeap* tls_malloc_heap = nullptr;
constinit thread_local bool tls_reporting = false;
}

namespace {

using namespace detail;

// Pages made accessible at once, so that the range has few mappings.
constexpr uint32_t MAP_CHUNK_PAGES = 512;

constexpr size_t MIN_RESERVE = size_t{16} << 20;
constexpr size_t MAX_RESERVE = size_t{1} << 43;
constexpr uint32_t MAX_CPUS = 4096;

std::atomic<bool> started{false};
void* mapping = nullptr;
size_t mapping_size = 0;

std::atomic<size_t> process_charged{0};
std::atomic<size_t> cpu_budgets{0};
std::atomic<size_t> process_limit{UNLIMITED};
std::atomic<testing::OverrunHook> overrun_hook{nullptr};

// Set once a thread binds with Routing::MALLOC in a build that replaces
// malloc: from then on blocks of the ranges may be anywhere.
std::atomic<bool> malloc_used_heaps{false};

constinit thread_local int tls_cpu = -1;

constexpr size_t align_up(size_t value, size_t align) noexcept {
    return (value + align - 1) & ~(align - 1);
}

[[noreturn, gnu::cold, gnu::noinline]] void not_in_heap(const void* ptr)
{
    panic("{} is not in a CPU heap", ptr);
}

[[noreturn, gnu::cold, gnu::noinline]] void unbound_allocation()
{
    panic("local allocation on a thread bound to no CPU");
}

[[noreturn, gnu::cold, gnu::noinline]] void invalid_block(const void* ptr, uint32_t cpu, const char* what)
{
    panic("{} is not a live block of the heap of CPU {} ({})", ptr, cpu, what);
}

class GlobalResource final: public std::pmr::memory_resource {
protected:
    void* do_allocate(size_t bytes, size_t alignment) override {
        return global_allocate(bytes, alignment);
    }
    void do_deallocate(void* ptr, size_t, size_t) override {
        global_free(ptr);
    }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }
};

// Never destroyed: blocks of the global heap may be freed by static
// destructors that run after this file's.
union GlobalResourceHolder {
    GlobalResource resource;
    constexpr GlobalResourceHolder(): resource() {}
    ~GlobalResourceHolder() {}
};

constinit GlobalResourceHolder global_resource_holder;

}


namespace detail {

bool take_process_budget(size_t bytes) noexcept
{
    size_t limit = process_limit.load(std::memory_order_relaxed);
    size_t current = process_charged.load(std::memory_order_relaxed);
    do {
        if (current > limit || bytes > limit - current) {
            return false;
        }
    }
    while (!process_charged.compare_exchange_weak(current, current + bytes, std::memory_order_relaxed));
    return true;
}

void return_process_budget(size_t bytes) noexcept {
    process_charged.fetch_sub(bytes, std::memory_order_relaxed);
}

void report_overrun(testing::OverrunKind kind, int cpu, size_t requested, size_t used, size_t limit)
{
    if (auto hook = overrun_hook.load(std::memory_order_acquire)) {
        bool reporting = std::exchange(tls_reporting, true);
        hook(testing::LimitOverrun{kind, cpu, requested, used, limit});
        tls_reporting = reporting;
        return;
    }

    if (tls_reporting) {
        // The report itself ran out: no formatting, no allocation.
        static const char message[] = "out of memory while reporting an out of memory condition\n";
        (void)!::write(2, message, sizeof(message) - 1);
        std::abort();
    }
    tls_reporting = true;

    const char* what = kind == testing::OverrunKind::CPU_LIMIT     ? "the CPU heap's limit" :
                       kind == testing::OverrunKind::PROCESS_LIMIT ? "the process memory limit" :
                                                                     "the CPU heap's reserved range";
    panic("out of memory: an allocation of {} bytes on {} {} exceeds {} ({} of {} bytes used)\n{}",
          requested, cpu >= 0 ? "CPU" : "the global heap", cpu >= 0 ? std::to_string(cpu) : std::string{},
          what, used, limit, format_heap_stats());
}


namespace {

// Takes a heap no thread holds; false if one does.
bool adopt_heap(CpuHeap* heap) noexcept
{
    uint32_t expected = HOLDER_FREE;
    return heap->holder.load(std::memory_order_relaxed) == HOLDER_FREE &&
           heap->holder.compare_exchange_strong(expected, HOLDER_ADOPTED, std::memory_order_seq_cst);
}

// Hands the heap back after a thread held it (bound or adopted), so that no
// block stays queued to a heap nobody holds. After giving the heap up, the
// thread looks at the queue: a block pushed before that is taken (the
// thread takes the heap again and frees it). A pusher looks at the holder
// after its push: a pusher that comes later sees the heap free and takes it
// itself. The fence and the push's sequentially consistent link make one of
// the two see the other. A push that is half done (its pusher was preempted
// between its two exchanges) makes this thread wait for it.
void release_heap(CpuHeap* heap) noexcept
{
    heap->drain_remote();
    while (true) {
        heap->holder.store(HOLDER_FREE, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);

        if (!heap->remote.maybe_pending() || !adopt_heap(heap)) {
            return;     // nothing queued, or the new holder drains
        }
        if (heap->drain_remote() == 0) {
            __builtin_ia32_pause();
        }
    }
}

}


namespace {

// A thread's batches of remote frees (start_remote_batches()), one list per
// CPU, linked through the blocks' first 8 bytes. Lives in the global heap.
struct RemoteBatches {
    struct List {
        void* first;
        uint32_t count;
        bool dirty;         // in `dirty`
    };

    RemoteBatchSender send;
    void* context;
    uint32_t cpus;
    uint32_t listed;        // entries of `dirty` in use
    List* lists;            // [cpus]
    uint32_t* dirty;        // [cpus]: CPUs whose list may not be empty
};

constinit thread_local RemoteBatches* tls_batches = nullptr;   // the default TLS model: cpu_heap.hpp

// Offers one list to the sender; true if it took the list.
bool send_batch(RemoteBatches* batches, uint32_t owner) noexcept
{
    RemoteBatches::List& list = batches->lists[owner];
    CpuHeap* heap = heap_of_cpu(owner);
    // Counted before the send, which may free the batch at once (when the
    // owner's reactor has stopped), so the count of blocks on their way
    // never goes below zero.
    const uint32_t count = list.count;
    heap->batched_sent.fetch_add(count, std::memory_order_relaxed);
    if (batches->send(batches->context, static_cast<int>(owner), list.first)) {
        list.first = nullptr;
        list.count = 0;
        return true;
    }
    heap->batched_sent.fetch_sub(count, std::memory_order_relaxed);
    return false;
}

// Frees a chain of blocks into `heap`, which the caller holds. Returns the
// number of blocks.
uint64_t free_chain(CpuHeap* heap, void* block) noexcept
{
    uint64_t count = 0;
    while (block) {
        void* next = *static_cast<void**>(block);
        heap->free(block);
        block = next;
        count++;
    }
    heap->batched_freed += count;
    heap->remote_batches++;
    return count;
}

}


// The queue path of a remote free, which threads without batches take.
void remote_free_queued(int owner, void* block) noexcept
{
    CpuHeap* heap = heap_of_cpu(static_cast<uint32_t>(owner));

    if (adopt_heap(heap)) {
        heap->free(block);
        heap->remote_adopted++;
        release_heap(heap);
        return;
    }

    heap->remote.push(block);

    // The holder may have left between the check above and the push, after
    // its last drain.
    if (heap->holder.load(std::memory_order_seq_cst) == HOLDER_FREE && adopt_heap(heap)) {
        release_heap(heap);
    }
}


void remote_free(int owner, void* block) noexcept
{
    if (RemoteBatches* batches = tls_batches) [[likely]] {
        RemoteBatches::List& list = batches->lists[owner];
        *static_cast<void**>(block) = list.first;
        list.first = block;
        list.count++;
        if (!list.dirty) {
            list.dirty = true;
            batches->dirty[batches->listed++] = static_cast<uint32_t>(owner);
        }
        // A full batch is offered once; if its ring is full, the next try is
        // at the flush, not on every free. A list sent here stays in `dirty`
        // until the flush, which skips empty lists.
        if (list.count % REMOTE_BATCH == 0) [[unlikely]] {
            (void)send_batch(batches, static_cast<uint32_t>(owner));
        }
        return;
    }
    remote_free_queued(owner, block);
}

}


void start_remote_batches(RemoteBatchSender send, void* context)
{
    if (!tls_heap) {
        panic("start_remote_batches() on a thread bound to no CPU");
    }
    if (tls_batches) {
        panic("start_remote_batches() twice on one thread");
    }
    const uint32_t cpus = heaps_layout.cpus;
    auto* batches = static_cast<RemoteBatches*>(global_allocate(sizeof(RemoteBatches)));
    auto* lists = static_cast<RemoteBatches::List*>(global_allocate(sizeof(RemoteBatches::List) * cpus));
    auto* dirty = static_cast<uint32_t*>(global_allocate(sizeof(uint32_t) * cpus));
    if (!batches || !lists || !dirty) {
        panic("out of memory for the remote free batches");
    }
    for (uint32_t c = 0; c < cpus; c++) {
        lists[c] = {};
    }
    *batches = RemoteBatches{
        .send = send, .context = context, .cpus = cpus, .listed = 0, .lists = lists, .dirty = dirty
    };
    tls_batches = batches;
}

void flush_remote_batches() noexcept
{
    RemoteBatches* batches = tls_batches;
    if (!batches || batches->listed == 0) [[likely]] {
        return;
    }
    uint32_t kept = 0;
    for (uint32_t c = 0; c < batches->listed; c++) {
        uint32_t owner = batches->dirty[c];
        RemoteBatches::List& list = batches->lists[owner];
        if (list.count > 0 && !send_batch(batches, owner)) {
            batches->dirty[kept++] = owner;
        }
        else {
            list.dirty = false;
        }
    }
    batches->listed = kept;
}

void stop_remote_batches() noexcept
{
    RemoteBatches* batches = tls_batches;
    if (!batches) {
        return;
    }
    tls_batches = nullptr;
    for (uint32_t c = 0; c < batches->listed; c++) {
        uint32_t owner = batches->dirty[c];
        void* block = batches->lists[owner].first;
        batches->lists[owner] = {};
        while (block) {
            void* next = *static_cast<void**>(block);
            detail::remote_free_queued(static_cast<int>(owner), block);
            block = next;
        }
    }
    global_free(batches->dirty);
    global_free(batches->lists);
    global_free(batches);
}

void free_remote_batch(void* batch) noexcept
{
    uint32_t owner = range_owner(batch);
    if (owner == NO_OWNER) {
        not_in_heap(batch);
    }
    CpuHeap* heap = heap_of_cpu(owner);

    if (tls_heap == heap) [[likely]] {
        heap->remote_drained += free_chain(heap, batch);
        return;
    }
    if (adopt_heap(heap)) {
        heap->remote_adopted += free_chain(heap, batch);
        release_heap(heap);
        return;
    }

    // Another thread holds the owner's heap: the blocks are queued to it.
    // They leave the batch count first, so that they are counted once.
    uint64_t count = 0;
    for (void* block = batch; block; block = *static_cast<void**>(block)) {
        count++;
    }
    heap->batched_sent.fetch_sub(count, std::memory_order_relaxed);
    while (batch) {
        void* next = *static_cast<void**>(batch);
        detail::remote_free_queued(static_cast<int>(owner), batch);
        batch = next;
    }
}


namespace detail {


void* CpuResource::do_allocate(size_t bytes, size_t alignment)
{
    if (tls_heap != heap_) [[unlikely]] {
        panic("allocation from the resource of CPU {} on a thread bound to CPU {}", heap_->cpu, tls_cpu);
    }
    return heap_->allocate(bytes, alignment);
}

void CpuResource::do_deallocate(void* ptr, size_t, size_t)
{
    if (owner_cpu(ptr) != static_cast<int>(heap_->cpu)) [[unlikely]] {
        panic("block {} freed through the resource of CPU {}, but it belongs to {}", ptr, heap_->cpu, owner_cpu(ptr));
    }
    cpu_free(ptr);
}


CpuHeap::CpuHeap(uint32_t cpu, char* data, uint32_t* page_map, Span* spans, uint32_t pages,
                 size_t limit_pages, size_t decommit_target_pages) noexcept:
    cpu(cpu), data(data), page_map(page_map), spans(spans), pages(pages),
    limit(limit_pages), decommit_target(decommit_target_pages),
    free_spans{}, classes{}, resource(this)
{
    for (unsigned cls = 0; cls < SIZE_CLASSES; cls++) {
        classes[cls].max = class_list_max(cls);
    }
}


void* CpuHeap::allocate(size_t size, size_t align)
{
    if (align <= HEAP_MIN_ALIGN) [[likely]] {
        if (size <= MAX_SMALL_SIZE) [[likely]] {
            return allocate_small(size_class_of(size));
        }
        return allocate_large(size, HEAP_PAGE_SIZE);
    }

    if (!std::has_single_bit(align)) [[unlikely]] {
        panic("alignment {} is not a power of two", align);
    }

    if (size <= MAX_SMALL_SIZE && align <= HEAP_PAGE_SIZE) {
        return allocate_aligned_small(size, align);
    }
    return allocate_large(size, std::max(align, HEAP_PAGE_SIZE));
}


// A class whose size is a multiple of `align` has every block aligned to it,
// as spans start on a page and align <= the page size.
void* CpuHeap::allocate_aligned_small(size_t size, size_t align)
{
    unsigned cls = size_class_of(std::max(size, align));
    while (cls < SIZE_CLASSES && size_class_size(cls) % align != 0) {
        cls++;
    }
    if (cls == SIZE_CLASSES) {
        return allocate_large(size, HEAP_PAGE_SIZE);
    }
    return allocate_small(cls);
}


void* CpuHeap::allocate_small_slow(unsigned cls)
{
    SizeClassState& state = classes[cls];

    // The current span, if any, is full; it waits in no list until a block of
    // it is freed.
    Span* span = state.partial.head;
    if (span) {
        state.partial.remove(span);
        span->list = SpanList::NONE;
    }
    else {
        const SizeClassInfo& info = size_class_info(cls);
        span = allocate_span(info.pages, HEAP_PAGE_SIZE, info.size);
        if (!span) {
            return nullptr;
        }

        uint32_t head = head_of(span);
        span->state      = SpanState::SMALL;
        span->size_class = static_cast<uint8_t>(cls);
        span->block_size = info.size;
        span->capacity   = info.blocks;
        span->used       = 0;
        span->free       = nullptr;
        span->bump       = page_addr(head);
        span->end        = span->bump + static_cast<size_t>(info.blocks) * info.size;

        for (uint32_t page = head; page < head + info.pages; page++) {
            page_map[page] = head;
        }

        MEMORIA_HEAP_POISON(span->bump, static_cast<size_t>(info.pages) << HEAP_PAGE_SHIFT);

        small_spans++;
        small_pages += info.pages;
        state.spans++;
    }

    state.current = span;
    return allocate_small(cls);
}


void* CpuHeap::allocate_large(size_t size, size_t align)
{
    // A zero-byte request with a large alignment still takes a page.
    size_t npages = std::max<size_t>((size >> HEAP_PAGE_SHIFT) + ((size & (HEAP_PAGE_SIZE - 1)) != 0), 1);
    if (npages > pages) [[unlikely]] {
        report_overrun(testing::OverrunKind::RESERVE, static_cast<int>(cpu), size,
                       static_cast<size_t>(wild) << HEAP_PAGE_SHIFT, static_cast<size_t>(pages) << HEAP_PAGE_SHIFT);
        return nullptr;
    }

    Span* span = allocate_span(static_cast<uint32_t>(npages), align, size);
    if (!span) {
        return nullptr;
    }

    large_spans++;
    large_pages += npages;

    char* addr = page_addr(head_of(span));
    MEMORIA_HEAP_UNPOISON(addr, npages << HEAP_PAGE_SHIFT);
    return addr;
}


Span* CpuHeap::span_of_block(const void* ptr) const
{
    const char* block = static_cast<const char*>(ptr);
    if (block < data) [[unlikely]] {
        invalid_block(ptr, cpu, "in the heap's metadata");
    }

    uint32_t page = page_of(block);
    if (page >= wild) [[unlikely]] {
        invalid_block(ptr, cpu, "past the pages in use");
    }

    uint32_t head = page_map[page];
    Span* span = &spans[head];

    if (span->state == SpanState::SMALL && head <= page && page < head + span->npages) [[likely]] {
        // A block starts at a multiple of the class size from the span's
        // start; the division is a multiplication by the class's reciprocal.
        uint32_t offset = static_cast<uint32_t>(block - page_addr(head));
        uint32_t index  = static_cast<uint32_t>((static_cast<uint64_t>(offset) * size_class_info(span->size_class).reciprocal) >> 32);
        if (index * span->block_size != offset || block >= span->bump) [[unlikely]] {
            invalid_block(ptr, cpu, "not at a block of its span");
        }
        return span;
    }

    if (span->state == SpanState::LARGE && head == page && block == page_addr(head)) {
        return span;
    }

    invalid_block(ptr, cpu, span->state == SpanState::FREE ? "in a free span" : "not at the start of a block");
}


// A large block, or a pointer that the fast path of free() did not take.
void CpuHeap::free_slow(void* ptr)
{
    Span* span = span_of_block(ptr);

    if (span->state == SpanState::SMALL) {
        // span_of_block() found a block, so the fast path saw it at the head
        // of its class's free list.
        invalid_block(ptr, cpu, "freed twice");
    }

    large_spans--;
    large_pages -= span->npages;
    MEMORIA_HEAP_POISON(ptr, static_cast<size_t>(span->npages) << HEAP_PAGE_SHIFT);
    release_span(span);
}


size_t CpuHeap::usable_size(const void* ptr) const
{
    Span* span = span_of_block(ptr);
    return span->state == SpanState::SMALL ? span->block_size
                                           : static_cast<size_t>(span->npages) << HEAP_PAGE_SHIFT;
}


void CpuHeap::flush_class_list(unsigned cls, uint32_t keep)
{
    SizeClassState& state = classes[cls];
    while (state.count > keep) {
        void* block = state.free;
        MEMORIA_HEAP_UNPOISON(block, sizeof(void*));
        state.free = *static_cast<void**>(block);
        state.count--;
        free_to_span(&spans[page_map[page_of(block)]], block);
    }
}


void CpuHeap::free_to_span(Span* span, void* block)
{
    bool was_full = span->exhausted();
    *static_cast<void**>(block) = span->free;
    span->free = block;
    MEMORIA_HEAP_POISON(block, span->block_size);
    span->used--;
    if (span->used == 0 || was_full) [[unlikely]] {
        release_small_span(span, was_full);
    }
}


void CpuHeap::release_small_span(Span* span, bool was_full)
{
    SizeClassState& state = classes[span->size_class];
    if (span == state.current) {
        return;
    }

    if (span->used == 0) {
        if (!was_full) {
            state.partial.remove(span);
        }
        span->list = SpanList::NONE;
        state.spans--;
        small_spans--;
        small_pages -= span->npages;
        release_span(span);
    }
    else {
        state.partial.push(span);
        span->list = SpanList::PARTIAL;
    }
}


Span* CpuHeap::make_span(uint32_t head, uint32_t npages, SpanState state) noexcept
{
    Span* span = &spans[head];
    *span = Span{};
    span->npages = npages;
    span->state  = state;
    return span;
}


void CpuHeap::set_free_ends(uint32_t head, uint32_t npages) noexcept
{
    page_map[head] = head;
    page_map[head + npages - 1] = head;
}


Span* CpuHeap::allocate_span(uint32_t npages, size_t align, size_t request)
{
    const uint64_t align_pages = align >> HEAP_PAGE_SHIFT;
    const uint64_t need = npages + align_pages - 1;

    if (need <= pages) {
        for (int committed = 1; committed >= 0; committed--) {
            Span* found = find_free(static_cast<uint32_t>(need), committed);
            if (!found) {
                continue;
            }

            uint32_t head = head_of(found);
            uint32_t end  = head + found->npages;

            // Take the piece from the end, so that the rest keeps its head
            // and only the piece's page map entries change.
            uint32_t pos;
            if (align_pages == 1) {
                pos = end - npages;
            }
            else {
                uintptr_t addr = reinterpret_cast<uintptr_t>(page_addr(head));
                pos = page_of(reinterpret_cast<const void*>(align_up(addr, align)));
            }

            if (!charge(committed ? 0 : npages, request)) {
                return nullptr;
            }

            remove_free(found);

            if (pos > head) {
                found->npages = pos - head;
                set_free_ends(head, pos - head);
                insert_free(found);
            }

            if (pos + npages < end) {
                Span* tail = make_span(pos + npages, end - pos - npages, SpanState::FREE);
                tail->committed = static_cast<uint8_t>(committed);
                set_free_ends(pos + npages, end - pos - npages);
                insert_free(tail);
            }

            Span* span = make_span(pos, npages, SpanState::LARGE);
            set_free_ends(pos, npages);
            return span;
        }
    }

    uintptr_t wild_addr = reinterpret_cast<uintptr_t>(page_addr(wild));
    uint64_t pos = (align_up(wild_addr, align) - reinterpret_cast<uintptr_t>(data)) >> HEAP_PAGE_SHIFT;
    if (pos + npages > pages) {
        report_overrun(testing::OverrunKind::RESERVE, static_cast<int>(cpu), request,
                       static_cast<size_t>(wild) << HEAP_PAGE_SHIFT, static_cast<size_t>(pages) << HEAP_PAGE_SHIFT);
        return nullptr;
    }

    if (!charge(npages, request)) {
        return nullptr;
    }

    ensure_mapped(static_cast<uint32_t>(pos + npages));

    uint32_t old_wild = wild;
    wild = static_cast<uint32_t>(pos + npages);

    Span* span = make_span(static_cast<uint32_t>(pos), npages, SpanState::LARGE);
    set_free_ends(static_cast<uint32_t>(pos), npages);

    if (pos > old_wild) {
        // The pages skipped for the alignment: free, never touched.
        Span* gap = make_span(old_wild, static_cast<uint32_t>(pos - old_wild), SpanState::FREE);
        gap->committed = 0;
        set_free_ends(old_wild, gap->npages);
        insert_free(coalesce(gap));
    }

    return span;
}


void CpuHeap::release_span(Span* span)
{
    span->state = SpanState::FREE;
    span->committed = 1;
    span->list = SpanList::NONE;
    insert_free(coalesce(span));

    if (free_spans[1].pages > decommit_target) [[unlikely]] {
        decommit_excess();
    }
}


Span* CpuHeap::coalesce(Span* span) noexcept
{
    uint32_t head = head_of(span);

    if (head > 0) {
        uint32_t left_head = page_map[head - 1];
        if (left_head < head) {
            Span* left = &spans[left_head];
            if (left->state == SpanState::FREE && left->committed == span->committed &&
                left_head + left->npages == head)
            {
                remove_free(left);
                left->npages += span->npages;
                span->state = SpanState::NONE;
                span = left;
                head = left_head;
            }
        }
    }

    uint32_t right_head = head + span->npages;
    if (right_head < wild) {
        Span* right = &spans[right_head];
        if (right->state == SpanState::FREE && right->committed == span->committed) {
            remove_free(right);
            span->npages += right->npages;
            right->state = SpanState::NONE;
        }
    }

    set_free_ends(head, span->npages);
    return span;
}


void CpuHeap::insert_free(Span* span) noexcept
{
    FreeSpans& set = free_spans[span->committed];
    span->list = SpanList::FREE;
    if (span->npages <= MAX_EXACT_PAGES) {
        set.exact[span->npages].push(span);
        set.nonempty[span->npages >> 6] |= uint64_t{1} << (span->npages & 63);
    }
    else {
        set.big.push(span);
    }
    set.pages += span->npages;
    set.spans++;
}


void CpuHeap::remove_free(Span* span) noexcept
{
    FreeSpans& set = free_spans[span->committed];
    if (span->npages <= MAX_EXACT_PAGES) {
        SpanQueue& queue = set.exact[span->npages];
        queue.remove(span);
        if (!queue.head) {
            set.nonempty[span->npages >> 6] &= ~(uint64_t{1} << (span->npages & 63));
        }
    }
    else {
        set.big.remove(span);
    }
    span->list = SpanList::NONE;
    set.pages -= span->npages;
    set.spans--;
}


Span* CpuHeap::find_free(uint32_t npages, int committed) noexcept
{
    FreeSpans& set = free_spans[committed];
    if (set.spans == 0) {
        return nullptr;
    }

    if (npages <= MAX_EXACT_PAGES) {
        uint32_t word = npages >> 6;
        uint64_t bits = set.nonempty[word] & (~uint64_t{0} << (npages & 63));
        while (true) {
            if (bits) {
                return set.exact[word * 64 + std::countr_zero(bits)].head;
            }
            if (++word == std::size(set.nonempty)) {
                break;
            }
            bits = set.nonempty[word];
        }
    }

    // Best fit among the big spans.
    Span* best = nullptr;
    for (Span* span = set.big.head; span; span = span->next) {
        if (span->npages >= npages && (!best || span->npages < best->npages)) {
            best = span;
            if (span->npages == npages) {
                break;
            }
        }
    }
    return best;
}


bool CpuHeap::charge(size_t npages, size_t request)
{
    if (npages == 0) {
        return true;
    }

    if (committed + npages > limit && !tls_reporting) [[unlikely]] {
        report_overrun(testing::OverrunKind::CPU_LIMIT, static_cast<int>(cpu), request,
                       committed << HEAP_PAGE_SHIFT, limit << HEAP_PAGE_SHIFT);
        return false;
    }

    size_t needed = (committed + npages) << HEAP_PAGE_SHIFT;
    if (needed > budget) {
        size_t want = needed - budget;
        size_t room = (limit << HEAP_PAGE_SHIFT) - std::min(budget, limit << HEAP_PAGE_SHIFT);
        size_t batch = std::min(std::max(want, heaps_layout.budget_batch), std::max(room, want));
        if (tls_reporting) [[unlikely]] {
            // The overrun report's own memory: charged, not checked.
            process_charged.fetch_add(want, std::memory_order_relaxed);
            batch = want;
        }
        else if (!take_process_budget(batch)) {
            if (batch == want || !take_process_budget(want)) {
                report_overrun(testing::OverrunKind::PROCESS_LIMIT, static_cast<int>(cpu), request,
                               process_charged.load(std::memory_order_relaxed),
                               process_limit.load(std::memory_order_relaxed));
                return false;
            }
            batch = want;
        }
        budget += batch;
        cpu_budgets.fetch_add(batch, std::memory_order_relaxed);
    }

    committed += npages;
    high_water = std::max(high_water, committed);
    return true;
}


void CpuHeap::uncharge(size_t npages) noexcept
{
    committed -= npages;
    return_budget();
}


// Keeps at most two batches of unused budget.
void CpuHeap::return_budget() noexcept
{
    size_t batch = heaps_layout.budget_batch;
    size_t spare = budget - (committed << HEAP_PAGE_SHIFT);
    if (spare > 2 * batch) {
        size_t give = spare - batch;
        budget -= give;
        cpu_budgets.fetch_sub(give, std::memory_order_relaxed);
        return_process_budget(give);
    }
}


void CpuHeap::ensure_mapped(uint32_t end_page)
{
    if (end_page <= mapped) {
        return;
    }

    uint64_t target = std::max<uint64_t>(end_page, static_cast<uint64_t>(mapped) + MAP_CHUNK_PAGES);
    target = std::min<uint64_t>(align_up(target, MAP_CHUNK_PAGES), pages);

    char* from = page_addr(mapped);
    size_t bytes = (target - mapped) << HEAP_PAGE_SHIFT;
    if (::mprotect(from, bytes, PROT_READ | PROT_WRITE) != 0) {
        int err = errno;
        panic("out of memory: can't map {} bytes of the heap of CPU {}: {}\n{}",
              bytes, cpu, std::strerror(err), format_heap_stats());
    }
    mapped = static_cast<uint32_t>(target);
}


// Returns the largest committed free spans to the kernel until no more than
// the target is left.
void CpuHeap::decommit_excess()
{
    FreeSpans& set = free_spans[1];
    while (set.pages > decommit_target && set.spans > 0) {
        Span* span = nullptr;
        for (Span* s = set.big.head; s; s = s->next) {
            if (!span || s->npages > span->npages) {
                span = s;
            }
        }
        if (!span) {
            for (size_t word = std::size(set.nonempty); word-- > 0;) {
                if (set.nonempty[word]) {
                    span = set.exact[word * 64 + 63 - std::countl_zero(set.nonempty[word])].head;
                    break;
                }
            }
        }

        remove_free(span);

        char* addr = page_addr(head_of(span));
        size_t bytes = static_cast<size_t>(span->npages) << HEAP_PAGE_SHIFT;
        if (::madvise(addr, bytes, MADV_DONTNEED) != 0) {
            int err = errno;
            panic("madvise(MADV_DONTNEED) of {} bytes at {} in the heap of CPU {} failed: {}",
                  bytes, static_cast<void*>(addr), cpu, std::strerror(err));
        }

        decommits++;
        decommitted_pages += span->npages;
        uncharge(span->npages);

        span->committed = 0;
        insert_free(coalesce(span));
    }
}

}


void start_heaps(const HeapConfig& config)
{
    if (started.load(std::memory_order_acquire)) {
        panic("the CPU heaps are already started");
    }
    if (config.cpus == 0 || config.cpus > MAX_CPUS) {
        panic("can't start {} CPU heaps (1 to {})", config.cpus, MAX_CPUS);
    }
    if (config.reserve_per_cpu > MAX_RESERVE) {
        panic("the reserve per CPU, {} bytes, is larger than {}", config.reserve_per_cpu, MAX_RESERVE);
    }

    const size_t range = std::bit_ceil(std::max(config.reserve_per_cpu, MIN_RESERVE));
    const size_t total = range * config.cpus;

    void* addr = ::mmap(nullptr, total + range, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (addr == MAP_FAILED) {
        int err = errno;
        panic("can't reserve {} bytes of address space for {} CPU heaps: {}", total, config.cpus, std::strerror(err));
    }

    // Ranges start on a multiple of their size; the slack around goes back.
    uintptr_t start = reinterpret_cast<uintptr_t>(addr);
    uintptr_t base  = align_up(start, range);
    if (base > start) {
        ::munmap(addr, base - start);
    }
    if (start + total + range > base + total) {
        ::munmap(reinterpret_cast<void*>(base + total), start + range - base);
    }

    const size_t header = align_up(sizeof(CpuHeap), HEAP_PAGE_SIZE);
    const size_t npages = (range - header - 2 * HEAP_PAGE_SIZE) / (HEAP_PAGE_SIZE + sizeof(uint32_t) + sizeof(Span));
    const size_t page_map_offset = header;
    const size_t spans_offset = align_up(page_map_offset + npages * sizeof(uint32_t), alignof(Span));
    const size_t data_offset = align_up(spans_offset + npages * sizeof(Span), HEAP_PAGE_SIZE);

    if (data_offset + npages * HEAP_PAGE_SIZE > range) {
        panic("CPU heap layout of a {} byte range does not fit", range);
    }

    size_t limit_bytes;
    if (config.limit_per_cpu) {
        limit_bytes = config.limit_per_cpu;
    }
    else if (config.process_limit == UNLIMITED) {
        limit_bytes = npages * HEAP_PAGE_SIZE;
    }
    else {
        size_t share = config.global_share == UNLIMITED ? config.process_limit / 8 : config.global_share;
        limit_bytes = (config.process_limit - std::min(share, config.process_limit)) / config.cpus;
    }
    const size_t limit_pages = std::min(limit_bytes >> HEAP_PAGE_SHIFT, npages);
    const size_t decommit_pages = config.decommit_target >> HEAP_PAGE_SHIFT;

    for (uint32_t cpu = 0; cpu < config.cpus; cpu++) {
        char* range_start = reinterpret_cast<char*>(base + cpu * range);
        if (::mprotect(range_start, data_offset, PROT_READ | PROT_WRITE) != 0) {
            int err = errno;
            panic("can't map the metadata of the heap of CPU {}: {}", cpu, std::strerror(err));
        }
        ::new (range_start) CpuHeap(
            cpu,
            range_start + data_offset,
            reinterpret_cast<uint32_t*>(range_start + page_map_offset),
            reinterpret_cast<Span*>(range_start + spans_offset),
            static_cast<uint32_t>(npages),
            limit_pages,
            decommit_pages
        );
    }

    mapping = reinterpret_cast<void*>(base);
    mapping_size = total;

    // `cpus` goes last: a thread that reads it non-zero (range_owner())
    // reads the rest of the layout too.
    heaps_layout.base = base;
    heaps_layout.range_size = range;
    heaps_layout.range_shift = static_cast<uint32_t>(std::countr_zero(range));
    heaps_layout.data_offset = data_offset;
    heaps_layout.pages = static_cast<uint32_t>(npages);
    heaps_layout.budget_batch = std::max(config.budget_batch, HEAP_PAGE_SIZE);
    std::atomic_ref<uint32_t>(heaps_layout.cpus).store(config.cpus, std::memory_order_release);

    process_limit.store(config.process_limit, std::memory_order_relaxed);
    started.store(true, std::memory_order_release);
}


void stop_heaps()
{
    if (!started.load(std::memory_order_acquire)) {
        panic("the CPU heaps are not started");
    }
    if (malloc_used_heaps.load(std::memory_order_acquire)) {
        panic("can't stop the CPU heaps: malloc has used them, so their ranges stay mapped until the process exits");
    }

    bind_thread(-1);

    for (uint32_t cpu = 0; cpu < heaps_layout.cpus; cpu++) {
        CpuHeap* heap = heap_of_cpu(cpu);
        if (heap->holder.load(std::memory_order_seq_cst) != HOLDER_FREE) {
            panic("can't stop the CPU heaps: a thread is still bound to CPU {}", cpu);
        }
    }

    for (uint32_t cpu = 0; cpu < heaps_layout.cpus; cpu++) {
        CpuHeap* heap = heap_of_cpu(cpu);
        cpu_budgets.fetch_sub(heap->budget, std::memory_order_relaxed);
        return_process_budget(heap->budget);
        heap->~CpuHeap();
    }

    started.store(false, std::memory_order_release);
    std::atomic_ref<uint32_t>(heaps_layout.cpus).store(0, std::memory_order_release);
    heaps_layout = HeapsLayout{};
    process_limit.store(UNLIMITED, std::memory_order_relaxed);

    ::munmap(mapping, mapping_size);
    mapping = nullptr;
    mapping_size = 0;
}


bool heaps_started() noexcept {
    return started.load(std::memory_order_acquire);
}

uint32_t heap_cpus() noexcept {
    return heaps_layout.cpus;
}

bool malloc_replaced() noexcept {
    return MEMORIA_REPLACE_MALLOC != 0;
}


void bind_thread(int cpu, Routing routing)
{
    if (cpu >= 0 && cpu == tls_cpu) {
        tls_malloc_heap = routing == Routing::MALLOC ? tls_heap : nullptr;
        if (routing == Routing::MALLOC && MEMORIA_REPLACE_MALLOC) {
            malloc_used_heaps.store(true, std::memory_order_release);
        }
        return;
    }

    if (CpuHeap* heap = tls_heap) {
        tls_heap = nullptr;
        tls_malloc_heap = nullptr;
        tls_cpu = -1;
        release_heap(heap);
    }

    if (cpu < 0) {
        return;
    }

    if (!heaps_started() || static_cast<uint32_t>(cpu) >= heaps_layout.cpus) {
        panic("can't bind a thread to CPU {}: there are {} CPU heaps", cpu, heaps_layout.cpus);
    }

    CpuHeap* heap = heap_of_cpu(static_cast<uint32_t>(cpu));
    while (true) {
        uint32_t expected = HOLDER_FREE;
        if (heap->holder.compare_exchange_strong(expected, HOLDER_BOUND, std::memory_order_seq_cst)) {
            break;
        }
        if (expected != HOLDER_ADOPTED) {
            panic("can't bind a thread to CPU {}: another thread is bound to it", cpu);
        }
        // Another thread frees a few blocks into the heap; it is quick.
        __builtin_ia32_pause();
    }

    if (routing == Routing::MALLOC && MEMORIA_REPLACE_MALLOC) {
        malloc_used_heaps.store(true, std::memory_order_release);
    }

    tls_heap = heap;
    tls_malloc_heap = routing == Routing::MALLOC ? heap : nullptr;
    tls_cpu = cpu;

    heap->drain_remote();
}

int current_cpu() noexcept {
    return tls_cpu;
}

Routing current_routing() noexcept {
    return tls_malloc_heap ? Routing::MALLOC : Routing::EXPLICIT;
}

void drain_remote_frees()
{
    if (CpuHeap* heap = tls_heap) {
        heap->drain_remote();
    }
}


int owner_cpu(const void* ptr) noexcept
{
    uint32_t owner = range_owner(ptr);
    return owner == NO_OWNER ? -1 : static_cast<int>(owner);
}


void* cpu_allocate(int cpu, size_t size, size_t align)
{
    if (cpu != tls_cpu) [[unlikely]] {
        panic("allocation on the heap of CPU {} from a thread bound to {}", cpu, tls_cpu);
    }
    return tls_heap->allocate(size, align);
}


void* local_allocate(size_t size)
{
    CpuHeap* heap = tls_heap;
    if (!heap) [[unlikely]] {
        unbound_allocation();
    }
    if (size <= MAX_SMALL_SIZE) [[likely]] {
        return heap->allocate_small(size_class_of(size));
    }
    return heap->allocate(size, HEAP_MIN_ALIGN);
}


void* local_allocate(size_t size, size_t align)
{
    CpuHeap* heap = tls_heap;
    if (!heap) [[unlikely]] {
        unbound_allocation();
    }
    return heap->allocate(size, align);
}


void cpu_free(void* block)
{
    uintptr_t offset = reinterpret_cast<uintptr_t>(block) - heaps_layout.base;
    uintptr_t owner = offset >> heaps_layout.range_shift;

    CpuHeap* heap = tls_heap;
    if (heap && heap->cpu == owner) [[likely]] {
        heap->free(block);
        return;
    }

    if (!block) {
        return;
    }
    if (range_owner(block) == NO_OWNER) {
        not_in_heap(block);
    }
    detail::remote_free(static_cast<int>(owner), block);
}


size_t usable_size(const void* block)
{
    uint32_t owner = range_owner(block);
    if (owner == NO_OWNER) {
        not_in_heap(block);
    }
    return heap_of_cpu(owner)->usable_size(block);
}


std::pmr::memory_resource* cpu_resource(int cpu)
{
    if (!heaps_started() || cpu < 0 || static_cast<uint32_t>(cpu) >= heaps_layout.cpus) {
        panic("there is no heap of CPU {} ({} CPU heaps)", cpu, heaps_layout.cpus);
    }
    return &heap_of_cpu(static_cast<uint32_t>(cpu))->resource;
}


std::pmr::memory_resource* local_resource() noexcept
{
    if (CpuHeap* heap = tls_heap) {
        return &heap->resource;
    }
    return global_resource();
}


std::pmr::memory_resource* global_resource() noexcept {
    return &global_resource_holder.resource;
}


// The system allocator. With the replacement built in, malloc is ours, so
// the global heap calls glibc's own entry points, which glibc exports for
// allocators that wrap it. glibc exports no such entry point for
// malloc_usable_size(); the usable size is read from the chunk header, as
// glibc's malloc_usable_size() does it (a test compares the two).
#if MEMORIA_REPLACE_MALLOC

extern "C" {
void* __libc_malloc(size_t size);
void* __libc_calloc(size_t count, size_t size);
void* __libc_realloc(void* block, size_t size);
void* __libc_memalign(size_t align, size_t size);
void  __libc_free(void* block);
}

namespace {

void* libc_malloc(size_t size) noexcept { return __libc_malloc(size); }
void* libc_calloc(size_t size) noexcept { return __libc_calloc(1, size); }
void* libc_realloc(void* block, size_t size) noexcept { return __libc_realloc(block, size); }
void* libc_memalign(size_t align, size_t size) noexcept { return __libc_memalign(align, size); }
void  libc_free(void* block) noexcept { __libc_free(block); }

// What the global heap charges for a block: the size of glibc's chunk, from
// its header (the word before the block, flags in the low 3 bits). It does
// not change while the block lives, so charge and refund agree, and reading
// it allocates nothing, so it works from the first allocation of the process
// on.
size_t libc_charge(const void* block) noexcept {
    return static_cast<const size_t*>(block)[-1] & ~size_t{7};
}

// glibc's own malloc_usable_size(), past ours. It is looked up on first use,
// which is never during the process's startup: the replacement asks for it
// only in malloc_usable_size() and realloc() of a glibc block on a CPU
// thread.
size_t libc_usable_size(const void* block) noexcept
{
    using Fn = size_t (*)(void*);
    static std::atomic<Fn> function{nullptr};
    Fn fn = function.load(std::memory_order_acquire);
    if (!fn) [[unlikely]] {
        fn = reinterpret_cast<Fn>(::dlvsym(RTLD_NEXT, "malloc_usable_size", "GLIBC_2.2.5"));
        if (!fn) {
            panic("can't find glibc's malloc_usable_size: {}", ::dlerror());
        }
        function.store(fn, std::memory_order_release);
    }
    return fn(const_cast<void*>(block));
}

}

#else

namespace {

void* libc_malloc(size_t size) noexcept { return ::malloc(size); }
void* libc_calloc(size_t size) noexcept { return ::calloc(1, size); }
void* libc_realloc(void* block, size_t size) noexcept { return ::realloc(block, size); }
void* libc_memalign(size_t align, size_t size) noexcept {
    void* ptr = nullptr;
    return ::posix_memalign(&ptr, align, size) == 0 ? ptr : nullptr;
}
void  libc_free(void* block) noexcept { ::free(block); }
size_t libc_usable_size(const void* block) noexcept { return ::malloc_usable_size(const_cast<void*>(block)); }
size_t libc_charge(const void* block) noexcept { return libc_usable_size(block); }

}

#endif


namespace detail {

namespace {

// Charges `bytes` of the global heap; false (after the report) if that
// exceeds the process limit.
bool charge_global(size_t bytes, size_t request) noexcept
{
    size_t before = process_charged.fetch_add(bytes, std::memory_order_relaxed);
    size_t limit = process_limit.load(std::memory_order_relaxed);
    if (before + bytes > limit && limit != UNLIMITED && !tls_reporting) [[unlikely]] {
        process_charged.fetch_sub(bytes, std::memory_order_relaxed);
        report_overrun(testing::OverrunKind::PROCESS_LIMIT, -1, request, before, limit);
        return false;
    }
    return true;
}

}

void* system_allocate(size_t size, size_t align, bool zero) noexcept
{
    void* ptr;
    if (align <= HEAP_MIN_ALIGN) {
        ptr = zero ? libc_calloc(size) : libc_malloc(size);
    }
    else {
        ptr = libc_memalign(align, size);
        if (ptr && zero) {
            std::memset(ptr, 0, size);
        }
    }
    if (!ptr) [[unlikely]] {
        return nullptr;
    }

    if (!charge_global(libc_charge(ptr), size)) [[unlikely]] {
        libc_free(ptr);
        return nullptr;
    }
    return ptr;
}


void* system_reallocate(void* block, size_t size) noexcept
{
    const size_t old = libc_charge(block);
    if (size > old && !charge_global(size - old, size)) [[unlikely]] {
        return nullptr;     // the test hook; the block stays as it is
    }
    const size_t charged = std::max(size, old);

    void* ptr = libc_realloc(block, size);
    if (!ptr) [[unlikely]] {
        process_charged.fetch_sub(charged - old, std::memory_order_relaxed);
        return nullptr;
    }

    // `charged` is held; the new block is charged its own chunk size.
    size_t now = libc_charge(ptr);
    if (now > charged) {
        process_charged.fetch_add(now - charged, std::memory_order_relaxed);
    }
    else {
        process_charged.fetch_sub(charged - now, std::memory_order_relaxed);
    }
    return ptr;
}


void system_free(void* block) noexcept
{
    if (block) {
        process_charged.fetch_sub(libc_charge(block), std::memory_order_relaxed);
        libc_free(block);
    }
}


size_t system_usable_size(const void* block) noexcept {
    return libc_usable_size(block);
}

}


void* global_allocate(size_t size, size_t align)
{
    void* ptr = system_allocate(size ? size : 1, align, false);
    if (!ptr) [[unlikely]] {
        if (overrun_hook.load(std::memory_order_acquire)) {
            return nullptr;
        }
        panic("out of memory: the system allocator failed {} bytes\n{}", size, format_heap_stats());
    }
    return ptr;
}


void global_free(void* block) noexcept
{
    system_free(block);
}

ProcessHeapStats process_heap_stats() noexcept
{
    ProcessHeapStats stats;
    stats.cpus = heaps_layout.cpus;
    stats.process_limit = process_limit.load(std::memory_order_relaxed);
    stats.process_charged = process_charged.load(std::memory_order_relaxed);
    stats.cpu_budgets = cpu_budgets.load(std::memory_order_relaxed);
    stats.global_bytes = stats.process_charged > stats.cpu_budgets ? stats.process_charged - stats.cpu_budgets : 0;
    return stats;
}


namespace testing {

OverrunHook set_overrun_hook(OverrunHook hook) noexcept {
    return overrun_hook.exchange(hook, std::memory_order_acq_rel);
}

}

}
