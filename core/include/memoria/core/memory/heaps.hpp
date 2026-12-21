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

// The per-CPU heaps and the global heap (docs/memory-design.md).
//
// start_heaps() reserves one contiguous range of address space per CPU. A
// thread binds itself to a CPU with bind_thread(); its allocations from
// local_resource() (or local_allocate()) then come from that CPU's heap with
// no locks and no atomics. Any address inside a range belongs to the range's
// CPU, so a free needs no header and no size.
//
// With the malloc replacement built in (malloc_replaced()), a thread bound
// with Routing::MALLOC also gets malloc, operator new and the rest of the C
// allocator from its CPU's heap; the reactors bind their threads so. Other
// threads allocate from the global heap. free() and operator delete look at
// the address and take any block, from either heap or from before the heaps
// started.
//
// A block of a CPU heap may be freed on any thread. On the thread bound to
// its CPU the free is local; elsewhere it is a remote free: the block is
// queued to its owner, which frees it at its next drain_remote_frees() (each
// reactor event loop iteration) or when its thread unbinds. When no thread is
// bound to the owner, the freeing thread takes the owner's heap for a moment
// and frees the block itself. A thread that started remote batches (the
// reactors) sends such blocks to their owners in batches instead (below).
//
// The global heap is the system allocator, counted: global_resource(),
// global_allocate(), global_new<T>(). Its blocks may be freed on any thread.
//
// Exceeding a limit terminates with the heaps' statistics in the message, as
// running out of memory does (docs/error-model.md). Allocation never returns
// an error.
//
//   memory::start_heaps({.cpus = 4});
//   memory::CpuBinding binding(2);                 // this thread is CPU 2
//   std::pmr::vector<int> v(memory::local_resource());

#include <memoria/core/error.hpp>
#include <memoria/core/memory/heap_size_classes.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <new>
#include <string>
#include <utility>

namespace memoria::memory {

inline constexpr size_t UNLIMITED = ~size_t{};

struct HeapConfig {
    // The number of CPU heaps.
    uint32_t cpus{1};

    // Address space reserved per CPU; rounded up to a power of two. It holds
    // the heap's metadata (about 1.6% of it) and its pages.
    size_t reserve_per_cpu{size_t{64} << 30};

    // The most a CPU heap may commit. 0: the process limit, less
    // global_share, divided by `cpus`; with no process limit, the reserve.
    size_t limit_per_cpu{0};

    // The most the CPU heaps and the global heap may hold together.
    size_t process_limit{UNLIMITED};

    // The part of the process limit kept for the global heap when
    // limit_per_cpu is derived. UNLIMITED: an eighth of the process limit.
    size_t global_share{UNLIMITED};

    // A CPU heap returns free pages to the kernel (MADV_DONTNEED) while it
    // has more free committed pages than this.
    size_t decommit_target{size_t{64} << 20};

