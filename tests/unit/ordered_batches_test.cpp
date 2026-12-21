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

// ordered_batches() against the check it replaced: each key in order, after
// the one before it (or the key before the batch), then before the key after
// the batch's place. The law: a batch is refused exactly when the model
// refuses it, by the same error at the same key; an accepted batch moves the
// key before the next batch to its last. Keys contiguous (BigInt: the check
// over all of them at once) and not (Varchar: a key a step).

#include <memoria/api/common/ordered_batch.hpp>
#include <memoria/core/datatypes/datatypes.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace memoria;

namespace {

// The model: the first error, as the text the check gives, or none.
template <typename T>
std::optional<std::string> model_error(const std::vector<T>& keys, const std::optional<T>& last, const std::optional<T>& upper)
{
    for (size_t c = 0; c < keys.size(); c++) {
        if (c > 0 || last) {
            const T& prev = c > 0 ? keys[c - 1] : *last;
            if (!(prev < keys[c])) {
                return fmt::format("{} after {}", keys[c], prev);
            }
        }
        if (upper && !(keys[c] < *upper)) {
            return fmt::format("{} is not before {}", keys[c], *upper);
        }
    }
    return std::nullopt;
}

std::string what_of(const std::function<void ()>& fn)
{
    try {
        fn();
    }
    catch (const std::exception& ex) {
        return ex.what();
    }
    return {};
}

template <typename DT, typename T, typename MakeKey>
void against_model(uint64_t seed, MakeKey&& make_key)
{
    using Buffer = BatchDTBuffer<DT>;
    std::mt19937_64 rng(seed);

    for (int t = 0; t < 2000; t++)
    {
        // Increasing keys, broken sometimes: a key repeated, two swapped,
        // one out of the bounds.
        const size_t n = rng() % 40;
        std::vector<int64_t> raw;
        int64_t k = 100 + static_cast<int64_t>(rng() % 50);
        for (size_t c = 0; c < n; c++) {
            k += static_cast<int64_t>(rng() % 3);
            raw.push_back(k);
        }
        if (n > 1 && rng() % 4 == 0) {
            const size_t c = rng() % (n - 1);
            std::swap(raw[c], raw[c + 1]);
        }

        std::optional<int64_t> lower_raw, upper_raw;
        if (rng() % 2) lower_raw = 90 + static_cast<int64_t>(rng() % 20);
        if (rng() % 2) upper_raw = raw.empty() ? 200 : raw.back() + static_cast<int64_t>(rng() % 4) - 1;

        std::vector<T> keys;
        for (int64_t r: raw) keys.push_back(make_key(r));
        std::optional<T> last, upper;
        if (lower_raw) last = make_key(*lower_raw);
        if (upper_raw) upper = make_key(*upper_raw);

        KeyBounds<DT> bounds;
        if (last) bounds.lower = DTValue<DT>(*last);
        if (upper) bounds.upper = DTValue<DT>(*upper);

        auto checked = ordered_batches<DT, Buffer>([&](Buffer& b) {
            for (const T& key: keys) b.append(key);
            return true;
        }, std::move(bounds));

        Buffer b;
        const std::string what = what_of([&] { checked(b); });
        const auto expected = model_error(keys, last, upper);

        INFO("seed " << seed << ", t " << t << ", error: " << what);
        if (expected) {
            REQUIRE(what.find(*expected) != std::string::npos);
        }
        else {
            REQUIRE(what.empty());

            // The next batch is after the last key of this one.
            if (!keys.empty()) {
                Buffer b2;
                auto again = what_of([&] {
                    // A second batch of the same producer: the same keys again.
                    checked(b2);
                });
                REQUIRE(again.find(fmt::format("{} after {}", keys.front(), keys.back())) != std::string::npos);
            }
        }
    }
}

}

TEST_CASE("ordered batches: refused as the key-by-key check refuses them", "[ctr-sources]")
{
    against_model<BigInt, int64_t>(51, [](int64_t r) { return r; });
    against_model<Varchar, std::string>(52, [](int64_t r) { return fmt::format("k{:06}", r); });
}
