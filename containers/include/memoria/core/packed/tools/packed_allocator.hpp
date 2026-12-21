
// Copyright 2013-2025 Victor Smirnov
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

#include <algorithm>

#include <memoria/core/types.hpp>
#include <memoria/core/memory/malloc.hpp>

#include <memoria/core/packed/tools/packed_allocator_types.hpp>
#include <memoria/core/packed/tools/packed_checks.hpp>
#include <memoria/profiles/common/block_operations.hpp>

#include <memoria/core/tools/bitmap.hpp>
#include <memoria/core/tools/dump.hpp>
#include <memoria/core/tools/assert.hpp>
#include <memoria/core/tools/span.hpp>

#include <memoria/core/memory/ptr_cast.hpp>

#include <type_traits>
#include <cstdlib>

namespace memoria {

enum class PackedBlockType {
    RAW_MEMORY = 0, ALLOCATABLE = 1
};


class alignas(8) PackedAllocator {


    using MyType    = PackedAllocator;
    using Allocator = PackedAllocator;

public:
    using Bitmap = uint64_t;


    static constexpr uint32_t VERSION = 1;

private:
    PackedAllocatable allocatable_;

    psize_t block_size_;
    psize_t layout_size_;
    psize_t bitmap_size_;

    uint8_t buffer_[1];

public:

    using FieldsList = meta::concat<
        typename PackedAllocatable::FieldsList,

        UInt32Value<VERSION>,
        decltype(block_size_),
        decltype(layout_size_),
        decltype(bitmap_size_)
    >;

    PackedAllocator() noexcept = default;

    PackedAllocatable& allocatable() noexcept {return allocatable_;}
    const PackedAllocatable& allocatable() const noexcept {return allocatable_;}


    bool is_allocatable(size_t idx) const noexcept
    {
        const Bitmap* bmp = bitmap();
        return GetBit(bmp, idx);
    }

    Bitmap* bitmap() noexcept {
        return ptr_cast<Bitmap>(buffer_ + layout_size_);
    }

    const Bitmap* bitmap() const  {
        return ptr_cast<const Bitmap>(buffer_ + layout_size_);
    }

    size_t allocated() const noexcept {
        return element_offset(elements());
    }

    size_t client_area() const noexcept {
        size_t m_s = my_size();
        return block_size_ - m_s - layout_size_ - bitmap_size_;
    }

    size_t free_space() const noexcept {
        size_t client_area  = this->client_area();
        size_t allocated    = this->allocated();
        return client_area - allocated;
    }

    size_t total_free_space() const noexcept
    {
        size_t space {};
        if (allocatable_.allocator_offset()) {
            const Allocator* alloc = allocatable_.allocator();
            space = alloc->total_free_space();
        }

        space += free_space();

        return space;
    }

    size_t elements() const noexcept {
        return layout_size_/4 - 1;
    }

    uint8_t* base() noexcept {
        return buffer_ + layout_size_ + bitmap_size_;
    }

    const uint8_t* base() const noexcept {
        return buffer_ + layout_size_ + bitmap_size_;
    }

    size_t layout_size() const noexcept {
        return layout_size_;
    }

    size_t bitmap_size() const noexcept {
        return bitmap_size_;
    }

    size_t block_size() const noexcept {
        return block_size_;
    }

    void set_block_size(size_t block_size) noexcept {
        this->block_size_ = block_size;
    }

    void init(size_t block_size, size_t blocks) noexcept
    {
        block_size_ = PackedAllocatable::round_down_bytes(block_size);

        size_t layout_blocks = blocks + (blocks % 2 ? 1 : 2);

        layout_size_ = layout_blocks * sizeof(psize_t);

        memset(buffer_, 0, layout_size_);

        bitmap_size_ = PackedAllocatable::round_up_bits(layout_blocks);

        Bitmap* bitmap = this->bitmap();
        memset(bitmap, 0, bitmap_size_);
    }

    static constexpr size_t empty_size(size_t blocks) noexcept
    {
        return block_size(0, blocks);
    }

    static constexpr size_t block_size(size_t client_area, size_t blocks) noexcept
    {
        return PackedAllocatable::round_up_bytes(
                my_size() +
                (blocks + (blocks % 2 ? 1 : 2)) * sizeof(psize_t) +
                PackedAllocatable::round_up_bits(blocks) +
                PackedAllocatable::round_up_bytes(client_area)
        );
    }

    static constexpr size_t client_area(size_t block_size, size_t blocks) noexcept
    {
        return PackedAllocatable::round_down_bytes(
                block_size -
                (my_size() + (blocks + (blocks % 2 ? 1 : 2)) * sizeof(psize_t)
                 + PackedAllocatable::round_up_bits(blocks))
        );
    }

    size_t compute_element_offset(const void* element) const noexcept
    {
        const uint8_t* base_ptr = base();
        const uint8_t* elt_ptr = ptr_cast<const uint8_t>(element);

        ptrdiff_t diff = reinterpret_cast<ptrdiff_t>(elt_ptr - base_ptr);

        return diff;
    }

