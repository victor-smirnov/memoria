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

// tsvector and tsquery (docs/sql-fts-extensions-design.md, FTS1): the engine
// orders, groups and indexes them by keys (lib/pg_tsearch.cpp's vector_key,
// query_key); the law is that the keys' order is PostgreSQL's (tsvector_cmp,
// tsquery_cmp, the port's functions): <, = and a btree index agree with them,
// and GROUP BY's classes are cmp's.
//
// FTS2: the parser and the dictionaries (to_tsvector's family). The laws: a
// text matches its own plainto_tsquery and phraseto_tsquery under any
// configuration (when they have lexemes), and a thread's dictionaries (their
// state is the thread's, lib/pg_ts_cache.cpp) give what another thread's do.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <filesystem>
#include <format>
#include <unistd.h>
#include <functional>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

struct Gen {
    std::mt19937_64 rng;

    size_t pick(size_t n) { return size_t(rng() % n); }

    std::string lexeme()
    {
        const char* s[] = {"a", "b", "ab", "ba", "a b", "x"};
        return std::string("''") + s[pick(std::size(s))] + "''";
    }

    std::string vector()
    {
        std::string r;
        const size_t n = pick(4);
        for (size_t i = 0; i < n; i++) {
            r += (i ? " " : "") + lexeme();
            if (pick(3) == 0) continue;
            const size_t np = 1 + pick(3);
            for (size_t j = 0; j < np; j++) {
                r += (j ? "," : ":") + std::to_string(1 + pick(5));
                if (pick(2)) r += "ABCD"[pick(4)];
            }
        }
        return r;
    }

    std::string operand()
    {
        std::string r = lexeme();
        if (pick(3) == 0) {
            r += ":";
            if (pick(2)) r += "*";
            if (pick(2)) r += "AB"[pick(2)];
            if (pick(2)) r += "CD"[pick(2)];
        }
        return r;
    }

    std::string query(int depth)
    {
        if (depth == 0 || pick(3) == 0) return operand();
        switch (pick(5)) {
            case 0: return "!" + query(depth - 1);
            case 1: return "(" + query(depth - 1) + " & " + query(depth - 1) + ")";
            case 2: return "(" + query(depth - 1) + " | " + query(depth - 1) + ")";
            case 3: return "(" + query(depth - 1) + " <-> " + query(depth - 1) + ")";
            default: return "(" + query(depth - 1) + std::format(" <{}> ", pick(4)) + query(depth - 1) + ")";
        }
    }
};

std::vector<std::string> column(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) {
        FAIL(text + ": " + to_string(st.error()));
    }
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) {
            FAIL(text + ": " + to_string(more.error()));
        }
        if (!*more) break;
        r.push_back(format(st->column(0)).value_or("NULL"));
    }
    return r;
}

// The law over a table x(id, v) of the type `type`: the pairs whose `<` and
// `=` are not cmp's, the rows out of cmp's order by ORDER BY and by an index,
// and GROUP BY's classes against cmp's.
void check_law(Database& db, const std::string& type)
{
    const std::string cmp = type + "_cmp";
    CHECK(column(db, std::format("SELECT count(*) FROM x a, x b WHERE (a.v < b.v) <> ({}(a.v, b.v) < 0) "
                                 "OR (a.v = b.v) <> ({}(a.v, b.v) = 0) OR (a.v > b.v) <> ({}(a.v, b.v) > 0)",
                                 cmp, cmp, cmp)) == std::vector<std::string>{"0"});
    // ORDER BY's rows: each not after the next by cmp.
    const auto by_sort = column(db, std::format("SELECT count(*) FROM (SELECT v, lead(v) OVER (ORDER BY v, id) n FROM x) s "
                                                "WHERE n IS NOT NULL AND {}(v, n) > 0", cmp));
    CHECK(by_sort == std::vector<std::string>{"0"});
    // GROUP BY's classes: as many as cmp's (a row's class: the least id cmp-equal to it).
    const auto groups = column(db, "SELECT count(*) FROM (SELECT v FROM x GROUP BY v) g");
    const auto classes = column(db, std::format("SELECT count(*) FROM x a WHERE NOT EXISTS "
                                                "(SELECT 1 FROM x b WHERE b.id < a.id AND {}(a.v, b.v) = 0)", cmp));
    CHECK(groups == classes);
    // Not trivial: classes of several values, some of them of other texts (a
    // tsquery's weights and prefixes are not cmp's).
    CHECK(std::stoi(groups.at(0)) < 140);
    CHECK(std::stoi(groups.at(0)) > 20);
    // An index's order and its point reads.
    REQUIRE(db.exec("CREATE INDEX x_v ON x (v)"));
    const auto by_index = column(db, std::format("SELECT count(*) FROM x a WHERE (SELECT count(*) FROM x b WHERE b.v = a.v) "
                                                 "<> (SELECT count(*) FROM x b WHERE {}(a.v, b.v) = 0)", cmp));
    CHECK(by_index == std::vector<std::string>{"0"});
    const auto ranges = column(db, std::format("SELECT count(*) FROM x a WHERE (SELECT count(*) FROM x b WHERE b.v > a.v) "
                                               "<> (SELECT count(*) FROM x b WHERE {}(b.v, a.v) > 0)", cmp));
    CHECK(ranges == std::vector<std::string>{"0"});
    REQUIRE(db.exec("DROP INDEX x_v"));
}

}   // namespace

