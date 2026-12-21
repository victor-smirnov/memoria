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

// The laws of numeric (docs/sql-numeric-design.md, section 3): text round
// trips, the canonical form, the fast paths equal to the long path, the order
// and the hash, the keys' order, the storage round trips.

#include <memoria/sql/array.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/dense_key.hpp>
#include <memoria/sql/dense_row.hpp>
#include <memoria/sql/numeric.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <random>
#include <string>
#include <vector>

namespace memoria::sql::numeric_detail {
extern thread_local bool fast_paths;
}

using namespace memoria;
using namespace memoria::sql;

namespace {

std::string zeros(size_t n) { return std::string(n, '0'); }

// Values of every kind: short, long (many digits before or after the point),
// zero at a large scale, the special ones.
std::vector<std::string> samples()
{
    return {
        "0", "1", "-1", "1.5", "-1.50", "0.000001", "123456789012345678901234567890.12345678",
        "99999999999999999999999999999999999999", "-99999999999999999999999999999999999999",
        "100000000000000000000000000000000000000", "-100000000000000000000000000000000000000",
        "1" + zeros(60), "-1" + zeros(60) + ".5", "0." + zeros(50) + "1", "-0." + zeros(45) + "7",
        "1." + zeros(50), "0." + zeros(40), "3.14159265358979323846264338327950288419716939937510",
        "NaN", "Infinity", "-Infinity",
    };
}

struct Fast {
    explicit Fast(bool on) { numeric_detail::fast_paths = on; }
    ~Fast() { numeric_detail::fast_paths = true; }
};

std::string show(const Expected<Numeric>& r)
{
    return r ? r->text() + "/" + std::to_string(r->scale) : "error: " + to_string(r.error());
}

}

TEST_CASE("numeric laws: text round trips, for every form (law 1)", "[sql][numeric]")
{
    TextPool pool;
    for (const auto& s: samples()) {
        auto n = Numeric::parse(s, pool);
        REQUIRE(n);
        auto back = Numeric::parse(n->text(), pool);
        REQUIRE(back);
        CHECK(back->text() == n->text());
        CHECK(back->scale == n->scale);
        CHECK(compare(*back, *n) == 0);
    }
    CHECK(Numeric::parse("1" + zeros(60), pool)->text() == "1" + zeros(60));
    CHECK(Numeric::parse("1e60", pool)->text() == "1" + zeros(60));
    CHECK(Numeric::parse("-0", pool)->text() == "0");
    CHECK(Numeric::parse("  inf ", pool)->text() == "Infinity");
    CHECK(Numeric::parse("-INFINITY", pool)->text() == "-Infinity");
    CHECK(Numeric::parse("nan", pool)->is_nan());
    CHECK(Numeric::parse("0x1F", pool)->text() == "31");
    CHECK(Numeric::parse("1_000.5", pool)->text() == "1000.5");
    auto bad = Numeric::parse("1.2.3", pool);
    REQUIRE_FALSE(bad);
    CHECK(to_string(bad.error()).find("invalid input syntax for type numeric: \"1.2.3\"") != std::string::npos);
    auto over = Numeric::parse("1e200000", pool);
    REQUIRE_FALSE(over);
    CHECK(to_string(over.error()).find("SQLSTATE 22003") != std::string::npos);
}

TEST_CASE("numeric laws: a value that fits the short form is short (law 2)", "[sql][numeric]")
{
    TextPool pool;
    auto n = [&](const std::string& s) { return *Numeric::parse(s, pool); };
    CHECK(n("99999999999999999999999999999999999999").is_short());
    CHECK_FALSE(n("100000000000000000000000000000000000000").is_short());
    CHECK_FALSE(n("1." + zeros(50)).is_short());   // its scale is past the short form's
    const Numeric big = n("1" + zeros(50));
    auto diff = sub(big, n("9" + std::string(49, '9')), pool);   // 10^50 - (10^50 - 1)
    REQUIRE(diff);
    CHECK(diff->text() == "1");
    CHECK(diff->is_short());
    auto q = div(big, n("1" + zeros(49)), pool);
    REQUIRE(q);
    CHECK(q->text() == "10.0000000000000000");
    CHECK(q->is_short());
}