    size_t resize_block(const void* element, size_t new_size)
    {
        size_t idx = find_element(element);
        return resize_block(idx, new_size);
    }

    size_t resize_block(size_t idx, size_t new_size)
    {
        MEMORIA_ASSERT(new_size, <=, std::numeric_limits<psize_t>::max());

        size_t allocation_size = PackedAllocatable::round_up_bytes(new_size);
        size_t size  = element_size(idx);
        if (allocation_size > size)
        {
            size_t delta = allocation_size - size;

            size_t free_space = this->free_space();
            if (delta > free_space)
            {
                enlarge(delta - free_space);
            }

            move_elements_up(idx + 1, delta);
        }
        else if (allocation_size < size)
        {
            size_t delta = size - allocation_size;
            move_elements_down(idx + 1, delta);

            if (allocatable_.allocator_offset())
            {
                pack();
            }
        }

        return allocation_size;
    }

    bool try_allocation(size_t idx, size_t new_size)
    {
        size_t allocation_size = PackedAllocatable::round_up_bytes(new_size);

        size_t size  = element_size(idx);
        size_t delta = allocation_size - size;

        if (delta > 0)
        {
            size_t free_space = this->free_space();
            if (delta > free_space)
            {
                if (allocatable_.allocator_offset() > 0)
                {
                    Allocator* alloc = allocatable_.allocator();
                    size_t my_idx = find_element(this);
                    return alloc->try_allocation(my_idx, delta - free_space);
                }
                else {
                    return false;
                }
            }
        }

        return true;
    }

    const Allocator* parent() const {
        return allocatable_.allocator_or_null();
    }

    Allocator* parent() {
        return allocatable_.allocator_or_null();
    }

    const Allocator* get_top_level() const
    {
        const Allocator* top_level_alloc = this;
        while (top_level_alloc->allocatable_.allocator_offset() > 0)
        {
            top_level_alloc = top_level_alloc->allocatable_.allocator();
        }

        return top_level_alloc;
    }

    Allocator* get_top_level()
    {
        Allocator* top_level_alloc = this;
        while (top_level_alloc->allocatable_.allocator_offset() > 0)
        {
            top_level_alloc = top_level_alloc->allocatable_.allocator();
        }

        return top_level_alloc;
    }


    psize_t* layout()  {
        return ptr_cast<psize_t>(buffer_);
    }

    const psize_t* layout() const  {
        return ptr_cast<const psize_t>(buffer_);
    }

    const psize_t& element_offset(size_t idx) const
    {
        return *(ptr_cast<const psize_t>(buffer_) + idx);
    }



    //TODO: rename to segment_size ?
    MMA_NODISCARD size_t element_size(size_t idx) const
    {
        size_t size2 = element_offset(idx + 1);
        size_t size1 = element_offset(idx);
        return size2 - size1;
    }

    size_t element_size_by_ptr(const void* element_ptr) const
    {
        size_t idx = find_element(element_ptr);
        return element_size(idx);
    }


    size_t find_element(const void* element_ptr) const
    {
        size_t offset  = compute_element_offset(element_ptr);

        MEMORIA_ASSERT(offset, >=, 0);

        for (psize_t c = 0; c < layout_size_ / 4; c++)
        {
            if (offset < element_offset(c))
            {
                return c - 1;
            }
        }

        panic("packed allocator: the element at offset {} is not in this allocator", offset);
    }


    template <typename T>
    const T* get(size_t idx) const
    {
        static_assert(IsPackedAlignedV<T>, "Invalid type alignment for packed allocator (8 bytes at most)");

        const T* addr = ptr_cast<const T>(base() + element_offset(idx));
        return addr;
    }

    template <typename T>
    T* get(size_t idx)
    {
        static_assert(IsPackedAlignedV<T>, "Invalid type alignment for packed allocator (8 bytes at most)");
        T* addr = ptr_cast<T>(base() + element_offset(idx));
        return addr;
    }

    bool is_empty(size_t idx) const
    {
        return element_size(idx) == 0;
    }

    AllocationBlock describe(size_t idx)
    {
        size_t offset  = element_offset(idx);
        size_t size    = element_size(idx);

        return AllocationBlock(size, offset, base() + offset);
    }

    AllocationBlockConst describe(size_t idx) const
    {
        size_t offset  = element_offset(idx);
        size_t size    = element_size(idx);

        return AllocationBlockConst(size, offset, base() + offset);
    }

    template <typename T>
    T* allocate(size_t idx, size_t block_size)
    {
        static_assert(IsPackedStructV<T>, "May allocate only Standard Layout types having PackedAllocatable as header");
        static_assert(IsPackedAlignedV<T>, "Invalid type alignment for packed allocator (8 bytes at most)");

        auto block = allocate(idx, block_size, PackedBlockType::ALLOCATABLE);

        T* object = block.cast<T>();

        object->init(block.size());

        return object;
    }

