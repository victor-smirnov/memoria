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

// Writ keys (writ_key_dt.hpp): making a key of a declared type from a Writ
// value, and checking a key image given to a container.

#include <optional>
#include <memoria/core/error.hpp>
#include <memoria/core/strings/u8_string.hpp>
#include <memoria/core/datatypes/catalog.hpp>
#include <memoria/core/datatypes/writ_key_dt.hpp>

#include <logos/writ/any_val.hpp>
#include <logos/writ/document.hpp>

#include <cstdint>
#include <vector>

namespace memoria {

// The declared key type of `key`: an Ordered datatype of the catalog, or an
// INVALID_ARGUMENT error.
Expected<const DatatypeDescr*> writ_key_type(const WritKey& key);

// The key type in a container's declaration: `memoria::WritKey(20ull)` for
// WritKey(20) (TypeDeclText).
U8String writ_key_declaration(const WritKey& key);

// The WritKey of the type parameter `param` of `declaration` (a container
// declaration's text, constructor arguments kept): WritKey() when it has no
// argument; PARSE_ERROR when it is not a WritKey or its argument not a type
// hash.
Expected<WritKey> writ_key_of_declaration(U8StringView declaration, size_t param);

// Two Writ values in the order of keys: Binary bytewise, then by length;
// the others in Writ's order (with the catalog's user datatypes). nullopt
// for values Writ does not order.
std::optional<int> writ_value_order(logos::writ::AnyVal a, logos::writ::AnyVal b) noexcept;

// A hash that agrees with writ_value_order()'s equality: an Interval by its
// span, an array by its elements', a NaN as every NaN, the others Writ's
// (M-R8: the tables hashed and compared by Writ's equality, which takes an
// Interval by its bytes and a NaN as unequal to itself).
uint64_t writ_value_hash(logos::writ::AnyVal v) noexcept;

// The key's value: the image's root, read in place (the image is not
// checked).
logos::writ::AnyVal writ_key_value(WritKeyView key) noexcept;

// writ_order of two arrays (WritTuple's values), integers and strings among
// their elements compared in place: the same order, cheaper (no Num a cell).
// nullopt where writ_order has none, or either is not an array.
std::optional<int> writ_tuple_order(logos::writ::AnyVal a, logos::writ::AnyVal b) noexcept;

// `value` converted to `type` (dt_convert: an INVALID_ARGUMENT error when it
// does not convert), its key image appended to `out`; the image's size in
// words.
Expected<size_t> writ_key_append(const DatatypeDescr& type, logos::writ::AnyVal value,
                                 std::vector<uint64_t>& out);

// INVALID_ARGUMENT unless `key` is a key image of `type`: a document image
// (writ_check_image()) whose root is a value of the type (dt_holds).
Expected<void> writ_key_check(const DatatypeDescr& type, WritKeyView key);

// A key image of its own.
class WritKeyImage {
    std::vector<uint64_t> words_;

public:
    WritKeyImage() = default;
    explicit WritKeyImage(std::vector<uint64_t> words): words_(std::move(words)) {}

    WritKeyView view() const noexcept { return WritKeyView(words_.data(), words_.size()); }
    operator WritKeyView() const noexcept { return view(); }

    const std::vector<uint64_t>& words() const noexcept { return words_; }
};

// `value` converted to `type`, as a key image.
// Key images made one at a time in a document reused (12.1 of
// docs/sql-engine-design.md, C14's cost): the value built in `arena()` after
// `start()`, then `finish` makes its image the document's own bytes, with no
// compaction or copy. The view is valid until the next start(). The value must be
// a value of the type as it is (no conversion, dt_holds).
class WritKeyBuilder {
    logos::writ::WritCtr doc_;
    size_t empty_{};
    const uint8_t* start_base_{};   // the chunk at start(): finish() refuses a moved one

    WritKeyBuilder(logos::writ::WritCtr doc, size_t empty): doc_(std::move(doc)), empty_(empty) {}

public:
    static Expected<WritKeyBuilder> make(size_t capacity = 4096);

    // Empties the document: the arena to build the next key's value in, with
    // `bytes` free (the document is one chunk that moves when it grows: values
    // of up to `bytes` are built without a move under their pointers).
    Expected<logos::writ::Arena*> start(size_t bytes = 256);
    Expected<WritKeyView> finish(const DatatypeDescr& type, logos::writ::AnyVal value);
};

inline Expected<WritKeyImage> writ_key_image(const DatatypeDescr& type, logos::writ::AnyVal value)
{
    std::vector<uint64_t> words;
    LOGOS_TRY_VOID(writ_key_append(type, value, words));
    return WritKeyImage(std::move(words));
}

}