TEST_CASE("sql tsearch: tsvector's order is tsvector_cmp's", "[sql][tsearch]")
{
    auto db = Database::open();
    REQUIRE(db);
    Gen g{std::mt19937_64(5)};
    REQUIRE(db->exec("CREATE TABLE x (id int PRIMARY KEY, v tsvector)"));
    for (int i = 1; i <= 150; i++) {
        REQUIRE(db->exec(std::format("INSERT INTO x VALUES ({}, '{}')", i, g.vector())));
    }
    check_law(*db, "tsvector");
}

TEST_CASE("sql tsearch: tsquery's order is tsquery_cmp's", "[sql][tsearch]")
{
    auto db = Database::open();
    REQUIRE(db);
    Gen g{std::mt19937_64(7)};
    REQUIRE(db->exec("CREATE TABLE x (id int PRIMARY KEY, v tsquery)"));
    for (int i = 1; i <= 150; i++) {
        REQUIRE(db->exec(std::format("INSERT INTO x VALUES ({}, '{}')", i, g.query(3))));
    }
    check_law(*db, "tsquery");
}

namespace {

// Texts of words of several languages, stop words, numbers, hyphens, e-mail
// addresses and URLs.
std::string text_of(std::mt19937_64& rng)
{
    static const char* words[] = {"The", "running", "foxes", "jumped", "over", "lazy", "dogs", "and", "a", "of",
                                  "Häuser", "Straßen", "und", "die", "булки", "мягких", "и", "не", "chevaux", "les",
                                  "wi-fi", "state-of-the-art", "user@example.org", "http://example.com/a/b?x=1", "3.14", "-12",
                                  "v1.2.3", "/usr/bin/ls", "<b>", "&amp;", "Ёлка", "naïve", "42"};
    std::string r;
    const size_t n = 1 + rng() % 8;
    for (size_t i = 0; i < n; i++) r += std::string(i ? (rng() % 4 ? " " : ", ") : "") + words[rng() % std::size(words)];
    return r;
}

std::string sql_quoted(const std::string& s)
{
    std::string r = "'";
    for (char c: s) r += c == '\'' ? std::string("''") : std::string(1, c);
    return r + "'";
}

}   // namespace

TEST_CASE("sql tsearch: a text matches its own plainto_tsquery and phraseto_tsquery", "[sql][tsearch]")
{
    auto db = Database::open();
    REQUIRE(db);
    std::mt19937_64 rng(11);
    const char* configs[] = {"simple", "english", "russian", "german", "french", "hindi"};
    REQUIRE(db->exec("CREATE TABLE t (id int PRIMARY KEY, cfg text, body text)"));
    for (int i = 1; i <= 300; i++) {
        REQUIRE(db->exec(std::format("INSERT INTO t VALUES ({}, '{}', {})", i, configs[rng() % std::size(configs)], sql_quoted(text_of(rng)))));
    }
    // Not trivial: most texts give lexemes.
    CHECK(std::stoi(column(*db, "SELECT count(*) FROM t WHERE numnode(plainto_tsquery(cfg::regconfig, body)) > 0").at(0)) > 200);
    CHECK(column(*db, "SELECT count(*) FROM t WHERE numnode(plainto_tsquery(cfg::regconfig, body)) > 0 "
                      "AND NOT to_tsvector(cfg::regconfig, body) @@ plainto_tsquery(cfg::regconfig, body)")
          == std::vector<std::string>{"0"});
    CHECK(column(*db, "SELECT count(*) FROM t WHERE numnode(phraseto_tsquery(cfg::regconfig, body)) > 0 "
                      "AND NOT to_tsvector(cfg::regconfig, body) @@ phraseto_tsquery(cfg::regconfig, body)")
          == std::vector<std::string>{"0"});
    // The default configuration's (english) forms are the explicit ones'.
    CHECK(column(*db, "SELECT count(*) FROM t WHERE to_tsvector(body) <> to_tsvector('english', body) "
                      "OR (body @@ plainto_tsquery(body)) <> (to_tsvector('english', body) @@ plainto_tsquery('english', body))")
          == std::vector<std::string>{"0"});
    // A failed lookup leaves the dictionaries usable.
    CHECK(!db->exec("SELECT to_tsvector('nosuch', 'x')"));
    CHECK(column(*db, "SELECT to_tsvector('english', 'running foxes')") == std::vector<std::string>{"'fox':2 'run':1"});
}