    template <typename T>
    T* allocate_space(size_t idx, size_t block_size)
    {
        static_assert(IsPackedAlignedV<T>, "Invalid type alignment for packed allocator (8 bytes at most)");
        static_assert(IsPackedStructV<T>, "May allocate only Standard Layout types having PackedAllocatable as header");

        auto block = allocate(idx, block_size, PackedBlockType::ALLOCATABLE);

        return block.cast<T>();
    }

    template <typename T>
    T* allocate_empty(size_t idx, bool do_init = true)
    {
        static_assert(IsPackedStructV<T>, "May allocate only Standard Layout types having PackedAllocatable as header");
        static_assert(IsPackedAlignedV<T>, "Invalid type alignment for packed allocator (8 bytes at most)");

        size_t block_size = T::empty_size();

        auto block = allocate(idx, block_size, PackedBlockType::ALLOCATABLE);

        T* object = block.cast<T>();

        if (do_init) {
            object->init();
        }

        return object;
    }


    template <typename T>
    T* allocate_default(size_t idx)
    {
        static_assert(IsPackedStructV<T>, "May allocate only Standard Layout types having PackedAllocatable as header");
        static_assert(IsPackedAlignedV<T>, "Invalid type alignment for packed allocator (8 bytes at most)");

        size_t available_client_area = this->free_space();
        size_t block_size = T::default_size(available_client_area);

        auto block = allocate(idx, block_size, PackedBlockType::ALLOCATABLE);

        T* object = block.cast<T>();

        object->init_default(block_size);

        return object;
    }



    PackedAllocator* allocate_allocator(size_t idx, size_t streams)
    {
        size_t block_size = PackedAllocator::empty_size(streams);

        auto block = allocate(idx, block_size, PackedBlockType::ALLOCATABLE);

        PackedAllocator* object = block.cast<PackedAllocator>();

        object->init(block_size, streams);

        return object;
    }


    template <typename T>
    T* allocate(size_t idx)
    {
        static_assert(IsPackedAlignedV<T>, "Invalid type alignment for packed allocator (8 bytes at most)");
        static_assert(!std::is_base_of<PackedAllocatable, T>::value,
                "Only classes that are not derived from PackedAllocatable "
                "should be instantiated this way");

        auto block = allocate(idx, sizeof(T), PackedBlockType::RAW_MEMORY);
        return block.cast<T>();
    }

    template <typename T>
    T* allocate_array_by_length(size_t idx, size_t length)
    {
        static_assert(IsPackedAlignedV<T>, "Invalid type alignment for packed allocator (8 bytes at most)");
        static_assert(!std::is_base_of<PackedAllocatable, T>::value,
                "Only classes that are not derived from PackedAllocatable "
                "should be instantiated this way");

        auto block = allocate(idx, length, PackedBlockType::RAW_MEMORY);
        return block.cast<T>();
    }

    template <typename T>
    T* allocate_array_by_size(size_t idx, size_t size)
    {
        static_assert(IsPackedAlignedV<T>, "Invalid type alignment for packed allocator (8 bytes at most)");
        static_assert(!std::is_base_of<PackedAllocatable, T>::value,
                "Only classes that are not derived from PackedAllocatable "
                "should be instantiated this way");

        auto block = allocate(idx, sizeof(T) * size, PackedBlockType::RAW_MEMORY);
        return block.cast<T>();
    }


    AllocationBlock allocate(size_t idx, size_t size, PackedBlockType type)
    {
        size_t allocation_size = PackedAllocatable::round_up_bytes(size);

        set_block_type(idx, type);

        resize_block(idx, allocation_size);

        size_t offset = element_offset(idx);

        memset(base() + offset, 0, allocation_size);

        if (type == PackedBlockType::ALLOCATABLE)
        {
            PackedAllocatable* alc = ptr_cast<PackedAllocatable>(base() + offset);
            alc->set_allocator_offset(this);
        }

        MEMORIA_ASSERT(reinterpret_cast<uintptr_t>(base() + offset) % 8, ==, 0);

        return AllocationBlock(allocation_size, offset, base() + offset);
    }

    void import_block(size_t idx, const PackedAllocator* src, size_t src_idx)
    {
        auto src_block  = src->describe(src_idx);
        auto type       = src->block_type(src_idx);

        resize_block(idx, src_block.size());

        set_block_type(idx, type);

        auto tgt_block  = this->describe(idx);

        const uint8_t* src_ptr    = src_block.ptr();
        uint8_t* tgt_ptr          = tgt_block.ptr();

        CopyByteBuffer(src_ptr, tgt_ptr, src_block.size());

        if (src_block.size() > 0 && type == PackedBlockType::ALLOCATABLE)
        {
            PackedAllocatable* element = ptr_cast<PackedAllocatable>(tgt_block.ptr());
            element->set_allocator_offset(this);
        }
    }

    void free(size_t idx)
    {
        size_t size = element_size(idx);
        if (size > 0)
        {
            move_elements_down(idx + 1, size);

            if (allocatable_.allocator_offset() > 0) {
                pack();
            }
        }
    }

