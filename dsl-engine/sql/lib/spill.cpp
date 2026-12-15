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

#include "spill.hpp"
#include "engine.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>
#include <utility>


namespace memoria::sql {

using Kind = RowLayout::Kind;

void RowCodec::encode(RowRef r, std::string& out) const
{
    const size_t start = out.size();
    out.append(4, '\0');
    const size_t words_at = out.size();
    out.append(size_t(layout_.stride) * 8, '\0');
    auto word = [&](size_t i) -> uint64_t* { return reinterpret_cast<uint64_t*>(out.data() + words_at) + i; };
    auto bytes = [&](std::string_view b) {
        const uint64_t off = out.size() - words_at;
        out.append(b);
        return off << 32 | uint64_t(uint32_t(b.size()));
    };
    for (size_t c = 0; c < layout_.arity(); c++) {
        const Value& v = r[c];
        const uint32_t at = layout_.slot[c];
        if (v.null) {
            *word(c >> 6) |= uint64_t(1) << (c & 63);
            continue;
        }
        switch (layout_.kinds[c]) {
            case Kind::boolean: *word(at) = v.b; break;
            case Kind::integer: *word(at) = uint64_t(v.i); break;
            case Kind::real: std::memcpy(word(at), &v.f, 8); break;
            case Kind::numeric: {
                const uint64_t meta = uint64_t(uint32_t(v.n.scale)) | uint64_t(v.n.kind) << 32 | uint64_t(v.n.is_long) << 40
                                      | uint64_t(v.n.negative) << 41;
                uint64_t w0, w1 = 0;
                if (v.n.is_long && v.n.kind == Numeric::Kind::finite) {
                    w0 = bytes(std::string_view(v.n.lng.bytes, v.n.lng.size));
                }
                else {
                    const auto u = static_cast<unsigned __int128>(v.n.coef);
                    w0 = uint64_t(u);
                    w1 = uint64_t(u >> 64);
                }
                // `out` may have grown: the words written by index after.
                *word(at) = w0;
                *word(at + 1) = w1;
                *word(at + 2) = meta;
                break;
            }
            case Kind::string: {
                const uint64_t w = bytes(v.s);
                *word(at) = w;
                break;
            }
        }
    }
    const auto size = uint32_t(out.size() - words_at);
    std::memcpy(out.data() + start, &size, 4);
}

void RowCodec::decode(std::string_view row, std::span<Value> out) const noexcept
{
    const char* base = row.data();
    auto word = [&](size_t i) {
        uint64_t w;
        std::memcpy(&w, base + i * 8, 8);
        return w;
    };
    auto bytes = [&](uint64_t w) { return std::string_view(base + (w >> 32), size_t(uint32_t(w))); };
    for (size_t c = 0; c < layout_.arity() && c < out.size(); c++) {
        const TypeId t = layout_.types[c].id;
        if (word(c >> 6) >> (c & 63) & 1) {
            out[c] = Value::null_of(t);
            continue;
        }
        const uint32_t at = layout_.slot[c];
        switch (layout_.kinds[c]) {
            case Kind::boolean: out[c] = Value::of_bool(word(at) != 0); break;
            case Kind::integer: out[c] = Value::of_int(t, int64_t(word(at))); break;
            case Kind::real: {
                double f;
                const uint64_t w = word(at);
                std::memcpy(&f, &w, 8);
                out[c] = Value::of_float(t, f);
                break;
            }
            case Kind::numeric: {
                const uint64_t meta = word(at + 2);
                Numeric n;
                n.scale = int32_t(uint32_t(meta));
                n.kind = Numeric::Kind(uint8_t(meta >> 32));
                n.is_long = (meta >> 40) & 1;
                n.negative = (meta >> 41) & 1;
                if (n.is_long && n.kind == Numeric::Kind::finite) {
                    const auto d = bytes(word(at));
                    n.lng = Numeric::Long{d.data(), uint32_t(d.size())};
                }
                else {
                    n.coef = static_cast<__int128>((static_cast<unsigned __int128>(word(at + 1)) << 64) | word(at));
                }
                Value v = Value::of_numeric(n);
                v.type = t;
                out[c] = v;
                break;
            }
            case Kind::string: out[c] = Value::of_text(t, bytes(word(at))); break;
        }
    }
}

namespace {

constexpr size_t BUFFER = 64 * 1024;

size_t padded(size_t n) noexcept { return (n + 7) & ~size_t(7); }

}

Expected<SpillFile> SpillFile::create(Storage* st)
{
    // A Vector<UBigInt> of the session's store (SS6); Datalog's evaluation
    // has no storage, and no work_mem.
    if (!st) return make_error(ErrorCode::INVALID_ARGUMENT, "a spill without a session store");
    LOGOS_TRY(auto ctr, st->create_spill());
    SpillFile f;
    f.ctr_ = std::move(ctr);
    return f;
}

Expected<uint64_t> SpillFile::append(std::string_view bytes)
{
    const uint64_t at = size();
    buf_.append(bytes);
    buf_.resize(padded(buf_.size()));
    if (buf_.size() >= BUFFER) {
        LOGOS_TRY_VOID(flush());
    }
    return at;
}

Expected<void> SpillFile::flush()
{
    if (buf_.empty()) return {};
    LOGOS_TRY_VOID(ctr_->append(std::span<const uint64_t>(reinterpret_cast<const uint64_t*>(buf_.data()), buf_.size() / 8)));
    written_ += buf_.size();
    buf_.clear();
    return {};
}

Expected<bool> SpillReader::next(std::string_view& row)
{
    // The container's bytes taken until `need` are unread, or its end (at_ = to_).
    auto fill = [&](size_t need) -> Expected<bool> {
        if (pos_ > 0) {
            buf_.erase(0, pos_);
            pos_ = 0;
        }
        while (buf_.size() < need && at_ < to_) {
            if (!cur_) {
                if (file_->buffered()) {
                    LOGOS_TRY_VOID(file_->flush());
                }
                LOGOS_TRY(cur_, file_->ctr().read_from(at_ / 8));
            }
            std::span<const uint64_t> piece;
            LOGOS_TRY(bool more, cur_->next(piece));
            if (!more) break;
            const size_t n = size_t(std::min<uint64_t>(piece.size() * 8, to_ - at_));
            buf_.append(reinterpret_cast<const char*>(piece.data()), n);
            at_ += n;
        }
        return buf_.size() >= need;
    };
    if (buf_.size() - pos_ < 4) {
        if (pos_ == buf_.size() && at_ >= to_) return false;
        LOGOS_TRY(bool ok, fill(4));
        if (!ok) {
            if (buf_.size() == pos_) return false;
            return make_error(ErrorCode::CORRUPT_DATA, "a spill's row is cut short");
        }
    }
    uint32_t size;
    std::memcpy(&size, buf_.data() + pos_, 4);
    // A row and its padding: the next row starts at a word.
    const size_t whole = padded(4 + size_t(size));
    if (buf_.size() - pos_ < whole) {
        LOGOS_TRY(bool ok, fill(whole));
        if (!ok) return make_error(ErrorCode::CORRUPT_DATA, "a spill's row is cut short");
    }
    row = std::string_view(buf_.data() + pos_ + 4, size);
    pos_ += whole;
    return true;
}

}
