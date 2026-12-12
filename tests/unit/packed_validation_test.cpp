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

// Load-time validation of packed structures (docs/error-model.md): each test
// builds a real structure in memory, checks that it validates, then corrupts
// a copy the way a damaged block would be (a size, an offset, a count) and
// checks that validate() returns ErrorCode::CORRUPT_DATA. The test runs
// outside an AssertionScope, so an assertion that fired would terminate it.
// The corruptions are ones readers trip over: an SSRLE size one short is the
// "pos < size" assertion of do_access(), a buffer size past its data is a read
// past the slot, a layout offset past the client area or a wrong back-offset
// is a write outside the block on the next update.

#include <memoria/core/packed/tools/packed_struct_ptrs.hpp>
#include <memoria/core/packed/datatype_buffer/packed_datatype_buffer.hpp>
#include <memoria/core/packed/datatype_buffer/packed_datatype_opt_buffer.hpp>
#include <memoria/core/packed/sseq/packed_ssrle_seq.hpp>
#include <memoria/core/packed/sseq/packed_allocation_map.hpp>
#include <memoria/core/packed/misc/packed_map.hpp>
#include <memoria/core/datatypes/datatypes.hpp>
#include <memoria/core/tools/assert.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace memoria;
using memoria::tests::require_ok;

namespace {

// A copy of a top-level allocator's bytes (the structure in its slot 0), to
// corrupt without touching the original.
class Copy {
    std::vector<uint64_t> mem_;
    size_t size_;
public:
    explicit Copy(const PackedAllocator* alloc):
        mem_(alloc->block_size() / sizeof(uint64_t) + 1), size_(alloc->block_size())
    {
        std::memcpy(mem_.data(), alloc, size_);
    }

    PackedAllocator* alloc() { return ptr_cast<PackedAllocator>(mem_.data()); }
    size_t size() const { return size_; }

    template <typename T>
    T* get(size_t slot = 0) { return alloc()->template get<T>(slot); }
};

// The PackedAllocator header: allocator_offset, block_size, layout_size,
// bitmap_size (psize_t each), then the layout. The test pokes the fields as
// a damaged block would hold them; it checks the positions first.
struct AllocatorFields {
    static uint32_t* field(PackedAllocator* a, size_t n) { return ptr_cast<uint32_t>(a) + n; }

    static void check_positions(PackedAllocator* a) {
        REQUIRE(*field(a, 1) == a->block_size());
        REQUIRE(*field(a, 2) == a->layout_size());
        REQUIRE(*field(a, 3) == a->bitmap_size());
    }

    static uint32_t* block_size(PackedAllocator* a)  { return field(a, 1); }
    static uint32_t* layout_size(PackedAllocator* a) { return field(a, 2); }
    static uint32_t* bitmap_size(PackedAllocator* a) { return field(a, 3); }
    static uint32_t* offset(PackedAllocator* a, size_t idx) { return field(a, 4) + idx; }
};

template <typename T>
Expected<void> validate_slot0(PackedAllocator* alloc) {
    LOGOS_TRY_VOID(alloc->validate(alloc->block_size()));
    return validate_packed_slot<T>(alloc, 0, true);
}

bool message_has(const Expected<void>& r, std::string_view part) {
    return !r && to_string(r.error()).find(part) != std::string::npos;
}

#define CHECK_CORRUPT(expr, part)                                       \
    do {                                                                \
        auto r_ = (expr);                                               \
        CHECK_ERROR(r_, ErrorCode::CORRUPT_DATA);                       \
        if (!r_) { INFO(to_string(r_.error())); CHECK(message_has(r_, part)); } \
    } while (0)


// -------------------------------------------------------------- datatype buffer

using BigIntSum = PackedDataTypeBufferT<BigInt, true, 1, DTOrdering::SUM>;
using VarcharMax = PackedDataTypeBufferT<Varchar, true, 1, DTOrdering::MAX>;

template <typename Buf, typename Fn>
std::unique_ptr<PkdStructHolder<Buf>> make_buffer(size_t n, Fn&& value)
{
    auto holder = PkdStructHolder<Buf>::make_empty_unique(64 * 1024);
    auto so = holder->get_so();
    for (size_t c = 0; c < n; c++) {
        auto v = value(c);
        auto state = so.make_update_state();
        REQUIRE(is_success(so.prepare_insert(c, 1, state.first, [&](size_t, size_t) -> const auto& { return v; })));
        so.commit_insert(c, 1, state.first, [&](size_t, size_t) -> const auto& { return v; });
    }
    return holder;
}

PackedAllocator* top(const auto& holder) {
    return const_cast<PackedAllocator*>(holder->get_ptr()->allocatable().allocator());
}

}