    // A CPU heap takes its share of the process limit in batches of this
    // size, so that committing pages rarely touches the shared counter.
    size_t budget_batch{size_t{4} << 20};
};

// Reserves the ranges and sets up the heaps. Terminates if the heaps are
// already started, the configuration is invalid or the reservation fails.
void start_heaps(const HeapConfig& config);

// Unmaps the ranges. For tests and tools: blocks of the CPU heaps become
// invalid, and no thread may be bound to a CPU. Terminates if malloc has
// used the heaps (a thread was bound with Routing::MALLOC while the
// replacement is built in): blocks of the ranges may then be anywhere, and
// the ranges stay mapped until the process exits.
void stop_heaps();

bool heaps_started() noexcept;

// The number of CPU heaps; 0 before start_heaps().
uint32_t heap_cpus() noexcept;

// True if this build replaces malloc and operator new (the CMake option
// MEMORIA_REPLACE_MALLOC; off under the sanitizers).
bool malloc_replaced() noexcept;


// What a bound thread takes from its CPU's heap.
enum class Routing: uint8_t {
    // local_allocate(), local_resource() and cpu_allocate() only; malloc and
    // operator new stay on the global heap. Tests and tools that start and
    // stop the heaps bind so.
    EXPLICIT,
    // malloc and operator new too, when the replacement is built in. The
    // reactors bind their threads so.
    MALLOC,
};

// Binds the calling thread to the heap of `cpu`: the thread's local
// allocations come from it, and the thread frees its blocks locally. At most
// one thread is bound to a CPU at a time. A thread may move to another CPU
// (tests drive several heaps from one thread); -1 unbinds it. Binding and
// unbinding free what other threads have queued to the heap.
void bind_thread(int cpu, Routing routing = Routing::EXPLICIT);

// The CPU the calling thread is bound to, or -1.
int current_cpu() noexcept;

// The calling thread's routing; EXPLICIT on a thread bound to no CPU.
Routing current_routing() noexcept;

class CpuBinding {
    int previous_;
    Routing previous_routing_;
public:
    explicit CpuBinding(int cpu, Routing routing = Routing::EXPLICIT):
        previous_(current_cpu()), previous_routing_(current_routing())
    {
        bind_thread(cpu, routing);
    }
    ~CpuBinding() {
        bind_thread(previous_, previous_routing_);
    }
    CpuBinding(const CpuBinding&) = delete;
    CpuBinding& operator=(const CpuBinding&) = delete;
};

// Frees the blocks other threads have queued to the calling thread's CPU
// heap. Cheap when there are none: two loads. Does nothing on a thread bound
// to no CPU. The reactor calls it on each event loop iteration. Blocks that
// travel in batches (below) are freed when their batch arrives, not here.
void drain_remote_frees();


// Remote frees in batches, for threads with an event loop and a transport
// to the other CPUs (the reactors; docs/memory-design.md, "Remote frees").
//
// On a thread that called start_remote_batches(), a free of a block of
// another CPU does not touch the owner's queue: the block joins a batch for
// that CPU on the freeing thread, linked through its first 8 bytes. A batch
// of REMOTE_BATCH blocks, and at flush_remote_batches() every batch, goes to
// send(context, owner, batch), which delivers it to the owner's thread; there
// free_remote_batch(batch) frees it. send() returns false when it cannot
// take the batch now (its ring is full); the batch keeps growing and is
// offered again at the next flush. Nothing here allocates.
using RemoteBatchSender = bool (*)(void* context, int owner, void* batch) noexcept;

inline constexpr uint32_t REMOTE_BATCH = 64;

// The calling thread must be bound to a CPU.
void start_remote_batches(RemoteBatchSender send, void* context);

// Offers every batch to the sender. Does nothing on a thread that did not
// start batches.
void flush_remote_batches() noexcept;

// Ends batching on this thread: the blocks still batched are freed as other
// threads free them (queued to their owners, or freed here when the owner's
// heap has no holder).
void stop_remote_batches() noexcept;

// Frees a batch a sender made. On the owner's thread the blocks are freed
// locally; elsewhere the owner's heap is taken if no thread holds it, or the
// blocks are queued to the owner. Any thread.
void free_remote_batch(void* batch) noexcept;


// The CPU whose range holds `ptr`, or -1 if it is in none.
int owner_cpu(const void* ptr) noexcept;

// Allocates from the heap of `cpu`; the calling thread must be bound to it.
// `align` is a power of two. Returns nullptr only when a limit is exceeded
// and the test hook is set (testing::set_overrun_hook()).
void* cpu_allocate(int cpu, size_t size, size_t align = HEAP_MIN_ALIGN);

// Allocates from the heap of the calling thread's CPU; the thread must be
// bound.
void* local_allocate(size_t size);
void* local_allocate(size_t size, size_t align);

// Frees a block of any CPU heap, on any thread. On the owner's thread the
// free is local; elsewhere it is a remote free (see the top of this file).
void cpu_free(void* block);

// The bytes a block of a CPU heap may use: its class size or its pages. Any
// thread may ask about a live block.
size_t usable_size(const void* block);


// std::pmr resources. A CPU's resource allocates on the thread bound to that
// CPU; it frees on any thread, as cpu_free() does. Resources compare equal
// only to themselves.
std::pmr::memory_resource* cpu_resource(int cpu);

// The resource of the calling thread's CPU, or global_resource() on a thread
// that is not bound.
std::pmr::memory_resource* local_resource() noexcept;


// The global heap: the system allocator, counted against the process limit.
std::pmr::memory_resource* global_resource() noexcept;

void* global_allocate(size_t size, size_t align = HEAP_MIN_ALIGN);
void global_free(void* block) noexcept;

template <typename T, typename... Args>
T* global_new(Args&&... args)
{
    void* ptr = global_allocate(sizeof(T), alignof(T) < HEAP_MIN_ALIGN ? HEAP_MIN_ALIGN : alignof(T));
    if (!ptr) {
        return nullptr;   // only under the test hook
    }
    return ::new (ptr) T(std::forward<Args>(args)...);
}

template <typename T>
void global_delete(T* obj) noexcept
{
    if (obj) {
        obj->~T();
        global_free(obj);
    }
}


// Statistics. A CPU heap's numbers are plain fields written by its own
// thread: read them there, or while the heap is idle.

struct SizeClassStats {
    uint32_t size{};
    uint64_t blocks_used{};     // blocks handed out
    uint64_t blocks_free{};     // blocks of the class's spans not handed out
    uint64_t blocks_listed{};   // of them, those in the class's own free list
    uint64_t spans{};
};

struct HeapStats {
    int cpu{-1};

