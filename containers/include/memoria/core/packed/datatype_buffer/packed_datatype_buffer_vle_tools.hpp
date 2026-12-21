
// Copyright 2019-2025 Victor Smirnov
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

#include <memoria/core/packed/tools/packed_ref.hpp>
#include <memoria/core/packed/tools/packed_allocator_types.hpp>
#include <memoria/core/packed/datatype_buffer/packed_datatype_buffer_common_tools.hpp>
#include <memoria/core/tools/span.hpp>

#include <memoria/core/tools/bitmap.hpp>

#include <memoria/api/common/ctr_batch_input.hpp>

#include <cstring>
#include <type_traits>


namespace memoria {
namespace pdtbuf_ {


// A dimension of variable-length values: a data block with the values one
// after another and an offsets block of size + 1 offsets, row r being the
// bytes [offsets[r], offsets[r + 1]) of the data block.
//
// The offsets are in BYTES, as the sizes of the packed blocks are: no
// computation in here mixes units. Values are spans of T (atoms); the
// interface to the buffer counts in atoms (lengths, Span<const T>), and the
// conversion happens once, where a length enters or leaves. Every offset is a
// whole number of atoms (validate()).
template <typename T0, typename PkdStruct, size_t Dimension, size_t Block, size_t Blocks, size_t DimensionsStart>
class PDTDimension<Span<T0>, PkdStruct, Dimension, Block, Blocks, DimensionsStart> {
    using T = std::remove_const_t<T0>;

    PkdStruct* pkd_buf_;
    size_t column_;

    using DataSizeType = psize_t;

    static constexpr size_t DataBlock       = Block + 0;
    static constexpr size_t OffsetsBlock    = Block + 1;

    // Bytes of an atom.
    static constexpr size_t AtomSize = sizeof(T);

    using MyType = PDTDimension;

public:
    static constexpr size_t Width = 2;

    PDTDimension(PkdStruct* pkd_buf, size_t column):
        pkd_buf_(pkd_buf),
        column_(column)
    {}


    constexpr size_t data_block_num() const noexcept {
        return DimensionsStart + Blocks * column_ + DataBlock;
    }

    constexpr size_t offsets_block_num() const noexcept {
        return DimensionsStart + Blocks * column_ + OffsetsBlock;
    }

    PkdPtr<T> data() {
        return pkd_ptr(pkd_buf_->template get<T>(data_block_num()), pkd_buf_);
    }

    PkdPtr<const T> data() const {
        return pkd_ptr(pkd_buf_->template get<const T>(data_block_num()), pkd_buf_);
    }

    // The data block as bytes.
    PkdPtr<uint8_t> bytes() {
        return pkd_ptr(pkd_buf_->template get<uint8_t>(data_block_num()), pkd_buf_);
    }

    PkdPtr<const uint8_t> bytes() const {
        return pkd_ptr(pkd_buf_->template get<const uint8_t>(data_block_num()), pkd_buf_);
    }

    PkdPtr<DataSizeType> offsets() {
        return pkd_ptr(pkd_buf_->template get<DataSizeType>(offsets_block_num()), pkd_buf_);
    }

    PkdPtr<const DataSizeType> offsets() const {
        return pkd_ptr(pkd_buf_->template get<DataSizeType>(offsets_block_num()), pkd_buf_);
    }

    static void allocate_empty(PkdStruct* alloc, size_t column)
    {
        alloc->template allocate_array_by_size<DataSizeType>(DimensionsStart + Blocks * column + OffsetsBlock, 1);
    }

    static size_t data_block_size(size_t capacity) {
        return 0;
    }

    // Load-time validation: the offsets block holds size + 1 offsets, they do
    // not decrease, each is a whole number of atoms, and the last one is
    // inside the data block.
    template <typename Metadata>
    Expected<void> validate(const Metadata& meta) const
    {
        LOGOS_TRY_VOID(pkd_buf_->validate_raw_slot(offsets_block_num(), "PackedDataTypeBuffer", "an offsets block"));
        LOGOS_TRY_VOID(pkd_buf_->validate_raw_slot(data_block_num(), "PackedDataTypeBuffer", "a data block"));
        size_t offsets_bytes = pkd_buf_->element_size(offsets_block_num());
        size_t size = meta.size();
        if (offsets_bytes / sizeof(DataSizeType) < size + 1) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "PackedDataTypeBuffer: column {} has room for {} offsets, the size {} needs {}",
                column_, offsets_bytes / sizeof(DataSizeType), size, size + 1
            );
        }