TEST_CASE("packed validation: a valid allocator and its structures pass", "[packed][validation]") {
    auto big = make_buffer<BigIntSum>(200, [](size_t c) { return int64_t(c); });
    REQUIRE(big->get_ptr()->has_index());
    REQUIRE_OK(validate_slot0<BigIntSum>(top(big)));

    std::vector<std::string> keys;
    for (size_t c = 0; c < 100; c++) keys.push_back("key " + std::to_string(1000 + c));
    auto vc = make_buffer<VarcharMax>(keys.size(), [&](size_t c) { return U8StringView(keys[c]); });
    REQUIRE_OK(validate_slot0<VarcharMax>(top(vc)));
}

TEST_CASE("packed validation: PackedAllocator layout", "[packed][validation]") {
    auto big = make_buffer<BigIntSum>(100, [](size_t c) { return int64_t(c); });

    SECTION("block size larger than its slot") {
        Copy copy(top(big));
        auto* buf = copy.get<PackedAllocator>();
        AllocatorFields::check_positions(buf);
        *AllocatorFields::block_size(buf) += 4096;
        CHECK_CORRUPT(validate_slot0<BigIntSum>(copy.alloc()), "exceeds the");
    }
    SECTION("layout with an odd number of entries") {
        Copy copy(top(big));
        auto* buf = copy.get<PackedAllocator>();
        *AllocatorFields::layout_size(buf) += 4;
        CHECK_CORRUPT(validate_slot0<BigIntSum>(copy.alloc()), "layout size");
    }
    SECTION("bitmap size that does not match the layout") {
        Copy copy(top(big));
        auto* buf = copy.get<PackedAllocator>();
        *AllocatorFields::bitmap_size(buf) += 8;
        CHECK_CORRUPT(validate_slot0<BigIntSum>(copy.alloc()), "bitmap size");
    }
    SECTION("slot offsets that decrease") {
        Copy copy(top(big));
        auto* buf = copy.get<PackedAllocator>();
        *AllocatorFields::offset(buf, 2) = *AllocatorFields::offset(buf, 1) - 8;
        CHECK_CORRUPT(validate_slot0<BigIntSum>(copy.alloc()), "before the end of slot");
    }
    SECTION("a slot offset that is not aligned") {
        Copy copy(top(big));
        auto* buf = copy.get<PackedAllocator>();
        size_t last = buf->layout_size() / 4 - 1;
        *AllocatorFields::offset(buf, last) += 4;
        CHECK_CORRUPT(validate_slot0<BigIntSum>(copy.alloc()), "aligned");
    }
    SECTION("slots past the client area") {
        Copy copy(top(big));
        auto* buf = copy.get<PackedAllocator>();
        size_t last = buf->layout_size() / 4 - 1;
        *AllocatorFields::offset(buf, last) = static_cast<uint32_t>(buf->client_area() + 8);
        CHECK_CORRUPT(validate_slot0<BigIntSum>(copy.alloc()), "past the client area");
    }
    SECTION("a nested structure that points to another allocator") {
        Copy copy(top(big));
        auto* buf = copy.get<PackedAllocator>();
        REQUIRE(buf->is_allocatable(BigIntSum::INDEX));
        auto* index = buf->template get<PackedAllocator>(BigIntSum::INDEX);
        *ptr_cast<uint32_t>(index) += 8;
        CHECK_CORRUPT(validate_slot0<BigIntSum>(copy.alloc()), "points to its allocator");
    }
}

