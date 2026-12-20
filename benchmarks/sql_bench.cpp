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

// The SQL engine's queries over intermediates (docs/sql-engine-design.md, 6.3):
// scans, a hash join, grouping, a sort, DISTINCT, a set operation, recursion,
// IN of a subquery, and a result of n rows stepped through.
//
//   sql_bench [n] [query]
//
// Tables: a(id int PRIMARY KEY, g int, v float8, s text) and b(id int PRIMARY
// KEY, w int), n rows each (g = id % 100, w = id % 7, s = 'row' || id); c(k int),
// 1000 rows (k = 1, 101, ...); d(id int PRIMARY KEY, g int), indexed by g, filled
// by `insert` (its runs after the first fail on the key: run it alone); k, a's
// columns without keys, filled by `copy-from*` (a's rows as COPY's text or binary,
// made before q_run, given in 64 KiB chunks) and by `insert-select` (the same rows
// by INSERT ... SELECT: the cost COPY is held to); `copy-to*` write a's rows to a
// counting sink, beside `select-all` stepping them (docs/sql-copy-design.md, C5). With
// `query`, that query once, inside `q_run` (callgrind --toggle-collect=*q_run*;
// perf stat's counters, with MEMORIA_PERF_CTL and MEMORIA_PERF_ACK set, enabled
// around it only: perf stat --delay=-1 --control fifo:CTL,ACK, scripts/perf-probe.sh);
// without, every query: the best of 5 runs, in ns per row of a.

#include <memoria/sql/database.hpp>
#include <memoria/sql/json.hpp>

#include <fmt/format.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

