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

// The strings and numerics' digits a statement makes while it runs: a Value is a
// view of them.

#pragma once

#include <deque>
#include <string>
#include <string_view>

namespace memoria::sql {

// Strings made while a statement runs (a concatenation, a cast's text): a
// stack with marks (docs/sql-work-mem.md, W1). An operator that gives rows in
// a loop marks before each row's sink and releases after it: what its
// consumers made for the row goes; one that keeps a value copies it first.
class TextPool {
public:
    std::string_view keep(std::string s)
    {
        n_++;
        return std::string_view(texts_.emplace_back(std::move(s)));
    }
    void clear() noexcept
    {
        texts_.clear();
        n_ = 0;
    }
    size_t size() const noexcept { return n_; }

    // A count, not deque::size() (about 15 instructions): marked and released
    // around every row a SELECT's operators give.
    size_t mark() const noexcept { return n_; }
    // The strings kept after mark m dropped.
    void release(size_t m) noexcept
    {
        while (n_ > m) {
            texts_.pop_back();
            n_--;
        }
    }

private:
    std::deque<std::string> texts_;
    size_t n_{};
};
};