TEST_CASE("sql tsearch: a thread's dictionaries give another thread's results", "[sql][tsearch]")
{
    const char* configs[] = {"english", "russian", "german", "simple"};
    std::mt19937_64 rng(13);
    std::vector<std::string> texts;
    for (int i = 0; i < 200; i++) texts.push_back(text_of(rng));
    auto run = [&](std::vector<std::string>& out) {
        auto db = Database::open();
        if (!db) return;
        for (size_t i = 0; i < texts.size(); i++) {
            auto st = db->prepare(std::format("SELECT to_tsvector('{}', {})::text", configs[i % std::size(configs)], sql_quoted(texts[i])));
            if (!st || !st->step()) return;
            out.push_back(format(st->column(0)).value_or("NULL"));
        }
    };
    std::vector<std::string> one;
    run(one);
    REQUIRE(one.size() == texts.size());
    std::vector<std::vector<std::string>> outs(4);
    std::vector<std::thread> threads;
    for (auto& o: outs) threads.emplace_back([&, p = &o] { run(*p); });
    for (auto& t: threads) t.join();
    for (const auto& o: outs) CHECK(o == one);
}

TEST_CASE("sql tsearch: ts_debug, ts_stat and tsvector_update_trigger agree with to_tsvector", "[sql][tsearch]")
{
    // FTS2b's laws: ts_debug's lexemes are to_tsvector's; ts_stat's (word,
    // ndoc, nentry) are the documents' lexemes counted; the trigger's tsvector
    // is to_tsvector of its columns joined by a blank (NULLs skipped), made
    // again by an UPDATE of a text column only.
    auto db = Database::open();
    REQUIRE(db);
    std::mt19937_64 rng(17);
    const char* configs[] = {"simple", "english", "russian", "german"};
    REQUIRE(db->exec("CREATE TABLE t (id int PRIMARY KEY, cfg text, a text, b varchar, n int, v tsvector, w tsvector)"));
    REQUIRE(db->exec("CREATE TRIGGER t_v BEFORE INSERT OR UPDATE ON t FOR EACH ROW "
                     "EXECUTE FUNCTION tsvector_update_trigger(v, 'pg_catalog.english', a, b)"));
    REQUIRE(db->exec("CREATE TRIGGER t_w BEFORE INSERT OR UPDATE ON t FOR EACH ROW "
                     "EXECUTE FUNCTION tsvector_update_trigger(w, 'pg_catalog.simple', b)"));
    for (int i = 1; i <= 200; i++) {
        const std::string a = rng() % 5 == 0 ? std::string("NULL") : sql_quoted(text_of(rng));
        const std::string b = rng() % 5 == 0 ? std::string("NULL") : sql_quoted(text_of(rng));
        REQUIRE(db->exec(std::format("INSERT INTO t (id, cfg, a, b, n) VALUES ({}, '{}', {}, {}, 0)", i, configs[rng() % std::size(configs)], a, b)));
    }
    const std::string joined = "coalesce(a, '') || ' ' || coalesce(b, '')";
    auto trigger_law = [&] {
        CHECK(column(*db, std::format("SELECT count(*) FROM t WHERE v IS DISTINCT FROM to_tsvector('english', {}) "
                                      "OR w IS DISTINCT FROM to_tsvector('simple', coalesce(b, ''))", joined))
              == std::vector<std::string>{"0"});
    };
    trigger_law();
    // An UPDATE of no text column keeps the tsvector (even one set by hand).
    REQUIRE(db->exec("UPDATE t SET v = 'kept', n = 1 WHERE id % 3 = 0"));
    CHECK(column(*db, "SELECT count(*) FROM t WHERE id % 3 = 0 AND v <> 'kept'") == std::vector<std::string>{"0"});
    REQUIRE(db->exec("UPDATE t SET a = upper(a), b = b WHERE id % 3 = 0"));
    trigger_law();

    CHECK(column(*db, std::format("SELECT count(*) FROM t WHERE array(SELECT DISTINCT unnest(lexemes) FROM ts_debug(cfg::regconfig, {}) "
                                  "ORDER BY 1) <> tsvector_to_array(to_tsvector(cfg::regconfig, {}))", joined, joined))
          == std::vector<std::string>{"0"});
    CHECK(std::stoi(column(*db, "SELECT count(*) FROM ts_stat('SELECT v FROM t')").at(0)) > 20);
    for (const char* weights: {"", ", 'a'", ", 'ABCD'"}) {
        const std::string counted = std::string(*weights ? "SELECT lexeme, count(*)::int, sum(array_length(positions, 1))::int "
                                                           "FROM t, unnest(setweight(v, 'A')) GROUP BY lexeme"
                                                         : "SELECT lexeme, count(*)::int, sum(coalesce(array_length(positions, 1), 1))::int "
                                                           "FROM t, unnest(v) GROUP BY lexeme");
        const std::string source = *weights ? "SELECT setweight(v, ''A'') FROM t" : "SELECT v FROM t";
        const std::string stat = std::format("SELECT word, ndoc, nentry FROM ts_stat('{}'{})", source, weights);
        CHECK(column(*db, std::format("SELECT count(*) FROM (({} EXCEPT {}) UNION ALL ({} EXCEPT {})) d", stat, counted, counted, stat))
              == std::vector<std::string>{"0"});
    }
}

