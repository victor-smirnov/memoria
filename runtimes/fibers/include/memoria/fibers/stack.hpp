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

#include <cstddef>
#include <cstdint>
#include <vector>

namespace memoria::fibers {

// A fiber stack: one private anonymous mapping whose lowest GUARD_SIZE bytes
// are PROT_NONE guard pages. Move-only; the destructor unmaps it.
//
// The guard is 64 KiB, not a page: a frame larger than the guard jumps it
// (the code is not built with -fstack-clash-protection), and the stack below
// is another fiber's, whose control block sits at its top (M-R4: a 96 KiB
// frame in a fiber of 64 KiB wrote into the next stack's control block with
// a one-page guard). The guard costs address space only.
//
//   base()                guard_end()                           top()
//   | guard page (no access) | usable stack, grows downwards  <-- |
class Stack {
    std::byte* base_{};
    std::size_t size_{};    // whole mapping, guard page included

public:
    Stack() noexcept = default;

    // Maps a stack with at least `usable_size` bytes above the guard page.
    // Terminates when the mapping fails: the process is out of address space
    // or of mappings, which is out of memory.
    static Stack allocate(std::size_t usable_size);

    Stack(Stack&& other) noexcept:
        base_(other.base_), size_(other.size_)
    {
        other.base_ = nullptr;
        other.size_ = 0;
    }

    Stack& operator=(Stack&& other) noexcept
    {
        if (this != &other) {
            release();
            base_ = other.base_;
            size_ = other.size_;
            other.base_ = nullptr;
            other.size_ = 0;
        }
        return *this;
    }

    Stack(const Stack&) = delete;
    Stack& operator=(const Stack&) = delete;

    ~Stack() noexcept {
        release();
    }

    explicit operator bool() const noexcept {return base_ != nullptr;}

    std::byte* base() const noexcept {return base_;}
    std::byte* top() const noexcept {return base_ + size_;}
    std::byte* guard_end() const noexcept {return base_ + guard_size();}

    // Bytes available to the fiber, guard pages excluded.
    std::size_t usable_size() const noexcept {
        return size_ > 0 ? size_ - guard_size() : 0;
    }

    bool in_guard_page(const void* addr) const noexcept
    {
        auto* a = static_cast<const std::byte*>(addr);
        return base_ && a >= base_ && a < guard_end();
    }

    // Forgets the mapping without unmapping it. For stacks that can't be
    // freed safely, such as one of a fiber that is still blocked.
    void abandon() noexcept
    {
        base_ = nullptr;
        size_ = 0;
    }

    static std::size_t page_size() noexcept;

    static constexpr std::size_t GUARD_SIZE = 64 * 1024;

    static std::size_t guard_size() noexcept {
        return round_to_pages(GUARD_SIZE);
    }

    static std::size_t round_to_pages(std::size_t size) noexcept
    {
        const std::size_t page = page_size();
        return (size + page - 1) / page * page;
    }

private:
    Stack(std::byte* base, std::size_t size) noexcept:
        base_(base), size_(size)
    {}

    void release() noexcept;
};


struct StackPoolStats {
    std::uint64_t allocated{};   // new mappings
    std::uint64_t reused{};      // acquisitions served from the cache
    std::uint64_t released{};    // mappings unmapped
    std::size_t cached{};        // stacks currently in the cache
};


// A cache of free stacks of one size. Not thread-safe: each scheduler owns one.
class StackPool {
    std::size_t stack_size_;
    std::size_t max_cached_;
    std::vector<Stack> free_;
    StackPoolStats stats_{};

public:
    // `stack_size` is rounded up to whole pages.
    StackPool(std::size_t stack_size, std::size_t max_cached);

    std::size_t stack_size() const noexcept {return stack_size_;}

    // Returns a stack with at least `usable_size` usable bytes. Sizes other
    // than the pool's own bypass the cache.
    Stack acquire(std::size_t usable_size);

    void release(Stack&& stack) noexcept;

    StackPoolStats stats() const noexcept
    {
        StackPoolStats ss = stats_;
        ss.cached = free_.size();
        return ss;
    }
};

}
