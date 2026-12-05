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

// References to packed structures that survive shifts of zones.
//
// A packed allocator keeps its zones (slots) back to back: when a zone grows
// or shrinks, every zone after it moves, and an address taken before points at
// stale memory. Logos rules this out by ownership (stdlib/mem/bt/pkd/alloc.logos:
// a view borrows the allocator, a shift needs it exclusively). In C++:
//
//  - PkdRef<T>: a structure as its top-level allocator, which does not move
//    while its block does not, and the slots down to the structure; resolved
//    on every access. Structure objects (SOs) keep these, not addresses.
//  - Every shift of zones is noted (pkd_note_shift()): with
//    MEMORIA_PKD_CHECKS, the top-level allocator's generation grows, and a
//    shift while a view of the block is borrowed (PkdBorrow) panics.
//  - Views an iterator hands out (DTView, DTSpan) point into its leaf: their
//    holder (LWMemHolder) borrows the leaf while any of them is alive, so a
//    change of the leaf in place under a live view panics too.

#include <memoria/core/config.hpp>
#include <memoria/core/error.hpp>

#include <unordered_map>

#include <cstddef>
#include <cstdint>

namespace memoria {

class PackedAllocator;

namespace pkd_checks {

#ifdef MEMORIA_PKD_CHECKS
inline constexpr bool Checks = true;
#else
inline constexpr bool Checks = false;
#endif

// The state of a top-level allocator's block for the checks: its
// generation (it changes with every shift of zones in the block), the views
// of it borrowed now, and the checked pointers into it alive now. Kept by
// the thread (by the block's address), not in the block; a state with
// neither borrows nor pointers may be dropped, and a new one starts at a
// generation no state had before, so a pointer never matches a stale one.
struct BlockState {
    uint64_t generation{};
    uint32_t borrows{};
    uint32_t pointers{};
    const char* borrower{};
};

namespace detail {

struct BlockStates {
    std::unordered_map<const void*, BlockState> states;
    uint64_t next_generation{1};

    BlockState& get(const void* top_level)
    {
        auto ii = states.find(top_level);
        if (ii != states.end()) {
            return ii->second;
        }

        if (states.size() >= 1u << 16) {
            std::erase_if(states, [](const auto& entry) {
                return entry.second.borrows == 0 && entry.second.pointers == 0;
            });
        }

        BlockState& state = states[top_level];
        state.generation = next_generation++;
        return state;
    }
};

inline BlockStates& block_states() noexcept
{
    thread_local BlockStates states;
    return states;
}

}

inline BlockState& block_state(const void* top_level) noexcept {
    return detail::block_states().get(top_level);
}

// Borrows (true) or releases (false) a view of the block of `top_level`, as
// PkdBorrow does: for views whose lifetime a holder counts (LWMemHolder).
inline void borrow_view_block(const void* top_level, bool borrow) noexcept
{
    if constexpr (Checks) {
        BlockState& state = detail::block_states().get(top_level);
        if (borrow) {
            state.borrows++;
            state.borrower = "a view handed out by an iterator";
        }
        else {
            state.borrows--;
        }
    }
}

// A shift of zones in the block of `top_level`: addresses into the block
// taken before are stale. No view of the block may be borrowed.
inline void note_shift(const void* top_level)
{
    if constexpr (Checks) {
        auto& states = detail::block_states();
        BlockState& state = states.get(top_level);
        if (MMA_UNLIKELY(state.borrows > 0)) {
            panic("packed allocator: zones shift while {} view(s) of the block are borrowed ({})",
                  state.borrows, state.borrower ? state.borrower : "?");
        }
        state.generation = states.next_generation++;
    }
}

}

}