TEST_CASE("numeric laws: the fast paths equal the long path (law 3)", "[sql][numeric]")
{
    std::mt19937_64 rng(20261211);
    auto value = [&]() {
        const int digits = int(rng() % 38) + 1;
        const int scale = int(rng() % std::min(digits + 1, 39));
        std::string s;
        for (int i = 0; i < digits; i++) s.push_back(char('0' + rng() % 10));
        if (scale > 0) s.insert(s.size() - size_t(scale), ".");
        if (s.front() == '.') s.insert(s.begin(), '0');
        if (rng() & 1) s.insert(s.begin(), '-');
        return s;
    };
    TextPool pool;
    for (int i = 0; i < 4000; i++) {
        const auto a = *Numeric::parse(value(), pool);
        const auto b = *Numeric::parse(value(), pool);
        const int32_t sc = int32_t(rng() % 45) - 3;
        auto both = [&](auto&& op) {
            std::string fast, slow;
            {
                Fast f(true);
                fast = show(op());
            }
            {
                Fast f(false);
                slow = show(op());
            }
            CHECK(fast == slow);
        };
        both([&] { return add(a, b, pool); });
        both([&] { return sub(a, b, pool); });
        both([&] { return mul(a, b, pool); });
        both([&] { return mod(a, b, pool); });
        both([&] { return round(a, sc, pool); });
        both([&] { return trunc(a, sc, pool); });
        both([&] { return apply_typmod(a, 38, std::clamp(sc, 0, 38), pool); });
        both([&] { return apply_typmod(a, 20, std::clamp(sc, 0, 20), pool); });
        CHECK(compare(a, b) == -compare(b, a));
    }
}

TEST_CASE("numeric laws: compare is a total order and hash agrees (law 4)", "[sql][numeric]")
{
    TextPool pool;
    std::vector<Numeric> v;
    for (const auto& s: samples()) v.push_back(*Numeric::parse(s, pool));
    for (const auto& a: v) {
        CHECK(compare(a, a) == 0);
        for (const auto& b: v) {
            CHECK(compare(a, b) == -compare(b, a));
            if (compare(a, b) == 0) CHECK(hash(a) == hash(b));
            for (const auto& c: v) {
                if (compare(a, b) <= 0 && compare(b, c) <= 0) CHECK(compare(a, c) <= 0);
            }
        }
    }
    auto n = [&](const std::string& s) { return *Numeric::parse(s, pool); };
    CHECK(compare(n("-Infinity"), n("-1" + zeros(60))) < 0);
    CHECK(compare(n("Infinity"), n("1" + zeros(60))) > 0);
    CHECK(compare(n("NaN"), n("Infinity")) > 0);
    CHECK(compare(n("NaN"), n("NaN")) == 0);
    // Equal across the forms and the scales.
    CHECK(compare(n("1"), n("1." + zeros(50))) == 0);
    CHECK(hash(n("1")) == hash(n("1." + zeros(50))));
    CHECK(hash(n("1" + zeros(60))) == hash(n("1" + zeros(60) + ".000")));
}

TEST_CASE("numeric laws: the keys' order is the values' (law 5)", "[sql][numeric]")
{
    TextPool pool;
    std::vector<Numeric> v;
    for (const auto& s: samples()) v.push_back(*Numeric::parse(s, pool));
    for (const auto& s: {"0.5", "0.05", "5", "50", "-0.5", "-5", "-50", "12", "120", "1.2", "-12", "-120", "-1.2", "1.25"}) {
        v.push_back(*Numeric::parse(s, pool));
    }
    auto key = [](const Numeric& n) {
        std::string k;
        dense::key_append(Value::of_numeric(n), k);
        return k;
    };
    for (const auto& a: v) {
        for (const auto& b: v) {
            const int c = compare(a, b);
            const int k = key(a).compare(key(b));
            CHECK((c < 0) == (k < 0));
            CHECK((c == 0) == (k == 0));
        }
        const std::string k = key(a);
        CHECK(dense::key_column_size(k, 0) == k.size());
    }
}

