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

// kb/embedded-sql.md: Memoria's SQL engine inside a C++ process. A database in
// a file, a table with an index, prepared statements with parameters, a
// transaction with a savepoint rolled back, an aggregate with a window, an
// error's SQLSTATE, and the file read again after a checkpoint.

#include <memoria/sql/database.hpp>

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAILED: %s\n", what);
        failures++;
    }
}

// The rows of a prepared statement, a line each: its columns joined by '|',
// NULL as an empty field.
std::vector<std::string> rows(Statement& st) {
    std::vector<std::string> out;
    for (;;) {
        auto more = st.step();
        if (!more) {
            out.push_back("error: " + sql_message(more.error()));
            break;
        }
        if (!*more) break;
        std::string line;
        for (size_t i = 0; i < st.column_count(); i++) {
            if (i) line += '|';
            line += format(st.column(i)).value_or("");
        }
        out.push_back(std::move(line));
    }
    return out;
}

std::vector<std::string> query(Database& db, const char* sql) {
    auto st = db.prepare(sql);
    if (!st) return {"error: " + sql_message(st.error())};
    return rows(*st);
}

void print(const char* title, const std::vector<std::string>& lines) {
    std::printf("%s\n", title);
    for (const auto& l: lines) std::printf("  %s\n", l.c_str());
}

}

int main() {
    const char* path = "orders.msql";
    std::filesystem::remove(path);
    {
        // A database in a file: made when the file is not there.
        auto db = *Database::open(path);
        check(bool(db.exec(R"(
            CREATE TABLE orders(
                id integer PRIMARY KEY,
                customer text NOT NULL,
                amount numeric(10, 2),
                placed date
            );
            CREATE INDEX orders_customer ON orders(customer);
        )")), "the schema");

        // Prepared once, run per row. A string of type `unknown` is an untyped
        // literal, as PostgreSQL's: cast to the column's type (numeric, date);
        // one of type `text` is text, and a date column refuses it.
        struct Order { int id; const char* customer; const char* amount; const char* placed; };
        const Order orders[] = {
            {1, "ann", "12.50", "2026-12-01"}, {2, "bob", "7.25", "2026-12-01"},
            {3, "ann", "30.00", "2026-12-02"}, {4, "cid", "7.25", "2026-12-03"},
            {5, "bob", "1.00", "2026-12-03"},
        };
        auto insert = *db.prepare("INSERT INTO orders VALUES ($1, $2, $3, $4)");
        check(bool(db.exec("BEGIN")), "BEGIN");
        for (const auto& o: orders) {
            insert.reset();
            check(bool(insert.bind(1, Value::of_int(TypeId::int4, o.id))), "bind id");
            check(bool(insert.bind(2, Value::of_text(TypeId::text, o.customer))), "bind customer");
            check(bool(insert.bind(3, Value::of_text(TypeId::unknown, o.amount))), "bind amount");
            check(bool(insert.bind(4, Value::of_text(TypeId::unknown, o.placed))), "bind placed");
            auto r = insert.step();
            if (!r) std::fprintf(stderr, "insert %d: %s\n", o.id, sql_message(r.error()).c_str());
            check(r && insert.changes() == 1, "an insert");
        }
        check(bool(db.exec("COMMIT")), "COMMIT");

        // A savepoint: the DELETE after it is undone, the INSERT before it kept.
        check(bool(db.exec(R"(
            BEGIN;
            INSERT INTO orders VALUES (6, 'cid', 5.00, '2026-12-04');
            SAVEPOINT before_delete;
            DELETE FROM orders;
            ROLLBACK TO SAVEPOINT before_delete;
            COMMIT;
        )")), "the savepoint");

        // A unique key violated: an error with PostgreSQL's SQLSTATE; nothing changes.
        auto dup = db.exec("INSERT INTO orders VALUES (1, 'dan', 1.00, '2026-12-05')");
        check(!dup && sqlstate(dup.error()) == "23505", "a duplicate key is 23505");
        std::printf("duplicate key: %s\n", dup ? "no error" : sqlstate(dup.error()).c_str());

        // Groups, an aggregate and a window over them.
        const auto totals = query(db, R"(
            SELECT customer, count(*), sum(amount),
                   rank() OVER (ORDER BY sum(amount) DESC)
            FROM orders GROUP BY customer ORDER BY 4)");
        print("totals:", totals);
        check(totals == std::vector<std::string>{"ann|2|42.50|1", "cid|2|12.25|2", "bob|2|8.25|3"}, "the totals");

        // A lookup by the index, with a parameter.
        auto by_customer = *db.prepare("SELECT id, placed FROM orders WHERE customer = $1 ORDER BY id");
        check(bool(by_customer.bind(1, Value::of_text(TypeId::text, "bob"))), "bind customer");
        const auto bob = rows(by_customer);
        print("bob:", bob);
        check(bob == std::vector<std::string>{"2|2026-12-01", "5|2026-12-03"}, "bob's orders");

        // The file is written here (and when the database closes), not at each commit.
        check(bool(db.checkpoint()), "the checkpoint");
    }
    {
        // Read again: the file holds the committed state.
        auto db = *Database::open(path);
        const auto again = query(db, "SELECT count(*), sum(amount) FROM orders");
        print("reopened:", again);
        check(again == std::vector<std::string>{"6|63.00"}, "the file read again");
    }
    if (failures) return 1;
    std::puts("embedded-sql: ok");
    return 0;
}
