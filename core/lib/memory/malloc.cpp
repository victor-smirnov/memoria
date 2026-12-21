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

// The replacement of the C allocator and of the C++ operator new / delete
// family (docs/memory-design.md, "Replacing malloc"). Built when the CMake
// option MEMORIA_REPLACE_MALLOC is on.
//
// An allocation on a thread bound with Routing::MALLOC comes from its CPU's
// heap; anywhere else from the global heap (glibc's __libc_malloc family,
// counted). A free looks at the address: inside a CPU's range it is a local
// free on that CPU's thread and a remote free elsewhere; outside, the block
// is glibc's, allocated through the global heap or before the heaps
// started, and goes back to glibc.
//
// glibc lets a program replace these by defining them (ELF interposition):
// glibc's own functions (strdup, getline, ...) and the shared libraries
// call ours. Core is a static archive, so the linker takes this object only
// if something asks for one of its symbols; Core's consumers link with
// -u memoria_malloc_replacement (core/CMakeLists.txt), so it always does.
//
// Following glibc: malloc(0) returns a unique block, realloc(p, 0) frees p
// and returns nullptr, and a request above PTRDIFF_MAX fails with ENOMEM.
// Other failures do not return: exceeding a limit terminates
// (docs/error-model.md).

#if MEMORIA_REPLACE_MALLOC

#include "cpu_heap.hpp"

#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>

#include <malloc.h>
#include <unistd.h>

extern "C" {
// The anchor that pulls this object out of the archive.
extern const int memoria_malloc_replacement;
[[gnu::used]] const int memoria_malloc_replacement = 1;
}

namespace {

using namespace memoria::memory;
using namespace memoria::memory::detail;

constexpr size_t MAX_REQUEST = PTRDIFF_MAX;

[[gnu::cold, gnu::noinline]] void* fail_enomem() noexcept
{
    errno = ENOMEM;
    return nullptr;
}

[[gnu::cold, gnu::noinline]] void* heap_allocate_slow(CpuHeap* heap, size_t size, size_t align) noexcept
{
    // An alignment above a CPU's range no request of it can meet: a failed
    // request, as on the global path, not an overrun of the reserve (M-R1).
    if (size > MAX_REQUEST || align > (size_t{1} << heaps_layout.range_shift)) {
        return fail_enomem();
    }
    // nullptr only under the test hook of a limit overrun.
    void* ptr = heap->allocate(size, align);
    return ptr ? ptr : fail_enomem();
}

[[gnu::always_inline]] inline void* heap_allocate(CpuHeap* heap, size_t size) noexcept
{
    if (size <= MAX_SMALL_SIZE) [[likely]] {
        if (void* ptr = heap->allocate_small(size_class_of(size))) [[likely]] {
            return ptr;
        }
        return fail_enomem();
    }
    return heap_allocate_slow(heap, size, HEAP_MIN_ALIGN);
}

[[gnu::noinline]] void* global_path(size_t size, size_t align, bool zero) noexcept
{
    if (size > MAX_REQUEST) {
        return fail_enomem();
    }
    void* ptr = system_allocate(size, align, zero);
    return ptr ? ptr : fail_enomem();
}

[[gnu::always_inline]] inline void* do_malloc(size_t size) noexcept
{
    if (CpuHeap* heap = tls_malloc_heap) [[likely]] {
        return heap_allocate(heap, size);
    }
    return global_path(size, 0, false);
}

// `align` is a power of two.
void* do_aligned(size_t align, size_t size) noexcept
{
    if (align <= HEAP_MIN_ALIGN) {
        return do_malloc(size);
    }
    if (CpuHeap* heap = tls_malloc_heap) {
        return heap_allocate_slow(heap, size, align);
    }
    return global_path(size, align, false);
}

[[gnu::always_inline]] inline void do_free(void* ptr) noexcept
{
    // The owner by arithmetic alone: it equals the bound heap's CPU only for
    // an address in that heap's range.
    uintptr_t owner = (reinterpret_cast<uintptr_t>(ptr) - heaps_layout.base) >> heaps_layout.range_shift;
    CpuHeap* heap = tls_heap;
    if (heap && heap->cpu == owner) [[likely]] {
        heap->free(ptr);
        return;
    }

    uint32_t range = range_owner(ptr);
    if (range != NO_OWNER) {
        remote_free(static_cast<int>(range), ptr);
        return;
    }
    system_free(ptr);
}

size_t do_usable_size(const void* ptr) noexcept
{
    if (!ptr) {
        return 0;
    }
    uint32_t owner = range_owner(ptr);
    if (owner != NO_OWNER) {
        return heap_of_cpu(owner)->usable_size(ptr);
    }
    return system_usable_size(ptr);
}

// Keeps a block in place when the new size fits it and uses at least half.
bool fits(size_t size, size_t usable) noexcept {
    return size <= usable && size >= usable / 2;
}

void* do_realloc(void* ptr, size_t size) noexcept
{
    if (!ptr) {
        return do_malloc(size);
    }
    if (size == 0) {
        do_free(ptr);
        return nullptr;
    }

    uint32_t owner = range_owner(ptr);
    if (owner == NO_OWNER && !tls_malloc_heap) {
        // glibc's block on a thread that allocates from glibc.
        if (size > MAX_REQUEST) {
            return fail_enomem();
        }
        void* moved = system_reallocate(ptr, size);
        return moved ? moved : fail_enomem();
    }

    // A block of any CPU, or glibc's on a thread that allocates from its
    // CPU's heap. Another CPU's block may be read here: the caller owns it
    // until it is freed.
    size_t usable = owner != NO_OWNER ? heap_of_cpu(owner)->usable_size(ptr) : system_usable_size(ptr);
    if (fits(size, usable)) {
        return ptr;
    }

    void* moved = do_malloc(size);
    if (!moved) {
        return nullptr;
    }
    std::memcpy(moved, ptr, std::min(size, usable));
    do_free(ptr);
    return moved;
}

void* do_calloc(size_t count, size_t size) noexcept
{
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) [[unlikely]] {
        return fail_enomem();
    }
    if (CpuHeap* heap = tls_malloc_heap) {
        void* ptr = heap_allocate(heap, total);
        if (ptr) {
            std::memset(ptr, 0, total);
        }
        return ptr;
    }
    return global_path(total, 0, true);
}


