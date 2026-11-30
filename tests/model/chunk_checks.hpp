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

// Checks of chunk iterators against a stream of the model, the same for
// every container: positions (entry_offset, chunk_offset), skips (next(n),
// prev(n)) and leaf walks (next_chunk, prev_chunk).
//
// `at(chunk, pos)` checks the chunk's element at its position against the
// model element `pos` and returns an error text, empty if they agree.
// `content(chunk, offset)` does the same for the chunk's whole leaf, which
// starts at stream position `offset`.

#include "model_support.hpp"

#include <memoria/prototypes/bt/rides/model.hpp>

#include <string>
#include <vector>

namespace memoria::tests::model {

namespace rm = memoria::bt::rides::model;

// The chunk is at stream position `pos` < size.
template <typename ChunkPtrT, typename At>
void check_at(const Trace& trace, const ChunkPtrT& chunk, size_t pos, At&& at, const std::string& what)
{
    trace.expect(static_cast<bool>(chunk), what + ": no chunk");
    trace.expect(!chunk->is_before_start(), what + ": the chunk is before the start");
    trace.expect(!chunk->is_after_end(), what + ": the chunk is after the end at position " + std::to_string(pos));
    trace.expect_eq(static_cast<size_t>(chunk->entry_offset()), pos, what + ": entry_offset");
    trace.expect(chunk->entry_offset_in_chunk() < chunk->chunk_size(), what + ": entry_offset_in_chunk is out of the chunk");
    trace.expect_eq(static_cast<size_t>(chunk->chunk_offset() + chunk->entry_offset_in_chunk()), pos,
                    what + ": chunk_offset + entry_offset_in_chunk");
    std::string err = at(chunk, pos);
    trace.expect(err.empty(), what + ": " + err);
}

template <typename ChunkPtrT>
void check_after_end(const Trace& trace, const ChunkPtrT& chunk, size_t size, const std::string& what)
{
    trace.expect(static_cast<bool>(chunk), what + ": no chunk");
    trace.expect(chunk->is_after_end(), what + ": the chunk is not after the end");
    trace.expect_eq(static_cast<size_t>(chunk->entry_offset()), size, what + ": entry_offset after the end");
}

// Where `chunk->next(n)` or `chunk->prev(n)` lands, by the model.
template <typename ChunkPtrT, typename At>
void check_skip(const Trace& trace, const ChunkPtrT& result, const rm::SkipResult& expected, size_t size,
                At&& at, const std::string& what)
{
    if (expected.after_end) {
        check_after_end(trace, result, size, what);
    }
    else if (expected.before_start) {
        // Before the start is position 0 of the first leaf, with the flag.
        trace.expect(static_cast<bool>(result), what + ": no chunk");
        trace.expect(result->is_before_start(), what + ": the chunk is not before the start");
        trace.expect_eq(result->entry_offset_in_chunk(), size_t{0}, what + ": entry_offset_in_chunk before the start");
        trace.expect_eq(static_cast<size_t>(result->chunk_offset()), size_t{0}, what + ": chunk_offset before the start");
    }
    else {
        check_at(trace, result, expected.pos, at, what);
    }
}

// Walks the leaves from `first` (at position 0) with next_chunk and back
// with prev_chunk. Each leaf starts where the one before ended, the leaves
// cover [0, size), and each leaf's content agrees with the model. Returns
// the stream position where each leaf ends.
//
// With `empty_leaves`, a leaf may hold no element of the stream (a BTFL leaf
// with only values of a key that started before it). Its chunk is "after
// the end" (is_after_end() compares the position with the leaf's size), and
// the walk goes on until next_chunk() has no leaf.
template <typename ChunkPtrT, typename Content>
std::vector<size_t> check_leaves(const Trace& trace, ChunkPtrT first, size_t size, Content&& content,
                                 const std::string& what, bool empty_leaves = false)
{
    std::vector<size_t> ends;
    if (size == 0) {
        trace.expect(!is_valid_chunk(first), what + ": an empty container has a valid first chunk");
        return ends;
    }

    size_t offset = 0;
    ChunkPtrT chunk = first;
    ChunkPtrT last;
    while (empty_leaves ? static_cast<bool>(chunk) : is_valid_chunk(chunk))
    {
        std::string w = what + ", leaf " + std::to_string(ends.size());
        trace.expect_eq(chunk->entry_offset_in_chunk(), size_t{0}, w + ": entry_offset_in_chunk");
        trace.expect_eq(static_cast<size_t>(chunk->chunk_offset()), offset, w + ": chunk_offset");
        trace.expect(empty_leaves || chunk->chunk_size() > 0, w + ": an empty leaf");
        std::string err = content(chunk, offset);
        trace.expect(err.empty(), w + ": " + err);

        offset += chunk->chunk_size();
        ends.push_back(offset);
        last = chunk;
        chunk = chunk->next_chunk();
    }
    trace.expect_eq(offset, size, what + ": the leaves' sizes add up to");

    // Back from the last leaf.
    size_t l = ends.size();
    chunk = last;
    while (chunk && !chunk->is_before_start())
    {
        trace.expect(l > 0, what + ": prev_chunk goes past the first leaf");
        l--;
        size_t start = l ? ends[l - 1] : 0;
        trace.expect_eq(static_cast<size_t>(chunk->chunk_offset()), start,
                        what + ", prev_chunk to leaf " + std::to_string(l) + ": chunk_offset");
        chunk = chunk->prev_chunk();
    }
    trace.expect_eq(l, size_t{0}, what + ": prev_chunk stops before the first leaf");

    return ends;
}

// The tests run on trees of three levels or more, so that rides climb and
// descend through branches.
inline void expect_deep(const Trace& trace, size_t height, size_t leaves)
{
    trace.expect(height >= 3, "the tree has " + std::to_string(height) + " levels (" + std::to_string(leaves) +
                 " leaves), the test needs 3 or more");
}

}
