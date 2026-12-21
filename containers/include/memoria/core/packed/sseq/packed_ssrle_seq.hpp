
// Copyright 2021-2025 Victor Smirnov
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

#include <memoria/core/memory/ptr_cast.hpp>
#include <memoria/core/ssrle/ssrle.hpp>

#include <memoria/core/tools/static_array.hpp>
#include <memoria/core/tools/optional.hpp>
#include <memoria/core/meta/list.hpp>
#include <memoria/profiles/common/block_operations.hpp>

#include <memoria/core/packed/sseq/packed_ssrle_seq_so.hpp>

#include <memoria/core/packed/tools/packed_allocator.hpp>
#include <memoria/core/packed/datatype_buffer/packed_datatype_buffer.hpp>

#include <memoria/core/integer/accumulator_common.hpp>

#include "ssrleseq/ssrleseq_reindex_fn.hpp"
#include "ssrleseq/ssrleseq_iterator.hpp"


#include <ostream>

namespace memoria {

template <size_t AlphabetSize> class IOSSRLEBuffer;

template <
    size_t AlphabetSize_,
    size_t BytesPerBlock_,
    bool Use64BitSize_ = false
>
struct PkdSSRLSeqTypes {
    static constexpr size_t AlphabetSize    = AlphabetSize_;
    static constexpr size_t BytesPerBlock   = BytesPerBlock_;
    static constexpr bool Use64BitSize      = Use64BitSize_;
};

template <typename Types> class PkdSSRLESeq;

template <
    size_t AlphabetSize,
    size_t BytesPerBlock = 256,
    bool Use64BitSize = false
>
using PkdSSRLESeqT = PkdSSRLESeq<PkdSSRLSeqTypes<AlphabetSize, BytesPerBlock, Use64BitSize>>;

template <typename Types_>
class PkdSSRLESeq: public PackedAllocator {

    using Base = PackedAllocator;

    template <typename, typename>
    friend class PackedSSRLESeqSO;

public:
    static constexpr uint32_t VERSION = 1;

    using Types  = Types_;
    using MyType = PkdSSRLESeq<Types_>;

    static constexpr PkdSearchType KeySearchType        = PkdSearchType::SUM;
    static constexpr PkdSearchType SearchType           = PkdSearchType::SUM;
    static constexpr PackedDataTypeSize SizeType        = PackedDataTypeSize::VARIABLE;


    static constexpr size_t AlphabetSize    = Types::AlphabetSize;
    static constexpr size_t BitsPerSymbol   = BitsPerSymbolConstexpr(AlphabetSize);

    static_assert(AlphabetSize >= 2 && AlphabetSize <= 256, "AlphabetSize must be in [2, ... 256]");

    using SymbolsRunT = SSRLERun<BitsPerSymbol>;
    using RunTraits   = SSRLERunTraits<BitsPerSymbol>;
    using CodeUnitT   = typename RunTraits::CodeUnitT;
    using SymbolT     = typename RunTraits::SymbolT;
    using RunSizeT    = typename RunTraits::RunSizeT;
    using SeqSizeT    = std::conditional_t<Types::Use64BitSize, uint64_t, UAcc128T>;

    using Iterator = ssrleseq::SymbolsRunIterator<MyType>;

    static constexpr size_t BytesPerBlockBase          = Types::BytesPerBlock;
    static constexpr size_t BytesPerBlock              = BytesPerBlockBase * BitsPerSymbol;
    static constexpr size_t AtomsPerBlock              = BytesPerBlock / sizeof(typename RunTraits::CodeUnitT);
    static constexpr size_t SegmentSizeInAtoms         = RunTraits::SEGMENT_SIZE_UNITS;

    static_assert(BytesPerBlock % 8 == 0, "Must be multiple of 8 bytes");
    // Runs do not cross an index block's boundary: a block is whole segments.
    static_assert(BytesPerBlock % RunTraits::SEGMENT_SIZE_BYTES == 0,
                  "an index block must be whole segments of runs");

    enum {
        METADATA, SIZE_INDEX, SUM_INDEX, SYMBOLS, TOTAL_SEGMENTS_
    };