TEST_CASE("packed validation: PackedDataTypeBuffer", "[packed][validation]") {
    SECTION("fixed size: more values than the column holds") {
        auto big = make_buffer<BigIntSum>(20, [](size_t c) { return int64_t(c); });
        Copy copy(top(big));
        auto* buf = copy.get<BigIntSum>();
        buf->metadata().set_size(buf->size() + 100);
        CHECK_CORRUPT(validate_slot0<BigIntSum>(copy.alloc()), "holds 20 values");
    }
    SECTION("the index has the wrong number of rows") {
        auto big = make_buffer<BigIntSum>(200, [](size_t c) { return int64_t(c); });
        Copy copy(top(big));
        auto* buf = copy.get<BigIntSum>();
        auto* index = buf->template get<BigIntSum>(BigIntSum::INDEX);
        index->metadata().set_size(index->size() - 1);
        CHECK_CORRUPT(validate_slot0<BigIntSum>(copy.alloc()), "the index has");
    }

    std::vector<std::string> keys;
    for (size_t c = 0; c < 50; c++) keys.push_back("key " + std::to_string(1000 + c));
    auto vc = make_buffer<VarcharMax>(keys.size(), [&](size_t c) { return U8StringView(keys[c]); });

    // The offsets of the Varchar column: slot 3 (data in slot 2).
    constexpr size_t OFFSETS = 3;

    SECTION("variable size: more rows than offsets") {
        Copy copy(top(vc));
        auto* buf = copy.get<VarcharMax>();
        buf->metadata().set_size(buf->size() + 10);
        CHECK_CORRUPT(validate_slot0<VarcharMax>(copy.alloc()), "offsets");
    }
    SECTION("variable size: offsets that decrease") {
        Copy copy(top(vc));
        auto* buf = copy.get<VarcharMax>();
        auto* offsets = buf->template get<uint32_t>(OFFSETS);
        offsets[10] = offsets[9] - 1;
        CHECK_CORRUPT(validate_slot0<VarcharMax>(copy.alloc()), "is less than offset");
    }
    SECTION("variable size: data past the data block") {
        Copy copy(top(vc));
        auto* buf = copy.get<VarcharMax>();
        auto* offsets = buf->template get<uint32_t>(OFFSETS);
        offsets[buf->size()] += 4096;
        CHECK_CORRUPT(validate_slot0<VarcharMax>(copy.alloc()), "the data ends at");
    }
}


// ------------------------------------------------------------------- SSRLE

namespace {

template <size_t AlphabetSize>
using Seq = PkdSSRLESeqT<AlphabetSize, 256, true>;

template <size_t AlphabetSize>
std::unique_ptr<PkdStructHolder<Seq<AlphabetSize>>> make_sequence(size_t runs, size_t symbols = AlphabetSize)
{
    using S = Seq<AlphabetSize>;
    using RunT = typename S::SymbolsRunT;
    std::vector<RunT> rr;
    for (size_t c = 0; c < runs; c++) {
        rr.push_back(RunT{1, c % symbols, c % 5 + 1});
    }

    auto holder = PkdStructHolder<S>::make_empty_unique(S::compute_block_size(runs * 8 * 2));
    auto so = holder->get_so();
    auto state = so.make_update_state();
    REQUIRE(is_success(so.prepare_insert(0, state.first, Span<const RunT>(rr.data(), rr.size()))));
    so.commit_insert(0, state.first, Span<const RunT>(rr.data(), rr.size()));
    return holder;
}

}

