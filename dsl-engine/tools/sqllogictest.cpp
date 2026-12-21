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

// sqllogictest: SQLite's test format run against the SQL engine
// (docs/sql-engine-design.md, 6.1).
//
//   sqllogictest [-v] FILE...                       the engine against the files' results
//   sqllogictest --pg CONNINFO --write OUT FILE     the oracle: FILE run in PostgreSQL,
//                                                   rewritten with its outcomes into OUT
//
// A record is `statement ok|error` or `query <types> [nosort|rowsort|valuesort]`,
// its SQL, and for a query `----` and the values, one a line, or "N values hashing
// to <md5>" above the hash threshold. Records under `skipif memoria` (with the
// reason in a comment above) are the subset's exclusions: listed, not deleted.
// Values are formatted as sqllogictest does from their PostgreSQL text: I an
// integer (a fraction truncated, t/f as 1/0), R with three decimals, T the text
// ("(empty)" for '', '@' for control characters), NULL for a null.

#include <memoria/sql/database.hpp>
#include <memoria/sql/md5.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#ifdef MEMORIA_SLT_WITH_LIBPQ
#include <libpq-fe.h>
#endif

using namespace memoria;

namespace {

// ---- MD5: memoria/sql/md5.hpp

using memoria::sql::Md5;

// ---- records

struct Record {
    int line{};
    std::vector<std::string> pre;      // the lines before it: conditions, comments
    std::string kind;                  // "statement", "query", "hash-threshold", "halt"
    bool expect_error{};
    std::string types;
    std::string sort{"nosort"};
    std::string label;
    std::string sql;
    std::vector<std::string> results;  // the lines after ----
    int threshold{};
    bool skip{};
};

std::vector<Record> read_records(std::istream& in)
{
    std::vector<Record> rs;
    std::vector<std::string> pre;
    std::string l;
    int n = 0;
    auto next = [&](std::string& x) {
        if (!std::getline(in, x)) return false;
        n++;
        if (!x.empty() && x.back() == '\r') x.pop_back();
        return true;
    };
    while (next(l)) {
        if (l.empty()) {
            continue;
        }
        if (l[0] == '#' || l.starts_with("skipif") || l.starts_with("onlyif")) {
            pre.push_back(l);
            continue;
        }
        Record r;
        r.line = n;
        r.pre = std::move(pre);
        pre.clear();
        std::istringstream ws(l);
        ws >> r.kind;
        for (const auto& p: r.pre) {
            std::istringstream ps(p);
            std::string w, db;
            ps >> w >> db;
            if (w == "skipif" && (db == "memoria" || db == "postgresql")) r.skip = true;
            if (w == "onlyif" && db != "memoria" && db != "postgresql") r.skip = true;
        }
        if (r.kind == "hash-threshold") {
            ws >> r.threshold;
            rs.push_back(std::move(r));
            continue;
        }
        if (r.kind == "halt") {
            rs.push_back(std::move(r));
            continue;
        }
        if (r.kind == "statement") {
            std::string w;
            ws >> w;
            r.expect_error = w == "error";
        }
        else if (r.kind == "query") {
            ws >> r.types;
            std::string w;
            if (ws >> w) r.sort = w;
            if (ws >> w) r.label = w;
        }
        else {
            continue;
        }
        bool results = false;
        while (next(l) && !l.empty()) {
            if (r.kind == "query" && l == "----") {
                results = true;
                continue;
            }
            if (results) {
                r.results.push_back(l);
            }
            else {
                r.sql += (r.sql.empty() ? "" : "\n") + l;
            }
        }
        rs.push_back(std::move(r));
    }
    return rs;
}

// A value of the PostgreSQL text, as sqllogictest formats its type letter.
std::string slt_value(const std::optional<std::string>& text, char type)
{
    if (!text) {
        return "NULL";
    }
    const std::string& s = *text;
    if (type == 'I') {
        if (s == "t") return "1";
        if (s == "f") return "0";
        char* end{};
        const long long i = std::strtoll(s.c_str(), &end, 10);
        if (*end == 0 && !s.empty()) return std::to_string(i);
        const double d = std::strtod(s.c_str(), &end);
        if (*end == 0 && !s.empty()) return std::to_string((long long)d);
        return "0";
    }
    if (type == 'R') {
        if (s == "t") return "1.000";
        if (s == "f") return "0.000";
        const double d = std::strtod(s.c_str(), nullptr);
        return std::format("{:.3f}", d);
    }
    if (s.empty()) return "(empty)";
    std::string r = s;
    for (auto& c: r) {
        if (c < ' ' || c > '~') c = '@';
    }
    return r;
}

// A query's outcome: the values in their record's order, or an error.
struct Outcome {
    bool error{};
    std::string message;
    size_t columns{};
    std::vector<std::vector<std::optional<std::string>>> rows;
};

std::vector<std::string> format_results(const Record& r, const Outcome& o, int threshold)
{
    std::vector<std::vector<std::string>> rows;
    for (const auto& row: o.rows) {
        std::vector<std::string> fr;
        for (size_t c = 0; c < row.size(); c++) {
            fr.push_back(slt_value(row[c], c < r.types.size() ? r.types[c] : 'T'));
        }
        rows.push_back(std::move(fr));
    }
    std::vector<std::string> values;
    if (r.sort == "rowsort") {
        std::sort(rows.begin(), rows.end());
    }
    for (auto& row: rows) {
        for (auto& v: row) values.push_back(std::move(v));
    }
    if (r.sort == "valuesort") {
        std::sort(values.begin(), values.end());
    }
    if (threshold > 0 && int(values.size()) > threshold) {
        Md5 md5;
        for (const auto& v: values) {
            md5.update(v.data(), v.size());
            md5.update("\n", 1);
        }
        return {std::format("{} values hashing to {}", values.size(), md5.hex())};
    }
    return values;
}

// ---- the engine

class Engine {
public:
    Engine(): db_(*sql::Database::open()) {}

