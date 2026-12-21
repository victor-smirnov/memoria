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

// The laws of Multimap<RowId, Value> (api/multimap/rowid_multimap_api.hpp;
// docs/sql-tables-design.md, T2, section 3), against a model of RIDs and
// rows, on random sequences of appends (single and batches), updates,
// removals of rows, of ranges and of the last rows, commits and reopens:
// stable, monotone across reopens, read and scan as the model, next_rid().

#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <map>
#include <random>
#include <vector>

using namespace memoria;

namespace {

using P = CoreApiProfile;
using CtrID = ApiProfileCtrID<P>;
using Heap = Multimap<RowId, UTinyInt>;
using IHeap = ICtrApi<Heap, P>;
using Rid = IHeap::Rid;
using Row = std::vector<uint8_t>;
using Model = std::map<Rid, Row>;

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

Row make_row(std::mt19937_64& rng)
{
    // Mostly short rows, some empty, a few across leaves.
    const uint64_t kind = rng() % 100;
    const size_t size = kind < 5 ? 0 : (kind < 97 ? 1 + rng() % 60 : 3000 + rng() % 9000);
    Row r(size);
    for (auto& b: r) {
        b = static_cast<uint8_t>(rng());
    }
    return r;
}

std::optional<Row> read_row(const IHeap& h, Rid rid)
{
    Row out;
    bool called = false;
    const bool found = h.read(rid, [&](Span<const uint8_t> row) {
        called = true;
        out.assign(row.begin(), row.end());
    });
    CHECK(found == called);
    return found ? std::optional<Row>(out) : std::nullopt;
}

Model scan_all(const IHeap& h, Rid from = 1)
{
    Model out;
    Rid last = 0;
    h.scan(from, [&](Rid rid, Span<const uint8_t> row) {
        CHECK(rid > last);   // increasing RIDs
        CHECK(rid != 0);
        last = rid;
        out.emplace(rid, Row(row.begin(), row.end()));
        return true;
    });
    return out;
}

// The container is the model: the sizes, next_rid(), every row by read and
// by scan, and RIDs that are not rows.
void check_all(const IHeap& h, const Model& model, Rid next)
{
    REQUIRE(h.size() == static_cast<int64_t>(model.size()));
    REQUIRE(h.next_rid() == next);
    REQUIRE(scan_all(h) == model);
    // scan_at(n): the model's rows from its n-th on (a few n, the end and past it).
    const size_t rows = model.size();
    for (size_t n: {size_t{0}, size_t{1}, rows / 3, rows / 2, rows > 0 ? rows - 1 : 0, rows, rows + 5}) {
        INFO("scan_at " << n);
        Model want;
        size_t i = 0;
        for (const auto& [rid, row]: model) {
            if (i++ >= n) want.emplace(rid, row);
        }
        Model got;
        const auto given = h.scan_at(static_cast<int64_t>(n), [&](Rid rid, Span<const uint8_t> row) {
            got.emplace(rid, Row(row.begin(), row.end()));
            return true;
        });
        CHECK(got == want);
        CHECK(given == static_cast<int64_t>(want.size()));
    }
    for (const auto& [rid, row]: model) {
        INFO("rid " << rid);
        auto got = read_row(h, rid);
        REQUIRE(got);
        CHECK(*got == row);
    }
    CHECK(!read_row(h, 0));
    CHECK(!h.contains(0));
    CHECK(!read_row(h, next));
    CHECK(!read_row(h, next + 1));
    CHECK(!h.contains(next + 1000));
    for (Rid rid = 1; rid < next; rid++) {
        if (!model.contains(rid)) {
            CHECK(!h.contains(rid));
        }
    }
}

}