    using Base::clear;

    using SumValueT  = SeqSizeT;
    using SizeValueT = SeqSizeT;

    using SumIndex    = PackedDataTypeBufferT<SumValueT, true, AlphabetSize, DTOrdering::SUM>;
    using SizeIndex   = PackedDataTypeBufferT<SizeValueT, true, 1, DTOrdering::SUM>;

    using SumIndexSO  = typename SumIndex::SparseObject;
    using SizeIndexSO = typename SizeIndex::SparseObject;

    class Metadata {
        SeqSizeT size_;
        uint64_t code_units_;
        psize_t flags_;
    public:
        const SeqSizeT& size() const        {return size_;}
        void set_size(const SeqSizeT& val)  {size_ = val;}

        void add_size(const SeqSizeT& val) {size_ += val;}
        void sub_size(const SeqSizeT& val) {size_ -= val;}

        const uint64_t& code_units() const  {return code_units_;}
        void set_code_units(uint64_t val)   {code_units_ = val;}

        psize_t flags() const {return flags_;}
        void set_flags(psize_t flags) {flags_ = flags;}

        SeqSizeT& size_mut()        {return size_;}
        uint64_t& code_units_mut()  {return code_units_;}

        const psize_t& flags_imm() const  {return flags_;}
        psize_t& flags_mut()        {return flags_;}
    };

    struct Tools {};

    using ExtData = std::tuple<>;
    using SparseObject = PackedSSRLESeqSO<ExtData, MyType>;

    static constexpr size_t number_of_indexes(size_t capacity) {
        return capacity <= BytesPerBlock ? 0 : div_up(capacity, BytesPerBlock);
    }

    static constexpr size_t div_up(size_t value, size_t divisor) {
        return (value / divisor) + ((value % divisor) ? 1 : 0);
    }

public:
    PkdSSRLESeq() = default;

    const SeqSizeT& size() const noexcept {return metadata()->size();}
    uint64_t code_units() const noexcept {return metadata()->code_units();}

    // FIXME: Make setters private/protected

    // ====================================== Accessors ================================= //

    const Metadata* metadata() const noexcept {
        return Base::template get<Metadata>(METADATA);
    }

    Metadata* metadata() noexcept {
        return Base::template get<Metadata>(METADATA);
    }

    bool has_sum_index() const noexcept {
        return element_size(SUM_INDEX) > 0;
    }

    SumIndex* sum_index() noexcept {
        return Base::template get<SumIndex>(SUM_INDEX);
    }

    const SumIndex* sum_index() const noexcept {
        return Base::template get<SumIndex>(SUM_INDEX);
    }

    bool has_size_index() const noexcept {
        return element_size(SIZE_INDEX) > 0;
    }

    SizeIndex* size_index() noexcept {
        return Base::template get<SizeIndex>(SIZE_INDEX);
    }

    const SizeIndex* size_index() const noexcept {
        return Base::template get<SizeIndex>(SIZE_INDEX);
    }

    Span<CodeUnitT> symbols_block() noexcept {
        return span<CodeUnitT>(this, SYMBOLS);
    }

    Span<const CodeUnitT> symbols() const noexcept {
        return span<CodeUnitT>(this, SYMBOLS).subspan(0, code_units());
    }

    size_t symbols_block_capacity() const noexcept {
        return symbols_block_capacity(metadata());
    }

    size_t symbols_block_capacity(const Metadata* meta) const noexcept {
        return symbols_block_size() - meta->code_units();
    }

    size_t symbols_block_size() const noexcept {
        return this->element_size(SYMBOLS);
    }

    bool has_index() const noexcept {
        return has_size_index() && has_sum_index();
    }

    Tools tools() const noexcept {
        return Tools();
    }

    Iterator iterator() const noexcept {
        return Iterator(span<CodeUnitT>(this, SYMBOLS).subspan(0, code_units()));
    }

    static Iterator iterator_from(Span<const CodeUnitT> units) {
        return Iterator(units);
    }