const std::vector<std::pair<std::string, std::string>> queries = {
    {"scan", "SELECT count(*) FROM a"},
    // A whole table's rows read (count(*) of one is its containers' sizes: "scan").
    {"scan-rows", "SELECT count(g) FROM a"},
    {"filter", "SELECT count(*) FROM a WHERE s LIKE 'row9%'"},
    // `~` (docs/sql-regex-design.md, R4): a literal prefix, a class, an alternation.
    {"regex-prefix", "SELECT count(*) FROM a WHERE s ~ '^row9'"},
    {"regex-class", "SELECT count(*) FROM a WHERE s ~ '[0-9]{3}7$'"},
    {"regex-alt", "SELECT count(*) FROM a WHERE s ~ 'row(12|345|9999)'"},
    {"join", "SELECT count(*) FROM a JOIN b ON a.id = b.id WHERE b.w = 3"},
    {"group", "SELECT g, count(*), sum(v), max(s) FROM a GROUP BY g"},
    // H-R6: window aggregates: a sliding frame re-summed, a running one, RANGE's
    // offsets, an exclusion.
    {"window-rows", "SELECT sum(x) FROM (SELECT sum(v) OVER (PARTITION BY g ORDER BY id ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) x FROM a) t"},
    {"window-running", "SELECT sum(x) FROM (SELECT sum(v) OVER (ORDER BY id) x FROM a) t"},
    {"window-range", "SELECT sum(x) FROM (SELECT count(*) OVER (ORDER BY id RANGE BETWEEN 2 PRECEDING AND 2 FOLLOWING EXCLUDE CURRENT ROW) x FROM a) t"},
    {"sort", "SELECT id FROM a ORDER BY s DESC LIMIT 10"},
    {"distinct", "SELECT count(*) FROM (SELECT DISTINCT substr(s, 1, 6) FROM a) t"},
    {"except", "SELECT count(*) FROM (SELECT g FROM a EXCEPT ALL SELECT w FROM b) t"},
    {"recursive", "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 100000) SELECT count(*) FROM r"},
    {"in", "SELECT count(*) FROM a WHERE id IN (SELECT id FROM b WHERE w = 1)"},
    // H-R10: an IN list's comparisons; a DISTINCT aggregate's sorted duplicates.
    {"in-list", "SELECT count(*) FROM a WHERE g + 0 IN (1, 3, 5, 7)"},
    {"agg-distinct", "SELECT g, cardinality(array_agg(DISTINCT v)) FROM a GROUP BY g"},
    {"rows", "SELECT id, s FROM a"},
    // numeric's short form (docs/sql-numeric-design.md, N6): casts, a product,
    // sums and an average (a division) per group, a comparison.
    {"numeric", "SELECT g, sum(id::numeric * 1.5), avg(id::numeric) FROM a WHERE id::numeric > 10.5 GROUP BY g"},
    // Reads by an index (12.1, C5), beside the same query planned without it
    // (`+ 0` hides the column): the plan before.
    {"point", "SELECT s FROM a WHERE id = 54321"},
    {"point-scan", "SELECT s FROM a WHERE id + 0 = 54321"},
    {"range", "SELECT count(*) FROM a WHERE id BETWEEN 50000 AND 50999"},
    {"range-scan", "SELECT count(*) FROM a WHERE id + 0 BETWEEN 50000 AND 50999"},
    {"ixjoin", "SELECT count(*) FROM c JOIN a ON a.id = c.k"},
    {"ixjoin-hash", "SELECT count(*) FROM c JOIN a ON a.id + 0 = c.k"},
    // Index maintenance (C14): n rows into a table with a primary key and an index.
    {"ixrange", "SELECT count(*) FROM c JOIN a ON a.id BETWEEN c.k AND c.k + 9"},
    {"ixrange-scan", "SELECT count(*) FROM c JOIN a ON a.id + 0 BETWEEN c.k AND c.k + 9"},
    {"ixleft", "SELECT count(a.id) FROM c LEFT JOIN a ON a.id BETWEEN c.k AND c.k + 9"},
    {"ixleft-scan", "SELECT count(a.id) FROM c LEFT JOIN a ON a.id + 0 BETWEEN c.k AND c.k + 9"},
    {"insert", "INSERT INTO d SELECT id, g FROM a"},
    // P1a (docs/sql-fts-extensions-design.md): an UPDATE of every other row of
    // a, the same through a view; n rows into d through a view of CHECK OPTION.
    {"update", "UPDATE a SET g = g + 1 WHERE id % 2 = 0"},
    {"view-update", "UPDATE av SET gg = gg + 1 WHERE k % 2 = 0"},
    {"view-insert", "INSERT INTO dv (k, gg) SELECT id, g FROM a"},
    // P1b (docs/sql-fts-extensions-design.md): n rows into a table of no index
    // (plain-insert) and into partitioned ones of four partitions, by RANGE (id),
    // by HASH (id), by LIST (g % 4) then RANGE (id); a leaf's scan (its query's
    // partition_member a row) against the root's.
    {"plain-insert", "INSERT INTO pn SELECT id, g FROM a"},
    {"part-range-insert", "INSERT INTO pr SELECT id, g FROM a"},
    {"part-hash-insert", "INSERT INTO ph SELECT id, g FROM a"},
    {"part-nested-insert", "INSERT INTO pl SELECT id, g FROM a"},
    {"part-root-scan", "SELECT count(*) FROM px"},
    {"part-leaf-scan", "SELECT count(*) FROM px1"},
    {"part-root-rows", "SELECT count(id) FROM px"},
    // E2: px's rows of g = 2 (one leaf of two: 3 % of the rows), a row by the
    // leaves' index on id, a nested loop into px by it (c's 1000 rows).
    {"part-prune", "SELECT count(id) FROM px WHERE g = 2"},
    {"part-point", "SELECT g FROM px WHERE id = 77777"},
    {"part-join", "SELECT count(*) FROM c JOIN px ON px.id = c.k"},
    // E3: px's DEFAULT (97 % of the rows) detached; attached again (its rows
    // checked against the DEFAULT's constraint, not copied: detached before q_run).
    {"part-detach", "ALTER TABLE px DETACH PARTITION pxd"},
    {"part-attach", "ALTER TABLE px ATTACH PARTITION pxd DEFAULT"},
    // E4: po as pr (RANGE (id) of four), its leaves tables of the columns in
    // the other order attached: an INSERT's rows and a read of them converted.
    {"part-order-insert", "INSERT INTO po SELECT id, g FROM a"},
    {"part-order-rows", "SELECT count(id) FROM po"},
    // P1c2b: pk as pr, its PRIMARY KEY (id) (each leaf's attached to it): an
    // INSERT's rows checked by their leaves' keys.
    {"part-key-insert", "INSERT INTO pk SELECT id, g FROM a"},
    // P1c3: pt as pr, a BEFORE and an AFTER ROW trigger of PL/pgSQL on it (its
    // leaves' clones fire); tn a table of the same triggers.
    {"part-trig-insert", "INSERT INTO pt SELECT id, g FROM a"},
    {"plain-trig-insert", "INSERT INTO tn SELECT id, g FROM a"},
    // P1c4: pf as pr, a foreign key (g) to kp (id) (each leaf's clone checks
    // its rows); tf a table of the same key; tq's (g) references the
    // partitioned kq (id) (a key looked up in its leaf).
    {"part-fk-insert", "INSERT INTO pf SELECT id, id FROM a"},
    {"plain-fk-insert", "INSERT INTO tf SELECT id, id FROM a"},
    {"part-fkpk-insert", "INSERT INTO tq SELECT id, id FROM a"},
    {"part-fkpk-one", "INSERT INTO tq VALUES (7, 7)"},   // (one key: the leaf's lookup, not kq read)
    // GIN (docs/sql-gin-design.md, G5): e(id, j jsonb) indexed by gin (j); the reads
    // beside the scan (`|| '{}'` hides the column); n rows into f (gin) and into h (none).
    {"gin-contains", "SELECT count(*) FROM e WHERE j @> '{\"k\": 7}'"},
    {"gin-contains-scan", "SELECT count(*) FROM e WHERE j || '{}' @> '{\"k\": 7}'"},
    {"gin-path", "SELECT count(*) FROM e WHERE j @@ '$.k == 7'"},
    {"gin-path-scan", "SELECT count(*) FROM e WHERE j || '{}' @@ '$.k == 7'"},
    {"gin-insert", "INSERT INTO f SELECT id, j FROM e"},
    // pg_trgm (docs/sql-fts-extensions-design.md, R2): similarity and ILIKE by the
    // trigram index and by a scan (the column hidden from it), an insert's cost.
    // tw's words differ (md5's): a query's trigrams few rows share; tg's every
    // row shares "item" (the bound passes every row: the index's worst case).
    {"trgm-sim", "SELECT count(*) FROM tw WHERE s % '827cbc 6dafe7'"},
    {"trgm-sim-scan", "SELECT count(*) FROM tw WHERE (s || '') % '827cbc 6dafe7'"},
    {"trgm-sim-common", "SELECT count(*) FROM tg WHERE s % 'item 12345 blue'"},
    {"trgm-sim-common-scan", "SELECT count(*) FROM tg WHERE (s || '') % 'item 12345 blue'"},
    {"trgm-ilike", "SELECT count(*) FROM tg WHERE s ILIKE '%M 1234%'"},
    {"trgm-ilike-scan", "SELECT count(*) FROM tg WHERE (s || '') ILIKE '%M 1234%'"},
    // R2b: a regular expression by the index (its trigram graph) and by a scan.
    {"trgm-regex", "SELECT count(*) FROM tg WHERE s ~ 'm 1234[0-9] (red|blue)'"},
    {"trgm-regex-scan", "SELECT count(*) FROM tg WHERE (s || '') ~ 'm 1234[0-9] (red|blue)'"},
    {"trgm-insert", "INSERT INTO tgi SELECT id, s FROM tg"},
    {"trgm-noindex-insert", "INSERT INTO tgn SELECT id, s FROM tg"},
    // FTS1 (docs/sql-fts-extensions-design.md): @@ by the ported code over a
    // table's tsvectors, their order (vector_key), their input.
    {"ts-match", "SELECT count(*) FROM tv WHERE v @@ 'item & (blue | red) & !1234'"},
    {"ts-phrase", "SELECT count(*) FROM tv WHERE v @@ 'item <-> 12345'"},
    {"ts-sort", "SELECT count(*) FROM (SELECT v FROM tv ORDER BY v) t"},
    {"ts-in", "SELECT count(*) FROM (SELECT (s || ':1')::tsvector FROM tg) t"},
    // FTS2: the parser and the dictionaries a row: simple's, english's
    // (snowball's stemmer, its stop words), a query's, text @@ text (both).
    {"ts-parse-simple", "SELECT count(*) FROM (SELECT to_tsvector('simple', s) FROM tg) t"},
    {"ts-parse-english", "SELECT count(*) FROM (SELECT to_tsvector('english', s || ' the running foxes jumped') FROM tg) t"},
    // FTS3: ts-parse-english's text by a user configuration; FTS3b by ispell,
    // synonym, thesaurus before english_stem.
    {"ts-parse-user", "SELECT count(*) FROM (SELECT to_tsvector('u_en', s || ' the running foxes jumped') FROM tg) t"},
    {"ts-parse-ispell", "SELECT count(*) FROM (SELECT to_tsvector('b_isp_c', s || ' the bookings of skies') FROM tg) t"},
    {"ts-parse-synonym", "SELECT count(*) FROM (SELECT to_tsvector('b_syn_c', s || ' the postgres indices') FROM tg) t"},
    {"ts-parse-thesaurus", "SELECT count(*) FROM (SELECT to_tsvector('b_th_c', s || ' the supernovae stars') FROM tg) t"},
    {"ts-plainto", "SELECT count(*) FROM (SELECT plainto_tsquery('english', s) FROM tg) t"},
    {"ts-text-match", "SELECT count(*) FROM tg WHERE s @@ 'blue'"},
    // FTS2b: ts_headline a row, a row's tsvector by tsvector_update_trigger,
    // ts_stat over the table's tsvectors.
    {"ts-headline", "SELECT count(*) FROM (SELECT ts_headline('english', s, 'blue'::tsquery) FROM tg) t"},
    {"ts-trigger-insert", "INSERT INTO tt(id, s) SELECT id, s FROM tg"},
    {"ts-stat", "SELECT count(*) FROM ts_stat('SELECT v FROM tv')"},
    // FTS4: @@ by tsvector_ops (tvi, tv's rows indexed) against tv's scan
    // (ts-match): a selective query, a word of every fourth row, a prefix; an
    // insert with the index; an index on to_tsvector('simple', s) (tge).
    {"ts-gin-selective", "SELECT count(*) FROM tvi WHERE v @@ 'item & 12345'"},
    {"ts-scan-selective", "SELECT count(*) FROM tv WHERE v @@ 'item & 12345'"},
    {"ts-gin-common", "SELECT count(*) FROM tvi WHERE v @@ 'blue'"},
    {"ts-gin-prefix", "SELECT count(*) FROM tvi WHERE v @@ '1234:*'"},
    {"ts-gin-insert", "INSERT INTO tvn SELECT id, v FROM tv"},
    {"ts-noindex-insert", "INSERT INTO tvp SELECT id, v FROM tv"},
    {"ts-expr-selective", "SELECT count(*) FROM tge WHERE to_tsvector('simple', s) @@ 'item & 12345'"},
    {"copy-from", "COPY k FROM STDIN"},
    {"copy-from-binary", "COPY k FROM STDIN (FORMAT binary)"},
    {"insert-select", "INSERT INTO k SELECT id, g, v, s FROM a"},
    {"copy-to", "COPY a TO STDOUT"},
    {"copy-to-binary", "COPY a TO STDOUT (FORMAT binary)"},
    {"select-all", "SELECT id, g, v, s FROM a"},
    {"jsonb-insert", "INSERT INTO h SELECT id, j FROM e"},
    // Sequences (docs/sql-sequences-design.md, S-R8): n rows into sq, its key a
    // default nextval, beside sk's given; n values in one statement; one value
    // in a statement of its own (it writes: the writer, the commit).
    {"serial-insert", "INSERT INTO sq(g) SELECT g FROM a"},
    {"keyed-insert", "INSERT INTO sk SELECT id, g FROM a"},
    {"nextval-rows", "SELECT nextval('qs') FROM a"},
    {"nextval-one", "SELECT nextval('qs')"},
    // SQ3: n rows into si, its key an identity column (ALWAYS).
    {"identity-insert", "INSERT INTO si(g) SELECT g FROM a"},
    // Arrays (docs/sql-pg-gaps-design.md, G12): built, subscripted, aggregated, searched.
    {"array-sub", "SELECT sum((ARRAY[id, g, v])[2]) FROM a"},
    {"array-agg", "SELECT g, cardinality(array_agg(id)) FROM a GROUP BY g"},
    {"array-any", "SELECT count(*) FROM a WHERE g = ANY('{1,5,9,13}'::int[])"},
    // PB1 (docs/sql-pgboss-design.md): a select list's SRF (project_set), a
    // table's rows through json and back by its row type.
    {"srf-series", "SELECT count(*) FROM (SELECT generate_series(1, 4) FROM a) s"},
    {"json-populate", "SELECT count(*), sum(x.g) FROM json_populate_recordset(NULL::a, (SELECT json_agg(a) FROM a)) x"},
    // PB3: bit strings, a row: sorted, an index's key (and its range), an operator.
    {"bit-sort", "SELECT count(*) FROM (SELECT v FROM tb ORDER BY v) t"},
    {"bit-insert", "INSERT INTO tbi SELECT id, v FROM tb"},
    {"bit-range", "SELECT count(*) FROM tbk WHERE v >= B'0100000000000000' AND v < B'1000000000000000'"},
    {"bit-ops", "SELECT count(*) FROM tb WHERE bit_count(v & B'1010101010101010' # (v << 3)) > 4"},
};

