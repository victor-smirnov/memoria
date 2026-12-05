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

// Writ documents in a Map (BTSS): Map<Key, WritDoc>, a document under a key
// (writ_doc_dt.hpp). A value is in one leaf, as 64-bit words, 8-aligned: a
// document is always read in place (WritCtr::over_bytes(), the document
// holds the leaf's memory). It is valid while the leaf is: in a writable
// snapshot, an update of the key changes it (as for any chunk).

#include <memoria/api/map/map_api.hpp>
#include <memoria/core/datatypes/writ_doc_dt.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/tools/writ_documents.hpp>

#include <logos/writ/document.hpp>

#include <cstring>
#include <memory>
#include <optional>
#include <vector>

namespace memoria {

// Puts `doc` under `key`, replacing a document there: true when there was
// one.
// kb-anchor: ctr.map_writ.upsert
template <typename Key, typename Profile>
Expected<bool> writ_upsert(ICtrApi<Map<Key, WritDoc>, Profile>& ctr, const DTTViewType<Key>& key,
                           const logos::writ::WritCtr& doc)
{
    LOGOS_TRY(auto image, writ_image(doc));
    std::span<const uint8_t> bytes = writ_image_bytes(image);

    // The image as words (whole words: writ_image()), aligned.
    std::vector<uint64_t> aligned;
    const uint64_t* words = reinterpret_cast<const uint64_t*>(bytes.data());
    if (reinterpret_cast<uintptr_t>(bytes.data()) % alignof(uint64_t) != 0) {
        aligned.resize(bytes.size() / sizeof(uint64_t));
        std::memcpy(aligned.data(), bytes.data(), bytes.size());
        words = aligned.data();
    }

    return catch_as_error([&]{
        return ctr.upsert_key(key, WritDocView(words, bytes.size() / sizeof(uint64_t)));
    });
}

// The document under `key`, checked (writ_check_image()) and read in place;
// nullopt when the key is not there. `how`, when given, says how it was
// read (copied only if the value is not 8-aligned in the leaf, which a leaf
// of words does not do).
// kb-anchor: ctr.map_writ.find
template <typename Key, typename Profile>
Expected<std::optional<logos::writ::WritCtr>> writ_find(const ICtrApi<Map<Key, WritDoc>, Profile>& ctr,
                                                        const DTTViewType<Key>& key,
                                                        WritRead* how = nullptr)
{
    if (how) {
        *how = WritRead::NONE;
    }

    LOGOS_TRY(auto ii, catch_as_error([&]{ return ctr.find(key); }));
    if (!ii->is_found(key)) {
        return std::optional<logos::writ::WritCtr>{};
    }

    LOGOS_TRY(auto value, catch_as_error([&]{ return ii->current_value(); }));
    std::span<const uint8_t> bytes = value.bytes();

    if (reinterpret_cast<uintptr_t>(bytes.data()) % alignof(uint64_t) != 0) [[unlikely]] {
        LOGOS_TRY(auto doc, writ_load_image(bytes));
        if (how) {
            *how = WritRead::COPIED;
        }
        return std::optional<logos::writ::WritCtr>{std::move(doc)};
    }

    LOGOS_TRY_VOID(writ_check_image(bytes));

    // The document keeps the value, and the value the leaf's memory.
    std::shared_ptr<const void> keep(nullptr, [value](const void*) {});
    LOGOS_TRY(auto doc, logos::writ::WritCtr::over_bytes(
        bytes.data(), bytes.size(), std::move(keep), logos::writ::ArenaMode::MultiChunk));
    if (how) {
        *how = WritRead::IN_PLACE;
    }
    return std::optional<logos::writ::WritCtr>{std::move(doc)};
}

}