TEST_CASE("numeric laws: rows, arrays and tables keep every form (law 6)", "[sql][numeric]")
{
    TextPool pool;
    std::vector<Value> row;
    std::vector<SqlType> types;
    for (const auto& s: samples()) {
        row.push_back(Value::of_numeric(*Numeric::parse(s, pool)));
        types.push_back(SqlType{TypeId::numeric});
    }
    std::vector<uint8_t> bytes;
    dense::encode(types, row, bytes);
    CHECK(bytes.size() == dense::encoded_size(types, row));
    std::vector<Value> back(row.size());
    REQUIRE(dense::decode(types, bytes, back));
    for (size_t i = 0; i < row.size(); i++) {
        CHECK(format(back[i]) == format(row[i]));
        CHECK(back[i].n.scale == row[i].n.scale);
    }

    ArrayBuilder ab(TypeId::numeric);
    for (const auto& v: row) ab.push(v);
    ab.push(Value::null_of(TypeId::numeric));
    const std::string arr = std::move(ab).finish();
    REQUIRE(valid_array(arr));
    auto view = ArrayView::of(arr);
    REQUIRE(view);
    size_t i = 0;
    for (const Value& v: *view) {
        if (i < row.size()) CHECK(format(v) == format(row[i]));
        else CHECK(v.null);
        i++;
    }
    CHECK(i == row.size() + 1);

    // Through a table, its index, sorts, groups and aggregates.
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE t (id int PRIMARY KEY, x numeric)"));
    REQUIRE(db->exec("CREATE INDEX t_x ON t (x)"));
    const auto all = samples();
    for (size_t k = 0; k < all.size(); k++) {
        REQUIRE(db->exec("INSERT INTO t VALUES (" + std::to_string(k) + ", '" + all[k] + "')"));
    }
    REQUIRE(db->exec("INSERT INTO t VALUES (1000, '1." + zeros(50) + "')"));
    auto st = db->prepare("SELECT x FROM t ORDER BY x");
    REQUIRE(st);
    std::vector<Numeric> got;
    while (true) {
        auto more = st->step();
        REQUIRE(more);
        if (!*more) break;
        got.push_back(own(st->column(0).n, pool));
    }
    REQUIRE(got.size() == all.size() + 1);
    for (size_t k = 1; k < got.size(); k++) CHECK(compare(got[k - 1], got[k]) <= 0);
    CHECK(got.back().is_nan());

    auto one = db->prepare("SELECT count(*) FROM t WHERE x = 1");
    REQUIRE(one);
    REQUIRE(*one->step());
    CHECK(format(one->column(0)) == "3");   // 1 and 1.000…0 twice
    auto big = db->prepare("SELECT x FROM t WHERE x > 1e59 AND x < 'Infinity'");
    REQUIRE(big);
    REQUIRE(*big->step());
    CHECK(format(big->column(0)) == "1" + zeros(60));
    CHECK_FALSE(*big->step());
}

namespace {

std::string one(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) {
        FAIL(std::string(text) + ": " + to_string(st.error()));
    }
    auto more = st->step();
    if (!more) {
        FAIL(std::string(text) + ": " + to_string(more.error()));
    }
    REQUIRE(*more);
    std::string line;
    for (size_t c = 0; c < st->column_count(); c++) {
        line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
    }
    return line;
}

