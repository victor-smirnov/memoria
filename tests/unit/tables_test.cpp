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

// The table model of the SQL engine (docs/sql-engine-design.md, 3.8): headers,
// rows, and the laws on every adapter of stage Q1.

#include <memoria/tables/ctr_relation.hpp>
#include <memoria/tables/header.hpp>
#include <memoria/tables/introspect_relation.hpp>
#include <memoria/tables/laws.hpp>
#include <memoria/tables/row.hpp>
#include <memoria/tables/row_table.hpp>

#include <memoria/introspect/synthetic.hpp>

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/vector/vector_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <logos/writ/object_array.hpp>
#include <logos/writ/view.hpp>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::tables;

namespace {

using P = CoreApiProfile;
using CtrID = ApiProfileCtrID<P>;

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

template <typename T>
T ok(Expected<T>&& e) {
    if (!e) {
        FAIL(to_string(e.error()));
    }
    if constexpr (!std::is_void_v<T>) {
        return std::move(*e);
    }
}

void ok(Expected<void>&& e) {
    if (!e) {
        FAIL(to_string(e.error()));
    }
}

void require_laws(const LawReport& rep) {
    INFO(rep.text());
    REQUIRE(rep.ok());
}

// Values made in one document, for tests.
struct Values {
    lw::WritCtr doc = *lw::WritCtr::make();

    lw::AnyVal i(int64_t v) { return ok(to_writ<BigInt>(doc.arena(), v)); }
    lw::AnyVal s(std::string_view v) { return ok(memoria::detail::dt_make_str(doc.arena(), v)); }
    lw::AnyVal d(double v) { return ok(to_writ<Double>(doc.arena(), v)); }
    lw::AnyVal array(std::initializer_list<lw::AnyVal> vs) {
        auto* a = *lw::ObjectArray::create(doc.arena(), vs.size() + 1);
        for (auto v: vs) {
            (void)a->push_back(v, doc.arena());
        }
        lw::AnyVal r;
        r.set_ref(a);
        return r;
    }
};

// A header with every kind of type, a key, an order, a dropped and a retyped
// column.
TableHeader full_header(Values& v)
{
    TableHeader h("people");
    RowType addr("address");
    ok(addr.add_column("city", ColType::of<Varchar>(), false));
    ok(addr.add_column("zip", ColType::of<BigInt>()));
    const uint32_t addr_t = h.add_type(std::move(addr));

    auto& row = h.row();
    const uint32_t id = ok(row.add_column("id", ColType::of<BigInt>(), false));
    ok(row.add_column("name", ColType::of<Varchar>(), false));
    ok(row.add_column("score", ColType::of<Double>(), true, v.d(0.5)));
    ok(row.add_column("tags", ColType::array(ColType::of<Varchar>())));
    ok(row.add_column("attrs", ColType::map(ColType::of<Varchar>(), ColType::any())));
    ok(row.add_column("home", ColType::row(addr_t)));
    ok(row.add_column("visits", ColType::relation(addr_t)));
    ok(row.add_column("legacy", ColType::of<BigInt>()));
    ok(row.drop_column("legacy"));
    ok(row.add_column("level", ColType::of<BigInt>(), true, v.i(1)));
    ok(row.change_type("level", ColType::of<Varchar>()));

    h.primary_key = {id};
    h.orders = {{SortKeyId{id, false}}};
    h.row_count = 3;
    return h;
}

}

TEST_CASE("tables: a header round-trips through its document", "[tables]")
{
    Values v;
    const TableHeader h = full_header(v);
    require_laws(check_header(h));

    // Ids are monotone, a dropped column stays, a retyped one has a new id.
    const auto& row = h.row();
    CHECK(row.next_id() == 10);
    CHECK(row.find("legacy") == nullptr);
    CHECK(row.find(uint32_t(7)) != nullptr);
    CHECK_FALSE(row.find(uint32_t(7))->live);
    REQUIRE(row.find("level") != nullptr);
    CHECK(row.find("level")->id == 9);   // was 8
    CHECK(row.find("level")->type == ColType::of<Varchar>());
    CHECK_FALSE(row.find("level")->has_default());   // 1 is not a Varchar

    // A column of a name that is there; a default of another type.
    TableHeader h2("t");
    ok(h2.row().add_column("a", ColType::of<BigInt>()));
    CHECK_FALSE(h2.row().add_column("a", ColType::of<BigInt>()));
    CHECK_FALSE(h2.row().add_column("b", ColType::of<BigInt>(), true, v.s("x")));
}

