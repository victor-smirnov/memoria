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

// The values of the interpreter (docs/sql-engine-design.md, 5.2): a cell is a
// 64-bit word of its column's kind; a symbol is an id of the program's symbol
// table, its order the order of its text.

#include <cstdint>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memoria::ee {

using Word = uint64_t;

enum class Kind: uint8_t {
    number,     // i64
    unsigned_,  // u64
    float_,     // f64
    symbol,     // a symbol table id
    boolean,    // a constraint's value, not a column's
};

std::string_view to_string(Kind k) noexcept;

inline Word from_i64(int64_t v) noexcept { return Word(v); }
inline int64_t as_i64(Word w) noexcept { return int64_t(w); }
// -0.0 is stored as 0.0: equal floats have equal words (a key's lookup).
inline Word from_f64(double v) noexcept { if (v == 0) v = 0; Word w; std::memcpy(&w, &v, 8); return w; }
inline double as_f64(Word w) noexcept { double v; std::memcpy(&v, &w, 8); return v; }

// Interned strings: an id per distinct text, in the order first seen.
class SymbolTable {
public:
    Word intern(std::string_view s);
    std::optional<Word> find(std::string_view s) const;
    std::string_view text(Word id) const noexcept { return *texts_[size_t(id)]; }
    size_t size() const noexcept { return texts_.size(); }

private:
    std::deque<std::string> storage_;
    std::vector<const std::string*> texts_;
    std::unordered_map<std::string_view, Word> ids_;
};

// -1, 0, 1 by the kind's order (a symbol's by its text).
int compare(Kind k, Word a, Word b, const SymbolTable& symbols) noexcept;

// As Soufflé writes and reads them: a number in decimal, a float as %g.
std::string format(Kind k, Word w, const SymbolTable& symbols);
std::optional<Word> parse(Kind k, std::string_view text, SymbolTable& symbols);

}