    void clear(size_t idx)
    {
        auto block = describe(idx);
        memset(block.ptr(), 0, block.size());
    }

    void set_block_type(size_t idx, PackedBlockType type)
    {
        Bitmap* bitmap = this->bitmap();
        SetBit(bitmap, idx, type == PackedBlockType::ALLOCATABLE);
    }

    PackedBlockType block_type(size_t idx) const
    {
        const Bitmap* bitmap = this->bitmap();
        return GetBit(bitmap, idx) ? PackedBlockType::ALLOCATABLE : PackedBlockType::RAW_MEMORY;
    }

    void dump(std::ostream& out = std::cout) const
    {
        out << "PackedAllocator Layout:" << std::endl;
        out << "Block Size: " << block_size_ << std::endl;
        out << "Layout Size: " << layout_size_ << std::endl;
        out << "Bitmap Size: " << bitmap_size_ << std::endl;

        out << "Allocated Size: " << allocated() << std::endl;
        out << "ClientArea Size: " << client_area() << std::endl;
        out << "FreeSpace Size: " << free_space() << std::endl;

        dump_layout(out);

        out << "PackedAllocator Block Types Bitmap:" << std::endl;
        const Bitmap* bitmap = this->bitmap();

        dumpSymbols<Bitmap>(out, layout_size_/4, 1, [bitmap](size_t idx){
            return GetBit(bitmap, idx);
        });
    }

    void dump_allocator(std::ostream& out = std::cout) const {
    	dump(out);
    }

    void dump_layout(std::ostream& out = std::cout) const
    {
        dumpArray<size_t>(out, layout_size_/4, [this](size_t idx){
            return this->element_offset(idx);
        });
    }


    size_t enlarge(size_t delta)
    {
        return resize(PackedAllocatable::round_up_bytes(block_size_ + delta));
    }

    size_t shrink(size_t delta)
    {
        return resize(PackedAllocatable::round_up_bytes(block_size_ - delta));
    }

    void resize_block(size_t new_size)
    {
        block_size_ = new_size;
    }

    size_t resize(size_t new_size)
    {
        if (allocatable_.allocator_offset() > 0)
        {
            Allocator* alloc = allocatable_.allocator();
            auto block_size_tmp = alloc->resize_block(this, new_size);
            block_size_ = block_size_tmp;
        }
        else if (new_size > block_size_)
        {
            // The top-level allocator is the block: it does not grow. A
            // mutation that needs more space than the block has must have been
            // refused by its prepare_*() step (PkdUpdateStatus::FAILURE).
            panic("packed allocator is out of space: requested {} bytes, the block has {}", new_size, block_size_);
        }

        return block_size_;
    }

    size_t pack()
    {
        size_t free_space = this->free_space();
        return resize(block_size_ - free_space);
    }

    MMA_NODISCARD size_t compute_free_space_up() const
    {
        size_t space{};

        const PackedAllocator* alloc = this;

        while (alloc)
        {
            space += alloc->free_space();
            alloc = alloc->allocatable_.allocator_or_null();
        }

        return space;
    }


    void generateDataEvents(IBlockDataEventHandler* handler) const
    {
        handler->startGroup("ALLOCATOR");

        handler->value("PARENT_ALLOCATOR", &allocatable_.allocator_offset());

        handler->value("BLOCK_SIZE",    &block_size_);

        size_t client_area = this->client_area();
        size_t free_space  = this->free_space();

        handler->value("CLIENT_AREA",  &client_area);
        handler->value("FREE_SPACE",   &free_space);

        handler->value("LAYOUT_SIZE",   &layout_size_);
        handler->value("BITMAP_SIZE",   &bitmap_size_);

        handler->endGroup();
    }


    template <typename SerializationData>
    void serialize(SerializationData& buf) const
    {
        FieldFactory<psize_t>::serialize(buf, allocatable_.allocator_offset_);
        FieldFactory<psize_t>::serialize(buf, block_size_);
        FieldFactory<psize_t>::serialize(buf, layout_size_);
        FieldFactory<psize_t>::serialize(buf, bitmap_size_);

        psize_t layout_size = layout_size_ / 4;

        FieldFactory<psize_t>::serialize(buf, layout(), layout_size);

        FieldFactory<Bitmap>::serialize(buf, bitmap(), bitmap_size_/sizeof(Bitmap));
    }


