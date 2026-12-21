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

// PkdRef, PkdPtr, PkdBorrow: packed structures and their zones without
// addresses that go stale when zones shift (packed_checks.hpp).

#include <memoria/core/packed/tools/packed_allocator.hpp>
#include <memoria/core/packed/tools/packed_checks.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace memoria {

template <typename T> class PkdPtr;

namespace pkd_checks::detail {

template <typename T>
concept NestableStruct = requires (const T& t) { t.allocatable(); };

}

// A packed structure where it is now: its top-level allocator (which does not
// move while its block does not) and the slots from it down to the structure,
// resolved on every access (a few loads a level). Zones shifting before the
// structure do not leave it stale, as a kept address would be.
template <typename T>
class PkdRef {
    template <typename> friend class PkdRef;

    static constexpr size_t MaxDepth = 6;

    uint8_t* top_{};
    uint8_t depth_{};
    std::array<uint8_t, MaxDepth> slots_{};

    // The chain from the top-level allocator down to `alloc`.
    [[gnu::noinline]] void set_chain(const PackedAllocator* alloc)
    {
        std::array<uint8_t, MaxDepth> up{};
        size_t n = 0;
        while (alloc->allocatable().has_allocator())
        {
            const PackedAllocator* parent = alloc->allocatable().allocator();
            if (MMA_UNLIKELY(n == MaxDepth)) {
                panic("PkdRef: packed allocators nested over {} levels", MaxDepth);
            }
            up[n++] = static_cast<uint8_t>(parent->find_element(alloc));
            alloc = parent;
        }

        top_ = const_cast<uint8_t*>(ptr_cast<const uint8_t>(alloc));
        depth_ = static_cast<uint8_t>(n);
        for (size_t c = 0; c < n; c++) {
            slots_[c] = up[n - 1 - c];
        }
    }

    void push(size_t idx)
    {
        if (MMA_UNLIKELY(depth_ == MaxDepth)) {
            panic("PkdRef: packed allocators nested over {} levels", MaxDepth);
        }
        slots_[depth_++] = static_cast<uint8_t>(idx);
    }

public:
    using element_type = T;

    PkdRef() noexcept = default;
    PkdRef(std::nullptr_t) noexcept {}

    // The structure in slot `idx` of `alloc`. A top-level allocator (a tree
    // node's: the common case) is the chain itself, without the walk up.
    PkdRef(const PackedAllocator* alloc, size_t idx)
    {
        if (!alloc->allocatable().has_allocator()) [[likely]] {
            top_ = const_cast<uint8_t*>(ptr_cast<const uint8_t>(alloc));
            depth_ = 1;
            slots_[0] = static_cast<uint8_t>(idx);
        }
        else {
            set_chain(alloc);
            push(idx);
        }
    }

    // The structure at `ptr`. A nested allocator is found by its
    // back-references; any other structure is taken as it is: it must be
    // top-level, or built with (allocator, slot) instead.
    PkdRef(T* ptr)
    {
        if (!ptr) {
            return;
        }

        if constexpr (pkd_checks::detail::NestableStruct<T>) {
            set_chain(ptr);
        }
        else {
            top_ = ptr_cast<uint8_t>(const_cast<std::remove_const_t<T>*>(ptr));
        }
    }

    // The structure in slot `idx` of this one (an allocator).
    template <typename U>
    PkdRef<U> child(size_t idx) const
    {
        PkdRef<U> ref;
        ref.top_ = top_;
        ref.depth_ = depth_;
        ref.slots_ = slots_;
        ref.push(idx);
        return ref;
    }

    T* get() const noexcept
    {
        uint8_t* p = top_;
        if (p) {
            for (size_t c = 0; c < depth_; c++) {
                p = ptr_cast<PackedAllocator>(p)->template get<uint8_t>(slots_[c]);
            }
        }
        return ptr_cast<T>(p);
    }

    T* operator->() const noexcept { return get(); }
    T& operator*() const noexcept { return *get(); }

    explicit operator bool() const noexcept { return top_ != nullptr; }

    // The structure's address now, checked against later shifts of zones.
    PkdPtr<T> ptr() const;
    PkdPtr<const T> cptr() const;

    // The block the structure is in (its top-level allocator).
    const void* top_level() const noexcept { return top_; }
};


// An address in a zone of a packed block, taken now. With
// MEMORIA_PKD_CHECKS, it remembers the block's generation and every access
// checks that no zone of the block has shifted since; without, it is the
// address.
template <typename T>
class PkdPtr {
    T* ptr_{};
#ifdef MEMORIA_PKD_CHECKS
    // The block's state: it stays where it is while a pointer into the block
    // is alive (packed_checks.hpp).
    pkd_checks::BlockState* state_{};
    uint64_t generation_{};

    void acquire() noexcept {
        if (state_) {
            state_->pointers++;
        }
    }

    void release() noexcept {
        if (state_) {
            state_->pointers--;
        }
    }

    void check() const
    {
        if (state_ && MMA_UNLIKELY(state_->generation != generation_)) {
            panic("packed allocator: an address into a zone is used after zones of its block shifted");
        }
    }

    PkdPtr(T* ptr, pkd_checks::BlockState* state, uint64_t generation) noexcept:
        ptr_(ptr), state_(state), generation_(generation)
    {
        acquire();
    }
#else
    void check() const noexcept {}
#endif

    template <typename> friend class PkdPtr;

public:
    using element_type = T;

    PkdPtr() noexcept = default;
    PkdPtr(std::nullptr_t) noexcept {}