TEST_CASE("rowid multimap: an empty heap", "[ctr-rowid]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto h = create(snp, Heap(), ctr_id(1));

        check_all(*h, {}, 1);
        CHECK(!h->remove(1));
        CHECK(h->remove(1, 100) == 0);
        CHECK(!h->update(1, Row{1, 2}));
        CHECK(h->scan(1, [](Rid, Span<const uint8_t>) { return true; }) == 0);

        // An append of no rows gives nothing.
        CHECK(h->append_rows([](auto&) { return true; }) == 1);
        check_all(*h, {}, 1);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("rowid multimap: the RIDs of appends, removals of the last rows", "[ctr-rowid]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto h = create(snp, Heap(), ctr_id(2));

        Model model;
        for (Rid r = 1; r <= 5; r++) {
            Row row(r, static_cast<uint8_t>(r));
            CHECK(h->append(row) == r);
            model[r] = row;
        }
        check_all(*h, model, 6);

        // The last two rows: their RIDs are not given again.
        CHECK(h->remove(4, 100) == 2);
        model.erase(4);
        model.erase(5);
        check_all(*h, model, 6);
        CHECK(h->append(Row{7}) == 6);
        model[6] = Row{7};
        check_all(*h, model, 7);

        // A row in the middle: the next keeps its RID.
        CHECK(h->remove(2));
        CHECK(!h->remove(2));
        model.erase(2);
        check_all(*h, model, 7);

        // All of them, then an append.
        CHECK(h->remove(1, 7) == 3);
        check_all(*h, {}, 7);
        CHECK(h->append(Row{}) == 7);
        check_all(*h, {{7, Row{}}}, 8);

        // A batch.
        const Rid first = h->append_rows([](auto& buff) {
            for (uint8_t c = 0; c < 10; c++) {
                buff.add_row(Span<const uint8_t>(&c, 1));
            }
            return true;
        });
        CHECK(first == 8);
        model = {{7, Row{}}};
        for (uint8_t c = 0; c < 10; c++) {
            model[8 + c] = Row{c};
        }
        check_all(*h, model, 18);

        // An update keeps the RID.
        CHECK(h->update(12, Row(5000, 9)));
        model[12] = Row(5000, 9);
        check_all(*h, model, 18);
        CHECK(scan_all(*h, 12).begin()->first == 12);
        CHECK(scan_all(*h, 13).size() == 5);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("rowid multimap: random operations against the model, commits and reopens", "[ctr-rowid]")
{
    for (uint32_t seed: {1u, 2u, 3u}) {
        INFO("seed " << seed);
        std::mt19937_64 rng(seed);
        auto store = create_memory_store();

        Model model;
        Rid next = 1;
        Rid given_max = 0;

        auto live_rid = [&]() -> Rid {
            auto it = model.begin();
            std::advance(it, static_cast<long>(rng() % model.size()));
            return it->first;
        };

        // A transaction per run of operations up to a commit; each commit is
        // the master the next one starts from.
        bool created = false;
        int op = 0;
        while (op < 600) {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_as_master();
                auto h = created ? find<Heap>(snp, ctr_id(3)) : create(snp, Heap(), ctr_id(3));
                created = true;
                for (; op < 600; op++)
                {
                    INFO("op " << op);
                    const uint64_t k = rng() % 100;
                    bool commit = false;
                    if (k < 35 || model.empty()) {
                        Row row = make_row(rng);
                        const Rid rid = h->append(row);
                        REQUIRE(rid == next);
                        REQUIRE(rid > given_max);
                        given_max = rid;
                        model[rid] = std::move(row);
                        next++;
                    }
                    else if (k < 45) {
                        std::vector<Row> rows(1 + rng() % 200);
                        for (auto& r: rows) {
                            r = make_row(rng);
                            if (r.size() > 100) r.resize(100);
                        }
                        size_t i = 0;
                        const Rid first = h->append_rows([&](auto& buff) {
                            // In several calls of the producer.
                            for (size_t n = 0; n < 50 && i < rows.size(); n++, i++) {
                                buff.add_row(Span<const uint8_t>(rows[i].data(), rows[i].size()));
                            }
                            return i == rows.size();
                        });
                        REQUIRE(first == next);
                        for (auto& r: rows) {
                            model[next++] = std::move(r);
                        }
                        given_max = next - 1;
                    }
                    else if (k < 60) {
                        const Rid rid = live_rid();
                        REQUIRE(h->remove(rid));
                        model.erase(rid);
                    }
                    else if (k < 65) {
                        // Not a row: deleted, never given, 0.
                        const Rid rid = rng() % (next + 10);
                        REQUIRE(h->remove(rid) == model.contains(rid));
                        model.erase(rid);
                    }
                    else if (k < 75) {
                        Rid a = rng() % (next + 5), b = rng() % (next + 5);
                        if (a > b) std::swap(a, b);
                        if (rng() % 4 == 0) b = next + 3;   // the last rows
                        size_t expected = 0;
                        for (auto it = model.lower_bound(std::max<Rid>(a, 1)); it != model.end() && it->first < b;) {
                            it = model.erase(it);
                            expected++;
                        }
                        REQUIRE(h->remove(a, b) == static_cast<int64_t>(expected));
                    }
                    else if (k < 90) {
                        const Rid rid = live_rid();
                        Row row = make_row(rng);
                        REQUIRE(h->update(rid, row));
                        model[rid] = std::move(row);
                    }
                    else if (k < 95) {
                        const Rid rid = rng() % (next + 10);
                        auto got = read_row(*h, rid);
                        REQUIRE(got.has_value() == model.contains(rid));
                        if (got) {
                            REQUIRE(*got == model[rid]);
                        }
                    }
                    else {
                        commit = true;
                    }

                    REQUIRE(h->next_rid() == next);
                    REQUIRE(h->size() == static_cast<int64_t>(model.size()));
                    if (op % 50 == 0) {
                        check_all(*h, model, next);
                    }
                    if (commit) {
                        op++;
                        return;
                    }
                }
                check_all(*h, model, next);
            }));
        }

        // Monotone across a reopen after the last rows are removed.
        value_or_throw(store->write([&](auto& snp) {
            snp.set_as_master();
            find<Heap>(snp, ctr_id(3))->remove(1, next + 1);
        }));
        (void)store->write([&](auto& snp) {
            auto h = find<Heap>(snp, ctr_id(3));
            check_all(*h, {}, next);
            REQUIRE(h->append(Row{1, 2, 3}) == next);
            snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
        });
    }
}