    template <typename DeserializationData>
    void deserialize(DeserializationData& buf)
    {
        FieldFactory<psize_t>::deserialize(buf, allocatable_.allocator_offset_);
        FieldFactory<psize_t>::deserialize(buf, block_size_);
        FieldFactory<psize_t>::deserialize(buf, layout_size_);
        FieldFactory<psize_t>::deserialize(buf, bitmap_size_);

        psize_t layout_size = layout_size_ / 4;

        FieldFactory<psize_t>::deserialize(buf, layout(), layout_size);

        FieldFactory<Bitmap>::deserialize(buf, bitmap(), bitmap_size_/sizeof(Bitmap));

        // The layout the bytes gave places the segments: they lie in this
        // allocator, and it in the block, before anything is read or written
        // through them (M-R20, M-R18's open item).
        if constexpr (requires { buf.overrun; buf.dst_end; }) {
            if (!buf.overrun && buf.dst_end) {
                if (!deserialized_layout_fits(buf.dst_end)) {
                    buf.refuse("an allocator's layout outside its block");
                    return;
                }
                // Its parent: none for the first (the node's), else one read before.
                const size_t offset = allocatable_.allocator_offset();
                const bool first = buf.allocators.empty();
                if (first ? offset != 0
                          : (offset == 0 || offset > static_cast<size_t>(reinterpret_cast<const char*>(this) - buf.dst_begin)
                             || std::find(buf.allocators.begin(), buf.allocators.end(),
                                          static_cast<const void*>(reinterpret_cast<const char*>(this) - offset)) == buf.allocators.end()))
                {
                    buf.refuse("an allocator's parent offset leads to no allocator of the block");
                    return;
                }
                buf.allocators.push_back(this);
            }
        }
    }

    // A deserialized allocator lies in [this, dst_end): its block, the
    // layout's offsets in order, its last offset within its block.
    bool deserialized_layout_fits(const char* dst_end) const noexcept
    {
        const uintptr_t self = reinterpret_cast<uintptr_t>(this);
        const uintptr_t end = reinterpret_cast<uintptr_t>(dst_end);
        if (self > end || block_size_ > end - self) {
            return false;
        }
        if (layout_size_ < 4 || layout_size_ % 4 != 0) {
            return false;
        }
        const size_t header = static_cast<size_t>(buffer_ - reinterpret_cast<const uint8_t*>(this));
        if (static_cast<size_t>(layout_size_) + bitmap_size_ > block_size_ ||
            header + layout_size_ + bitmap_size_ > block_size_) {
            return false;
        }
        const size_t room = block_size_ - (header + layout_size_ + bitmap_size_);
        const psize_t* lt = layout();
        const size_t n = layout_size_ / 4;
        for (size_t c = 0; c < n; c++) {
            if (lt[c] > room || (c > 0 && lt[c] < lt[c - 1])) {
                return false;
            }
        }
        return true;
    }

    template <typename T, typename SerializationData>
    void serializeSegment(SerializationData& buf, size_t segment) const
    {
        auto data = this->describe(segment);
        FieldFactory<T>::serialize(buf, ptr_cast<const T>(data.ptr()), data.size() / (psize_t)sizeof(T));
    }

    template <typename T, typename DeserializationData>
    void deserializeSegment(DeserializationData& buf, size_t segment)
    {
        auto data = this->describe(segment);
        FieldFactory<T>::deserialize(buf, ptr_cast<T>(data.ptr()), data.size() / (psize_t)sizeof(T));
    }


    constexpr static size_t my_size()  {
        return sizeof(MyType);
    }


    void print_layout() const
    {
        println("Packed allocator layout: {} {} {}", layout_size_/4, bitmap_size_, block_size_);
        for (size_t c = 0; c < layout_size_/4; c++) {
            AllocationBlockConst block = describe(c);
            println("\tblock: {} :: {} :: {}", c, block.offset(), block.size());
        }
    }


    PackedAllocatorUpdateState make_allocator_update_state()
    {
        const Allocator* alloc = get_top_level();
        return PackedAllocatorUpdateState(alloc->free_space());
    }

    Expected<void> check_blocks() const
    {
        size_t total = allocated();
        if (total > block_size_) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "PackedAllocator: allocated data {} exceeds the block size {}", total, block_size_
            );
        }