void check(const Expected<void>& r)
{
    if (!r) {
        fmt::print(stderr, "{}\n", to_string(r.error()));
        std::exit(1);
    }
}

// perf stat's control FIFOs (its --control fifo:CTL,ACK): a command written,
// its "ack" read back, so the counters are on before q_run's first instruction.
// Neither variable set: nothing (callgrind's runs, the timed ones).
class PerfControl {
    int ctl_ = -1, ack_ = -1;

    void command(const char* c)
    {
        if (ctl_ < 0) return;
        if (::write(ctl_, c, std::strlen(c)) < 0) std::exit(1);
        char buf[8];
        if (::read(ack_, buf, sizeof buf) <= 0) std::exit(1);
    }

public:
    PerfControl()
    {
        const char* ctl = std::getenv("MEMORIA_PERF_CTL");
        const char* ack = std::getenv("MEMORIA_PERF_ACK");
        if (!ctl || !ack) return;
        ctl_ = ::open(ctl, O_WRONLY);
        ack_ = ::open(ack, O_RDONLY);
        if (ctl_ < 0 || ack_ < 0) {
            fmt::print(stderr, "perf control: cannot open {} / {}\n", ctl, ack);
            std::exit(1);
        }
    }
    ~PerfControl()
    {
        if (ctl_ >= 0) ::close(ctl_);
        if (ack_ >= 0) ::close(ack_);
    }
    PerfControl(const PerfControl&) = delete;
    PerfControl& operator=(const PerfControl&) = delete;

