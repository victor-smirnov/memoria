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

// The laws of DenseSQLRow (memoria/sql/dense_row.hpp; docs/sql-tables-design.md,
// T5): a row written then read gives its values, NULLs included, for every
// stored type and counts of columns across the map's words (48, 112, ...); the
// columns not used read NULL; a column past the row's reads its default; the
// row is a multiple of 8 bytes; a row cut short is refused, not read past.

#include <memoria/sql/dense_row.hpp>

#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <sys/mman.h>
#include <unistd.h>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

const TypeId kinds[] = {TypeId::boolean, TypeId::int2, TypeId::int4, TypeId::int8, TypeId::float4, TypeId::float8,
                        TypeId::numeric, TypeId::text, TypeId::varchar, TypeId::bpchar, TypeId::date, TypeId::time,
                        TypeId::timestamp, TypeId::timestamptz, TypeId::interval, TypeId::bytea};

struct Gen {
    std::mt19937_64 rng;
    std::deque<std::string> texts;

    int64_t edge_int()
    {
        const int64_t e[] = {0, 1, -1, std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max(), 42};
        return rng() % 3 == 0 ? e[rng() % 6] : int64_t(rng());
    }

    std::string_view text(bool bytes)
    {
        const size_t sizes[] = {0, 1, 7, 8, 9, 127, 128, 300, 20000};
        std::string s(sizes[rng() % 9], '\0');
        for (auto& c: s) c = bytes ? char(rng()) : char('a' + rng() % 26);
        return texts.emplace_back(std::move(s));
    }

    Value value(TypeId t)
    {
        if (rng() % 5 == 0) return Value::null_of(t);
        switch (t) {
            case TypeId::boolean: return Value::of_bool(rng() & 1);
            case TypeId::int2: return Value::of_int(t, int16_t(rng()));
            case TypeId::int4: return Value::of_int(t, int32_t(rng()));
            case TypeId::float4: {
                const float f[] = {0.0f, -0.0f, 1.5f, std::numeric_limits<float>::infinity(), float(int32_t(rng())) / 7.0f};
                return Value::of_float(t, double(f[rng() % 5]));
            }
            case TypeId::float8: {
                const double d[] = {0.0, -0.0, std::nan(""), -std::numeric_limits<double>::infinity(),
                                    std::bit_cast<double>(rng() & 0x7fefffffffffffffull)};
                return Value::of_float(t, d[rng() % 5]);
            }
            case TypeId::numeric: {
                Numeric n;
                n.coef = (static_cast<i128>(edge_int()) << (rng() % 60)) | i128(rng() % 1000);
                n.scale = int32_t(rng() % 39);
                return Value::of_numeric(n);
            }
            case TypeId::interval: {
                Interval iv;
                iv.months = int32_t(rng());
                iv.days = int32_t(rng());
                iv.us = edge_int();
                return Value::of_interval(iv);
            }
            case TypeId::text: case TypeId::varchar: case TypeId::bpchar: return Value::of_text(t, text(false));
            case TypeId::bytea: return Value::of_text(t, text(true));
            default: return Value::of_int(t, edge_int());
        }
    }
};

bool same_value(const Value& a, const Value& b)
{
    if (a.null || b.null) return a.null == b.null && a.type == b.type;
    if (a.type != b.type) return false;
    switch (a.type) {
        case TypeId::boolean: return a.b == b.b;
        case TypeId::float4: case TypeId::float8: return std::bit_cast<uint64_t>(a.f) == std::bit_cast<uint64_t>(b.f);
        case TypeId::numeric: return a.n.coef == b.n.coef && a.n.scale == b.n.scale;
        case TypeId::interval: return a.iv == b.iv;
        case TypeId::text: case TypeId::varchar: case TypeId::bpchar: case TypeId::bytea: return a.s == b.s;
        default: return a.i == b.i;
    }
}

}

TEST_CASE("sql dense row: written then read, every type and count of columns", "[sql-dense]")
{
    Gen g{std::mt19937_64(7), {}};
    for (size_t n: {0, 1, 2, 47, 48, 49, 63, 64, 111, 112, 113, 140}) {
        for (int round = 0; round < 40; round++) {
            std::vector<SqlType> types(n);
            std::vector<Value> row(n);
            for (size_t c = 0; c < n; c++) {
                types[c] = SqlType{kinds[g.rng() % std::size(kinds)]};
                row[c] = g.value(types[c].id);
            }
            std::vector<uint8_t> bytes{1, 2, 3, 4, 5, 6, 7, 8};   // appended after what is there
            dense::encode(types, row, bytes);
            REQUIRE(bytes.size() % 8 == 0);
            std::span<const uint8_t> mine(bytes.data() + 8, bytes.size() - 8);

            std::vector<Value> back(n);
            REQUIRE(dense::decode(types, mine, back));
            for (size_t c = 0; c < n; c++) {
                INFO("n " << n << " column " << c << " type " << int(types[c].id));
                CHECK(same_value(row[c], back[c]));
            }

            // The columns not used read NULL; the others as written.
            std::vector<uint8_t> used(n);
            for (auto& u: used) u = g.rng() & 1;
            REQUIRE(dense::decode(types, mine, back, &used));
            for (size_t c = 0; c < n; c++) {
                CHECK(same_value(used[c] ? row[c] : Value::null_of(types[c].id), back[c]));
            }

            // Read unaligned: the leaf's bytes need not be 8-aligned.
            std::vector<uint8_t> shifted(mine.size() + 3);
            std::memcpy(shifted.data() + 3, mine.data(), mine.size());
            REQUIRE(dense::decode(types, std::span<const uint8_t>(shifted.data() + 3, mine.size()), back));
            for (size_t c = 0; c < n; c++) CHECK(same_value(row[c], back[c]));

            // Cut short: refused or read as written, never past the bytes
            // (asan checks the latter).
            if (mine.size() > 8) {
                std::vector<uint8_t> cut(mine.begin(), mine.end() - 8);
                auto r = dense::decode(types, cut, back);
                (void)r;
            }
        }
    }
}