TEST_CASE("sql tsearch: a GIN index of tsvector finds the rows a scan finds", "[sql][tsearch][gin]")
{
    // FTS4's law: col @@ q read by tsvector_ops (gin, gist built as it) and by
    // an index on to_tsvector(cfg, body) gives the scan's rows, for queries of
    // and, or, not, phrases, prefixes and weights; writes keep the indexes.
    auto db = Database::open();
    REQUIRE(db);
    std::mt19937_64 rng(23);
    static const char* lexemes[] = {"fox", "dog", "frog", "cat", "run", "jump", "red", "blue", "item", "1", "12", "123", "1234", "ab", "abc", "abd"};
    auto lexeme = [&] { return std::string(lexemes[rng() % std::size(lexemes)]); };
    REQUIRE(db->exec("CREATE TABLE t (id int PRIMARY KEY, body text, v tsvector)"));
    REQUIRE(db->exec("CREATE INDEX t_v ON t USING gin (v)"));
    REQUIRE(db->exec("CREATE INDEX t_body ON t USING gin (to_tsvector('simple', body))"));
    auto doc = [&] {
        std::string s;
        const size_t n = rng() % 7;
        for (size_t i = 0; i < n; i++) s += (i ? " " : "") + lexeme();
        return s;
    };
    for (int i = 1; i <= 400; i++) {
        const std::string d = doc();
        REQUIRE(db->exec(std::format("INSERT INTO t VALUES ({}, '{}', setweight(to_tsvector('simple', '{}'), '{}'))", i, d, d, "ABCD"[rng() % 4])));
    }
    // A query's text: operands (a prefix, a weight sometimes) under &, |, !, <->.
    std::function<std::string(int)> query = [&](int depth) -> std::string {
        if (depth == 0 || rng() % 3 == 0) {
            std::string o = lexeme();
            if (rng() % 4 == 0) o += ":*";
            else if (rng() % 6 == 0) o += ":A";
            return o;
        }
        switch (rng() % 4) {
            case 0: return "(" + query(depth - 1) + " & " + query(depth - 1) + ")";
            case 1: return "(" + query(depth - 1) + " | " + query(depth - 1) + ")";
            case 2: return "!" + query(depth - 1);
            default: return "(" + query(depth - 1) + " <-> " + query(depth - 1) + ")";
        }
    };
    auto check_all = [&](int n) {
        for (int k = 0; k < n; k++) {
            const std::string q = query(3);
            INFO(q);
            const auto by_index = column(*db, std::format("SELECT count(*) FROM t WHERE v @@ '{}'", q));
            const auto by_scan = column(*db, std::format("SELECT count(*) FROM t WHERE (v || '') @@ '{}'", q));
            CHECK(by_index == by_scan);
            const auto by_expr = column(*db, std::format("SELECT count(*) FROM t WHERE to_tsvector('simple', body) @@ '{}'", q));
            const auto by_expr_scan = column(*db, std::format("SELECT count(*) FROM t WHERE to_tsvector('simple', body || '') @@ '{}'", q));
            CHECK(by_expr == by_expr_scan);
        }
    };
    // The indexes are read (not the scan).
    auto plan = [&](const std::string& sql) {
        std::string r;
        for (const auto& l: column(*db, "EXPLAIN " + sql)) r += l + "\n";
        return r;
    };
    CHECK(plan("SELECT * FROM t WHERE v @@ 'fox'").find("gin t_v") != std::string::npos);
    CHECK(plan("SELECT * FROM t WHERE to_tsvector('simple', body) @@ 'fox'").find("gin t_body") != std::string::npos);
    CHECK(plan("SELECT * FROM t WHERE (v || '') @@ 'fox'").find("gin") == std::string::npos);
    check_all(150);
    // Writes: updates of either column, deletes, inserts.
    for (int i = 0; i < 100; i++) {
        const int id = 1 + int(rng() % 400);
        const std::string d = doc();
        switch (rng() % 3) {
            case 0: REQUIRE(db->exec(std::format("UPDATE t SET body = '{}', v = to_tsvector('simple', '{}') WHERE id = {}", d, d, id))); break;
            case 1: REQUIRE(db->exec(std::format("DELETE FROM t WHERE id = {}", id))); break;
            default: REQUIRE(db->exec(std::format("INSERT INTO t VALUES ({}, '{}', to_tsvector('simple', '{}'))", 1000 + i, d, d))); break;
        }
    }
    check_all(100);
    // GiST: the same index.
    REQUIRE(db->exec("DROP INDEX t_v"));
    REQUIRE(db->exec("CREATE INDEX t_g ON t USING gist (v tsvector_ops (siglen = 8))"));
    CHECK(plan("SELECT * FROM t WHERE v @@ 'fox'").find("gin t_g") != std::string::npos);
    check_all(50);
}