    Outcome run(const std::string& text, bool query)
    {
        Outcome o;
        auto st = db_.prepare(text);
        // A simple query's statement: no values come with it.
        if (st) {
            if (auto r = st->require_no_params(); !r) st = std::unexpected(std::move(r.error()));
        }
        if (!st) {
            o.error = true;
            o.message = to_string(st.error());
            return o;
        }
        o.columns = st->column_count();
        while (true) {
            auto r = st->step();
            if (!r) {
                o.error = true;
                o.message = to_string(r.error());
                return o;
            }
            if (!*r) break;
            if (!query) continue;
            std::vector<std::optional<std::string>> row;
            for (size_t c = 0; c < st->column_count(); c++) row.push_back(sql::format(st->column(c)));
            o.rows.push_back(std::move(row));
        }
        return o;
    }

private:
    sql::Database db_;
};

#ifdef MEMORIA_SLT_WITH_LIBPQ
class Postgres {
public:
    explicit Postgres(const std::string& conninfo)
    {
        PGconn* admin = PQconnectdb((conninfo + " dbname=postgres").c_str());
        if (PQstatus(admin) != CONNECTION_OK) {
            std::cerr << "sqllogictest: " << PQerrorMessage(admin);
            std::exit(2);
        }
        PQclear(PQexec(admin, "DROP DATABASE IF EXISTS slt"));
        PQclear(PQexec(admin, "CREATE DATABASE slt"));
        PQfinish(admin);
        conn_ = PQconnectdb((conninfo + " dbname=slt").c_str());
        if (PQstatus(conn_) != CONNECTION_OK) {
            std::cerr << "sqllogictest: " << PQerrorMessage(conn_);
            std::exit(2);
        }
        PQclear(PQexec(conn_, "SET client_min_messages = error"));
    }
    ~Postgres() { PQfinish(conn_); }

    Outcome run(const std::string& text, bool)
    {
        Outcome o;
        PGresult* r = PQexec(conn_, text.c_str());
        const auto status = PQresultStatus(r);
        if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK) {
            o.error = true;
            o.message = PQresultErrorMessage(r);
            PQclear(r);
            return o;
        }
        o.columns = size_t(PQnfields(r));
        for (int i = 0; i < PQntuples(r); i++) {
            std::vector<std::optional<std::string>> row;
            for (int c = 0; c < PQnfields(r); c++) {
                if (PQgetisnull(r, i, c)) row.emplace_back();
                else row.emplace_back(PQgetvalue(r, i, c));
            }
            o.rows.push_back(std::move(row));
        }
        PQclear(r);
        return o;
    }

private:
    PGconn* conn_{};
};
#endif

