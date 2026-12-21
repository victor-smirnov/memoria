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

// The OLTP store's eviction queue scan on a queue of a few leaves. The scan
// used to leave only the loop over one leaf at the first marker a reader can
// still see, and went on releasing the blocks of the next leaves.

#include <memoria/store/oltp/eviction_queue_scan.hpp>

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <vector>

namespace {

// A leaf of the queue, as the chunk iterator of Vector<UBigInt> shows it.
struct Chunk {
    std::vector<std::vector<uint64_t>>* leaves;
    size_t idx;

    const std::vector<uint64_t>& keys() const {return (*leaves)[idx];}
    bool is_after_end() const {return false;}
    bool is_before_start() const {return false;}

    std::shared_ptr<Chunk> next_chunk() const {
        if (idx + 1 < leaves->size()) {
            return std::make_shared<Chunk>(Chunk{leaves, idx + 1});
        }
        return {};
    }
};

uint64_t marker(uint64_t seq) {return seq << 4 | 0xF;}

}

TEST_CASE("oltp.eviction_queue_scan") {
    // Snapshot 1 evicted 10 and 11, snapshot 2 evicted 20, 21 and 22 (the
    // last two in the next leaf), snapshot 3 evicted 30.
    std::vector<std::vector<uint64_t>> leaves{
        {marker(1), 10, 11},
        {marker(2), 20},
        {21, 22},
        {marker(3), 30},
    };

    auto is_marker = [](uint64_t v) {return (v & 0xF) == 0xF;};
    auto seq = [](uint64_t v) {return v >> 4;};

    auto scan = [&](uint64_t oldest_reader, std::vector<uint64_t>& released) {
        return memoria::oltp::scan_eviction_queue(
            std::make_shared<Chunk>(Chunk{&leaves, 0}), oldest_reader, is_marker, seq,
            [&](uint64_t v) {released.push_back(v);}
        );
    };

    // A reader of snapshot 2: only snapshot 1's blocks go.
    std::vector<uint64_t> released;
    CHECK(scan(2, released) == 3);
    CHECK(released == std::vector<uint64_t>{10, 11});

    // No reader older than 4: everything goes.
    released.clear();
    CHECK(scan(4, released) == 9);
    CHECK(released == std::vector<uint64_t>{10, 11, 20, 21, 22, 30});

    // A reader of snapshot 1: nothing goes.
    released.clear();
    CHECK(scan(1, released) == 0);
    CHECK(released.empty());
}
