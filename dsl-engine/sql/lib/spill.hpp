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

// Rows spilled past work_mem (docs/sql-work-mem.md, W3): a row's bytes, the
// spills, their sequential readers. A spill is a Vector<UBigInt> of the
// session's store (docs/session-store-design.md, SS6): its IO is the store's,
// a fiber waiting in msqld, not a thread's pwrite.

#include "rows.hpp"

#include <memoria/core/error.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace memoria::sql {

// A row's bytes: the words of Rows' layout (RowLayout), a string's or a long
// numeric's slot its offset and length in the bytes after the words.
class RowCodec {
public:
    RowCodec() = default;
    explicit RowCodec(std::span<const SqlType> types): layout_(types) {}

    // [u32 size][the row], appended to `out`.
    void encode(RowRef r, std::string& out) const;
    // The values of a row's bytes (no size), their strings views into them.
    void decode(std::string_view row, std::span<Value> out) const noexcept;
    const RowLayout& layout() const noexcept { return layout_; }

private:
    RowLayout layout_;
};

class Storage;

// A spill's container: words appended, read from a position, removed with
// it (SS-L6). Storage::create_spill() makes them.
class SpillCtr {
public:
    virtual ~SpillCtr() = default;
    virtual Expected<void> append(std::span<const uint64_t> words) = 0;
    // The words from a position, a leaf's at a time.
    class Cursor {
    public:
        virtual ~Cursor() = default;
        // The next piece, valid until the next call; false at the end.
        virtual Expected<bool> next(std::span<const uint64_t>& piece) = 0;
    };
    virtual Expected<std::unique_ptr<Cursor>> read_from(uint64_t word) = 0;
};

// A spill: rows ([u32 size][the row], each padded to a word) appended
// through a buffer, read at offsets (bytes, of words).
class SpillFile {
public:
    static Expected<SpillFile> create(Storage* st);

    SpillFile() = default;
    SpillFile(SpillFile&& o) noexcept = default;
    SpillFile& operator=(SpillFile&& o) noexcept = default;
    ~SpillFile() = default;

    // A row's bytes appended (padded to a word); the offset they start at.
    Expected<uint64_t> append(std::string_view bytes);
    Expected<void> flush();
    // The size written and buffered.
    uint64_t size() const noexcept { return written_ + buf_.size(); }
    bool buffered() const noexcept { return !buf_.empty(); }
    SpillCtr& ctr() noexcept { return *ctr_; }

private:
    std::unique_ptr<SpillCtr> ctr_;
    std::string buf_;
    uint64_t written_{};
};

// The rows of [from, to) of a spill, one at a time.
class SpillReader {
public:
    SpillReader(SpillFile& file, uint64_t from, uint64_t to): file_(&file), at_(from), to_(to) {}

    // The next row's bytes, valid until the next call; false at the end.
    Expected<bool> next(std::string_view& row);

private:
    SpillFile* file_;
    uint64_t at_, to_;    // at_: the bytes taken from the container so far
    std::unique_ptr<SpillCtr::Cursor> cur_;
    std::string buf_;     // the bytes taken and not given yet, from pos_
    size_t pos_{};
};

}
