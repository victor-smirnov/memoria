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

// The small-object size classes of the CPU heaps (docs/memory-design.md).
//
// Classes go from 16 bytes to 16 KiB: multiples of 16 up to 256, then eight
// classes per doubling (288, 320, ... 512, 576, ... 16384). A request is
// rounded up to its class. Above 112 bytes the rounding wastes less than 12%
// of the block (at most 1/9 in the doubling part); at and below 112 bytes it
// wastes at most 15 bytes, which the 16-byte alignment of every block
// requires anyway.
//
// A class's blocks are cut from a span of `pages` pages; `blocks` of them fit,
// and the rest of the span (the tail) is at most 1/32 of it.

#include <array>
#include <cstddef>
#include <cstdint>

namespace memoria::memory {

inline constexpr size_t HEAP_PAGE_SHIFT = 12;
inline constexpr size_t HEAP_PAGE_SIZE  = size_t{1} << HEAP_PAGE_SHIFT;

// Every block of a CPU heap is aligned to this.
inline constexpr size_t HEAP_MIN_ALIGN  = 16;

// The largest request served by a size class; larger ones get whole pages.
inline constexpr size_t MAX_SMALL_SIZE  = 16384;

inline constexpr size_t SIZE_CLASSES    = 64;

struct SizeClassInfo {
    uint32_t size;     // block size, bytes
    uint32_t pages;    // pages per span
    uint32_t blocks;   // blocks per span
    // ceil(2^32 / size): offset * reciprocal >> 32 is offset / size for
    // every offset inside a span (checked by the unit tests).
    uint32_t reciprocal;
};

namespace detail {

consteval uint32_t reciprocal_of(uint32_t size) {
    return static_cast<uint32_t>(((uint64_t{1} << 32) + size - 1) / size);
}

consteval SizeClassInfo make_size_class(uint32_t size)
{
    // Spans hold at least 8 blocks up to 4 KiB and 4 above, so that a refill
    // serves several allocations, and lose at most 1/32 to the tail.
    const uint32_t min_blocks = size <= 4096 ? 8 : 4;
    SizeClassInfo best{size, 0, 0, reciprocal_of(size)};
    uint32_t best_tail = ~uint32_t{};
    for (uint32_t pages = 1; pages <= 64; pages++) {
        uint32_t bytes  = pages * static_cast<uint32_t>(HEAP_PAGE_SIZE);
        uint32_t blocks = bytes / size;
        uint32_t tail   = bytes - blocks * size;
        if (blocks >= min_blocks && tail * 32 <= bytes) {
            return SizeClassInfo{size, pages, blocks, reciprocal_of(size)};
        }
        if (blocks >= min_blocks && tail < best_tail) {
            best = SizeClassInfo{size, pages, blocks, reciprocal_of(size)};
            best_tail = tail;
        }
    }
    return best;
}

consteval std::array<SizeClassInfo, SIZE_CLASSES> make_size_classes()
{
    std::array<SizeClassInfo, SIZE_CLASSES> classes{};
    size_t idx = 0;
    for (uint32_t size = 16; size <= 256; size += 16) {
        classes[idx++] = make_size_class(size);
    }
    for (uint32_t base = 256; base < MAX_SMALL_SIZE; base *= 2) {
        uint32_t step = base / 8;
        for (uint32_t c = 1; c <= 8; c++) {
            classes[idx++] = make_size_class(base + c * step);
        }
    }
    return classes;
}

inline constexpr std::array<SizeClassInfo, SIZE_CLASSES> SIZE_CLASS_TABLE = make_size_classes();

// The class of a size, by size rounded up to 16 bytes (up to 1 KiB) and to
// 128 bytes (up to 16 KiB). Every class boundary falls on those steps.
template <size_t Step, size_t Max>
consteval std::array<uint8_t, Max / Step + 1> make_class_index()
{
    std::array<uint8_t, Max / Step + 1> index{};
    for (size_t slot = 0; slot <= Max / Step; slot++) {
        size_t size = slot * Step;
        uint8_t cls = 0;
        while (SIZE_CLASS_TABLE[cls].size < size) {
            cls++;
        }
        index[slot] = cls;
    }
    return index;
}

inline constexpr auto CLASS_INDEX_16  = make_class_index<16, 1024>();
inline constexpr auto CLASS_INDEX_128 = make_class_index<128, MAX_SMALL_SIZE>();

}

static_assert(detail::SIZE_CLASS_TABLE[SIZE_CLASSES - 1].size == MAX_SMALL_SIZE);

// The size class of a request of `size` bytes, 0 <= size <= MAX_SMALL_SIZE.
constexpr unsigned size_class_of(size_t size) noexcept
{
    return size <= 1024 ? detail::CLASS_INDEX_16[(size + 15) >> 4]
                        : detail::CLASS_INDEX_128[(size + 127) >> 7];
}

constexpr const SizeClassInfo& size_class_info(unsigned cls) noexcept {
    return detail::SIZE_CLASS_TABLE[cls];
}

constexpr size_t size_class_size(unsigned cls) noexcept {
    return detail::SIZE_CLASS_TABLE[cls].size;
}

// The block size a request of `size` bytes gets from a CPU heap: its class's
// size, or whole pages above MAX_SMALL_SIZE.
constexpr size_t heap_block_size(size_t size) noexcept
{
    return size <= MAX_SMALL_SIZE ? size_class_size(size_class_of(size))
                                  : (size + HEAP_PAGE_SIZE - 1) & ~(HEAP_PAGE_SIZE - 1);
}

}
