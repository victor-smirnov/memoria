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

// The order of keys, an invariant of keyed containers (Map, Set) that L0
// keeps (docs/ctr-api-design.md, section 5): a batch's keys are strictly
// increasing, after the key before the batch's place and before the key
// after it. ordered_batches() wraps a producer: after each fill it checks
// the buffer's keys, and throws INVALID_ARGUMENT at the first out of order;
// the container removes what the batch inserted before (ctr_insert_batch),
// so a refused batch changes nothing.
//
// The bounds are owned values: a view of a leaf would be borrowed through
// the insertion that changes the leaf.

#include <memoria/api/common/ctr_batch_input.hpp>
#include <memoria/core/datatypes/dt_values.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/tools/optional.hpp>

#include <limits>
#include <memory>
#include <tuple>
#include <utility>

namespace memoria {

// The bytes of a view's data, for a variable-size datatype (0 for a
// fixed-size one; the largest size_t when the datatype does not describe
// its data).
template <typename DT>
inline size_t dt_view_data_size(const typename DataTypeTraits<DT>::ViewType& view)
{
    using Traits = DataTypeTraits<DT>;
    if constexpr (Traits::isFixedSize) {
        return 0;
    }
    else if constexpr (requires { Traits::describe_data(view); }) {
        size_t size = 0;
        std::apply([&](const auto&... span) {
            ((size += span.size() * sizeof(typename std::remove_cvref_t<decltype(span)>::value_type)), ...);
        }, Traits::describe_data(view));
        return size;
    }
    else {
        return std::numeric_limits<size_t>::max();
    }
}

// A key longer than `max_bytes` (a container's: four of them fill a branch,
// Q-R4) is refused, INVALID_ARGUMENT.
template <typename KeyDT>
void check_key_bytes(const typename DataTypeTraits<KeyDT>::ViewType& key, size_t max_bytes)
{
    if constexpr (!DataTypeTraits<KeyDT>::isFixedSize) {
        const size_t bytes = dt_view_data_size<KeyDT>(key);
        if (MMA_UNLIKELY(bytes > max_bytes)) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "a key of {} bytes is longer than the container's largest, {} bytes (four fill a branch node)",
                bytes, max_bytes));
        }
    }
}

template <typename KeyDT>
struct KeyBounds {
    Optional<DTValue<KeyDT>> lower;     // the key before the batch's place
    Optional<DTValue<KeyDT>> upper;     // the key after it
};

// The keys of a buffer: a map's key column, or a set's buffer itself, when
// it gives its keys back (get(i)).
template <typename Buffer>
decltype(auto) batch_keys(Buffer& b)
{
    if constexpr (requires { b.keys().get(0); }) {
        return b.keys();
    }
    else {
        return b;
    }
}

// The first c in [1, n) with keys c - 1, c not increasing; n when there is
// none. Where the keys are contiguous (fixed-size ones), all the pairs are
// compared without an exit (a loop the compiler vectorizes), and the first
// bad one is looked for only when there is one; a key a step otherwise. Two
// keys a step and the bounds' checks cost a clone of Multimap<UBigInt> geo 1
// 10 instructions a key, a search that stops at the first (adjacent_find) 7
// (docs/packed-performance.md, 5.21).
template <typename View, typename Keys>
size_t first_not_increasing(const Keys& keys, size_t n)
{
    if constexpr (requires { keys.span(); }) {
        const auto* p = keys.span().data();
        bool increasing = true;
        for (size_t c = 1; c < n; c++) {
            increasing &= View(p[c - 1]) < View(p[c]);
        }
        if (increasing) {
            return n;
        }
        size_t c = 1;
        while (View(p[c - 1]) < View(p[c])) {
            c++;
        }
        return c;
    }
    else {
        View prev = keys.get(0);
        for (size_t c = 1; c < n; c++) {
            View key = keys.get(c);
            if (!(prev < key)) {
                return c;
            }
            prev = key;
        }
        return n;
    }
}

template <typename KeyDT, typename Buffer>
CtrBatchInputFn<Buffer> ordered_batches(CtrBatchInputFn<Buffer> producer, KeyBounds<KeyDT> bounds,
                                        size_t max_key_bytes = std::numeric_limits<size_t>::max())
{
    using View = DTViewT<KeyDT>;

    // Keys ordered by < (Q-R2: three_way_comparable left FixedArray's keys,
    // which have < and no <=>, unchecked).
    if constexpr (!requires(Buffer& b) { { batch_keys(b).get(0) } -> std::convertible_to<View>; } ||
                  !requires(const View& a, const View& b) { { a < b } -> std::convertible_to<bool>; }) {
        return producer;
    }
    else {
        // Shared: std::function copies the callable.
        auto last = std::make_shared<Optional<DTValue<KeyDT>>>(std::move(bounds.lower));
        auto upper = std::make_shared<Optional<DTValue<KeyDT>>>(std::move(bounds.upper));

        return [producer = std::move(producer), last, upper, max_key_bytes](Buffer& b) {
            const bool done = producer(b);
            auto& keys = batch_keys(b);
            const size_t n = keys.size();
            if (n == 0) {
                return done;
            }
            if constexpr (!DataTypeTraits<KeyDT>::isFixedSize) {
                if (max_key_bytes != std::numeric_limits<size_t>::max()) {
                    for (size_t c = 0; c < n; c++) {
                        check_key_bytes<KeyDT>(View(keys.get(c)), max_key_bytes);
                    }
                }
            }

            // The first key out of order: after the key before the batch,
            // then after the one before it in the batch.
            size_t bad = n;
            if (*last && !(dt_view<KeyDT>(**last) < View(keys.get(0)))) {
                bad = 0;
            }
            else {
                bad = first_not_increasing<View>(keys, n);
            }

            // Of the increasing keys before it, the first not before the
            // key after the batch's place: none when the last of them is
            // (docs/packed-performance.md, 5.21). The checks were both of
            // every key, in order; the error is the one they found first.
            if (*upper && bad > 0 && !(View(keys.get(bad - 1)) < dt_view<KeyDT>(**upper))) {
                size_t c = 0;
                while (View(keys.get(c)) < dt_view<KeyDT>(**upper)) {
                    c++;
                }
                throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                    "a keyed batch out of order: {} is not before {}, the container's key after the "
                    "batch's place", View(keys.get(c)), dt_view<KeyDT>(**upper)));
            }
            if (bad < n) {
                const View key = keys.get(bad);
                const View prev = bad > 0 ? View(keys.get(bad - 1)) : dt_view<KeyDT>(**last);
                throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                    "a keyed batch out of order: {} after {} (keys are strictly increasing, after the "
                    "container's keys before the batch's place)", key, prev));
            }

            *last = DTValue<KeyDT>(View(keys.get(n - 1)));
            return done;
        };
    }
}

}