TEST_CASE("sql tsearch: a configuration parses as its definition says, whatever its history", "[sql][tsearch][fts3]")
{
    // FTS3's law: after any sequence of ALTER ... MAPPING and ALTER DICTIONARY,
    // a configuration's to_tsvector is that of one made at once with its
    // final map (pg_ts_config_map's rows) over dictionaries of its final
    // options: the cache keeps no definition the catalog no longer has.
    auto db = Database::open();
    REQUIRE(db);
    std::mt19937_64 rng(31);
    REQUIRE(db->exec("CREATE TEXT SEARCH DICTIONARY d_stop (TEMPLATE = simple, stopwords = english)"));
    REQUIRE(db->exec("CREATE TEXT SEARCH DICTIONARY d_ru (TEMPLATE = snowball, language = russian)"));
    REQUIRE(db->exec("CREATE TEXT SEARCH CONFIGURATION c (COPY = simple)"));
    static const char* dicts[] = {"simple", "english_stem", "d_stop", "d_ru", "german_stem"};
    static const char* tokens[] = {"asciiword", "word", "int", "uint", "email", "hword", "hword_part", "numword"};
    auto pick = [&](auto& arr) { return std::string(arr[rng() % std::size(arr)]); };
    for (int step = 0; step < 60; step++) {
        const std::string tok = pick(tokens);
        std::string with = pick(dicts);
        if (rng() % 2) with += ", " + pick(dicts);
        switch (rng() % 5) {
            case 0: (void)db->exec(std::format("ALTER TEXT SEARCH CONFIGURATION c ADD MAPPING FOR {} WITH {}", tok, with)); break;
            case 1: REQUIRE(db->exec(std::format("ALTER TEXT SEARCH CONFIGURATION c ALTER MAPPING FOR {} WITH {}", tok, with))); break;
            case 2: REQUIRE(db->exec(std::format("ALTER TEXT SEARCH CONFIGURATION c DROP MAPPING IF EXISTS FOR {}", tok))); break;
            case 3: REQUIRE(db->exec(std::format("ALTER TEXT SEARCH CONFIGURATION c ALTER MAPPING REPLACE {} WITH {}", pick(dicts), pick(dicts)))); break;
            default: REQUIRE(db->exec(std::format("ALTER TEXT SEARCH DICTIONARY d_stop (accept = {}, stopwords = {})", rng() % 2 ? "true" : "false",
                                                  rng() % 2 ? "english" : "russian")));
        }
        // A configuration made at once from c's rows.
        const auto rows = column(*db, "SELECT t.alias || ':' || string_agg(m.mapdict::regdictionary::text, ', ' ORDER BY m.mapseqno) "
                                      "FROM pg_ts_config_map m JOIN ts_token_type('default') t ON t.tokid = m.maptokentype "
                                      "WHERE m.mapcfg = 'c'::regconfig GROUP BY t.alias");
        REQUIRE(db->exec("DROP TEXT SEARCH CONFIGURATION IF EXISTS f"));
        REQUIRE(db->exec("CREATE TEXT SEARCH CONFIGURATION f (PARSER = default)"));
        for (const auto& r: rows) {
            const auto colon = r.find(':');
            REQUIRE(db->exec(std::format("ALTER TEXT SEARCH CONFIGURATION f ADD MAPPING FOR {} WITH {}", r.substr(0, colon), r.substr(colon + 1))));
        }
        for (int k = 0; k < 5; k++) {
            const std::string t = sql_quoted(text_of(rng));
            INFO(t);
            CHECK(column(*db, std::format("SELECT to_tsvector('c', {})", t)) == column(*db, std::format("SELECT to_tsvector('f', {})", t)));
        }
    }
}