TEST_CASE("packed validation: PkdSSRLESeq", "[packed][validation]") {
    auto small = make_sequence<4>(20);
    REQUIRE(!small->get_ptr()->has_index());
    REQUIRE_OK(validate_slot0<Seq<4>>(top(small)));

    auto large = make_sequence<4>(3000);
    REQUIRE(large->get_ptr()->has_index());
    REQUIRE_OK(validate_slot0<Seq<4>>(top(large)));

    SECTION("size one short of the runs (do_access() asserted pos < size)") {
        Copy copy(top(small));
        auto* seq = copy.get<Seq<4>>();
        seq->metadata()->sub_size(1);
        CHECK_CORRUPT(validate_slot0<Seq<4>>(copy.alloc()), "the runs hold");
    }
    SECTION("more code units than the symbols block") {
        Copy copy(top(small));
        auto* seq = copy.get<Seq<4>>();
        seq->metadata()->set_code_units(seq->symbols_block_size());
        CHECK_CORRUPT(validate_slot0<Seq<4>>(copy.alloc()), "code units, the symbols block holds");
    }
    SECTION("a run that ends past the code units") {
        Copy copy(top(small));
        auto* seq = copy.get<Seq<4>>();
        auto units = seq->symbols_block();
        // The last run's first unit: runs are 1-4 units, the size in the
        // low two bits of the first.
        size_t last = 0;
        for (size_t u = 0; u < seq->code_units(); u += (units[u] & 0x3) + 1) {
            last = u;
        }
        REQUIRE((units[last] & 0x3) < 3);
        units[last] |= 0x3;   // the size bits: four units, past the end
        CHECK_CORRUPT(validate_slot0<Seq<4>>(copy.alloc()), "past the end");
    }
    SECTION("a symbol outside the alphabet") {
        // Alphabets 3 and 4 have the same layout (2 bits per symbol).
        auto seq4 = make_sequence<4>(20, 4);
        Copy copy(top(seq4));
        CHECK_CORRUPT(validate_slot0<Seq<3>>(copy.alloc()), "the alphabet has 3");
    }
    SECTION("the size index has a row too few") {
        Copy copy(top(large));
        auto* seq = copy.get<Seq<4>>();
        auto* index = seq->size_index();
        index->metadata().set_size(index->size() - 1);
        CHECK_CORRUPT(validate_slot0<Seq<4>>(copy.alloc()), "rows");
    }
    SECTION("the size index does not sum to the size") {
        Copy copy(top(large));
        auto* seq = copy.get<Seq<4>>();
        seq->metadata()->add_size(1);
        CHECK_CORRUPT(validate_slot0<Seq<4>>(copy.alloc()), "symbols, the size is");
    }
}


// ------------------------------------------------------ the other structures

TEST_CASE("packed validation: PkdAllocationMap", "[packed][validation]") {
    using AMap = PkdAllocationMap<PkdAllocationMapTypes>;
    size_t alloc_size = PackedAllocator::block_size(8192, 1);
    std::vector<uint64_t> memory(alloc_size / sizeof(uint64_t) + 1);
    auto* alloc = ptr_cast<PackedAllocator>(memory.data());
    alloc->allocatable().setTopLevelAllocator();
    alloc->init(alloc_size, 1);
    auto* map = alloc->template allocate_default<AMap>(0);
    map->enlarge(map->capacity() / AMap::ValuesPerBranch * AMap::ValuesPerBranch);

    REQUIRE_OK(validate_slot0<AMap>(alloc));

    SECTION("size past the capacity") {
        map->set_size(map->capacity() + AMap::ValuesPerBranch);
        CHECK_CORRUPT(validate_slot0<AMap>(alloc), "exceeds the capacity");
    }
    SECTION("capacity larger than the bitmaps") {
        map->metadata()->capacity() *= 4;
        CHECK_CORRUPT(validate_slot0<AMap>(alloc), "it needs");
    }
}

TEST_CASE("packed validation: PackedDataTypeOptBuffer", "[packed][validation]") {
    using Opt = PackedDataTypeOptBufferT<BigInt, true, 1, DTOrdering::MAX>;
    auto holder = PkdStructHolder<Opt>::make_empty_unique(64 * 1024);
    auto so = holder->get_so();
    for (size_t c = 0; c < 40; c++) {
        Optional<int64_t> v = c % 3 ? Optional<int64_t>{int64_t(c)} : Optional<int64_t>{};
        auto state = so.make_update_state();
        REQUIRE(is_success(so.prepare_insert(c, 1, state.first, [&](size_t, size_t) -> const auto& { return v; })));
        so.commit_insert(c, 1, state.first, [&](size_t, size_t) -> const auto& { return v; });
    }
    REQUIRE_OK(validate_slot0<Opt>(top(holder)));

    SECTION("the array has a value fewer than the bitmap's ones") {
        Copy copy(top(holder));
        auto* opt = copy.get<Opt>();
        opt->array()->metadata().set_size(opt->array()->size() - 1);
        CHECK_CORRUPT(validate_slot0<Opt>(copy.alloc()), "the bitmap has");
    }
}

