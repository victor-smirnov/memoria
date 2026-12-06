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


#include <memoria/ee/store.hpp>

#include <algorithm>
#include <bit>

namespace memoria::ee {

namespace {

inline uint64_t mix(uint64_t h, uint64_t w) noexcept
{
    h ^= w + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h ^= h >> 31;
    h *= 0xbf58476d1ce4e5b9ull;
    return h ^ (h >> 29);
}

}

uint64_t hash_words(std::span<const Word> w) noexcept
{
    uint64_t h = 0x84222325cbf29ce4ull;
    for (auto x: w) {
        h = mix(h, x);
    }
    return h;
}

bool Store::contains(std::span<const Word> t) const
{
    if (arity_ == 0) {
        return n_ > 0;
    }
    if (slots_.empty()) {
        return false;
    }
    const size_t m = slots_.size() - 1;
    for (size_t i = hash_words(t) & m;; i = (i + 1) & m) {
        const uint32_t s = slots_[i];
        if (!s) {
            return false;
        }
        if (std::equal(t.begin(), t.end(), data_.begin() + size_t(s - 1) * arity_)) {
            return true;
        }
    }
}

void Store::grow()
{
    std::vector<uint32_t> slots(slots_.empty() ? 64 : slots_.size() * 2, 0);
    const size_t m = slots.size() - 1;
    for (size_t r = 0; r < n_; r++) {
        for (size_t i = hash_words(row(r)) & m;; i = (i + 1) & m) {
            if (!slots[i]) {
                slots[i] = uint32_t(r + 1);
                break;
            }
        }
    }
    slots_ = std::move(slots);
}

bool Store::insert(std::span<const Word> t)
{
    if (arity_ == 0) {
        if (n_) {
            return false;
        }
        n_ = 1;
        return true;
    }
    if (2 * (n_ + 1) > slots_.size()) {
        grow();
    }
    const size_t m = slots_.size() - 1;
    size_t i = hash_words(t) & m;
    for (;; i = (i + 1) & m) {
        const uint32_t s = slots_[i];
        if (!s) {
            break;
        }
        if (std::equal(t.begin(), t.end(), data_.begin() + size_t(s - 1) * arity_)) {
            return false;
        }
    }
    data_.insert(data_.end(), t.begin(), t.end());
    slots_[i] = uint32_t(++n_);
    return true;
}

uint64_t Store::project_hash(uint64_t, std::span<const Word> r, const std::vector<uint32_t>& cols) const
{
    uint64_t h = 0x84222325cbf29ce4ull;
    for (auto c: cols) {
        h = mix(h, r[c]);
    }
    return h;
}

const std::vector<uint32_t>* Store::candidates(uint64_t mask, std::span<const Word> key) const
{
    Index* ix = nullptr;
    for (auto& i: indexes_) {
        if (i.mask == mask) {
            ix = &i;
            break;
        }
    }
    if (!ix) {
        Index i;
        i.mask = mask;
        for (uint64_t b = mask; b; b &= b - 1) {
            i.cols.push_back(uint32_t(std::countr_zero(b)));
        }
        indexes_.push_back(std::move(i));
        ix = &indexes_.back();
    }
    for (; ix->indexed < n_; ix->indexed++) {
        ix->buckets[project_hash(mask, row(ix->indexed), ix->cols)].push_back(uint32_t(ix->indexed));
    }
    uint64_t h = 0x84222325cbf29ce4ull;
    for (auto w: key) {
        h = mix(h, w);
    }
    auto it = ix->buckets.find(h);
    return it == ix->buckets.end() ? nullptr : &it->second;
}

void Store::clear()
{
    n_ = 0;
    data_.clear();
    slots_.clear();
    indexes_.clear();
}

}
