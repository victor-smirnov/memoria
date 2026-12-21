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

// Writ documents as bytes, the way containers keep them: a document is its
// image, the single chunk compactify() makes (WritCtr::from_bytes() loads it
// back). An image read from a store is checked before it is loaded
// (logos::writ::check_image(), with Memoria's datatypes, writ_datatypes.hpp).

#include <memoria/core/error.hpp>

#include <logos/writ/config.hpp>
#include <logos/writ/document.hpp>

#include <cstdint>
#include <span>
#include <vector>

namespace memoria {

// Whether this Logos refuses writes into a document's borrowed bytes: a
// document writ_find() reads in place is the store's block
// (docs/writ-read-only-design.md). Logos defines LOGOS_WRIT_BORROWED_READ_ONLY
// from the version that does. Memoria builds with every Logos from its minimum
// (cmake/LogosWrit.cmake): with an older one, such a document is read-only by
// convention only.
// kb-anchor: core.writ_documents.borrowed_read_only
#if defined(LOGOS_WRIT_BORROWED_READ_ONLY)
inline constexpr bool writ_borrowed_read_only = true;
#else
inline constexpr bool writ_borrowed_read_only = false;
#endif

// How a container's writ_find() read a document.
// kb-anchor: core.writ_documents.read_kind
enum class WritRead {
    NONE,       // no document under the key
    IN_PLACE,   // over the leaf's memory
    COPIED,     // copied out: over more leaves, or not 8-aligned in the leaf
};

// How a document's image is made (review M-R16).
// kb-anchor: core.writ_documents.image_mode
enum class WritImageMode {
    // The document itself when it is in one chunk: its arena's dead content
    // (values overwritten or removed) goes with it, and two equal documents
    // built differently have different images. The cheaper one.
    AS_IS,
    // Always compactified: only what the root reaches, removed data not
    // written. Costs a copy of the document: for an edited order of 640
    // bytes, 41.8 thousand instructions per writ_upsert into a Map instead of
    // 30.4 (benchmarks/writ_upsert_bench), the image 640 bytes instead of 683.
    COMPACT,
};

// The image of `doc`: the document itself when it is in one chunk (AS_IS),
// a compactified copy otherwise. Its bytes are writ_image_bytes().
Expected<logos::writ::WritCtr> writ_image(const logos::writ::WritCtr& doc, WritImageMode mode = WritImageMode::AS_IS);

inline std::span<const uint8_t> writ_image_bytes(const logos::writ::WritCtr& image) {
    return {image.blob_data(), image.blob_size()};
}

// CORRUPT_DATA when `image` is not a document's image: check_image()'s
// fault, with its path; a user datatype must be one registered, and its
// value whole and accepted by its check.
Expected<void> writ_check_image(std::span<const uint8_t> image);

// A checked image loaded into a document of its own (a copy).
Expected<logos::writ::WritCtr> writ_load_image(std::span<const uint8_t> image);

// The root of an image read in place (C16 of docs/sql-engine-design.md): no
// document made, its objects read where they are (an image's references are
// relative). Valid while the image's words are. `image` is 8-aligned (a
// container's leaf may not be: writ_image_aligned); it is checked
// (writ_check_image(): CORRUPT_DATA), as not every write checks it; null when
// empty.
Expected<logos::writ::AnyVal> writ_image_root(std::span<const uint64_t> image);

// `image` 8-aligned: itself when it is, else copied into `buffer`.
std::span<const uint64_t> writ_image_aligned(std::span<const uint64_t> image, std::vector<uint64_t>& buffer);

}