TEST_CASE("sql tsearch: two databases' objects of one OID on one thread", "[sql][tsearch][fts3]")
{
    // The port's cache is keyed by definitions, not OIDs: two databases' first
    // objects share an OID; each parses by its own.
    auto a = Database::open();
    auto b = Database::open();
    REQUIRE(a);
    REQUIRE(b);
    REQUIRE(a->exec("CREATE TEXT SEARCH DICTIONARY d (TEMPLATE = simple, stopwords = english)"));
    REQUIRE(b->exec("CREATE TEXT SEARCH DICTIONARY d (TEMPLATE = snowball, language = english)"));
    REQUIRE(a->exec("CREATE TEXT SEARCH CONFIGURATION c (PARSER = default)"));
    REQUIRE(b->exec("CREATE TEXT SEARCH CONFIGURATION c (PARSER = default)"));
    REQUIRE(a->exec("ALTER TEXT SEARCH CONFIGURATION c ADD MAPPING FOR asciiword WITH d"));
    REQUIRE(b->exec("ALTER TEXT SEARCH CONFIGURATION c ADD MAPPING FOR asciiword WITH d"));
    CHECK(column(*a, "SELECT 'd'::regdictionary::oid") == column(*b, "SELECT 'd'::regdictionary::oid"));
    for (int i = 0; i < 4; i++) {
        CHECK(column(*a, "SELECT to_tsvector('c', 'The running foxes')") == std::vector<std::string>{"'foxes':3 'running':2"});
        CHECK(column(*b, "SELECT to_tsvector('c', 'The running foxes')") == std::vector<std::string>{"'fox':3 'run':2 'the':1"});
        CHECK(column(*a, "SELECT ts_lexize('d', 'Foxes')") == std::vector<std::string>{"{foxes}"});
        CHECK(column(*b, "SELECT ts_lexize('d', 'Foxes')") == std::vector<std::string>{"{fox}"});
    }
    // A change in one is not the other's.
    REQUIRE(a->exec("ALTER TEXT SEARCH DICTIONARY d (stopwords)"));
    CHECK(column(*a, "SELECT to_tsvector('c', 'The running foxes')") == std::vector<std::string>{"'foxes':3 'running':2 'the':1"});
    CHECK(column(*b, "SELECT to_tsvector('c', 'The running foxes')") == std::vector<std::string>{"'fox':3 'run':2 'the':1"});
}

