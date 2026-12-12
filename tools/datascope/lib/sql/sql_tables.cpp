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

// The SQL databases in the open stores (docs/sql-tables-design.md, T-i):
// their relations, a table's columns and rows, read with the engine's
// catalog and rows (memoria/sql/inspect.hpp) in each snapshot that has a SQL
// catalog (memory stores: the engine's databases).

#include <memoria/datascope/sql_tables.hpp>

#include <memoria/introspect/row_relation.hpp>
#include <memoria/sql/inspect.hpp>

#include <generator>
#include <optional>
#include <string>
#include <vector>

namespace memoria::datascope {

using namespace introspect;
using introspect::store::RegistryPtr;
using introspect::store::SnapshotPtr;
using introspect::store::StorePtr;

namespace {

struct RelationRow {
    std::string store_id;
    Identifier snapshot_id;
    std::int64_t oid;
    std::string schema;
    std::string name;
    std::string kind;
    std::optional<std::string> table;
    std::int64_t clustered;
    std::optional<std::string> ctr_ids;
    std::string sql;
};

struct ColumnRow {
    std::string store_id;
    Identifier snapshot_id;
    std::int64_t table_oid;
    std::int64_t ordinal;
    std::string name;
    std::string type;
    std::int64_t not_null;
};

struct DataRow {
    std::string store_id;
    Identifier snapshot_id;
    std::optional<std::int64_t> table_oid;
    std::optional<std::int64_t> rid;
    std::optional<std::string> row;
    std::optional<std::string> error;
};

std::optional<std::string> text_of(const Bindings& b, std::size_t col)
{
    if (auto* v = b.eq(col)) {
        if (auto t = v->as_text()) return std::string(*t);
        return std::string("\x01");   // bound to what no row has
    }
    return std::nullopt;
}

std::optional<std::int64_t> int_of(const Bindings& b, std::size_t col)
{
    if (auto* v = b.eq(col)) return v->as_integer().value_or(-1);
    return std::nullopt;
}

// The SQL databases a {store_id?, snapshot_id?} read selects: each snapshot
// that has a catalog, its inspection kept with the snapshot.
struct Visit {
    StorePtr st;
    SnapshotPtr snp;
    std::shared_ptr<const sql::Inspection> db;
    std::string error;      // the catalog could not be read (db is null)
};

std::vector<Visit> databases(const RegistryPtr& reg, const Bindings& b)
{
    std::vector<Visit> out;
    const auto store_id = text_of(b, 0);
    const auto snapshot_id = text_of(b, 1);
    for (auto& st: reg->list()) {
        if (store_id && st->name() != *store_id) continue;
        for (auto& r: st->snapshots()) {
            if (snapshot_id && r.snapshot_id != *snapshot_id) continue;
            SnapshotPtr snp;
            try {
                snp = st->open_snapshot(r.snapshot_id);
            }
            catch (...) {
                continue;   // the snapshots relation reports it
            }
            if (!snp || !snp->memory()) continue;
            // An unreadable catalog is not "no catalog" (M-R10: the database
            // vanished); it is kept as its error, which sql_rows reports.
            struct Opened { std::shared_ptr<const sql::Inspection> db; std::string error; };
            auto opened = std::static_pointer_cast<const Opened>(snp->cached("sql.inspection", [&]() -> std::shared_ptr<void> {
                auto in = sql::Inspection::open(snp->memory());
                if (!in) return std::make_shared<Opened>(Opened{nullptr, to_string(in.error())});
                if (!*in) return std::make_shared<Opened>();
                return std::make_shared<Opened>(Opened{std::make_shared<const sql::Inspection>(std::move(**in)), {}});
            }));
            if (opened->db || !opened->error.empty()) out.push_back(Visit{st, snp, opened->db, opened->error});
        }
    }
    return out;
}

}

void add_sql_table_relations(Catalog& c, RegistryPtr reg)
{
    c.add(RowRelation<RelationRow>("sql_relations",
            "The relations of the SQL databases in the open stores (the engine's catalog): tables, views, indexes; "
            "one database a snapshot that has a SQL catalog.")
        .column("store_id", &RelationRow::store_id, "Store name.")
        .column("snapshot_id", &RelationRow::snapshot_id, "Snapshot id.")
        .column("oid", &RelationRow::oid, "The relation's OID in the database's catalog.")
        .column("schema", &RelationRow::schema, "Its schema.")
        .column("name", &RelationRow::name, "Its name.")
        .column("kind", &RelationRow::kind, "table, view or index.")
        .column("table_name", &RelationRow::table, "An index's table: schema.name.")
        .column("clustered", &RelationRow::clustered, "1: a table clustered by its integer primary key.")
        .column("ctr_ids", &RelationRow::ctr_ids,
                "Its containers' ids, space-separated (a table: its rows, its unique keys' indexes, its large values).")
        .column("sql", &RelationRow::sql, "Its SQL as the catalog keeps it (a table's: CREATE TABLE and the ALTERs since).")
        .pattern({"store_id", "snapshot_id"}, 20, 5)
        .pattern({"store_id"}, 60, 20)
        .pattern({}, 200, 60)
        .build([reg](const Bindings& b) -> std::generator<RelationRow> {
            for (auto& v: databases(reg, b)) {
                if (!v.db) continue;    // sql_rows reports its error
                for (const auto& r: v.db->relations()) {
                    std::string ids;
                    for (auto n: r.containers) {
                        if (!n) continue;
                        if (!ids.empty()) ids += ' ';
                        ids += sql::Inspection::ctr_text(n);
                    }
                    co_yield RelationRow{v.st->name(), Identifier{v.snp->id()}, std::int64_t(r.oid), r.schema, r.name, r.kind,
                                         r.table.empty() ? std::nullopt : std::optional<std::string>(r.table),
                                         r.clustered ? 1 : 0, ids.empty() ? std::nullopt : std::optional<std::string>(ids), r.sql};
                }
            }
        }));

    c.add(RowRelation<ColumnRow>("sql_columns", "The columns of the tables of the SQL databases in the open stores.")
        .column("store_id", &ColumnRow::store_id, "Store name.")
        .column("snapshot_id", &ColumnRow::snapshot_id, "Snapshot id.")
        .column("table_oid", &ColumnRow::table_oid, "The table's OID (sql_relations.oid).")
        .column("ordinal", &ColumnRow::ordinal, "The column's position, from 1.")
        .column("name", &ColumnRow::name, "Its name.")
        .column("type", &ColumnRow::type, "Its SQL type.")
        .column("not_null", &ColumnRow::not_null, "1: NOT NULL.")
        .pattern({"store_id", "snapshot_id", "table_oid"}, 8, 2)
        .pattern({"store_id", "snapshot_id"}, 80, 20)
        .pattern({"store_id"}, 240, 60)
        .pattern({}, 800, 200)
        .build([reg](const Bindings& b) -> std::generator<ColumnRow> {
            const auto oid = int_of(b, 2);
            for (auto& v: databases(reg, b)) {
                if (!v.db) continue;
                for (const auto& r: v.db->relations()) {
                    if (r.kind != "table" || (oid && std::int64_t(r.oid) != *oid)) continue;
                    for (std::size_t i = 0; i < r.cols.size(); i++) {
                        co_yield ColumnRow{v.st->name(), Identifier{v.snp->id()}, std::int64_t(r.oid), std::int64_t(i + 1),
                                           r.cols[i].name, r.cols[i].type, r.cols[i].not_null ? 1 : 0};
                    }
                }
            }
        }));

    c.add(RowRelation<DataRow>("sql_rows",
            "The rows of the tables of the SQL databases in the open stores, read as the engine reads them: the row's "
            "RID (a clustered table's: its key) and the row as a JSON object of its columns. Bind table_oid.")
        .column("store_id", &DataRow::store_id, "Store name.")
        .column("snapshot_id", &DataRow::snapshot_id, "Snapshot id.")
        .column("table_oid", &DataRow::table_oid, "The table's OID (sql_relations.oid).")
        .column("rid", &DataRow::rid, "The row's id.")
        .column("row", &DataRow::row, "The row: a JSON object, numbers and booleans as JSON's, the rest as strings.")
        .column("error", &DataRow::error, "Why the table (or the database's catalog) could not be read, after the rows "
                "read before the failure; NULL in rows.")
        .pattern({"store_id", "snapshot_id", "table_oid"}, 1000, 100)
        .pattern({"store_id", "table_oid"}, 3000, 300)
        .pattern({}, 100000, 10000)
        .build([reg](const Bindings& b) -> std::generator<DataRow> {
            const auto oid = int_of(b, 2);
            for (auto& v: databases(reg, b)) {
                if (!v.db) {
                    co_yield DataRow{v.st->name(), Identifier{v.snp->id()}, oid, {}, {}, v.error};
                    continue;
                }
                for (const auto& r: v.db->relations()) {
                    if (r.kind != "table" || (oid && std::int64_t(r.oid) != *oid)) continue;
                    // A batch at a time, each from the row number after the
                    // last (the snapshot does not change): a LIMIT bounds the
                    // read (M-R20, M-R10's open item: the whole table was
                    // collected before the first row).
                    constexpr std::size_t BATCH = 256;
                    std::uint64_t from = 0;
                    while (true) {
                        std::vector<DataRow> rows;
                        bool more = false;
                        auto ok = v.db->rows(r.oid, [&](std::int64_t rid, std::string_view json) {
                            if (rows.size() == BATCH) {
                                more = true;
                                return false;
                            }
                            rows.push_back(DataRow{v.st->name(), Identifier{v.snp->id()}, std::int64_t(r.oid), rid, std::string(json), {}});
                            return true;
                        }, from);
                        // A read error is a row, not the end of the table (M-R10:
                        // it was dropped, and a damaged table looked short).
                        if (!ok) rows.push_back(DataRow{v.st->name(), Identifier{v.snp->id()}, std::int64_t(r.oid), {}, {}, to_string(ok.error())});
                        for (auto& row: rows) co_yield row;
                        if (!ok || !more) break;
                        from += BATCH;
                    }
                }
            }
        }));
}

}