    Iterator iterator(size_t atom_idx) const noexcept {
        auto syms = span<CodeUnitT>(this, SYMBOLS).subspan(0, code_units());
        return Iterator(syms, atom_idx);
    }

    Iterator block_iterator(size_t block_num) const noexcept {
        auto syms = span<CodeUnitT>(this, SYMBOLS).subspan(0, code_units());
        return Iterator(syms, block_num * AtomsPerBlock);
    }


public:

    // ===================================== Allocation ================================= //

    using PackedAllocator::block_size;

    size_t compute_block_size(const MyType* other) const {
        return compute_block_size(this->symbols_block_size() + other->symbols_block_size());
    }

    static size_t compute_block_size(size_t symbols_block_capacity)
    {
        size_t metadata_length = PackedAllocatable::round_up_bytes(sizeof(Metadata));

        size_t symbols_block_capacity_aligned = PackedAllocatable::round_up_bytes(
                    symbols_block_capacity
        );

        size_t index_size = number_of_indexes(symbols_block_capacity_aligned);

        size_t size_index_length{};
        size_t sum_index_length{};

        if (index_size > 0) {
            size_index_length   = SizeIndex::compute_block_size(index_size);
            sum_index_length    = SumIndex::compute_block_size(index_size);
        }

        size_t block_size       = Base::block_size(
                    metadata_length
                    + size_index_length
                    + sum_index_length
                    + symbols_block_capacity_aligned,
                    TOTAL_SEGMENTS_);

        return block_size;
    }

    void init(size_t block_size)
    {
        MEMORIA_ASSERT(block_size, >=, empty_size());
        return init();
    }

    void init() {
        return init_bs(empty_size());
    }

    void init_bs(size_t block_size)
    {
        Base::init(block_size, TOTAL_SEGMENTS_);

        auto meta = Base::template allocate<Metadata>(METADATA);

        meta->set_size(SeqSizeT{});
        meta->set_code_units(0);

        Base::set_block_type(SIZE_INDEX, PackedBlockType::ALLOCATABLE);
        Base::set_block_type(SUM_INDEX,  PackedBlockType::ALLOCATABLE);
        Base::set_block_type(SYMBOLS, PackedBlockType::RAW_MEMORY);
    }

    void clear()
    {
        Base::resize_block(SYMBOLS, 0);

        removeIndex();

        auto meta = this->metadata();

        meta->set_size(SeqSizeT{});
        meta->set_code_units(0);
    }

    void reset() {
        auto meta = this->metadata();

        meta->set_size(SeqSizeT{});
        meta->set_code_units(0);
    }


public:
    static constexpr size_t default_size(size_t available_space)
    {
        return empty_size();
    }

    void init_default(size_t block_size) {
        return init();
    }


    static size_t empty_size()
    {
        size_t metadata_length     = PackedAllocatable::round_up_bytes(sizeof(Metadata));
        size_t size_index_length   = 0;
        size_t sum_index_length    = 0;
        size_t symbols_block_capacity = 0;

        size_t block_size          = Base::block_size(
                    metadata_length
                    + size_index_length
                    + sum_index_length
                    + symbols_block_capacity,
                    TOTAL_SEGMENTS_);

        return block_size;
    }


    void removeIndex()
    {
        Base::free(SIZE_INDEX);
        Base::free(SUM_INDEX);
    }


    void createIndex(size_t capacity) {
        allocate_empty<SizeIndex>(SIZE_INDEX);
        allocate_empty<SumIndex>(SUM_INDEX);
    }

    // ========================================= Update ================================= //

private:

public:

    void ensure_capacity(size_t capacity)
    {
        size_t current_capacity = this->symbols_block_capacity();

        if (current_capacity < capacity) {
            return enlargeData(capacity - current_capacity);
        }
    }

    bool has_capacity(size_t required_capacity) const
    {
        size_t current_capacity = this->symbols_block_capacity();
        return current_capacity >= required_capacity;
    }


    void enlargeData(size_t length)
    {
        size_t new_size = this->element_size(SYMBOLS) + length;
        Base::resize_block(SYMBOLS, new_size);
    }


public:




    // Load-time validation, for a sequence with `available` bytes (its slot):
    // the allocator's layout, the metadata slot, the code units inside the
    // symbols block; each run decodes inside the code units without crossing
    // a segment, its symbols are in the alphabet, a padding run is not empty;
    // the runs hold `size` symbols; when the sequence has indexes, both are
    // valid buffers with a row per block of code units and the size index
    // sums to `size`. Fails with ErrorCode::CORRUPT_DATA.
    Expected<void> validate(size_t available) const
    {
        constexpr const char* NAME = "PkdSSRLESeq";

        LOGOS_TRY_VOID(Base::validate(available));
        LOGOS_TRY_VOID(Base::validate_elements(TOTAL_SEGMENTS_, NAME));
        LOGOS_TRY_VOID(Base::validate_slot_size(METADATA, sizeof(Metadata), NAME, "metadata"));
        LOGOS_TRY_VOID(Base::validate_raw_slot(SYMBOLS, NAME, "the symbols block"));

        const Metadata* meta = this->metadata();
        size_t capacity = symbols_block_size() / sizeof(CodeUnitT);
        if (meta->code_units() > capacity) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "{}: {} code units, the symbols block holds {}", NAME, meta->code_units(), capacity
            );
        }
        size_t code_units = meta->code_units();

        const CodeUnitT* units = ptr_cast<const CodeUnitT>(Base::base() + Base::element_offset(SYMBOLS));