// Q-R3 (docs/sql-ctr-review.md): a scan's function that changes the heap
// is refused; advance_next_rid() skips RIDs, in an empty heap too.
TEST_CASE("rowid multimap: a scan's function changing the heap; advance_next_rid()", "[ctr-rowid]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto h = create(snp, Heap(), ctr_id(4));
        const std::vector<uint8_t> row{1, 2, 3};
        const Span<const uint8_t> r(row.data(), row.size());
        for (int c = 0; c < 10; c++) {
            h->append(r);
        }
        std::string res = "accepted";
        try {
            h->scan(1, [&](uint64_t, Span<const uint8_t>) {
                h->append(r);
                return true;
            });
        }
        catch (const std::exception& ex) {
            res = ex.what();
        }
        INFO(res);
        CHECK(res != "accepted");

        const uint64_t next = h->next_rid();
        h->advance_next_rid(next + 100);
        CHECK(h->next_rid() == next + 100);
        CHECK(h->append(r) == next + 100);
        h->advance_next_rid(5);
        CHECK(h->next_rid() == next + 101);

        auto e = create(snp, Heap(), ctr_id(5));
        e->advance_next_rid(40);
        CHECK(e->next_rid() == 40);
        CHECK(e->size() == 0);
        CHECK_FALSE(e->contains(39));
        CHECK(e->append(r) == 40);
        CHECK(e->size() == 1);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
