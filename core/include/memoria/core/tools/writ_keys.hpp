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

#include <memoria/core/error.hpp>
#include <memoria/core/strings/u8_string.hpp>
#include <memoria/core/datatypes/catalog.hpp>
#include <memoria/core/datatypes/writ_key_dt.hpp>

#include <logos/writ/any_val.hpp>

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

// The key's value: the image's root, read in place (the image is not
// checked).
logos::writ::AnyVal writ_key_value(WritKeyView key) noexcept;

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
inline Expected<WritKeyImage> writ_key_image(const DatatypeDescr& type, logos::writ::AnyVal value)
{
    std::vector<uint64_t> words;
    LOGOS_TRY_VOID(writ_key_append(type, value, words));
    return WritKeyImage(std::move(words));
}

}
