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

#include "external_sort.hpp"

namespace memoria::sql {

HashedSpill::HashedSpill(std::span<const SqlType> types, Ctx& ctx): ctx_(&ctx)
{
    types_.push_back(SqlType{TypeId::int8});
    types_.insert(types_.end(), types.begin(), types.end());
    colls_ = nondet_colls(types);
    sort_.emplace(types_, std::vector<ExternalSort::Key>{{0, false, false}}, ctx,
                  ctx.work_mem > 0 ? ctx.work_mem : int64_t(64) << 20);
    codec_ = RowCodec(types_);
    row_.resize(types_.size());
}

Expected<void> HashedSpill::add(RowRef r)
{
    const Value h = Value::of_int(TypeId::int8, int64_t(hash_values(r, colls_)));
    LOGOS_TRY_VOID(sort_->append(RowRef(&h, 1), r));
    size_++;
    return {};
}

namespace {

// The Bloom filter's 7 bits of a hash (double hashing: Kirsch and Mitzenmacher).
template <typename Fn>
void bloom_bits(uint64_t h, uint64_t mask, Fn&& fn)
{
    const uint64_t h2 = ((h >> 32) | (h << 32)) * 0x9E3779B97F4A7C15ull | 1;
    for (int i = 0; i < 7; i++) fn((h + uint64_t(i) * h2) & mask);
}

}

bool HashedSpill::maybe(uint64_t h) const noexcept
{
    bool all = true;
    bloom_bits(h, bloom_.size() * 64 - 1, [&](uint64_t bit) { all = all && (bloom_[bit >> 6] >> (bit & 63)) & 1; });
    return all;
}

Expected<void> HashedSpill::seal()
{
    LOGOS_TRY(file_, SpillFile::create(ctx_->st));
    size_t words = 1;
    while (words * 64 < size_ * 10) words <<= 1;
    bloom_.assign(words, 0);
    const uint64_t mask = words * 64 - 1;
    std::string bytes, last;
    int64_t last_hash = 0;
    uint64_t kept = 0;
    LOGOS_TRY(bool done, sort_->finish(types_.size(), [&](RowRef x) -> Expected<bool> {
        bytes.clear();
        codec_.encode(x, bytes);
        const int64_t h = x[0].i;
        const bool same_hash = kept > 0 && h == last_hash;
        if (same_hash && bytes == last) return true;   // a repeat
        // A new piece only where the hash changes: a hash's rows in one piece.
        const bool start = !same_hash && (pieces_.empty() || file_.size() - pieces_.back().second >= PIECE);
        LOGOS_TRY(uint64_t off, file_.append(bytes));
        if (start) pieces_.emplace_back(h, off);
        if (!same_hash) {
            bloom_bits(uint64_t(h), mask, [&](uint64_t bit) { bloom_[bit >> 6] |= uint64_t(1) << (bit & 63); });
        }
        last.swap(bytes);
        last_hash = h;
        kept++;
        return true;
    }));
    (void)done;
    LOGOS_TRY_VOID(file_.flush());
    sort_.reset();
    size_ = kept;
    return {};
}

Expected<bool> HashedSpill::contains(RowRef r)
{
    if (pieces_.empty()) return false;
    const uint64_t uh = hash_values(r, colls_);
    if (!maybe(uh)) return false;
    const int64_t h = int64_t(uh);
    // The last piece whose first hash is h or less: the only one with h's rows.
    auto it = std::upper_bound(pieces_.begin(), pieces_.end(), h, [](int64_t v, const auto& p) { return v < p.first; });
    if (it == pieces_.begin()) return false;
    const uint64_t end = it == pieces_.end() ? file_.size() : it->second;
    --it;
    SpillReader rd(file_, it->second, end);
    std::string_view b;
    while (true) {
        LOGOS_TRY(bool more, rd.next(b));
        if (!more) return false;
        codec_.decode(b, std::span<Value>(row_.data(), 1));
        if (row_[0].i < h) continue;
        if (row_[0].i > h) return false;
        codec_.decode(b, row_);
        bool eq = true;
        for (size_t i = 0; i < r.size() && eq; i++) {
            eq = i < colls_.size() && colls_[i] && !r[i].null && !row_[i + 1].null ? compare(row_[i + 1], r[i], colls_[i]) == 0
                                                                                  : same(row_[i + 1], r[i]);
        }
        if (eq) return true;
    }
}

Expected<bool> HashedSpill::each(const std::function<Expected<bool> (RowRef)>& fn)
{
    if (pieces_.empty()) return true;
    SpillReader rd(file_, 0, file_.size());
    std::string_view b;
    while (true) {
        if (ctx_->due()) [[unlikely]] { LOGOS_TRY_VOID(ctx_->poll_interrupt()); }
        LOGOS_TRY(bool more, rd.next(b));
        if (!more) return true;
        codec_.decode(b, row_);
        LOGOS_TRY(bool m, fn(RowRef(row_).subspan(1)));
        if (!m) return false;
    }
}

}
