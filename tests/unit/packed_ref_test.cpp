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

// References into packed blocks across shifts of zones: PkdRef follows its
// structure, a stale PkdPtr and a shift under a borrowed view panic
// (MEMORIA_PKD_CHECKS).

#include <memoria/core/packed/tools/packed_ref.hpp>
#include <memoria/core/tools/assert.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <vector>

using namespace memoria;

namespace {

// A top-level allocator of three slots, slot 1 a nested allocator of two.
struct Blocks {
    std::vector<uint64_t> memory;
    PackedAllocator* top;

    Blocks(): memory(PackedAllocator::block_size(4096, 3) / sizeof(uint64_t) + 1)
    {
        top = ptr_cast<PackedAllocator>(memory.data());
        top->allocatable().setTopLevelAllocator();
        top->init(PackedAllocator::block_size(4096, 3), 3);

        top->allocate(0, 64, PackedBlockType::RAW_MEMORY);
        size_t nested_size = PackedAllocator::block_size(256, 2);
        PackedAllocator* nested = top->allocate(1, nested_size, PackedBlockType::ALLOCATABLE).cast<PackedAllocator>();
        nested->init(nested_size, 2);
        nested->allocate(0, 64, PackedBlockType::RAW_MEMORY);
        nested->allocate(1, 64, PackedBlockType::RAW_MEMORY);
        top->allocate(2, 64, PackedBlockType::RAW_MEMORY);

        *top->get<uint64_t>(2) = 0xA2;
        *nested->get<uint64_t>(1) = 0xB1;
    }

    PackedAllocator* nested() { return top->get<PackedAllocator>(1); }
};

}

TEST_CASE("PkdRef follows its structure when zones before it shift", "[packed][pkd-ref]") {
    Blocks b;
    PkdRef<uint64_t> in_top(b.top, 2);
    PkdRef<uint64_t> in_nested(b.nested(), 1);
    PkdRef<PackedAllocator> nested(b.nested());

    REQUIRE(*in_top == 0xA2);
    REQUIRE(*in_nested == 0xB1);
    uint64_t* old_top = in_top.get();
    uint64_t* old_nested = in_nested.get();

    b.top->resize_block(size_t{0}, 256);
    CHECK(*in_top == 0xA2);
    CHECK(*in_nested == 0xB1);
    b.nested()->resize_block(size_t{0}, 128);

    CHECK(in_top.get() != old_top);
    CHECK(in_nested.get() != old_nested);
    CHECK(*in_top == 0xA2);
    CHECK(*in_nested == 0xB1);
    CHECK(nested.get() == b.nested());
    CHECK(nested.child<uint64_t>(1).get() == in_nested.get());
}

#ifdef MEMORIA_PKD_CHECKS

TEST_CASE("A PkdPtr used after a shift of its block panics", "[packed][pkd-ref]") {
    Blocks b;
    PkdPtr<uint64_t> fresh(b.top->get<uint64_t>(2), b.top);
    CHECK(*fresh == 0xA2);

    b.top->resize_block(size_t{0}, 256);

    AssertionScope scope;
    CHECK_THROWS_AS(*fresh, AssertionFailure);

    PkdPtr<uint64_t> again(b.top->get<uint64_t>(2), b.top);
    CHECK(*again == 0xA2);
}

TEST_CASE("A shift in a nested allocator stales pointers into the whole block", "[packed][pkd-ref]") {
    Blocks b;
    PkdPtr<uint64_t> p(b.top->get<uint64_t>(2), b.top);

    b.nested()->resize_block(size_t{0}, 128);

    AssertionScope scope;
    CHECK_THROWS_AS(*p, AssertionFailure);
}

TEST_CASE("A shift while a view of the block is borrowed panics", "[packed][pkd-ref]") {
    Blocks b;
    {
        PkdBorrow borrow(b.top, "test view");
        AssertionScope scope;
        CHECK_THROWS_AS(b.top->resize_block(size_t{0}, 256), AssertionFailure);
    }

    b.top->resize_block(size_t{0}, 256);
    CHECK(*b.top->get<uint64_t>(2) == 0xA2);
}

#endif