        SeqSizeT total{};
        size_t idx = 0;
        while (idx < code_units)
        {
            size_t unit_size = (units[idx] & RunTraits::make_mask(RunTraits::CODE_WORD_SIZE_BITS)) + 1;
            if (idx + unit_size > code_units) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "{}: the run at code unit {} takes {} units, past the end at {}", NAME, idx, unit_size, code_units
                );
            }

            if (idx / SegmentSizeInAtoms != (idx + unit_size - 1) / SegmentSizeInAtoms) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "{}: the run at code unit {} ({} units) crosses a segment boundary", NAME, idx, unit_size
                );
            }

            // The pattern fits the run's code word: decode_unit_to() takes
            // the run length's bits as what the pattern leaves (M-R3: a
            // longer pattern made them wrap, and shifts by 64 or more).
            {
                size_t pattern_length = (units[idx] >> RunTraits::CODE_WORD_SIZE_BITS) & RunTraits::make_mask(RunTraits::LEN_BITS);
                size_t header_bits = RunTraits::CODE_WORD_SIZE_BITS + RunTraits::LEN_BITS;
                if (header_bits + pattern_length * BitsPerSymbol > unit_size * sizeof(CodeUnitT) * 8) {
                    return make_error(ErrorCode::CORRUPT_DATA,
                        "{}: the run at code unit {} has a pattern of {} symbols, its {} units hold fewer",
                        NAME, idx, pattern_length, unit_size
                    );
                }
            }

            SymbolsRunT run;
            RunTraits::decode_unit_to(units + idx, run);

            if (run) {
                for (size_t s = 0; s < run.pattern_length(); s++) {
                    if (run.symbol(s) >= AlphabetSize) {
                        return make_error(ErrorCode::CORRUPT_DATA,
                            "{}: the run at code unit {} has symbol {}, the alphabet has {}", NAME, idx, run.symbol(s), AlphabetSize
                        );
                    }
                }
                total += SeqSizeT{run.full_run_length()};
                idx += unit_size;
            }
            else if (run.is_padding()) {
                size_t length = run.run_length();
                if (length == 0 || idx + length > code_units) {
                    return make_error(ErrorCode::CORRUPT_DATA,
                        "{}: the padding at code unit {} has {} units, the code units end at {}", NAME, idx, length, code_units
                    );
                }
                // A padding fills its segment to the end, as the writer puts
                // it (M-R20, M-R3's open item: one ending elsewhere was seen
                // only when a block's index row disagreed).
                if ((idx + length) % SegmentSizeInAtoms != 0) {
                    return make_error(ErrorCode::CORRUPT_DATA,
                        "{}: the padding at code unit {} has {} units, it ends inside a segment of {}",
                        NAME, idx, length, SegmentSizeInAtoms
                    );
                }
                idx += length;
            }
            else {
                // Readers stop at a unit that is neither a run nor a padding.
                break;
            }
        }

        if (total != meta->size()) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "{}: the runs hold {} symbols, the size is {}", NAME, total, meta->size()
            );
        }

        if (has_size_index() || has_sum_index())
        {
            if (!(has_size_index() && has_sum_index())) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "{}: one of the size and sum indexes is missing", NAME
                );
            }

            MEMORIA_TRY_VOID_CONTEXT(validate_packed_slot<SizeIndex>(this, SIZE_INDEX), "{}: the size index", NAME);
            MEMORIA_TRY_VOID_CONTEXT(validate_packed_slot<SumIndex>(this, SUM_INDEX), "{}: the sum index", NAME);

            size_t blocks = div_up(code_units, AtomsPerBlock);
            if (size_index()->size() != blocks || sum_index()->size() != blocks) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "{}: the size and sum indexes have {} and {} rows, the code units make {} blocks",
                    NAME, size_index()->size(), sum_index()->size(), blocks
                );
            }

            typename SizeIndex::ExtData ext_data{};
            SizeIndexSO sizes(&ext_data, const_cast<SizeIndex*>(size_index()));
            SeqSizeT indexed = sizes.sum(0);
            if (indexed != meta->size()) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "{}: the size index sums to {}, the size is {}", NAME, indexed, meta->size()
                );
            }

            // Each block's row, against its runs: rank, select and the
            // optional buffers' value positions read the rows (M-R3: a row
            // moved to another, the total kept, passed). One more walk of the
            // runs, at load only, of a sequence that has an index.
            ExtData seq_ext{};
            SparseObject seq_so(&seq_ext, const_cast<MyType*>(this));
            MEMORIA_TRY_VOID_CONTEXT(seq_so.check(), "{}: the indexes", NAME);
        }

        return {};
    }

    template <typename SerializationData>
    void serialize(SerializationData& buf) const
    {
        Base::serialize(buf);

        const Metadata* meta = this->metadata();

        FieldFactory<SeqSizeT>::serialize(buf, meta->size());
        FieldFactory<uint64_t>::serialize(buf, meta->code_units());
        FieldFactory<psize_t>::serialize(buf, meta->flags_imm());

        if (has_size_index()){
            size_index()->serialize(buf);
        }

        if (has_sum_index()){
            sum_index()->serialize(buf);
        }

        auto code_units = this->symbols();
        FieldFactory<CodeUnitT>::serialize(buf, code_units.data(), code_units.size());
    }


    template <typename DeserializationData>
    void deserialize(DeserializationData& buf)
    {
        Base::deserialize(buf);
        if constexpr (requires { buf.overrun; }) {
            if (buf.overrun) {
                return;     // its allocator refused (M-R20): nothing is read through it
            }
        }

        Metadata* meta = this->metadata();

        FieldFactory<SeqSizeT>::deserialize(buf, meta->size_mut());
        FieldFactory<uint64_t>::deserialize(buf, meta->code_units_mut());
        FieldFactory<psize_t>::deserialize(buf, meta->flags_mut());

        if (has_size_index()) {
            size_index()->deserialize(buf);
        }

        if (has_sum_index()) {
            sum_index()->deserialize(buf);
        }

        FieldFactory<CodeUnitT>::deserialize(buf, symbols_block().data(), meta->code_units());
    }
};


template <typename Types>
struct PackedStructTraits<PkdSSRLESeq<Types>> {
    using SearchKeyDataType = BigInt;

    using AccumType = BigInt;
    using SearchKeyType = BigInt;

    static constexpr PackedDataTypeSize DataTypeSize = PackedDataTypeSize::VARIABLE;

    static constexpr PkdSearchType KeySearchType = PkdSearchType::SUM;
    static constexpr size_t Indexes = PkdSSRLESeq<Types>::AlphabetSize;
};



}