TEST_CASE("packed validation: PackedMap", "[packed][validation]") {
    using Map = PackedMap<Varchar, Varchar>;
    size_t alloc_size = PackedAllocator::block_size(16 * 1024, 1);
    std::vector<uint64_t> memory(alloc_size / sizeof(uint64_t) + 1);
    auto* alloc = ptr_cast<PackedAllocator>(memory.data());
    alloc->allocatable().setTopLevelAllocator();
    alloc->init(alloc_size, 1);
    PackedMapSO<Map> so(alloc->template allocate_empty<Map>(0));
    for (auto [key, value]: {std::pair{"one", "1"}, std::pair{"two", "2"}}) {
        auto us = so.make_update_state();
        REQUIRE(is_success(so.prepare_set(U8StringView(key), U8StringView(value), us.first)));
        so.commit_set(U8StringView(key), U8StringView(value), us.first);
    }
    REQUIRE(so.size() == 2);
    REQUIRE_OK(validate_slot0<Map>(alloc));

    SECTION("more values than keys") {
        Copy copy(alloc);
        auto* map = copy.get<Map>();
        map->values()->metadata().set_size(3);
        CHECK_CORRUPT(validate_slot0<Map>(copy.alloc()), "values");
    }
}


// ------------------------------------------- M-R3 (docs/memoria-review.md)

TEST_CASE("M-R3: a raw slot marked allocatable is refused", "[packed][validation][memoria-review]") {
    std::vector<std::string> keys;
    for (size_t c = 0; c < 50; c++) {
        keys.push_back("key " + std::to_string(1000 + c));
    }
    auto vc = make_buffer<VarcharMax>(keys.size(), [&](size_t c){ return U8StringView(keys[c]); });
    REQUIRE_OK(validate_slot0<VarcharMax>(top(vc)));

    // A move of the slots writes a back-offset into every slot marked
    // allocatable: into a raw one's data (an offset of a Varchar buffer).
    Copy copy(top(vc));
    auto* buf = copy.get<VarcharMax>();
    // Slot 3: the offsets of column 0 (slot 2 its data, 0 and 1 the
    // metadata and the index).
    REQUIRE(buf->element_size(3) > 0);
    REQUIRE(!buf->is_allocatable(3));
    buf->set_block_type(3, PackedBlockType::ALLOCATABLE);
    CHECK_CORRUPT(validate_slot0<VarcharMax>(copy.alloc()), "marked allocatable");
}

namespace {

template <size_t AlphabetSize>
std::unique_ptr<PkdStructHolder<Seq<AlphabetSize>>> make_sequence_of(std::vector<typename Seq<AlphabetSize>::SymbolsRunT> rr)
{
    using S = Seq<AlphabetSize>;
    using RunT = typename S::SymbolsRunT;
    auto holder = PkdStructHolder<S>::make_empty_unique(S::compute_block_size(64));
    auto so = holder->get_so();
    auto state = so.make_update_state();
    REQUIRE(is_success(so.prepare_insert(0, state.first, Span<const RunT>(rr.data(), rr.size()))));
    so.commit_insert(0, state.first, Span<const RunT>(rr.data(), rr.size()));
    return holder;
}

}