    void enable() { command("enable\n"); }
    void disable() { command("disable\n"); }
};

[[gnu::noinline]] int64_t q_run(Statement& st)
{
    int64_t rows = 0;
    while (true) {
        auto r = st.step();
        if (!r) {
            fmt::print(stderr, "{}\n", to_string(r.error()));
            std::exit(1);
        }
        if (!*r) break;
        rows++;
    }
    return rows;
}

}

int main(int argc, char** argv)
{
    const size_t n = argc > 1 ? size_t(std::atoll(argv[1])) : 100000;
    const std::string only = argc > 2 ? argv[2] : "";

    auto db = Database::open();
    if (!db) {
        fmt::print(stderr, "{}\n", to_string(db.error()));
        return 1;
    }
    check(db->exec("CREATE TABLE a(id int PRIMARY KEY, g int, v float8, s text); CREATE TABLE b(id int PRIMARY KEY, w int)"));
    const std::string gen = fmt::format("WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < {}) ", n);
    check(db->exec("INSERT INTO a " + gen + "SELECT n, n % 100, n * 0.5, 'row' || n FROM r"));
    check(db->exec("INSERT INTO b " + gen + "SELECT n, n % 7 FROM r"));
    check(db->exec("CREATE TABLE c(k int); CREATE TABLE d(id int PRIMARY KEY, g int); CREATE INDEX d_g ON d(g)"));
    check(db->exec("CREATE TABLE k(id int, g int, v float8, s text)"));
    check(db->exec("CREATE VIEW av AS SELECT g AS gg, id AS k FROM a WHERE g >= 0"));
    check(db->exec("CREATE VIEW dv AS SELECT g AS gg, id AS k FROM d WHERE g >= 0"));
    // (Before P1a a view took no CHECK OPTION: the probes' baseline ran without.)
    if (auto r = db->exec("ALTER VIEW dv SET (check_option = local)"); !r) fmt::print(stderr, "{}\n", to_string(r.error()));
    if (only.starts_with("part-") || only == "plain-insert" || only == "plain-trig-insert" || only == "plain-fk-insert") {
        // P1b: not made for the other probes (their baselines predate PARTITION BY).
        const int q = int(n / 4);
        check(db->exec("CREATE TABLE pn(id int, g int)"));
        check(db->exec(fmt::format("CREATE TABLE pr(id int, g int) PARTITION BY RANGE (id); "
                                   "CREATE TABLE pr0 PARTITION OF pr FOR VALUES FROM (MINVALUE) TO ({0}); "
                                   "CREATE TABLE pr1 PARTITION OF pr FOR VALUES FROM ({0}) TO ({1}); "
                                   "CREATE TABLE pr2 PARTITION OF pr FOR VALUES FROM ({1}) TO ({2}); "
                                   "CREATE TABLE pr3 PARTITION OF pr FOR VALUES FROM ({2}) TO (MAXVALUE)", q, 2 * q, 3 * q)));
        if (only == "part-key-insert") {
            check(db->exec(fmt::format("CREATE TABLE pk(id int, g int, PRIMARY KEY (id)) PARTITION BY RANGE (id); "
                                       "CREATE TABLE pk0 PARTITION OF pk FOR VALUES FROM (MINVALUE) TO ({0}); "
                                       "CREATE TABLE pk1 PARTITION OF pk FOR VALUES FROM ({0}) TO ({1}); "
                                       "CREATE TABLE pk2 PARTITION OF pk FOR VALUES FROM ({1}) TO ({2}); "
                                       "CREATE TABLE pk3 PARTITION OF pk FOR VALUES FROM ({2}) TO (MAXVALUE)", q, 2 * q, 3 * q)));
        }
        if (only.ends_with("trig-insert")) {
            check(db->exec("CREATE FUNCTION tgb() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN NEW.g := NEW.g + 1; RETURN NEW; END $$; "
                           "CREATE FUNCTION tga() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NULL; END $$"));
            check(db->exec(fmt::format("CREATE TABLE pt(id int, g int) PARTITION BY RANGE (id); "
                                       "CREATE TABLE pt0 PARTITION OF pt FOR VALUES FROM (MINVALUE) TO ({0}); "
                                       "CREATE TABLE pt1 PARTITION OF pt FOR VALUES FROM ({0}) TO ({1}); "
                                       "CREATE TABLE pt2 PARTITION OF pt FOR VALUES FROM ({1}) TO ({2}); "
                                       "CREATE TABLE pt3 PARTITION OF pt FOR VALUES FROM ({2}) TO (MAXVALUE); CREATE TABLE tn(id int, g int)", q, 2 * q, 3 * q)));
            for (const char* t: {"pt", "tn"}) {
                check(db->exec(fmt::format("CREATE TRIGGER {0}b BEFORE INSERT ON {0} FOR EACH ROW EXECUTE FUNCTION tgb(); "
                                           "CREATE TRIGGER {0}a AFTER INSERT ON {0} FOR EACH ROW EXECUTE FUNCTION tga()", t)));
            }
        }
        if (only.ends_with("fk-insert") || only.starts_with("part-fkpk")) {
            check(db->exec("CREATE TABLE kp(id int PRIMARY KEY); INSERT INTO kp SELECT id FROM a"));
            check(db->exec(fmt::format("CREATE TABLE kq(id int PRIMARY KEY) PARTITION BY RANGE (id); "
                                       "CREATE TABLE kq0 PARTITION OF kq FOR VALUES FROM (MINVALUE) TO ({0}); "
                                       "CREATE TABLE kq1 PARTITION OF kq FOR VALUES FROM ({0}) TO ({1}); "
                                       "CREATE TABLE kq2 PARTITION OF kq FOR VALUES FROM ({1}) TO ({2}); "
                                       "CREATE TABLE kq3 PARTITION OF kq FOR VALUES FROM ({2}) TO (MAXVALUE); INSERT INTO kq SELECT id FROM a",
                                       q, 2 * q, 3 * q)));
            check(db->exec(fmt::format("CREATE TABLE pf(id int, g int REFERENCES kp) PARTITION BY RANGE (id); "
                                       "CREATE TABLE pf0 PARTITION OF pf FOR VALUES FROM (MINVALUE) TO ({0}); "
                                       "CREATE TABLE pf1 PARTITION OF pf FOR VALUES FROM ({0}) TO ({1}); "
                                       "CREATE TABLE pf2 PARTITION OF pf FOR VALUES FROM ({1}) TO ({2}); "
                                       "CREATE TABLE pf3 PARTITION OF pf FOR VALUES FROM ({2}) TO (MAXVALUE); "
                                       "CREATE TABLE tf(id int, g int REFERENCES kp); CREATE TABLE tq(id int, g int REFERENCES kq)",
                                       q, 2 * q, 3 * q)));
        }
        check(db->exec("CREATE TABLE ph(id int, g int) PARTITION BY HASH (id); "
                       "CREATE TABLE ph0 PARTITION OF ph FOR VALUES WITH (MODULUS 4, REMAINDER 0); "
                       "CREATE TABLE ph1 PARTITION OF ph FOR VALUES WITH (MODULUS 4, REMAINDER 1); "
                       "CREATE TABLE ph2 PARTITION OF ph FOR VALUES WITH (MODULUS 4, REMAINDER 2); "
                       "CREATE TABLE ph3 PARTITION OF ph FOR VALUES WITH (MODULUS 4, REMAINDER 3)"));
        check(db->exec(fmt::format("CREATE TABLE pl(id int, g int) PARTITION BY LIST ((g % 4)); "
                                   "CREATE TABLE pl0 PARTITION OF pl FOR VALUES IN (0, 1) PARTITION BY RANGE (id); "
                                   "CREATE TABLE pl0a PARTITION OF pl0 FOR VALUES FROM (MINVALUE) TO ({0}); "
                                   "CREATE TABLE pl0b PARTITION OF pl0 FOR VALUES FROM ({0}) TO (MAXVALUE); "
                                   "CREATE TABLE pl1 PARTITION OF pl FOR VALUES IN (2, 3)", 2 * q)));
        check(db->exec("CREATE TABLE px(id int, g int) PARTITION BY LIST (g); "
                       "CREATE TABLE px1 PARTITION OF px FOR VALUES IN (1, 2, 3); CREATE TABLE pxd PARTITION OF px DEFAULT; "
                       "INSERT INTO px SELECT id, g FROM a; CREATE INDEX ON px (id)"));
        if (only == "part-attach") check(db->exec("ALTER TABLE px DETACH PARTITION pxd"));
        if (only.starts_with("part-order")) {
            check(db->exec("CREATE TABLE po(id int, g int) PARTITION BY RANGE (id)"));
            for (int i = 0; i < 4; i++) {
                const std::string lo = i ? fmt::format("{}", i * q) : "MINVALUE", hi = i < 3 ? fmt::format("{}", (i + 1) * q) : "MAXVALUE";
                check(db->exec(fmt::format("CREATE TABLE po{0}(g int, id int); ALTER TABLE po ATTACH PARTITION po{0} FOR VALUES FROM ({1}) TO ({2})", i, lo, hi)));
            }
            if (only == "part-order-rows") check(db->exec("INSERT INTO po SELECT id, g FROM a"));
        }
    }
    check(db->exec("CREATE SEQUENCE qs; CREATE TABLE sq(id bigint PRIMARY KEY DEFAULT nextval('qs'), g int); "
                   "CREATE TABLE sk(id bigint PRIMARY KEY, g int); "
                   "CREATE TABLE si(id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY, g int)"));
    check(db->exec("INSERT INTO c WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 100 FROM r WHERE n < 99901) SELECT n FROM r"));
    check(db->exec("CREATE EXTENSION pg_trgm; CREATE TABLE tg(id int PRIMARY KEY, s text); CREATE INDEX tg_s ON tg USING gin (s gin_trgm_ops); "
                   "CREATE TABLE tgi(id int PRIMARY KEY, s text); CREATE INDEX tgi_s ON tgi USING gin (s gin_trgm_ops); "
                   "CREATE TABLE tgn(id int PRIMARY KEY, s text)"));
    check(db->exec("CREATE TABLE tt(id int PRIMARY KEY, s text, v tsvector); CREATE TRIGGER tt_v BEFORE INSERT ON tt FOR EACH ROW "
                   "EXECUTE FUNCTION tsvector_update_trigger(v, 'pg_catalog.simple', s)"));
    check(db->exec("INSERT INTO tg " + gen + "SELECT n, 'item ' || n || ' ' || (ARRAY['red', 'green', 'blue', 'amber'])[n % 4 + 1] FROM r"));
    check(db->exec("CREATE TABLE tw(id int PRIMARY KEY, s text); CREATE INDEX tw_s ON tw USING gin (s gin_trgm_ops)"));
    check(db->exec("CREATE TABLE tb(id int PRIMARY KEY, v bit(16)); INSERT INTO tb SELECT id, ((id * 7919) % 65536)::bit(16) FROM tg; "
                   "CREATE TABLE tbi(id int PRIMARY KEY, v varbit); CREATE INDEX tbi_v ON tbi (v); "
                   "CREATE TABLE tbk(id int PRIMARY KEY, v bit(16)); CREATE INDEX tbk_v ON tbk (v); INSERT INTO tbk SELECT id, v FROM tb"));
    check(db->exec("CREATE TABLE tv(id int PRIMARY KEY, v tsvector); INSERT INTO tv SELECT id, "
                   "('item:1 ' || split_part(s, ' ', 2) || ':2 ' || split_part(s, ' ', 3) || ':3')::tsvector FROM tg"));
    check(db->exec("CREATE TABLE tvi(id int PRIMARY KEY, v tsvector); CREATE INDEX tvi_v ON tvi USING gin (v); "
                   "INSERT INTO tvi SELECT id, v FROM tv; "
                   "CREATE TABLE tvn(id int PRIMARY KEY, v tsvector); CREATE INDEX tvn_v ON tvn USING gin (v); "
                   "CREATE TABLE tvp(id int PRIMARY KEY, v tsvector); "
                   "CREATE TABLE tge(id int PRIMARY KEY, s text); CREATE INDEX tge_s ON tge USING gin (to_tsvector('simple', s)); "
                   "INSERT INTO tge SELECT id, s FROM tg"));
    // FTS3: a user configuration (as english), FTS3b the templates ispell,
    // synonym, thesaurus over PostgreSQL's samples.
    check(db->exec("CREATE TEXT SEARCH CONFIGURATION u_en (COPY = english); "
                   "CREATE TEXT SEARCH DICTIONARY b_isp (TEMPLATE = ispell, DictFile = ispell_sample, AffFile = ispell_sample); "
                   "CREATE TEXT SEARCH DICTIONARY b_syn (TEMPLATE = synonym, Synonyms = synonym_sample); "
                   "CREATE TEXT SEARCH DICTIONARY b_th (TEMPLATE = thesaurus, DictFile = thesaurus_sample, Dictionary = english_stem); "
                   "CREATE TEXT SEARCH CONFIGURATION b_isp_c (COPY = english); "
                   "ALTER TEXT SEARCH CONFIGURATION b_isp_c ALTER MAPPING FOR asciiword WITH b_isp, english_stem; "
                   "CREATE TEXT SEARCH CONFIGURATION b_syn_c (COPY = english); "
                   "ALTER TEXT SEARCH CONFIGURATION b_syn_c ALTER MAPPING FOR asciiword WITH b_syn, english_stem; "
                   "CREATE TEXT SEARCH CONFIGURATION b_th_c (COPY = english); "
                   "ALTER TEXT SEARCH CONFIGURATION b_th_c ALTER MAPPING FOR asciiword WITH b_th, english_stem"));
    check(db->exec("INSERT INTO tw " + gen + "SELECT n, substr(md5(n::text), 1, 6) || ' ' || substr(md5((n * 7)::text), 1, 6) FROM r"));
    const bool jsonb = jsonb_supported();
    if (jsonb) {
        check(db->exec("CREATE TABLE e(id int PRIMARY KEY, j jsonb); CREATE TABLE f(id int PRIMARY KEY, j jsonb); "
                       "CREATE TABLE h(id int PRIMARY KEY, j jsonb); CREATE INDEX e_j ON e USING gin (j); CREATE INDEX f_j ON f USING gin (j)"));
        check(db->exec("INSERT INTO e " + gen + "SELECT n, jsonb_build_object('k', n % 1000, 'g', n % 100, 't', jsonb_build_array('x' || (n % 3))) FROM r"));
    }

    // COPY's data: a's rows in the format, by COPY TO.
    auto copied = [&](const char* sql) {
        std::string data;
        auto st = db->prepare(sql);
        if (!st) {
            fmt::print(stderr, "{}\n", to_string(st.error()));
            std::exit(1);
        }
        st->copy_streams({{}, [&](std::string_view b) -> Expected<void> {
            data += b;
            return {};
        }});
        // Not by q_run: outside the count.
        if (auto r = st->step(); !r) {
            fmt::print(stderr, "{}\n", to_string(r.error()));
            std::exit(1);
        }
        return data;
    };
    std::string source;
    size_t at = 0;
    size_t sunk = 0;
    for (const auto& [name, sql]: queries) {
        const bool load = name.ends_with("insert") || name.ends_with("update") || name.starts_with("copy-from") || name == "insert-select" || name.starts_with("nextval");
        if ((!only.empty() && name != only) || (only.empty() && load)) continue;
        if (!jsonb && (name.starts_with("gin") || name.starts_with("jsonb"))) continue;
        if (only.empty() && name.starts_with("part-")) continue;   // P1b: by name only (the tables made for it)
        auto st = db->prepare(sql);
        if (!st) {
            fmt::print(stderr, "{}: {}\n", name, to_string(st.error()));
            return 1;
        }
        if (name.starts_with("copy-from")) {
            source = copied(name.ends_with("binary") ? "COPY a TO STDOUT (FORMAT binary)" : "COPY a TO STDOUT");
            st->copy_streams({[&]() -> Expected<std::optional<std::string_view>> {
                if (at == source.size()) return std::optional<std::string_view>();
                const size_t m = std::min<size_t>(65536, source.size() - at);
                at += m;
                return std::optional<std::string_view>(std::string_view(source).substr(at - m, m));
            }, {}});
        }
        if (name.starts_with("copy-to")) {
            st->copy_streams({{}, [&](std::string_view b) -> Expected<void> {
                sunk += b.size();
                return {};
            }});
        }
        if (!only.empty()) {
            PerfControl perf;
            perf.enable();
            const int64_t rows = q_run(*st);
            perf.disable();
            fmt::print("{} {} rows, {} changed, {} bytes in, {} bytes out\n", name, rows, st->changes(), source.size(), sunk);
            return 0;
        }
        double best = 1e300;
        int64_t rows = 0;
        for (int i = 0; i < 5; i++) {
            st->reset();
            const auto t0 = std::chrono::steady_clock::now();
            rows = q_run(*st);
            const auto t1 = std::chrono::steady_clock::now();
            best = std::min(best, std::chrono::duration<double, std::nano>(t1 - t0).count());
        }
        fmt::print("{:<10} {:8.1f} ns/row  ({} rows out)\n", name, best / double(n), rows);
    }
    return 0;
}