// The error's SQLSTATE and its text (message, detail), "none" when it ran.
std::pair<std::string, std::string> error_of(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (st) {
        while (true) {
            auto more = st->step();
            if (!more) return {sqlstate(more.error()), sql_message(more.error()) + "|" + sql_detail(more.error())};
            if (!*more) return {"none", ""};
        }
    }
    return {sqlstate(st.error()), sql_message(st.error()) + "|" + sql_detail(st.error())};
}

}

TEST_CASE("numeric J0.3: type modifiers of PostgreSQL's range", "[sql][numeric]")
{
    auto db = Database::open();
    REQUIRE(db);
    // A negative scale rounds left of the point; a scale past the precision
    // holds only small values (numeric(3, 9) < 10^-6).
    CHECK(one(*db, "SELECT 123.45::numeric(5,-2), 123.45::numeric(3,-1), 0.000000123::numeric(3,9)") == "100|120|0.000000123");
    REQUIRE(db->exec("CREATE TABLE m (a numeric(3,-6), b numeric(1000,1000))"));
    REQUIRE(db->exec("INSERT INTO m VALUES (123456789, 0.5)"));
    CHECK(one(*db, "SELECT a, format_type(atttypid, atttypmod) FROM m, pg_attribute WHERE attrelid = 'm'::regclass AND attname = 'a'")
          == "123000000|numeric(3,-6)");
    // information_schema's numeric_scale is PostgreSQL's (typmod - 4) & 65535.
    CHECK(one(*db, "SELECT numeric_precision, numeric_scale FROM information_schema.columns WHERE table_name = 'm' AND column_name = 'a'")
          == "3|2042");
    CHECK(error_of(*db, "SELECT 1::numeric(1001)") == std::pair<std::string, std::string>{"22023", "NUMERIC precision 1001 must be between 1 and 1000|"});
    CHECK(error_of(*db, "SELECT 1::numeric(5,-1001)").second == "NUMERIC scale -1001 must be between -1000 and 1000|");
    CHECK(error_of(*db, "SELECT 'x'::varchar(0)").second == "length for type varchar must be at least 1|");
    // The overflow's detail is PostgreSQL's.
    CHECK(error_of(*db, "INSERT INTO m (a) VALUES (999500000)").second
          == "numeric field overflow|A field with precision 3, scale -6 must round to an absolute value less than 10^9.");
    CHECK(error_of(*db, "INSERT INTO m (a) VALUES ('inf')").second
          == "numeric field overflow|A field with precision 3, scale -6 cannot hold an infinite value.");
    CHECK(error_of(*db, "SELECT 1.0::numeric(4,4)").second
          == "numeric field overflow|A field with precision 4, scale 4 must round to an absolute value less than 1.");
    // A function's result has no typmod: an assignment rounds it.
    REQUIRE(db->exec("CREATE TABLE r (x numeric(20,10), y numeric(20,10))"));
    REQUIRE(db->exec("INSERT INTO r VALUES (2, 0)"));
    REQUIRE(db->exec("UPDATE r SET y = sqrt(abs(x))"));
    CHECK(one(*db, "SELECT y FROM r") == "1.4142135624");
}

