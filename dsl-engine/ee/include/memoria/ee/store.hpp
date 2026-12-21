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

// An in-memory relation of the interpreter (docs/sql-engine-design.md, 3.7 and
// 5.2): a set of tuples of words, appended in order, with hash indexes on column
// sets built on first use and caught up on each lookup.

#include <memoria/ee/values.hpp>

#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

namespace memoria::ee {

uint64_t hash_words(std::span<const Word> w) noexcept;

class Store {
public:
    explicit Store(uint32_t arity): arity_(arity) {}

    uint32_t arity() const noexcept { return arity_; }
    size_t size() const noexcept { return n_; }
    bool empty() const noexcept { return n_ == 0; }

    std::span<const Word> row(size_t i) const noexcept { return {data_.data() + i * arity_, arity_}; }

    // False when the tuple is there already.
    bool insert(std::span<const Word> t);
    bool contains(std::span<const Word> t) const;

    // The rows whose columns `mask` (a bit per column) may equal `key` (the
    // key's words in column order): a hash bucket; the caller compares.
    const std::vector<uint32_t>* candidates(uint64_t mask, std::span<const Word> key) const;

    void clear();

private:
    struct Index {
        uint64_t mask{};
        std::vector<uint32_t> cols;
        std::unordered_map<uint64_t, std::vector<uint32_t>> buckets;
        size_t indexed{};
    };

    uint64_t project_hash(uint64_t mask, std::span<const Word> row, const std::vector<uint32_t>& cols) const;
    void grow();

    uint32_t arity_;
    size_t n_{};
    std::vector<Word> data_;
    std::vector<uint32_t> slots_;   // row + 1; 0 empty
    mutable std::vector<Index> indexes_;
};

}