TEST_CASE("sql tsearch: a dictionary's files from --tsearch-data before the built-in ones", "[sql][tsearch][fts3]")
{
    // FTS3b: Database::set_tsearch_data's directory is searched first; a name
    // it does not have is a built-in file's (PostgreSQL's samples).
    const char* tmp = std::getenv("TMPDIR");
    const auto dir = std::filesystem::path(tmp ? tmp : "/tmp") / std::format("tsdata-{}", ::getpid());
    std::filesystem::create_directories(dir);
    auto put = [&](const char* name, const char* text) {
        std::FILE* f = std::fopen((dir / name).c_str(), "w");
        REQUIRE(f);
        std::fputs(text, f);
        std::fclose(f);
    };
    put("synonym_sample.syn", "memoria\tmem\nboost hana\n");
    put("mine.syn", "colour color\n");
    put("mine.stop", "and\nor\n");
    Database::set_tsearch_data(dir.string());
    struct Reset {
        std::filesystem::path dir;
        ~Reset()
        {
            Database::set_tsearch_data({});
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } reset{dir};
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TEXT SEARCH DICTIONARY s1 (TEMPLATE = synonym, SYNONYMS = synonym_sample)"));
    REQUIRE(db->exec("CREATE TEXT SEARCH DICTIONARY s2 (TEMPLATE = synonym, SYNONYMS = mine)"));
    REQUIRE(db->exec("CREATE TEXT SEARCH DICTIONARY st (TEMPLATE = simple, STOPWORDS = mine)"));
    REQUIRE(db->exec("CREATE TEXT SEARCH DICTIONARY isp (TEMPLATE = ispell, DictFile = ispell_sample, AffFile = ispell_sample)"));
    CHECK(column(*db, "SELECT ts_lexize('s1', 'Memoria')") == std::vector<std::string>{"{mem}"});
    CHECK(column(*db, "SELECT ts_lexize('s1', 'postgres') IS NULL") == std::vector<std::string>{"t"});   // the built-in sample's word
    CHECK(column(*db, "SELECT ts_lexize('s2', 'colour')") == std::vector<std::string>{"{color}"});
    CHECK(column(*db, "SELECT ts_lexize('st', 'or')") == std::vector<std::string>{"{}"});
    CHECK(column(*db, "SELECT ts_lexize('st', 'the')") == std::vector<std::string>{"{the}"});
    CHECK(column(*db, "SELECT ts_lexize('isp', 'skies')") == std::vector<std::string>{"{sky}"});   // a built-in file
    // A name of a file of neither: PostgreSQL's error.
    auto r = db->exec("CREATE TEXT SEARCH DICTIONARY s3 (TEMPLATE = synonym, SYNONYMS = none_such)");
    REQUIRE(!r);
    CHECK(sqlstate(r.error()) == "F0000");   // ERRCODE_CONFIG_FILE_ERROR, PostgreSQL's
}

TEST_CASE("sql tsearch: a thesaurus parses by its subdictionary's current definition", "[sql][tsearch][fts3]")
{
    // FTS3b's law: a thesaurus's entry is made again when its subdictionary's
    // definition is another (PostgreSQL's invalidation of pg_ts_dict re-runs
    // thesaurus_init: the thesaurus file compiled by the subdictionary as it
    // is, the name looked up again). Through random ALTERs, DROPs and
    // CREATEs of the subdictionary, a thesaurus's to_tsvector is that of a
    // thesaurus made afresh over the same subdictionary, or 42704 while there
    // is none.
    auto db = Database::open();
    REQUIRE(db);
    std::mt19937_64 rng(77);
    static const char* defs[] = {"TEMPLATE = snowball, language = english", "TEMPLATE = snowball, language = english, stopwords = english",
                                 "TEMPLATE = simple", "TEMPLATE = simple, stopwords = english", "TEMPLATE = snowball, language = german"};
    REQUIRE(db->exec(std::format("CREATE TEXT SEARCH DICTIONARY sub ({})", defs[0])));
    REQUIRE(db->exec("CREATE TEXT SEARCH DICTIONARY th (TEMPLATE = thesaurus, DictFile = thesaurus_sample, Dictionary = sub)"));
    REQUIRE(db->exec("CREATE TEXT SEARCH CONFIGURATION c (COPY = english)"));
    REQUIRE(db->exec("ALTER TEXT SEARCH CONFIGURATION c ALTER MAPPING FOR asciiword, asciihword, hword_asciipart WITH th, english_stem"));
    static const char* words[] = {"one", "two", "three", "postgres", "supernovae", "stars", "new", "the", "booking", "tickets", "sn"};
    bool exists = true;
    for (int step = 0; step < 40; step++) {
        switch (rng() % 4) {
            case 0:
                if (exists) REQUIRE(db->exec(std::format("DROP TEXT SEARCH DICTIONARY sub")));
                exists = false;
                break;
            case 1:
                if (!exists) REQUIRE(db->exec(std::format("CREATE TEXT SEARCH DICTIONARY sub ({})", defs[rng() % std::size(defs)])));
                exists = true;
                break;
            default:
                if (exists) {
                    const std::string d = defs[rng() % 2];
                    if (d.find("stopwords") != std::string::npos) REQUIRE(db->exec("ALTER TEXT SEARCH DICTIONARY sub (stopwords = english)"));
                    else REQUIRE(db->exec("ALTER TEXT SEARCH DICTIONARY sub (stopwords)"));
                }
        }
        std::string text;
        for (int k = 0, n = 1 + int(rng() % 8); k < n; k++) text += std::string(k ? " " : "") + words[rng() % std::size(words)];
        INFO(step << ": " << text);
        if (!exists) {
            auto r = db->exec(std::format("SELECT to_tsvector('c', '{}')", text));
            REQUIRE(!r);
            CHECK(sqlstate(r.error()) == "42704");
            continue;
        }
        REQUIRE(db->exec("DROP TEXT SEARCH CONFIGURATION IF EXISTS f"));
        REQUIRE(db->exec("DROP TEXT SEARCH DICTIONARY IF EXISTS fresh"));
        REQUIRE(db->exec("CREATE TEXT SEARCH DICTIONARY fresh (TEMPLATE = thesaurus, DictFile = thesaurus_sample, Dictionary = sub)"));
        REQUIRE(db->exec("CREATE TEXT SEARCH CONFIGURATION f (COPY = english)"));
        REQUIRE(db->exec("ALTER TEXT SEARCH CONFIGURATION f ALTER MAPPING FOR asciiword, asciihword, hword_asciipart WITH fresh, english_stem"));
        CHECK(column(*db, std::format("SELECT to_tsvector('c', '{}')", text)) == column(*db, std::format("SELECT to_tsvector('f', '{}')", text)));
    }
}

TEST_CASE("sql tsearch: tsvector indexes find a scan's rows across reopens of each store", "[sql][tsearch][gin][n-r4]")
{
    // N-R4 (docs/extensions-partitions-review.md): FTS4's law on the file
    // stores, the database closed and opened again between the checks (the
    // indexes and their expressions read back), with writes in between,
    // committed and rolled back.
    for (auto kind: {StoreKind::oltp, StoreKind::swmr}) {
        CAPTURE(int(kind));
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-nr4-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937_64 rng(31 + int(kind));
        static const char* lexemes[] = {"fox", "dog", "frog", "cat", "run", "jump", "red", "ab", "abc", "abd"};
        auto lexeme = [&] { return std::string(lexemes[rng() % std::size(lexemes)]); };
        auto doc = [&] {
            std::string s;
            const size_t n = rng() % 6;
            for (size_t i = 0; i < n; i++) s += (i ? " " : "") + lexeme();
            return s;
        };
        std::function<std::string(int)> query = [&](int depth) -> std::string {
            if (depth == 0 || rng() % 3 == 0) return lexeme() + (rng() % 4 == 0 ? ":*" : rng() % 6 == 0 ? ":A" : "");
            switch (rng() % 4) {
                case 0: return "(" + query(depth - 1) + " & " + query(depth - 1) + ")";
                case 1: return "(" + query(depth - 1) + " | " + query(depth - 1) + ")";
                case 2: return "!" + query(depth - 1);
                default: return "(" + query(depth - 1) + " <-> " + query(depth - 1) + ")";
            }
        };
        std::optional<Database> db;
        auto open = [&] {
            db.reset();
            auto o = Database::open(path.string(), kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        open();
        REQUIRE(db->exec("CREATE TABLE t (id int PRIMARY KEY, body text, v tsvector)"));
        REQUIRE(db->exec("CREATE INDEX t_v ON t USING gin (v)"));
        REQUIRE(db->exec("CREATE INDEX t_g ON t USING gist (v tsvector_ops (siglen = 16))"));
        REQUIRE(db->exec("CREATE INDEX t_body ON t USING gin (to_tsvector('english', body))"));
        int next = 1;
        auto write = [&](int n) {
            for (int i = 0; i < n; i++) {
                const std::string d = doc();
                switch (rng() % 3) {
                    case 0: REQUIRE(db->exec(std::format("UPDATE t SET body = '{}', v = setweight(to_tsvector('simple', '{}'), 'B') WHERE id = {}", d, d, 1 + int(rng() % std::max(1, next))))); break;
                    case 1: REQUIRE(db->exec(std::format("DELETE FROM t WHERE id = {}", 1 + int(rng() % std::max(1, next))))); break;
                    default:
                        REQUIRE(db->exec(std::format("INSERT INTO t VALUES ({}, '{}', setweight(to_tsvector('simple', '{}'), '{}'))", next, d, d, "ABCD"[rng() % 4])));
                        next++;
                }
            }
        };
        auto check_all = [&](int n) {
            for (int k = 0; k < n; k++) {
                const std::string q = query(3);
                INFO(q);
                CHECK(column(*db, std::format("SELECT count(*) FROM t WHERE v @@ '{}'", q))
                      == column(*db, std::format("SELECT count(*) FROM t WHERE (v || '') @@ '{}'", q)));
                CHECK(column(*db, std::format("SELECT count(*) FROM t WHERE to_tsvector('english', body) @@ '{}'", q))
                      == column(*db, std::format("SELECT count(*) FROM t WHERE to_tsvector('english', body || '') @@ '{}'", q)));
            }
        };
        write(300);
        for (int round = 0; round < 4; round++) {
            open();
            check_all(40);
            REQUIRE(db->exec("BEGIN"));
            write(30);
            REQUIRE(db->exec("ROLLBACK"));
            write(60);
            check_all(20);
        }
        db.reset();
        std::filesystem::remove(path, ec);
    }
}