        const PackedAllocator* parent = this->parent();
        if (parent) {
            size_t my_size = parent->element_size_by_ptr(this);
            if (my_size < block_size_) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "PackedAllocator: block size {} exceeds the parent allocator's element size {}", block_size_, my_size
                );
            }
        }

        return {};
    }

    // Load-time validation (docs/error-model.md): checks, without asserting,
    // everything a reader of this allocator relies on, for an allocator that
    // has `available` bytes from its start (the block, or the slot its parent
    // gives it):
    //
    // - the header, the layout and the bitmap fit into the block, and the
    //   block into `available`;
    // - the layout has an even number of entries, at least two, and the
    //   bitmap has a bit for each;
    // - the slot offsets start at 0, do not decrease, are 8-byte aligned and
    //   end inside the client area.
    //
    // The structures in the slots are validated by their own validate(), see
    // validate_packed_slot(), which also checks that a nested allocator
    // points back at this one. Fails with ErrorCode::CORRUPT_DATA.
    Expected<void> validate(size_t available) const
    {
        if (available < my_size()) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "PackedAllocator: {} bytes cannot hold the header of {} bytes", available, my_size()
            );
        }

        if (block_size_ > available) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "PackedAllocator: block size {} exceeds the {} bytes available", block_size_, available
            );
        }

        if (layout_size_ < 2 * sizeof(psize_t) || layout_size_ % (2 * sizeof(psize_t)) != 0) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "PackedAllocator: layout size {} is not a positive multiple of {}", layout_size_, 2 * sizeof(psize_t)
            );
        }

        size_t entries = layout_size_ / sizeof(psize_t);
        if (bitmap_size_ != PackedAllocatable::round_up_bits(entries)) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "PackedAllocator: bitmap size {} does not match the {} layout entries (expected {})",
                bitmap_size_, entries, PackedAllocatable::round_up_bits(entries)
            );
        }

        size_t meta_size = size_t{my_size()} + layout_size_ + bitmap_size_;
        if (meta_size > block_size_) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "PackedAllocator: header, layout ({}) and bitmap ({}) take {} bytes, more than the block size {}",
                layout_size_, bitmap_size_, meta_size, block_size_
            );
        }

        size_t client_area = this->client_area();
        const psize_t* offsets = layout();

        if (offsets[0] != 0) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "PackedAllocator: slot 0 starts at {}, not at 0", offsets[0]
            );
        }

        for (size_t c = 1; c < entries; c++)
        {
            if (offsets[c] < offsets[c - 1]) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "PackedAllocator: slot {} starts at {}, before the end of slot {} at {}", c - 1, offsets[c - 1], c, offsets[c]
                );
            }
            if (offsets[c] % PackedAllocationAlignment != 0) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "PackedAllocator: slot offset {} of entry {} is not {}-byte aligned", offsets[c], c, PackedAllocationAlignment
                );
            }
        }

        if (offsets[entries - 1] > client_area) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "PackedAllocator: slots end at {}, past the client area of {} bytes", offsets[entries - 1], client_area
            );
        }

        return {};
    }

    // The layout that init(block_size, blocks) makes for a structure of
    // `blocks` slots (an even number of entries, see init()).
    Expected<void> validate_elements(size_t blocks, const char* struct_name) const
    {
        size_t entries = blocks + (blocks % 2 ? 1 : 2);
        if (layout_size_ / sizeof(psize_t) != entries) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "{}: the allocator has {} layout entries, a structure of {} slots has {}",
                struct_name, layout_size_ / sizeof(psize_t), blocks, entries
            );
        }
        return {};
    }

    // At least `bytes` in slot `idx`.
    Expected<void> validate_slot_size(size_t idx, size_t bytes, const char* struct_name, const char* slot_name) const
    {
        size_t size = element_size(idx);
        if (size < bytes) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "{}: {} (slot {}) has {} bytes, it needs {}", struct_name, slot_name, idx, size, bytes
            );
        }
        return {};
    }

    // A slot of plain data (an array) is not marked allocatable: every move of
    // the slots writes a back-offset into the first bytes of each allocatable
    // one (reattach_allocatables()), here into the data (M-R3: a Varchar
    // buffer's first offset, then a memmove of ~2^64 bytes). The allocator
    // does not know its slots' types (a structure's header may hold 0, not its
    // back-offset), the structure that owns the slot checks it.
    Expected<void> validate_raw_slot(size_t idx, const char* struct_name, const char* slot_name) const
    {
        if (is_allocatable(idx) && element_size(idx) > 0) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "{}: {} (slot {}) is plain data, marked allocatable", struct_name, slot_name, idx
            );
        }
        return {};
    }

    void for_each_block(std::function<void (size_t, AllocationBlockConst)> fn) const {
        size_t size = elements();
        for (size_t s = 0; s < size; s++) {
            fn(s, describe(s));
        }
    }

private:
    psize_t& set_element_offset(size_t idx)
    {
        return *(ptr_cast<psize_t>(buffer_) + idx);
    }


    // Elements [idx, elements()) lie one after another: their data move by
    // one memmove, then the layout's offsets from idx on, and the allocators
    // among them, which keep their offset from this one
    // (docs/packed-performance.md 5.18).
    void move_elements_up(size_t idx, size_t delta)
    {
        pkd_checks::note_shift(get_top_level());

        psize_t* offsets = layout();
        const size_t entries = layout_size_ / 4;
        const size_t from = offsets[idx];
        const size_t to = offsets[entries - 1];
        if (to > from) {
            std::memmove(base() + from + delta, base() + from, to - from);
        }

        for (size_t ii = idx; ii < entries; ii++) {
            offsets[ii] += delta;
        }
        reattach_allocatables(idx);
    }

    void move_elements_down(size_t idx, size_t delta)
    {
        pkd_checks::note_shift(get_top_level());

        psize_t* offsets = layout();
        const size_t entries = layout_size_ / 4;
        const size_t from = offsets[idx];
        const size_t to = offsets[entries - 1];
        if (to > from) {
            std::memmove(base() + from - delta, base() + from, to - from);
        }

        for (size_t ii = idx; ii < entries; ii++) {
            offsets[ii] -= delta;
        }
        reattach_allocatables(idx);
    }

    // The allocators among elements [idx, elements()) after a move.
    void reattach_allocatables(size_t idx)
    {
        const size_t n = elements();
        for (size_t ii = idx; ii < n; ii++) {
            if (is_allocatable(ii) && element_size(ii) > 0) {
                ptr_cast<PackedAllocatable>(base() + element_offset(ii))->set_allocator_offset(this);
            }
        }
    }
};