// operator new: a failure calls the new handler and tries again, and throws
// std::bad_alloc when there is no handler.
[[gnu::cold, gnu::noinline]] void* new_failed(size_t size, size_t align)
{
    while (true) {
        std::new_handler handler = std::get_new_handler();
        if (!handler) {
            throw std::bad_alloc();
        }
        handler();
        if (void* ptr = do_aligned(align, size)) {
            return ptr;
        }
    }
}

[[gnu::always_inline]] inline void* do_new(size_t size)
{
    if (void* ptr = do_malloc(size)) [[likely]] {
        return ptr;
    }
    return new_failed(size, HEAP_MIN_ALIGN);
}

void* do_new_aligned(size_t size, std::align_val_t align)
{
    if (void* ptr = do_aligned(static_cast<size_t>(align), size)) [[likely]] {
        return ptr;
    }
    return new_failed(size, static_cast<size_t>(align));
}

void* do_new_nothrow(size_t size, size_t align) noexcept
{
    if (void* ptr = do_aligned(align, size)) [[likely]] {
        return ptr;
    }
    try {
        return new_failed(size, align);
    }
    catch (...) {
        return nullptr;
    }
}

}


extern "C" {

void* malloc(size_t size) noexcept {
    return do_malloc(size);
}

void free(void* ptr) noexcept {
    do_free(ptr);
}

void free_sized(void* ptr, size_t) noexcept {
    do_free(ptr);
}

void free_aligned_sized(void* ptr, size_t, size_t) noexcept {
    do_free(ptr);
}

void* calloc(size_t count, size_t size) noexcept {
    return do_calloc(count, size);
}

void* realloc(void* ptr, size_t size) noexcept {
    return do_realloc(ptr, size);
}

void* reallocarray(void* ptr, size_t count, size_t size) noexcept
{
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) {
        return fail_enomem();
    }
    return do_realloc(ptr, total);
}

int posix_memalign(void** result, size_t align, size_t size) noexcept
{
    if (!std::has_single_bit(align) || align % sizeof(void*) != 0) {
        return EINVAL;
    }
    int saved = errno;
    void* ptr = do_aligned(align, size);
    if (!ptr) {
        errno = saved;
        return ENOMEM;
    }
    *result = ptr;
    return 0;
}

void* aligned_alloc(size_t align, size_t size) noexcept
{
    if (!std::has_single_bit(align)) {
        errno = EINVAL;
        return nullptr;
    }
    return do_aligned(align, size);
}

// glibc rounds an alignment that is not a power of two up to one.
void* memalign(size_t align, size_t size) noexcept
{
    if (align > (SIZE_MAX >> 1) + 1) {
        errno = EINVAL;
        return nullptr;
    }
    return do_aligned(std::bit_ceil(std::max<size_t>(align, 1)), size);
}

void* valloc(size_t size) noexcept {
    return do_aligned(HEAP_PAGE_SIZE, size);
}

void* pvalloc(size_t size) noexcept
{
    size_t rounded;
    if (__builtin_add_overflow(size, HEAP_PAGE_SIZE - 1, &rounded)) {
        return fail_enomem();
    }
    rounded &= ~(HEAP_PAGE_SIZE - 1);
    return do_aligned(HEAP_PAGE_SIZE, rounded ? rounded : HEAP_PAGE_SIZE);
}

size_t malloc_usable_size(void* ptr) noexcept {
    return do_usable_size(ptr);
}

}


void* operator new(size_t size) {
    return do_new(size);
}

void* operator new[](size_t size) {
    return do_new(size);
}

void* operator new(size_t size, const std::nothrow_t&) noexcept {
    return do_new_nothrow(size, HEAP_MIN_ALIGN);
}

void* operator new[](size_t size, const std::nothrow_t&) noexcept {
    return do_new_nothrow(size, HEAP_MIN_ALIGN);
}

void* operator new(size_t size, std::align_val_t align) {
    return do_new_aligned(size, align);
}

void* operator new[](size_t size, std::align_val_t align) {
    return do_new_aligned(size, align);
}

void* operator new(size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    return do_new_nothrow(size, static_cast<size_t>(align));
}

void* operator new[](size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    return do_new_nothrow(size, static_cast<size_t>(align));
}

void operator delete(void* ptr) noexcept { do_free(ptr); }
void operator delete[](void* ptr) noexcept { do_free(ptr); }
void operator delete(void* ptr, size_t) noexcept { do_free(ptr); }
void operator delete[](void* ptr, size_t) noexcept { do_free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { do_free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { do_free(ptr); }
void operator delete(void* ptr, size_t, std::align_val_t) noexcept { do_free(ptr); }
void operator delete[](void* ptr, size_t, std::align_val_t) noexcept { do_free(ptr); }
void operator delete(void* ptr, const std::nothrow_t&) noexcept { do_free(ptr); }
void operator delete[](void* ptr, const std::nothrow_t&) noexcept { do_free(ptr); }
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { do_free(ptr); }
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { do_free(ptr); }

#endif