    size_t reserved{};          // bytes of the range
    size_t capacity{};          // bytes of the range available for pages
    size_t metadata{};          // bytes of page map and span table in use
    size_t mapped{};            // bytes of pages made accessible so far
    size_t committed{};         // bytes of pages in use or free and not returned
    size_t high_water{};        // the most `committed` has been
    size_t limit{};
    size_t budget{};            // bytes of the process limit this heap holds

    size_t small_spans{};
    size_t small_pages{};
    size_t small_used{};        // bytes of small blocks handed out (class sizes)
    size_t large_spans{};
    size_t large_pages{};

    size_t free_spans{};
    size_t free_committed_pages{};
    size_t free_decommitted_pages{};

    uint64_t decommits{};       // madvise(MADV_DONTNEED) calls
    uint64_t decommitted_pages{};   // pages returned by them

    uint64_t remote_pending{};  // blocks queued or sent in batches by other threads, not yet freed
    uint64_t remote_queued{};   // of them, those in the queue
    uint64_t remote_in_batches{};   // of them, those in batches on their way
    uint64_t remote_drained{};  // queued and batched blocks freed so far
    uint64_t remote_adopted{};  // blocks other threads freed while no thread was bound
    uint64_t remote_batches{};  // batches freed so far (their blocks count in remote_drained)
    uint64_t remote_batched{};  // blocks that came in those batches

    std::array<SizeClassStats, SIZE_CLASSES> classes{};
};

struct ProcessHeapStats {
    uint32_t cpus{};
    size_t process_limit{};
    size_t process_charged{};   // CPU heaps' budgets plus the global heap
    size_t cpu_budgets{};       // the CPU heaps' part of it
    size_t global_bytes{};      // the global heap's part of it
    uint64_t global_blocks{};
};

HeapStats heap_stats(int cpu);
ProcessHeapStats process_heap_stats() noexcept;

// The process numbers and each CPU heap's, several lines. What a limit
// overrun prints.
std::string format_heap_stats();


// Walks the span map, the free span lists and the small-object free lists of
// a CPU heap and checks that they agree: the spans tile the used part of the
// range and every page belongs to one span, free spans are coalesced and
// listed by size, free lists hold free blocks of their class only, and the
// counters match what the walk finds. A violation is CORRUPT_DATA with a
// description of the first one found. Call it on the CPU's thread or while
// the heap is idle.
Expected<void> check_heap(int cpu);


namespace detail {
// A free of a block of `owner` on a thread that is not bound to it: queues
// the block to the owner, or frees it if no thread holds the owner's heap.
[[gnu::noinline]] void remote_free(int owner, void* block) noexcept;
}


// Tests only.
namespace testing {

enum class OverrunKind: uint8_t {
    CPU_LIMIT,          // the CPU heap's limit
    PROCESS_LIMIT,      // the process limit
    RESERVE,            // the CPU's range is full
};

struct LimitOverrun {
    OverrunKind kind;
    int cpu;            // -1 for the global heap
    size_t requested;   // bytes the allocation asked for
    size_t used;        // bytes held before it
    size_t limit;
};

using OverrunHook = void (*)(const LimitOverrun&);

// With a hook set, a limit overrun calls it and the allocation returns
// nullptr, instead of terminating. Returns the previous hook.
OverrunHook set_overrun_hook(OverrunHook hook) noexcept;

// Corruptions for check_heap()'s tests.
void poke_free_link(void* free_block, void* link);
void poke_class_used(int cpu, unsigned cls, int64_t delta);
// Returns the entry's previous value.
uint32_t poke_page_map(int cpu, const void* page_addr, uint32_t value);

}

}