// After a commit: the space it took from the block (its top-level
// allocator's free space at the prepare step less now) is at most the space
// its prepare step counted in `state`; more would have let the commit run out
// of space halfway. With MEMORIA_PKD_CHECKS. The counts are upper bounds: a
// prepare step need not count space a commit frees. MEMORIA_PKD_CONSUMED_LOG
// in the environment prints every commit that took less than counted.
inline void pkd_check_consumed(const PackedAllocator* alloc, const PackedAllocatorUpdateState& state, const char* op)
{
    if constexpr (pkd_checks::Checks) {
        const PackedAllocator* top = alloc->get_top_level();
        int64_t consumed = state.available() - static_cast<int64_t>(top->free_space());
        if (MMA_UNLIKELY(consumed > state.allocated())) {
            panic("packed allocator: {} took {} bytes from the block, its prepare step counted {}",
                  op, consumed, state.allocated());
        }

        static const bool log = std::getenv("MEMORIA_PKD_CONSUMED_LOG") != nullptr;
        if (MMA_UNLIKELY(log && consumed != state.allocated())) {
            fmt::print(stderr, "PKD_CONSUMED {} prepared={} consumed={}\n", op, state.allocated(), consumed);
        }
    }
}

// Load-time validation of the structure of type T in slot `idx` of `alloc`,
// an allocator whose own layout has been validated (PackedAllocator::validate).
// An empty slot is valid unless `required`. A structure with validate(size_t)
// is validated with the slot's size; for any other type the slot must hold
// sizeof(T) bytes. Errors are ErrorCode::CORRUPT_DATA.
template <typename T>
Expected<void> validate_packed_slot(const PackedAllocator* alloc, size_t idx, bool required = false)
{
    size_t size = alloc->element_size(idx);
    if (size == 0) {
        if (required) {
            return make_error(ErrorCode::CORRUPT_DATA, "slot {}: the structure is missing", idx);
        }
        return {};
    }

    if constexpr (requires (const T& t) { { t.validate(size) } -> std::same_as<Expected<void>>; }) {
        // A nested allocator grows and shrinks through its parent, which it
        // finds by its back-offset.
        if constexpr (std::is_base_of_v<PackedAllocator, T>) {
            if (!alloc->is_allocatable(idx)) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "slot {}: a packed allocator in a slot that is not marked allocatable", idx
                );
            }
            if (size < PackedAllocator::my_size()) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "slot {}: {} bytes, too few for a packed allocator", idx, size
                );
            }

            const T* element = alloc->template get<T>(idx);
            size_t expected = static_cast<size_t>(ptr_cast<const uint8_t>(element) - ptr_cast<const uint8_t>(alloc));
            if (element->allocatable().allocator_offset() != expected) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "slot {}: the structure points to its allocator {} bytes back, the allocator is {} bytes back",
                    idx, element->allocatable().allocator_offset(), expected
                );
            }
        }
        MEMORIA_TRY_VOID_CONTEXT(alloc->template get<T>(idx)->validate(size), "slot {}", idx);
    }
    else {
        if (size < sizeof(T)) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "slot {}: {} bytes, the structure needs {}", idx, size, sizeof(T)
            );
        }
    }

    return {};
}

template <typename T>
T* get(PackedAllocator* alloc, size_t idx)  {
    return alloc->template get<T>(idx);
}

template <typename T>
const T* get(const PackedAllocator* alloc, size_t idx)  {
    return alloc->template get<T>(idx);
}

template <typename T>
T* get(PackedAllocator& alloc, size_t idx)  {
    return alloc.template get<T>(idx);
}

template <typename T>
const T* get(const PackedAllocator& alloc, size_t idx)  {
    return alloc.template get<T>(idx);
}


template <typename T>
T* allocate(PackedAllocator* alloc, size_t idx)  {
    return alloc->template allocate<T>(idx);
}


template <typename T>
T* allocate(PackedAllocator& alloc, size_t idx)  {
    return alloc.template allocate<T>(idx);
}

template <typename T>
Span<T> span(PackedAllocator* alloc, size_t idx)  {
    size_t offset  = alloc->element_offset(idx);
    size_t size    = alloc->element_size(idx);

    return Span<T>(ptr_cast<T>(alloc->base() + offset), size / sizeof(T));
}

template <typename T>
Span<const T> span(const PackedAllocator* alloc, size_t idx)  {
    size_t offset  = alloc->element_offset(idx);
    size_t size    = alloc->element_size(idx);

    return Span<const T>(ptr_cast<const T>(alloc->base() + offset), size / sizeof(T));
}



template <typename... Types> struct SerializeTool;