TEST_CASE("M-R3: an SSRLE sequence's index rows are validated", "[packed][validation][memoria-review]") {
    auto large = make_sequence<4>(3000);
    REQUIRE(large->get_ptr()->has_index());

    SECTION("a sum index row moved to another, the total kept") {
        Copy copy(top(large));
        auto* seq = copy.get<Seq<4>>();
        auto* sums = seq->sum_index();
        auto col = sums->template dimension<0>(1).data().raw();
        size_t n = sums->size();
        REQUIRE(n > 1);
        auto k = col[n - 1];
        REQUIRE(k > 0);
        col[0] += k;
        col[n - 1] -= k;
        CHECK_CORRUPT(validate_slot0<Seq<4>>(copy.alloc()), "index");
    }
    SECTION("a padding that ends inside a segment (M-R20)") {
        // Runs of 1-4 units leave paddings at segment ends; one made a unit
        // longer ends inside the next segment.
        using S = Seq<4>;
        using RunT = typename S::SymbolsRunT;
        std::vector<RunT> rr;
        for (size_t c = 0; c < 600; c++) {
            rr.push_back(RunT{c % 7 + 1, (c * 2654435761u) & 0x3FFF, (c * 7919) % 100000 + 1});
        }
        auto holder = PkdStructHolder<S>::make_empty_unique(S::compute_block_size(600 * 8 * 2));
        auto so = holder->get_so();
        auto state = so.make_update_state();
        REQUIRE(is_success(so.prepare_insert(0, state.first, Span<const RunT>(rr.data(), rr.size()))));
        so.commit_insert(0, state.first, Span<const RunT>(rr.data(), rr.size()));
        REQUIRE_OK(validate_slot0<S>(top(holder)));

        Copy copy(top(holder));
        auto* seq = copy.get<S>();
        auto units = seq->symbols_block();
        size_t idx = 0, padding = ~size_t{0};
        while (idx < seq->code_units()) {
            RunT run;
            S::RunTraits::decode_unit_to(units.data() + idx, run);
            if (run.is_padding()) {
                padding = idx;
                break;
            }
            idx += (units[idx] & 0x3) + 1;
        }
        REQUIRE(padding != ~size_t{0});
        RunT run;
        S::RunTraits::decode_unit_to(units.data() + padding, run);
        S::RunTraits::encode_run(RunT::make_padding(run.run_length() + 1), units.data() + padding, 1);
        CHECK_CORRUPT(validate_slot0<S>(copy.alloc()), "ends inside a segment");
    }
    SECTION("a run whose pattern does not fit its code word") {
        auto small = make_sequence<4>(20);
        Copy copy(top(small));
        auto* seq = copy.get<Seq<4>>();
        auto units = seq->symbols_block();
        units[0] = static_cast<uint16_t>(31u << 2);   // one unit, a pattern of 31 symbols
        CHECK_CORRUPT(validate_slot0<Seq<4>>(copy.alloc()), "pattern");
    }
}

TEST_CASE("M-R3: an allocation map's levels are validated", "[packed][validation][memoria-review]") {
    using AMap = PkdAllocationMap<PkdAllocationMapTypes>;
    size_t alloc_size = PackedAllocator::block_size(8192, 1);
    std::vector<uint64_t> memory(alloc_size / sizeof(uint64_t) + 1);
    auto* alloc = ptr_cast<PackedAllocator>(memory.data());
    alloc->allocatable().setTopLevelAllocator();
    alloc->init(alloc_size, 1);
    auto* map = alloc->template allocate_default<AMap>(0);
    map->enlarge(map->capacity() / AMap::ValuesPerBranch * AMap::ValuesPerBranch);
    REQUIRE_OK(validate_slot0<AMap>(alloc));

    map->set_bits(0, 0, 2);
    map->reindex();
    REQUIRE_OK(validate_slot0<AMap>(alloc));
    // The upper level says the pair of blocks 0, 1 is free: select_fw() at
    // level 1 hands them out again.
    SetBit(map->symbols(1), 0, 0);
    map->reindex_level(1);
    CHECK_CORRUPT(validate_slot0<AMap>(alloc), "level");
}

TEST_CASE("M-R3: SSRLE select backward of greater symbols and count backward", "[packed][memoria-review]") {
    using RunT = Seq<4>::SymbolsRunT;
    using SeqSizeT = Seq<4>::SeqSizeT;

    auto s1 = make_sequence_of<4>({RunT{1, 0, 1}, RunT{1, 2, 1}});   // 0 2
    auto so1 = s1->get_so();
    CHECK(so1.select_bw_gt(SeqSizeT{0}, 1).idx == SeqSizeT{1});
    CHECK(so1.select_bw_ge(SeqSizeT{0}, 2).idx == SeqSizeT{1});
    CHECK(so1.select_bw_ge(SeqSizeT{1}, 0).idx == SeqSizeT{0});
    CHECK(so1.select_bw_gt(SeqSizeT{1}, 1).idx == so1.size());

    auto s2 = make_sequence_of<4>({RunT{1, 1, 1}, RunT{1, 0, 2}});   // 1 0 0
    auto so2 = s2->get_so();
    CHECK(so2.count_bw(SeqSizeT{2}, 0) == SeqSizeT{2});
    CHECK(so2.count_bw(SeqSizeT{1}, 0) == SeqSizeT{1});
    CHECK(so2.count_bw(SeqSizeT{0}, 1) == SeqSizeT{1});
    CHECK(so2.count_fw(SeqSizeT{1}, 0) == SeqSizeT{2});
}