TEST_CASE("numeric J0.3: numeric's own functions", "[sql][numeric]")
{
    auto db = Database::open();
    REQUIRE(db);
    CHECK(one(*db, "SELECT scale(1.500), min_scale(1.500), trim_scale(1.500), scale('NaN'::numeric)") == "3|1|1.5|NULL");
    CHECK(one(*db, "SELECT factorial(20), factorial(0)") == "2432902008176640000|1");
    CHECK(error_of(*db, "SELECT factorial(-1)").second == "factorial of a negative number is undefined|");
    CHECK(one(*db, "SELECT pg_typeof(log(100)), log(100.0), log10(1000.0), log(2, 8)")
          == "double precision|2.0000000000000000|3.0000000000000000|3.0000000000000000");
    CHECK(error_of(*db, "SELECT log(2.0::float8, 8)").first == "42883");
    CHECK(one(*db, "SELECT gcd(12.5, 7.5), lcm(4, 6.0), pg_typeof(gcd(4, 6))") == "2.5|12.0|integer");
    CHECK(one(*db, "SELECT power('-2'::numeric, '3'), mod(7::numeric, '2'), pg_typeof(power(2, '0.5'))")
          == "-8.0000000000000000|1|double precision");
    CHECK(one(*db, "SELECT width_bucket(5.35, 0.024, 10.06, 5), width_bucket(5, 0, 10, 3), width_bucket('NaN'::numeric, 0, 10, 3), "
                   "width_bucket(3.0, 10.0, 0.0, 4), width_bucket('NaN'::float8, 0, 2, 3)")
          == "3|2|4|3|4");
    CHECK(error_of(*db, "SELECT width_bucket(1.0, 'NaN'::numeric, 2, 3)") == std::pair<std::string, std::string>{"2201G", "lower and upper bounds cannot be NaN|"});
    CHECK(error_of(*db, "SELECT width_bucket(1, 0, 2, 0)").second == "count must be greater than zero|");
    CHECK(error_of(*db, "SELECT * FROM generate_series(1::numeric, 'NaN'::numeric)").second == "stop value cannot be NaN|");
    CHECK(error_of(*db, "SELECT * FROM generate_series(1, 3, 'Infinity'::numeric)").second == "step size cannot be infinity|");
    // A step past numeric's range ends the series (PostgreSQL's NumericVar).
    CHECK(one(*db, "SELECT count(*) FROM generate_series(6 * (10::numeric ^ 131071), 9 * (10::numeric ^ 131071), 10::numeric ^ 131071)")
          == "4");
}

TEST_CASE("numeric J0.3: aggregates' sums are exact and unbounded", "[sql][numeric]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE v (a numeric)"));
    REQUIRE(db->exec("INSERT INTO v VALUES (0), (3e-500), (-3e-500), (4e-500 - 1e-16383), (-4e-500 + 1e-16383)"));
    // Just under 12.5e-1000: a square rounded to 16383 digits made it 13.
    CHECK(one(*db, "SELECT trim_scale(variance(a) * 1e1000) FROM v") == "12");
    REQUIRE(db->exec("DELETE FROM v"));
    REQUIRE(db->exec("INSERT INTO v SELECT 9e131071 + x FROM generate_series(1, 5) x"));
    // The sum of squares is past numeric's range, the variance is not.
    CHECK(one(*db, "SELECT variance(a) FROM v") == "2.5000000000000000");
    CHECK(error_of(*db, "SELECT sum(a) FROM v").second == "value overflows numeric format|");
}

TEST_CASE("numeric J0.3: integer literals as PostgreSQL 16's scanner reads them", "[sql][numeric]")
{
    auto db = Database::open();
    REQUIRE(db);
    CHECK(one(*db, "SELECT 0x1F, 0o17, 0b101, 1_000, -0x80000000, pg_typeof(-0x80000000), 0xFFFFFFFFFFFFFFFFFF, 1_000.5_5")
          == "31|15|5|1000|-2147483648|integer|4722366482869645213695|1000.55");
    CHECK(error_of(*db, "SELECT 1000_").second == "trailing junk after numeric literal at or near \"1000_\"|");
    CHECK(error_of(*db, "SELECT 123abc").second == "trailing junk after numeric literal at or near \"123abc\"|");
    CHECK(error_of(*db, "SELECT 1e+").second == "trailing junk after numeric literal at or near \"1e+\"|");
    CHECK(error_of(*db, "SELECT 0x").second == "invalid hexadecimal integer at or near \"0x\"|");
    // A cast of a constant fails where the plan is made: no position (PostgreSQL's).
    CHECK(sql_position(db->exec("SELECT 32767.5::int2").error()) == 0);
    CHECK(sql_position(db->exec("SELECT 'abc'::int").error()) > 0);
}
