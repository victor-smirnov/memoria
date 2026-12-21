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

#include <memoria/fibers/stack.hpp>

#include <memoria/core/error.hpp>

#include <cerrno>
#include <cstring>

#include <sys/mman.h>
#include <unistd.h>

namespace memoria::fibers {

std::size_t Stack::page_size() noexcept
{
    static const std::size_t size = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    return size;
}

Stack Stack::allocate(std::size_t usable_size)
{
    const std::size_t guard = guard_size();
    const std::size_t size = round_to_pages(usable_size) + guard;

    void* addr = ::mmap(
        nullptr, size,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK,
        -1, 0
    );

    // Both fail only when the process is out of address space or of memory
    // mappings, which is out of memory: it terminates.
    if (addr == MAP_FAILED) {
        panic("memoria::fibers: can't map a fiber stack of {} bytes: {}", size, std::strerror(errno));
    }

    if (::mprotect(addr, guard, PROT_NONE) != 0) {
        panic("memoria::fibers: can't protect a fiber stack guard page: {}", std::strerror(errno));
    }

    return Stack(static_cast<std::byte*>(addr), size);
}

void Stack::release() noexcept
{
    if (base_) {
        ::munmap(base_, size_);
        base_ = nullptr;
        size_ = 0;
    }
}


StackPool::StackPool(std::size_t stack_size, std::size_t max_cached):
    stack_size_(Stack::round_to_pages(stack_size)),
    max_cached_(max_cached)
{
    // release() must not allocate, so the cache never grows past this.
    free_.reserve(max_cached_);
}

Stack StackPool::acquire(std::size_t usable_size)
{
    if (usable_size <= stack_size_ && !free_.empty())
    {
        Stack stack = std::move(free_.back());
        free_.pop_back();
        ++stats_.reused;
        return stack;
    }

    ++stats_.allocated;
    return Stack::allocate(usable_size > stack_size_ ? usable_size : stack_size_);
}

void StackPool::release(Stack&& stack) noexcept
{
    if (stack.usable_size() == stack_size_ && free_.size() < max_cached_) {
        free_.push_back(std::move(stack));
    }
    else {
        ++stats_.released;
        Stack dropped = std::move(stack);
    }
}

}