void write_record(std::ostream& out, const Record& r, const std::vector<std::string>& results, bool error)
{
    for (const auto& p: r.pre) out << p << "\n";
    if (r.kind == "hash-threshold") {
        out << "hash-threshold " << r.threshold << "\n\n";
        return;
    }
    if (r.kind == "halt") {
        out << "halt\n\n";
        return;
    }
    if (r.kind == "statement" || error) {
        out << "statement " << (error ? "error" : "ok") << "\n" << r.sql << "\n\n";
        return;
    }
    out << "query " << r.types << " " << r.sort;
    if (!r.label.empty()) out << " " << r.label;
    out << "\n" << r.sql << "\n----\n";
    for (const auto& v: results) out << v << "\n";
    out << "\n";
}

template <typename DB>
int run_file(DB& db, const std::string& file, std::ostream* rewrite, bool verbose, int& total, int& failed, int& skipped)
{
    std::ifstream in(file);
    if (!in) {
        std::cerr << "sqllogictest: cannot read " << file << "\n";
        return 2;
    }
    auto records = read_records(in);
    // sqllogictest's results are made with a threshold of 8 unless a file sets one.
    int threshold = 8;
    for (const auto& r: records) {
        if (r.kind == "hash-threshold") {
            threshold = r.threshold;
            if (rewrite) write_record(*rewrite, r, {}, false);
            continue;
        }
        if (r.kind == "halt") {
            if (rewrite) write_record(*rewrite, r, {}, false);
            break;
        }
        if (r.skip) {
            skipped++;
            if (rewrite) write_record(*rewrite, r, r.results, r.expect_error);
            continue;
        }
        total++;
        const bool query = r.kind == "query";
        Outcome o = db.run(r.sql, query);
        if (rewrite) {
            write_record(*rewrite, r, o.error ? std::vector<std::string>{} : format_results(r, o, threshold), o.error);
            continue;
        }
        bool ok;
        std::string why;
        if (r.kind == "statement") {
            ok = o.error == r.expect_error;
            if (!ok) why = o.error ? "error: " + o.message : "expected an error";
        }
        else if (o.error) {
            ok = false;
            why = "error: " + o.message;
        }
        else if (o.columns != r.types.size()) {
            // The values are compared flattened: a result of another width
            // with as many values passed (M-R13).
            ok = false;
            why = std::format("{} columns, the record declares {} ({})", o.columns, r.types.size(), r.types);
        }
        else {
            auto got = format_results(r, o, threshold);
            ok = got == r.results;
            if (!ok) {
                why = "results differ: got";
                for (size_t i = 0; i < got.size() && i < 12; i++) why += " " + got[i];
                if (got.size() > 12) why += " ...";
                why += " | expected";
                for (size_t i = 0; i < r.results.size() && i < 12; i++) why += " " + r.results[i];
            }
        }
        if (!ok) {
            failed++;
            if (verbose) {
                std::cout << file << ":" << r.line << ": " << why << "\n    " << r.sql << "\n";
            }
        }
    }
    return 0;
}

}

int main(int argc, char** argv)
{
    std::vector<std::string> files;
    std::string pg, out;
    bool verbose = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "-v") verbose = true;
        else if (a == "--pg" && i + 1 < argc) pg = argv[++i];
        else if (a == "--write" && i + 1 < argc) out = argv[++i];
        else files.push_back(a);
    }
    if (files.empty()) {
        std::cerr << "usage: sqllogictest [-v] FILE... | --pg CONNINFO --write OUT FILE\n";
        return 2;
    }
    int total = 0, failed = 0, skipped = 0;
    if (!pg.empty()) {
#ifdef MEMORIA_SLT_WITH_LIBPQ
        if (out.empty() || files.size() != 1) {
            std::cerr << "sqllogictest: --pg takes one FILE and --write OUT\n";
            return 2;
        }
        Postgres db(pg);
        std::ofstream o(out);
        const int r = run_file(db, files[0], &o, verbose, total, failed, skipped);
        std::cout << std::format("{}: {} records from PostgreSQL, {} skipped\n", files[0], total, skipped);
        return r;
#else
        std::cerr << "sqllogictest: built without libpq\n";
        return 2;
#endif
    }
    for (const auto& f: files) {
        Engine db;
        int ft = 0, ff = 0, fs = 0;
        const int r = run_file(db, f, nullptr, verbose, ft, ff, fs);
        if (r) return r;
        std::cout << std::format("{}: {} records, {} failed, {} skipped\n", f, ft, ff, fs);
        total += ft;
        failed += ff;
        skipped += fs;
    }
    if (files.size() > 1) {
        std::cout << std::format("total: {} records, {} failed, {} skipped\n", total, failed, skipped);
    }
    return failed ? 1 : 0;
}