TEST_CASE("tables: decode refuses what is not a header", "[tables]")
{
    Values v;
    auto doc = *lw::WritCtr::make();
    doc.set_root(v.i(1));
    auto r = decode(doc);
    REQUIRE_FALSE(r);
    CHECK(to_string(r.error()).find("not a table header") != std::string::npos);

    // A type naming a row type that is not there.
    TableHeader h("t");
    ok(h.row().add_column("x", ColType::row(5)));
    auto enc = ok(encode(h));
    auto bad = decode(enc);
    REQUIRE_FALSE(bad);
    CHECK(to_string(bad.error()).find("refers to no row type") != std::string::npos);
}

TEST_CASE("tables: rows: built against the header, read back", "[tables]")
{
    Values v;
    const TableHeader h = full_header(v);
    const auto& rt = h.row();
    const auto& addr = h.type(0);

    RowBuilder ab(addr, &h);
    ok(ab.set("city", v.s("Lund")));
    lw::WritCtr adoc = ok(ab.build_doc());
    const lw::AnyVal home = adoc.root();

    RowBuilder b(rt, &h);
    ok(b.set("id", v.i(7)));
    ok(b.set("name", v.s("Ada")));
    ok(b.set("tags", v.array({v.s("x"), v.s("y")})));
    ok(b.set("home", home));
    ok(b.set("visits", v.array({home, home})));
    ok(b.set("level", lw::AnyVal{}));   // a present null

    // Misuse: the wrong type, a null in a non-nullable column, a dropped column.
    CHECK_FALSE(b.set("id", v.s("seven")));
    CHECK_FALSE(b.set("name", lw::AnyVal{}));
    CHECK_FALSE(b.set(uint32_t(7), v.i(1)));
    CHECK_FALSE(b.set("tags", v.array({v.i(1)})));
    CHECK_FALSE(b.set("home", v.i(1)));

    lw::WritCtr doc = ok(b.build_doc());
    const lw::Row* row = RowView::row_of(doc);
    REQUIRE(row);
    RowView view(rt, row);
    ok(view.check(&h));

    CHECK(value_equal(view.get("id"), v.i(7)));
    CHECK(value_equal(view.get("name"), v.s("Ada")));
    // Absent: the default; present null: null.
    CHECK_FALSE(view.is_present(rt.find("score")->id));
    CHECK(value_equal(view.get("score"), v.d(0.5)));
    CHECK(view.is_present(rt.find("level")->id));
    CHECK(view.get("level").is_null());
    // Nested: a row, a relation of rows, read with their row type.
    RowView hv(addr, reinterpret_cast<const lw::Row*>(view.get("home").resolve()));
    CHECK(value_equal(hv.get("city"), v.s("Lund")));
    CHECK(hv.get("zip").is_null());
    CHECK(holds(ColType::relation(0), view.get("visits"), &h));

    // A non-nullable column without a default must be set.
    RowBuilder missing(rt, &h);
    ok(missing.set("id", v.i(1)));
    auto r = missing.build_doc();
    REQUIRE_FALSE(r);
    CHECK(to_string(r.error()).find("'name'") != std::string::npos);
}

TEST_CASE("tables: a row written before a column existed reads its default", "[tables]")
{
    Values v;
    TableHeader h("t");
    ok(h.row().add_column("a", ColType::of<BigInt>(), false));
    RowBuilder b(h.row());
    ok(b.set("a", v.i(1)));
    lw::WritCtr doc = ok(b.build_doc());

    ok(h.row().add_column("b", ColType::of<Varchar>(), false, v.s("none")));
    RowView view(h.row(), RowView::row_of(doc));
    ok(view.check(&h));
    CHECK(value_equal(view.get("b"), v.s("none")));
}

TEST_CASE("tables: row documents as a relation, and the laws' own faults", "[tables]")
{
    Values v;
    auto h = std::make_shared<TableHeader>("t");
    const uint32_t k = ok(h->row().add_column("k", ColType::of<BigInt>(), false));
    ok(h->row().add_column("s", ColType::of<Varchar>()));
    ok(h->row().add_column("n", ColType::of<BigInt>(), true, v.i(-1)));
    h->primary_key = {k};

    auto make_rows = [&](std::vector<int64_t> keys) {
        std::vector<lw::WritCtr> rows;
        for (auto key: keys) {
            RowBuilder b(h->row());
            ok(b.set("k", v.i(key)));
            if (key % 3) {
                ok(b.set("s", v.s(fmt::format("s{}", key))));
            }
            if (key % 2) {
                ok(b.set("n", v.i(key * 10)));
            }
            rows.push_back(ok(b.build_doc()));
        }
        return rows;
    };

    const Order by_k{SortKey{0, false}};
    require_laws(check_relation(*row_table(h, make_rows({1, 2, 3, 5, 8, 13}), {by_k})));
    require_laws(check_relation(*row_table(h, {}, {by_k})));

    // The laws catch a wrong order (L3), a repeated key (L4).
    auto unsorted = check_relation(*row_table(h, make_rows({1, 3, 2}), {by_k}));
    CHECK_FALSE(unsorted.ok());
    CHECK(unsorted.text().find("L3") != std::string::npos);
    auto repeated = check_relation(*row_table(h, make_rows({1, 2, 2})));
    CHECK_FALSE(repeated.ok());
    CHECK(repeated.text().find("L4") != std::string::npos);

    // And a scan that is not the model (L0).
    RowSet model(3);
    model.add(std::vector<lw::AnyVal>{v.i(1), v.s("s1"), v.i(10)});
    auto other = check_relation(*row_table(h, make_rows({1, 2})), model);
    CHECK_FALSE(other.ok());
    CHECK(other.text().find("extra row") != std::string::npos);
}