        auto offs = offsets();
        for (size_t c = 0; c <= size; c++) {
            if (offs[c] % AtomSize) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "PackedDataTypeBuffer: column {}, offset {} of row {} is not a whole number of {}-byte atoms",
                    column_, offs[c], c, AtomSize
                );
            }
            if (c < size && offs[c + 1] < offs[c]) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "PackedDataTypeBuffer: column {}, offset {} of row {} is less than offset {} of row {}",
                    column_, offs[c + 1], c + 1, offs[c], c
                );
            }
        }

        size_t data_capacity = pkd_buf_->element_size(data_block_num());
        if (offs[size] > data_capacity) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "PackedDataTypeBuffer: column {}, the data ends at byte {}, the data block holds {}",
                column_, offs[size], data_capacity
            );
        }

        return {};
    }

    template <typename Metadata>
    static void init_metadata(Metadata& metadata, size_t column) {
    }

    static constexpr size_t empty_size_aligned() {
        return PackedAllocatable::round_up_bytes(sizeof(psize_t));
    }

    // Bytes of the values.
    template <typename Metadata>
    size_t data_bytes(const Metadata& meta) const {
        return offsets()[meta.size()];
    }

    // Atoms of the values.
    template <typename Metadata>
    size_t data_size(const Metadata& meta) const {
        return data_bytes(meta) / AtomSize;
    }

    template <typename Metadata>
    size_t joint_data_length(const Metadata& my_meta, const PkdStruct* other, const Metadata& other_meta) const
    {
        size_t my_data_bytes = data_bytes(my_meta);
        size_t other_data_bytes = other->template dimension<Dimension>(column_).data_bytes(other_meta);

        size_t data_size = PackedAllocatable::round_up_bytes(my_data_bytes + other_data_bytes);

        size_t offsets_size = PackedAllocatable::round_up_bytes(
             (my_meta.offsets_size() + other_meta.offsets_size() - 1) * sizeof (DataSizeType)
        );

        return data_size + offsets_size;
    }

    void set(Span<const T>& span, size_t row) const
    {
        auto offs = offsets();
        // A view of the value: valid until zones of the block shift.
        const T* start = ptr_cast<const T>(bytes().raw() + offs[row]);
        span = Span<const T>(start, (offs[row + 1] - offs[row]) / AtomSize);
    }

    void lengths(size_t& value, size_t row, size_t size) const {
        value = length(row, size);
    }

    // Atoms of rows [row, row + size).
    size_t length(size_t row, size_t size) const
    {
        auto offs = offsets();
        return (offs[row + size] - offs[row]) / AtomSize;
    }

    size_t length(size_t row) const {
        return length(row, 1);
    }

    // Room for `extra_size` rows of `extra_data_length` atoms at `start`.
    void insert_space(size_t start, size_t extra_size, size_t extra_data_length)
    {
        auto& meta = pkd_buf_->metadata();

        size_t extra_bytes = extra_data_length * AtomSize;
        size_t offsets_size = meta.offsets_size();
        size_t data_bytes = this->data_bytes(meta);

        pkd_buf_->resize_block(offsets_block_num(), (offsets_size + extra_size) * sizeof(DataSizeType));
        pkd_buf_->resize_block(data_block_num(), data_bytes + extra_bytes);

        auto offsets = this->offsets();
        auto data = this->bytes();

        size_t data_start = offsets[start];

        MemMoveBuffer(offsets.raw() + start, offsets.raw() + (start + extra_size), offsets_size - start);
        MemMoveBuffer(data.raw() + data_start, data.raw() + data_start + extra_bytes, data_bytes - data_start);

        shift_offsets_right(start + extra_size, offsets_size + extra_size, extra_bytes);
    }

    void remove_space(size_t start, size_t size)
    {
        auto& meta = pkd_buf_->metadata();

        size_t room_start = start;
        size_t room_end = start + size;

        size_t data_bytes = this->data_bytes(meta);
        size_t offsets_size = meta.offsets_size();

        auto offsets = this->offsets();
        auto data    = this->bytes();

        size_t data_start  = offsets[room_start];
        size_t data_end    = offsets[room_end];
        size_t removed     = data_end - data_start;

        shift_offsets_left(room_end, offsets_size, removed);

        MemMoveBuffer(offsets.raw() + room_end, offsets.raw() + room_start, offsets_size - room_end);
        MemMoveBuffer(data.raw() + data_end, data.raw() + data_start, data_bytes - data_end);

        pkd_buf_->resize_block(offsets_block_num(), (offsets_size - size) * sizeof(DataSizeType));
        pkd_buf_->resize_block(data_block_num(), data_bytes - removed);
    }

    // Row `idx` takes the length of `value`; its bytes are not written.
    void resize_row(size_t idx, const Span<const T>& value) {
        resize_block(idx, 1, value.length());
    }

    // Rows [idx, idx + size) take new_len atoms in all; the rows after them
    // move, the bytes of the rows are not written.
    void resize_block(size_t idx, size_t size, size_t new_len)
    {
        auto& meta = pkd_buf_->metadata();

        size_t offsets_size = meta.offsets_size();
        size_t data_bytes = this->data_bytes(meta);

        auto offsets = this->offsets();

        size_t offset1 = offsets[idx];
        size_t offset2 = offsets[idx + size];

        size_t current_bytes = offset2 - offset1;
        size_t new_bytes = new_len * AtomSize;

        size_t tail_bytes = data_bytes - offset2;

        if (current_bytes < new_bytes)
        {
            size_t delta = new_bytes - current_bytes;

            pkd_buf_->resize_block(data_block_num(), data_bytes + delta);
            auto data = this->bytes();
            MemMoveBuffer(data.raw() + offset2, data.raw() + offset2 + delta, tail_bytes);

            shift_offsets_right(idx + size, offsets_size, delta);
        }
        else if (current_bytes > new_bytes)
        {
            size_t delta = current_bytes - new_bytes;

            auto data = this->bytes();
            MemMoveBuffer(data.raw() + offset2, data.raw() + offset2 - delta, tail_bytes);
            pkd_buf_->resize_block(data_block_num(), data_bytes - delta);

            shift_offsets_left(idx + size, offsets_size, delta);
        }
    }

    // Writes `value` at the start of row `idx` and makes row idx + 1 start
    // right after it. Rows written one after another this way fill a room
    // resize_block() made for them, the boundaries between them included.
    void replace_row(size_t idx, const Span<const T>& value)
    {
        auto offsets = this->offsets();
        size_t offset = offsets[idx];
        size_t value_bytes = value.size() * AtomSize;

        if (value_bytes) {
            std::memcpy(this->bytes().raw() + offset, value.data(), value_bytes);
        }

        offsets[idx + 1] = offset + value_bytes;
    }

    // Rows [copy_from, copy_from + count), `data_length` atoms, to rows
    // [copy_to, ...) of `other`, which has room for them.
    void copy_to(PkdStruct* other, size_t copy_from, size_t count, size_t copy_to, size_t data_length) const
    {
        auto other_dim = other->template dimension<Dimension>(column_);

        auto offsets = this->offsets();
        auto other_offsets = other_dim.offsets();

        size_t other_data_start = other_offsets[copy_to];
        size_t data_start = offsets[copy_from];

        size_t length_bytes = data_length * AtomSize;
        if (length_bytes) {
            std::memcpy(other_dim.bytes().raw() + other_data_start, this->bytes().raw() + data_start, length_bytes);
        }

        for (size_t i = 0; i < count; i++)
        {
            other_offsets[copy_to + i] = offsets[copy_from + i] - data_start + other_data_start;
        }
    }

    // Rows [idx, idx + size) from rows [start, start + size) of an input
    // buffer, whose offsets are in atoms; `data_length` atoms in all.
    template <typename Buffer>
    void copy_from_databuffer(size_t idx, size_t start, size_t size, size_t data_length, const Buffer& buffer)
    {
        const auto* buffer_offsets = buffer.template offsets<Dimension>(start);
        const auto* data_src = buffer.template data<Dimension>(start);

        auto local_offsets = this->offsets();

        size_t local_offset_prefix  = local_offsets[idx];
        size_t buffer_offset_prefix = buffer_offsets[0];

        size_t length_bytes = data_length * AtomSize;
        if (length_bytes) {
            std::memcpy(this->bytes().raw() + local_offset_prefix, data_src, length_bytes);
        }

        for (size_t c = 0; c < size; c++) {
            local_offsets[c + idx] = (buffer_offsets[c] - buffer_offset_prefix) * AtomSize + local_offset_prefix;
        }
    }

    template <typename DT>
    void copy_from_databuffer(size_t idx, size_t start, size_t size, size_t data_length, const BatchDTBuffer<DT>& buffer)
    {
        auto local_offsets = this->offsets();
        size_t local_offset_prefix  = local_offsets[idx];

        for (size_t c = 0; c < size; c++) {
            auto val = buffer.get(c + start);
            auto descr = DataTypeTraits<DT>::describe_data(val);
            auto span = std::get<0>(descr);
            size_t value_bytes = span.size() * AtomSize;

            if (value_bytes) {
                std::memcpy(this->bytes().raw() + local_offset_prefix, span.data(), value_bytes);
            }

            local_offset_prefix += value_bytes;
            local_offsets[c + idx + 1] = local_offset_prefix;
        }
    }

    void copy_from(size_t idx, const Span<const T>& span) {
        replace_row(idx, span);
    }

    // The bytes the block grows by when `span` is inserted.
    template <typename Metadata>
    size_t estimate_insert_upsize(const Span<const T>& span, const Metadata& meta) const
    {
        size_t offsets_block0 = pkd_buf_->element_size(offsets_block_num());
        size_t offsets_block1 = PackedAllocatable::round_up_bytes(
            (meta.offsets_size() + 1) * sizeof(DataSizeType)
        );

        size_t data_block0 = pkd_buf_->element_size(data_block_num());
        size_t data_block1 = PackedAllocatable::round_up_bytes(
            data_bytes(meta) + span.length() * AtomSize
        );

        return data_block1 - data_block0 + offsets_block1 - offsets_block0;
    }

    // The bytes the block grows by when row `idx` takes `span`.
    template <typename Metadata>
    size_t estimate_replace_upsize(size_t idx, const Span<const T>& span, const Metadata& meta) const
    {
        size_t existing_bytes = this->length(idx) * AtomSize;
        size_t new_bytes      = span.length() * AtomSize;

        if (existing_bytes < new_bytes)
        {
            size_t data_block0 = pkd_buf_->element_size(data_block_num());
            size_t data_block1 = PackedAllocatable::round_up_bytes(
                data_bytes(meta) - existing_bytes + new_bytes
            );

            return data_block1 > data_block0 ? data_block1 - data_block0 : 0;
        }

        return 0;
    }

    template <typename SerializationData, typename Metadata>
    void serialize(const Metadata& meta, SerializationData& buf) const
    {
        FieldFactory<DataSizeType>::serialize(buf, offsets().raw(), meta.offsets_size());
        FieldFactory<T>::serialize(buf, data().raw(), this->data_size(meta));
    }

    template <typename DeserializationData, typename Metadata>
    void deserialize(const Metadata& meta, DeserializationData& buf)
    {
        FieldFactory<DataSizeType>::deserialize(buf, offsets().raw(), meta.offsets_size());
        FieldFactory<T>::deserialize(buf, data().raw(), this->data_size(meta));
    }


    // The dimension's blocks, in bytes, after `other` is merged into it.
    template <typename Metadata>
    size_t compute_dimension_size_for_merge(const PDTDimension& other, const Metadata& meta, const Metadata& other_meta) const
    {
        size_t offsets_size = PackedAllocatable::round_up_bytes(
            (meta.size() + other_meta.size() + 1) * sizeof (DataSizeType)
        );

        size_t data_size = PackedAllocatable::round_up_bytes(
            this->data_bytes(meta) + other.data_bytes(other_meta)
        );

        return offsets_size + data_size;
    }

    // ... after `size` rows of `data_len` atoms are inserted.
    template <typename Metadata>
    size_t compute_dimension_size_for_insert(size_t size, size_t data_len, const Metadata& meta) const
    {
        size_t offsets_size = PackedAllocatable::round_up_bytes(
            (meta.size() + size + 1) * sizeof (DataSizeType)
        );

        size_t data_size = PackedAllocatable::round_up_bytes(
            this->data_bytes(meta) + data_len * AtomSize
        );

        return offsets_size + data_size;
    }

    // ... after rows [idx, idx + size) take `data_len` atoms in all.
    template <typename Metadata>
    size_t compute_dimension_size_for_update(size_t idx, size_t size, size_t data_len, const Metadata& meta) const
    {
        size_t offsets_size = PackedAllocatable::round_up_bytes(
            (meta.size() + 1) * sizeof (DataSizeType)
        );

        auto offsets = this->offsets();
        size_t existing_bytes = offsets[idx + size] - offsets[idx];

        size_t data_size = PackedAllocatable::round_up_bytes(
            this->data_bytes(meta) - existing_bytes + data_len * AtomSize
        );

        return offsets_size + data_size;
    }

    // ... after rows [start, end) are removed.
    template <typename Metadata>
    size_t compute_dimension_size_for_remove(size_t start, size_t end, const Metadata& meta) const
    {
        size_t offsets_size = PackedAllocatable::round_up_bytes(
            (meta.size() - (end - start) + 1) * sizeof (DataSizeType)
        );

        auto offsets = this->offsets();
        size_t removed_bytes = offsets[end] - offsets[start];

        size_t data_size = PackedAllocatable::round_up_bytes(
            this->data_bytes(meta) - removed_bytes
        );

        return offsets_size + data_size;
    }

private:
    void shift_offsets_right(size_t start, size_t end, size_t shift_bytes) {
        auto offsets = this->offsets();
        for (size_t c = start; c < end; c++){
            offsets[c] += shift_bytes;
        }
    }

    void shift_offsets_left(size_t start, size_t end, size_t shift_bytes) {
        auto offsets = this->offsets();
        for (size_t c = start; c < end; c++){
            offsets[c] -= shift_bytes;
        }
    }
};


}}