    // A pointer to T is a pointer to const T.
    template <typename U> requires (std::is_same_v<const U, T> && !std::is_same_v<U, T>)
    PkdPtr(const PkdPtr<U>& other) noexcept:
#ifdef MEMORIA_PKD_CHECKS
        PkdPtr(other.ptr_, other.state_, other.generation_)
#else
        ptr_(other.ptr_)
#endif
    {}

    // `ptr` into the block of the top-level allocator `top_level`.
    PkdPtr(T* ptr, const void* top_level) noexcept: ptr_(ptr)
#ifdef MEMORIA_PKD_CHECKS
        , state_(top_level ? &pkd_checks::block_state(top_level) : nullptr),
          generation_(state_ ? state_->generation : 0)
#endif
    {
#ifdef MEMORIA_PKD_CHECKS
        acquire();
#else
        (void)top_level;
#endif
    }

#ifdef MEMORIA_PKD_CHECKS
    PkdPtr(const PkdPtr& other) noexcept: ptr_(other.ptr_), state_(other.state_), generation_(other.generation_) {
        acquire();
    }

    PkdPtr& operator=(const PkdPtr& other) noexcept
    {
        if (this != &other) {
            release();
            ptr_ = other.ptr_;
            state_ = other.state_;
            generation_ = other.generation_;
            acquire();
        }
        return *this;
    }

    ~PkdPtr() noexcept { release(); }
#endif

    // The address, checked: for a call that takes it now.
    T* raw() const { check(); return ptr_; }

    T* operator->() const { return raw(); }
    T& operator*() const { return *raw(); }
    T& operator[](ptrdiff_t idx) const { return raw()[idx]; }

    PkdPtr operator+(ptrdiff_t delta) const
    {
        PkdPtr p = *this;
        p.ptr_ = raw() + delta;
        return p;
    }

    PkdPtr operator-(ptrdiff_t delta) const { return *this + (-delta); }

    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    bool operator==(std::nullptr_t) const noexcept { return ptr_ == nullptr; }

    template <typename U>
    bool operator==(const PkdPtr<U>& other) const noexcept { return ptr_ == other.ptr_; }
};


template <typename T>
PkdPtr<T> PkdRef<T>::ptr() const {
    return PkdPtr<T>(get(), top_);
}

template <typename T>
PkdPtr<const T> PkdRef<T>::cptr() const {
    return PkdPtr<const T>(get(), top_);
}


// `ptr` into the block of `alloc`, checked (with MEMORIA_PKD_CHECKS; without,
// the top-level allocator is not looked up).
template <typename T>
PkdPtr<T> pkd_ptr(T* ptr, const PackedAllocator* alloc) noexcept
{
    if constexpr (pkd_checks::Checks) {
        return PkdPtr<T>(ptr, alloc->get_top_level());
    }
    else {
        return PkdPtr<T>(ptr, nullptr);
    }
}


// The generation of a block when views into it were taken (and kept: an
// iterator's cached key, a span of a column). check() panics if zones of the
// block have shifted since: the views point at stale bytes (with
// MEMORIA_PKD_CHECKS; without, nothing).
class PkdStamp {
#ifdef MEMORIA_PKD_CHECKS
    // Kept where it is while the stamp is alive (packed_checks.hpp).
    pkd_checks::BlockState* state_{};
    uint64_t generation_{};

    void acquire() noexcept {
        if (state_) {
            state_->pointers++;
        }
    }

    void release() noexcept {
        if (state_) {
            state_->pointers--;
        }
    }
#endif

public:
    PkdStamp() noexcept = default;

    // Views into the block of the top-level allocator `top_level`, taken now.
    explicit PkdStamp(const void* top_level) noexcept
#ifdef MEMORIA_PKD_CHECKS
        : state_(top_level ? &pkd_checks::block_state(top_level) : nullptr),
          generation_(state_ ? state_->generation : 0)
    {
        acquire();
    }
#else
    {
        (void)top_level;
    }
#endif

#ifdef MEMORIA_PKD_CHECKS
    PkdStamp(const PkdStamp& other) noexcept: state_(other.state_), generation_(other.generation_) {
        acquire();
    }

    PkdStamp& operator=(const PkdStamp& other) noexcept
    {
        if (this != &other) {
            release();
            state_ = other.state_;
            generation_ = other.generation_;
            acquire();
        }
        return *this;
    }

    ~PkdStamp() noexcept { release(); }
#endif

    // The views are about to be used: zones of their block must not have
    // shifted since they were taken.
    void check(const char* views) const
    {
#ifdef MEMORIA_PKD_CHECKS
        if (state_ && MMA_UNLIKELY(state_->generation != generation_)) {
            panic("packed allocator: {} used after zones of its block shifted", views);
        }
#else
        (void)views;
#endif
    }
};


// A view of a packed block borrowed for a scope: while one is alive, a shift
// of the block's zones panics (MEMORIA_PKD_CHECKS; without, nothing).
class PkdBorrow {
#ifdef MEMORIA_PKD_CHECKS
    const void* top_{};
#endif
public:
    PkdBorrow(const void* top_level, const char* borrower = nullptr) noexcept
#ifdef MEMORIA_PKD_CHECKS
        : top_(top_level)
    {
        if (top_) {
            pkd_checks::BlockState& state = pkd_checks::block_state(top_);
            state.borrows++;
            state.borrower = borrower;
        }
    }
#else
    {
        (void)top_level;
        (void)borrower;
    }
#endif

    PkdBorrow(const PkdBorrow&) = delete;
    PkdBorrow& operator=(const PkdBorrow&) = delete;

#ifdef MEMORIA_PKD_CHECKS
    ~PkdBorrow() noexcept
    {
        if (top_) {
            pkd_checks::block_state(top_).borrows--;
        }
    }
#endif
};

}