TEST_CASE("tables: containers as relations: the laws", "[tables]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        Values v;

        for (int64_t size: {0, 1, 5000}) {
            INFO("size " << size);
            const uint64_t base = 1000 + uint64_t(size) * 10;

            auto mii = create(snp, Map<BigInt, BigInt>(), ctr_id(base + 1));
            RowSet mii_model(2);
            for (int64_t c = 0; c < size; c++) {
                mii->upsert_key(c * 2 - 100, c * c);
                mii_model.add(std::vector<lw::AnyVal>{v.i(c * 2 - 100), v.i(c * c)});
            }
            auto mii_r = ctr_relation(mii, "Map<BigInt, BigInt>");
            CHECK(mii_r->schema().keys == std::vector<ColumnSet>{ColumnSet{0}});
            require_laws(check_relation(*mii_r, mii_model));

            auto mss = create(snp, Map<Varchar, Varchar>(), ctr_id(base + 2));
            std::map<std::string, std::string> mss_data;
            for (int64_t c = 0; c < size; c++) {
                mss_data[fmt::format("k{:06}", c * 3)] = fmt::format("v{}", c);
            }
            RowSet mss_model(2);
            for (const auto& [key, val]: mss_data) {
                mss->upsert_key(U8StringView(key), U8StringView(val));
                mss_model.add(std::vector<lw::AnyVal>{v.s(key), v.s(val)});
            }
            require_laws(check_relation(*ctr_relation(mss, "Map<Varchar, Varchar>"), mss_model));

            auto set = create(snp, Set<Varchar>(), ctr_id(base + 3));
            RowSet set_model(1);
            for (const auto& [key, val]: mss_data) {
                set->upsert(U8StringView(key));
                set_model.add(std::vector<lw::AnyVal>{v.s(key)});
            }
            require_laws(check_relation(*ctr_relation(set, "Set<Varchar>"), set_model));

            // Runs of 0 to 2500 values: some longer than a batch.
            auto mm = create(snp, Multimap<Varchar, Varchar>(), ctr_id(base + 4));
            RowSet mm_model(2);
            for (int64_t c = 0; c < size / 50; c++) {
                const std::string key = fmt::format("m{:05}", c);
                const int64_t n = c % 7 == 3 ? 2500 : c % 5;
                std::vector<std::string> run;
                for (int64_t j = 0; j < n; j++) {
                    run.push_back(fmt::format("{}:{}", c, j));
                }
                std::vector<U8StringView> views(run.begin(), run.end());
                mm->upsert(U8StringView(key), Span<const U8StringView>(views.data(), views.size()));
                for (const auto& val: run) {
                    mm_model.add(std::vector<lw::AnyVal>{v.s(key), v.s(val)});
                }
            }
            auto mm_r = ctr_relation(mm, "Multimap<Varchar, Varchar>");
            CHECK(mm_r->schema().keys.empty());
            require_laws(check_relation(*mm_r, mm_model));

            auto vec = create(snp, Vector<UTinyInt>(), ctr_id(base + 5));
            std::vector<uint8_t> bytes;
            RowSet vec_model(2);
            for (int64_t c = 0; c < size; c++) {
                bytes.push_back(uint8_t(c * 7));
                vec_model.add(std::vector<lw::AnyVal>{v.i(c), v.i(uint8_t(c * 7))});
            }
            if (size) {
                vec->append(Span<const uint8_t>(bytes.data(), bytes.size()));
            }
            require_laws(check_relation(*ctr_relation(vec, "Vector<UTinyInt>"), vec_model));
        }
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("tables: datascope's relations: the laws", "[tables]")
{
    auto set = introspect::synthetic::make_synthetic({.nodes = 300, .roots = 3, .damage_every = 17});
    size_t checked = 0;
    for (const auto& r: introspect_relations(set.catalog)) {
        INFO(r->name());
        if (!r->scan_pattern()) {
            continue;   // a function (trange): its arguments are mandatory
        }
        require_laws(check_relation(*r));
        checked++;
    }
    CHECK(checked >= 2);
}

namespace {

// A relation with a fault to switch on: an eq pattern that ignores its binding
// (L2), a cell of another type than its column's (L1).
class Faulty final: public Relation {
public:
    enum class Fault { none, eq_ignores_binding, wrong_type };

    Faulty(Fault f, Values& v): fault_(f), v_(v)
    {
        schema_.columns = {Column{"k", ColType::of<BigInt>(), false}};
        schema_.keys = {ColumnSet{0}};
        patterns_ = {AccessPattern{{}, std::nullopt, std::nullopt, 4, 3},
                     AccessPattern{ColumnSet{0}, std::nullopt, std::nullopt, 1, 1}};
    }

    const Schema& schema() const noexcept override { return schema_; }
    std::span<const AccessPattern> patterns() const noexcept override { return patterns_; }
    std::string name() const override { return "faulty"; }

    std::unique_ptr<Cursor> open(uint32_t p, const Bindings& b) const override
    {
        check_bindings(p, b);
        std::vector<lw::AnyVal> rows;
        for (int64_t k: {1, 2, 3}) {
            lw::AnyVal cell = fault_ == Fault::wrong_type && k == 2 ? v_.s("2") : v_.i(k);
            if (p == 0 || fault_ == Fault::eq_ignores_binding || value_equal(cell, b.eq_value(0))) {
                rows.push_back(cell);
            }
        }
        return std::make_unique<Rows>(std::move(rows));
    }

private:
    struct Rows final: Cursor {
        explicit Rows(std::vector<lw::AnyVal> r): rows(std::move(r)) {}
        bool next(RowBatch& out) override {
            out.clear();
            for (; pos < rows.size(); pos++) {
                out.append()[0] = rows[pos];
            }
            return !out.empty();
        }
        std::vector<lw::AnyVal> rows;
        size_t pos{};
    };

    Fault fault_;
    Values& v_;
    Schema schema_;
    std::vector<AccessPattern> patterns_;
};

}

TEST_CASE("tables: the laws catch a wrong pattern and a wrong type", "[tables]")
{
    Values v;
    require_laws(check_relation(Faulty(Faulty::Fault::none, v)));

    auto eq = check_relation(Faulty(Faulty::Fault::eq_ignores_binding, v));
    CHECK_FALSE(eq.ok());
    CHECK(eq.text().find("pattern 1 {k = ") != std::string::npos);
    CHECK(eq.text().find("L2: an extra row") != std::string::npos);

    auto type = check_relation(Faulty(Faulty::Fault::wrong_type, v));
    CHECK_FALSE(type.ok());
    CHECK(type.text().find("L1: column 'k' (BigInt, not null) holds \"2\"") != std::string::npos);
}

// M-R8 (docs/memoria-review.md): value_equal and value_hash took Writ's
// equality, which compares an Interval by its bytes (1 mon != 30 days, which
// the order makes equal) and a NaN as unequal to itself (the order: equal).
// An equality binding and a range over the same value disagreed.
TEST_CASE("M-R8: tables: equality and hash agree with the order", "[tables][memoria-review]")
{
    auto doc = *logos::writ::WritCtr::make(1024);
    auto interval = [&](int64_t us, int32_t days, int32_t months) {
        uint8_t b[16];
        std::memcpy(b, &us, 8);
        std::memcpy(b + 8, &days, 4);
        std::memcpy(b + 12, &months, 4);
        return ok(memoria::detail::dt_user_value(doc.arena(), WritUserCode<Interval>, b));
    };
    const auto month = interval(0, 0, 1);
    const auto days30 = interval(0, 30, 0);
    const auto itype = ColType::of<Interval>();
    REQUIRE(value_order(itype, month, days30) == 0);
    CHECK(value_equal(month, days30));
    CHECK(value_hash(month) == value_hash(days30));

    const auto nan1 = ok(memoria::detail::dt_make_f64(doc.arena(), std::numeric_limits<double>::quiet_NaN()));
    const auto nan2 = ok(memoria::detail::dt_make_f64(doc.arena(), -std::numeric_limits<double>::quiet_NaN()));
    const auto dtype = ColType::of<Double>();
    REQUIRE(value_order(dtype, nan1, nan2) == 0);
    CHECK(value_equal(nan1, nan2));
    CHECK(value_hash(nan1) == value_hash(nan2));
}