template <typename Head, typename... Tail>
struct SerializeTool<Head, Tail...> {
    template <typename SerializationData>
    static void serialize(const PackedAllocator* allocator, SerializationData& buf, size_t idx = 0)
    {
        if (!allocator->is_empty(idx))
        {
            const Head* obj = allocator->template get<Head>(idx);
            obj->serialize(buf);
        }

        SerializeTool<Tail...>::serialize(allocator, buf, idx + 1);
    }
};

template <typename Head, typename... Tail>
struct SerializeTool<TypeList<Head, Tail...>> {
    template <typename SerializationData>
    static void serialize(const PackedAllocator* allocator, SerializationData& buf, size_t idx = 0)
    {
        if (!allocator->is_empty(idx))
        {
            const Head* obj = allocator->template get<Head>(idx);
            obj->serialize(buf);
        }

        SerializeTool<Tail...>::serialize(allocator, buf, idx + 1);
    }
};

template <>
struct SerializeTool<> {
    template <typename SerializationData>
    static void serialize(const PackedAllocator* allocator, SerializationData& buf, size_t idx = 0) {}
};

template <>
struct SerializeTool<TypeList<>> {
    template <typename SerializationData>
    static void serialize(const PackedAllocator* allocator, SerializationData& buf, size_t idx = 0) {}
};



template <typename... Types> struct DeserializeTool;

template <typename Head, typename... Tail>
struct DeserializeTool<Head, Tail...> {

    template <typename DeserializationData>
    static void deserialize(PackedAllocator* allocator, DeserializationData& buf, size_t idx = 0)
    {
        // Bounded (M-R20): nothing more after an overrun; a segment the
        // layout does not have is one (its offsets would be read past it).
        if constexpr (requires { buf.overrun; }) {
            if (buf.overrun) {
                return;
            }
            if (idx >= allocator->elements()) {
                buf.refuse("a segment the allocator's layout does not have");
                return;
            }
        }
        if (!allocator->is_empty(idx))
        {
            Head* obj = allocator->template get<Head>(idx);
            obj->deserialize(buf);
        }

        DeserializeTool<Tail...>::deserialize(allocator, buf, idx + 1);
    }
};

template <typename Head, typename... Tail>
struct DeserializeTool<TypeList<Head, Tail...>> {

    template <typename DeserializationData>
    static void deserialize(PackedAllocator* allocator, DeserializationData& buf, size_t idx = 0)
    {
        // Bounded (M-R20): nothing more after an overrun; a segment the
        // layout does not have is one (its offsets would be read past it).
        if constexpr (requires { buf.overrun; }) {
            if (buf.overrun) {
                return;
            }
            if (idx >= allocator->elements()) {
                buf.refuse("a segment the allocator's layout does not have");
                return;
            }
        }
        if (!allocator->is_empty(idx))
        {
            Head* obj = allocator->template get<Head>(idx);
            obj->deserialize(buf);
        }

        DeserializeTool<Tail...>::deserialize(allocator, buf, idx + 1);
    }
};

template <>
struct DeserializeTool<> {
    template <typename DeserializationData>
    static void deserialize(PackedAllocator* allocator, DeserializationData& buf, size_t idx = 0) {}
};

template <>
struct DeserializeTool<TypeList<>> {
    template <typename DeserializationData>
    static void deserialize(PackedAllocator* allocator, DeserializationData& buf, size_t idx = 0) {}
};



template <typename... Types> struct GenerateDataEventsTool;

template <typename Head, typename... Tail>
struct GenerateDataEventsTool<Head, Tail...> {
    static void generateDataEvents(const PackedAllocator* allocator, IBlockDataEventHandler* handler, size_t idx = 0)
    {
        if (!allocator->is_empty(idx))
        {
            Head* obj = allocator->template get<Head>(idx);
            obj->generateDataEvents(handler);
        }

        DeserializeTool<Tail...>::generateDataEvents(allocator, handler, idx + 1);
    }
};

template <typename Head, typename... Tail>
struct GenerateDataEventsTool<TypeList<Head, Tail...>> {
    static void generateDataEvents(const PackedAllocator* allocator, IBlockDataEventHandler* handler, size_t idx = 0)
    {
        if (!allocator->is_empty(idx))
        {
            Head* obj = allocator->template get<Head>(idx);
            obj->generateDataEvents(handler);
        }

        DeserializeTool<Tail...>::generateDataEvents(allocator, handler, idx + 1);
    }
};

template <>
struct GenerateDataEventsTool<> {
    static void generateDataEvents(PackedAllocator* allocator, IBlockDataEventHandler* handler, size_t idx = 0) {}
};

template <>
struct GenerateDataEventsTool<TypeList<>> {
    static void generateDataEvents(PackedAllocator* allocator, IBlockDataEventHandler* handler, size_t idx = 0) {}
};

template <typename PkdStructSO>
void dump(const PkdStructSO* ps, std::ostream& out = std::cout)
{
    TextBlockDumper dumper(out);
    ps->generateDataEvents(&dumper);
}

}