TEST_CASE("sql dense row: columns added after the row read their defaults", "[sql-dense]")
{
    std::vector<SqlType> types{SqlType{TypeId::int8}, SqlType{TypeId::text}};
    std::vector<Value> row{Value::of_int(TypeId::int8, 5), Value::of_text(TypeId::text, "five")};
    std::vector<uint8_t> bytes;
    dense::encode(types, row, bytes);

    std::vector<SqlType> wider{SqlType{TypeId::int8}, SqlType{TypeId::text}, SqlType{TypeId::int4}, SqlType{TypeId::text}};
    std::vector<Value> missing{Value{}, Value{}, Value::of_int(TypeId::int4, 42), Value::null_of(TypeId::text)};
    std::vector<Value> back(4);
    REQUIRE(dense::decode(wider, bytes, back, nullptr, missing));
    CHECK(back[0].i == 5);
    CHECK(back[1].s == "five");
    CHECK((!back[2].null && back[2].i == 42));
    CHECK(back[3].null);

    // No defaults given: NULL.
    REQUIRE(dense::decode(wider, bytes, back));
    CHECK(back[2].null);

    // A row's size: the header, two slots, the string's body padded.
    CHECK(bytes.size() == 8 + 16 + 8);
}

TEST_CASE("sql dense row: large values moved out read the same", "[sql-dense]")
{
    // A store of moved values by RID, as the large-value table is.
    std::vector<std::string> store{""};
    const dense::PutLarge put = [&](std::span<const uint8_t> b) -> uint64_t {
        store.emplace_back(reinterpret_cast<const char*>(b.data()), b.size());
        return store.size() - 1;
    };
    size_t reads = 0;
    const dense::GetLarge get = [&](uint64_t rid, size_t size) -> Expected<std::string_view> {
        reads++;
        if (rid >= store.size() || store[rid].size() != size) {
            return make_error(ErrorCode::CORRUPT_DATA, "no value {}", rid);
        }
        return std::string_view(store[rid]);
    };

    Gen g{std::mt19937_64(5), {}};
    for (int round = 0; round < 300; round++) {
        const size_t n = 1 + g.rng() % 12;
        std::vector<SqlType> types(n);
        std::vector<Value> row(n);
        for (size_t c = 0; c < n; c++) {
            types[c] = SqlType{kinds[g.rng() % std::size(kinds)]};
            row[c] = g.value(types[c].id);
        }
        const size_t before = store.size();
        std::vector<uint8_t> bytes;
        dense::encode(types, row, bytes, &put);
        const size_t moved = store.size() - before;

        // Within the threshold, or nothing left to move (every string under LargeValue moved or small).
        if (moved) CHECK(bytes.size() <= std::max<size_t>(dense::LargeRow, 8 * (1 + n) + 16 * n + 24 * n));
        if (dense::encoded_size(types, row) <= dense::LargeRow) CHECK(moved == 0);

        std::vector<Value> back(n);
        REQUIRE(dense::decode(types, bytes, back, nullptr, {}, &get));
        for (size_t c = 0; c < n; c++) CHECK(same_value(row[c], back[c]));

        // The moved values' RIDs are the ones written.
        std::vector<uint64_t> rids;
        REQUIRE(dense::moved_values(types, bytes, rids));
        CHECK(rids.size() == moved);
        for (uint64_t r: rids) CHECK((r >= before && r < store.size()));

        // A column not used is not read.
        std::vector<uint8_t> none(n, 0);
        const size_t r0 = reads;
        REQUIRE(dense::decode(types, bytes, back, &none, {}, &get));
        CHECK(reads == r0);

        // Without a table to read from: refused, not read past.
        if (moved) CHECK(!dense::decode(types, bytes, back));
    }
}

// M-R18 (docs/memoria-review.md): the null map's words were read before the
// row's size was checked: an 8-byte row declaring 65535 columns read 1023
// words past it. The row ends at a page that cannot be read.
TEST_CASE("M-R18: a dense row declaring more map words than it has", "[sql-dense][memoria-review]")
{
    const size_t page = size_t(sysconf(_SC_PAGESIZE));
    void* mem = mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REQUIRE(mem != MAP_FAILED);
    REQUIRE(mprotect(static_cast<uint8_t*>(mem) + page, page, PROT_NONE) == 0);
    uint8_t* row = static_cast<uint8_t*>(mem) + page - 8;
    const uint64_t w0 = uint64_t(0xFFFF) << 48;
    std::memcpy(row, &w0, 8);

    std::vector<SqlType> types(4, SqlType{TypeId::int8});
    std::vector<Value> back(types.size());
    auto r = dense::decode(types, std::span<const uint8_t>(row, 8), back);
    CHECK(!r);
    std::vector<uint64_t> rids;
    CHECK(!dense::moved_values(types, std::span<const uint8_t>(row, 8), rids));
    munmap(mem, 2 * page);
}
