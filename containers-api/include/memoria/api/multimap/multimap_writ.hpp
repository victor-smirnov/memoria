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

// Writ documents in a Multimap (BTFL): a key's values are a document's image
// (writ_documents.hpp), of any size, over as many leaves as it takes. The
// values are 64-bit words (Multimap<Key, UBigInt>, an image is whole words)
// or bytes (Multimap<Key, UTinyInt>).
//
// Reading: an image in one leaf is read in place, no copy
// (WritCtr::over_bytes(), the document holds the leaf); one over more leaves
// is copied out first. In place needs the image 8-aligned in the leaf: words
// always are, bytes when the values before them in the leaf are whole words.
// A document read in place borrows its leaf and
// must not live through a change of that leaf in a writable snapshot: an update of its key, an
// insert or removal of another key in the leaf. MEMORIA_PKD_CHECKS panics at the change ("zones
// shift while ... view(s) of the block are borrowed"), without the checks the document reads
// shifted bytes (Q-R18). Copy it out (writ_load_image() of its bytes) to keep it across writes.

#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/tools/writ_documents.hpp>

#include <logos/writ/document.hpp>

#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

namespace memoria {

// A Multimap value type that holds documents: its elements as stored.
template <typename Value> struct WritValueElement;
template <> struct WritValueElement<UBigInt>  { using Type = uint64_t; };
template <> struct WritValueElement<UTinyInt> { using Type = uint8_t; };

template <typename Value>
concept WritValueType = requires { typename WritValueElement<Value>::Type; };

namespace detail {

// A chunk's values as bytes, in the leaf.
template <typename Value, typename ValuesSpan>
std::span<const uint8_t> writ_value_bytes(const ValuesSpan& span)
{
    using Elem = typename WritValueElement<Value>::Type;
    auto storage = span.storage();
    using Stored = std::remove_cvref_t<decltype(storage[0])>;
    static_assert(sizeof(Stored) == sizeof(Elem), "a value is stored as its element");
    return {reinterpret_cast<const uint8_t*>(storage.data()), storage.size() * sizeof(Elem)};
}

}

// Puts `doc` under `key`, replacing a document there: true when there was
// one. The image goes in batches, a large one over many leaves. `mode`:
// whether the arena's dead content goes too (WritImageMode).
// kb-anchor: ctr.multimap_writ.upsert
template <typename Key, WritValueType Value, typename Profile>
Expected<bool> writ_upsert(ICtrApi<Multimap<Key, Value>, Profile>& ctr, const DTTViewType<Key>& key,
                           const logos::writ::WritCtr& doc, WritImageMode mode = WritImageMode::AS_IS)
{
    using Elem = typename WritValueElement<Value>::Type;

    LOGOS_TRY(auto image, writ_image(doc, mode));
    std::span<const uint8_t> bytes = writ_image_bytes(image);

    // The image as elements (whole words: writ_image()), aligned.
    std::vector<Elem> aligned;
    const Elem* elems = reinterpret_cast<const Elem*>(bytes.data());
    const size_t size = bytes.size() / sizeof(Elem);
    if (reinterpret_cast<uintptr_t>(bytes.data()) % alignof(Elem) != 0) {
        aligned.resize(size);
        std::memcpy(aligned.data(), bytes.data(), bytes.size());
        elems = aligned.data();
    }

    return catch_as_error([&]{
        constexpr size_t Batch = 64 * 1024 / sizeof(Elem);
        size_t done = 0;
        return ctr.upsert(key, [&](auto& buff) {
            if (done == 0) {
                buff.symbols().append_run(0, 1);
                buff.keys().append(key);
            }
            // Each batch's values a run of their own: the runs of the
            // structure stream join.
            size_t n = std::min(Batch, size - done);
            buff.symbols().append_run(1, n);
            buff.values().append(Span<const Elem>(elems + done, n));
            done += n;
            return done >= size;
        });
    });
}

// The document under `key`, checked (writ_check_image()); nullopt when the
// key is not there. `how`, when given, says how it was read.
// kb-anchor: ctr.multimap_writ.find
template <typename Key, WritValueType Value, typename Profile>
Expected<std::optional<logos::writ::WritCtr>> writ_find(const ICtrApi<Multimap<Key, Value>, Profile>& ctr,
                                                        const DTTViewType<Key>& key,
                                                        WritRead* how = nullptr)
{
    using Elem = typename WritValueElement<Value>::Type;
    using ValuesChunkPtr = typename ICtrApi<Multimap<Key, Value>, Profile>::KeysChunkT::ValuesChunkPtr;

    if (how) {
        *how = WritRead::NONE;
    }

    LOGOS_TRY(auto kk, catch_as_error([&]{ return ctr.find_key(key); }));
    if (!kk->is_found(key)) {
        return std::optional<logos::writ::WritCtr>{};
    }

    LOGOS_TRY(ValuesChunkPtr vv, catch_as_error([&]{ return kk->values_chunk(); }));
    // The count is from disk (M-R16: a negative one wrapped, and the buffer
    // below was allocated outside the error capture).
    const auto count = vv->size();
    if (count < 0 || static_cast<uint64_t>(count) > std::numeric_limits<size_t>::max() / sizeof(Elem) / 2) {
        return make_error(ErrorCode::CORRUPT_DATA, "A Writ document of {} elements", count);
    }
    const size_t size = static_cast<size_t>(count) * sizeof(Elem);
    if (size % sizeof(uint64_t) != 0) {
        return make_error(ErrorCode::CORRUPT_DATA, "A Writ document of {} bytes, not whole words", size);
    }

    if (size > 0)
    {
        auto span = vv->values();
        std::span<const uint8_t> first = detail::writ_value_bytes<Value>(span);
        if (first.size() == size && reinterpret_cast<uintptr_t>(first.data()) % alignof(uint64_t) == 0)
        {
            LOGOS_TRY_VOID(writ_check_image(first));
            // The document keeps the chunk, and the chunk its leaf; the
            // column borrows the leaf (Q-R18: a shift of the leaf under the
            // document went unseen, a crash). The pointer is the bytes, not
            // null: Logos sees such a chunk as borrowed, read-only (M-R16).
            std::shared_ptr<const void> keep(first.data(), [vv, span](const void*) {});
            LOGOS_TRY(auto doc, logos::writ::WritCtr::over_bytes(
                first.data(), first.size(), std::move(keep), logos::writ::ArenaMode::MultiChunk));
            if (how) {
                *how = WritRead::IN_PLACE;
            }
            return std::optional<logos::writ::WritCtr>{std::move(doc)};
        }
    }

    std::vector<uint64_t> buffer;
    LOGOS_TRY_VOID(catch_as_error([&]{ buffer.resize(size / sizeof(uint64_t)); }));
    uint8_t* out = reinterpret_cast<uint8_t*>(buffer.data());
    size_t done = 0;
    LOGOS_TRY_VOID(catch_as_error([&]{
        while (done < size && !vv->is_after_end())
        {
            auto span = vv->values();
            std::span<const uint8_t> bytes = detail::writ_value_bytes<Value>(span);
            size_t n = std::min(bytes.size(), size - done);
            std::memcpy(out + done, bytes.data(), n);
            done += n;
            vv = vv->next_chunk();
        }
    }));

    if (MMA_UNLIKELY(done != size)) {
        return make_error(ErrorCode::CORRUPT_DATA, "A document's image of {} bytes has {} in the container", size, done);
    }

    LOGOS_TRY(auto doc, writ_load_image({out, size}));
    if (how) {
        *how = WritRead::COPIED;
    }
    return std::optional<logos::writ::WritCtr>{std::move(doc)};
}

}
