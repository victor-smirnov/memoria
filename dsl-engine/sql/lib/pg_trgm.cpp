// pg_trgm (docs/sql-fts-extensions-design.md, R1, R2b): contrib/pg_trgm's
// trgm_op.c and trgm_regexp.c of PostgreSQL 19.0, compiled as C++ in this translation unit with
// the port's stand-ins for the server (lib/pg_port, pg_port_rt.cpp). The
// source is PostgreSQL's but for its three settings' variables, thread_local
// (marked MEMORIA in it). Its license: lib/pg_port/COPYRIGHT.

// The engine's headers first: the port's macros (Max, Assert, ERROR) after them.
#include "pg_trgm.hpp"
#include "pg_port.hpp"
#include <memoria/sql/array.hpp>

#include <algorithm>
#include <charconv>

#include "contrib_pg_trgm/trgm_op.c"
// R2b: the trigrams and the graph of a regular expression (unchanged; its
// lists the port's nodes/pg_list.h).
#include "nodes/pg_list.h"
#include "contrib_pg_trgm/trgm_regexp.c"

namespace {

// A TRGM's trigrams as entries: 3 bytes each, sorted, distinct.
std::vector<std::string> entries_of(const TRGM* t)
{
    std::vector<std::string> r;
    if (!t) return r;
    const int n = ARRNELEM(t);
    const trgm* p = GETARR(t);
    r.reserve(size_t(n));
    for (int i = 0; i < n; i++) r.emplace_back(reinterpret_cast<const char*>(p[i]), 3);
    std::ranges::sort(r);
    r.erase(std::unique(r.begin(), r.end()), r.end());
    return r;
}

// R2b: createTrgmNFA's trigrams as entries in its order (its graph's color
// trigrams' groups index them).
std::vector<std::string> entries_in_order(const TRGM* t)
{
    std::vector<std::string> r;
    const int n = ARRNELEM(t);
    const trgm* p = GETARR(t);
    r.reserve(size_t(n));
    for (int i = 0; i < n; i++) r.emplace_back(reinterpret_cast<const char*>(p[i]), 3);
    return r;
}

}
#include "utils/array.h"
#include "utils/builtins.h"

namespace memoria::sql::trgm {

namespace {

namespace pp = pg_port;

// The statement's thresholds (similarity, word, strict word), read once.
const std::array<double, 3>& limits(Ctx& ctx);

double setting_or(Ctx& ctx, std::string_view name, double dflt)
{
    if (!ctx.session) return dflt;
    auto v = ctx.session->show(name);
    if (!v) return dflt;
    double d = dflt;
    const auto& s = *v;
    auto r = std::from_chars(s.data(), s.data() + s.size(), d);
    return r.ec == std::errc{} ? d : dflt;
}

text* to_text(std::string_view s)
{
    return cstring_to_text_with_len(s.data(), int(s.size()));
}

const std::array<double, 3>& limits(Ctx& ctx)
{
    if (!ctx.trgm_limits_read) {
        ctx.trgm_limits = {setting_or(ctx, "pg_trgm.similarity_threshold", 0.3),
                           setting_or(ctx, "pg_trgm.word_similarity_threshold", 0.6),
                           setting_or(ctx, "pg_trgm.strict_word_similarity_threshold", 0.5)};
        ctx.trgm_limits_read = true;
    }
    return ctx.trgm_limits;
}

Unexpected error_of(const pp::Report& r)
{
    return sql_error_detail_hint(r.sqlstate, r.message, r.detail, r.hint);
}

PGFunction function_of(Fn fn)
{
    switch (fn) {
        case Fn::trgm_similarity: return similarity;
        case Fn::trgm_word_similarity: return word_similarity;
        case Fn::trgm_strict_word_similarity: return strict_word_similarity;
        case Fn::trgm_similarity_dist: return similarity_dist;
        case Fn::trgm_similarity_op: return similarity_op;
        case Fn::trgm_word_similarity_op: return word_similarity_op;
        case Fn::trgm_word_similarity_commutator_op: return word_similarity_commutator_op;
        case Fn::trgm_word_similarity_dist_op: return word_similarity_dist_op;
        case Fn::trgm_word_similarity_dist_commutator_op: return word_similarity_dist_commutator_op;
        case Fn::trgm_strict_word_similarity_op: return strict_word_similarity_op;
        case Fn::trgm_strict_word_similarity_commutator_op: return strict_word_similarity_commutator_op;
        case Fn::trgm_strict_word_similarity_dist_op: return strict_word_similarity_dist_op;
        case Fn::trgm_strict_word_similarity_dist_commutator_op: return strict_word_similarity_dist_commutator_op;
        case Fn::trgm_show_limit: return show_limit;
        case Fn::trgm_set_limit: return set_limit;
        case Fn::trgm_show: return show_trgm;
        default: return nullptr;
    }
}

}

namespace {

// The call's world in the database's ctype (L1).
pp::Env ctype_env()
{
    pp::Env env;
    env.collation = default_ctype_collation();
    env.ctype_kind = env.collation == CollCUtf8 ? 1 : 0;   // pgre_raw::CtypePosix
    return env;
}


}

Expected<std::vector<std::string>> gin_entries(std::string_view text)
{
    const pp::Env env = ctype_env();
    pp::Call call(env);
    std::vector<std::string> r;
    if (!call.run([&] { r = entries_of(generate_trgm(const_cast<char*>(text.data()), int(text.size()))); })) {
        return error_of(call.error());
    }
    return r;
}

Expected<GinQuery> gin_query(GinStrategy s, const Value& q, Ctx& ctx)
{
    GinQuery r;
    if (q.null) {
        r.mode = GinQuery::Mode::none;
        return r;
    }
    if (s == GinStrategy::regex || s == GinStrategy::iregex) {
        // R2b: trgm_gin.c's extraction for ~ and ~* (both case-insensitive
        // trigrams, IGNORECASE): createTrgmNFA's trigrams, in its order, and
        // its graph; none (no trigram, a graph too complex): the full scan.
        const pp::Env env = ctype_env();
        pp::Call call(env);
        auto g = std::make_shared<GinGraph>();
        bool scan = false;
        const std::string_view t = q.s;
        bool ok = call.run([&] {
            TrgmPackedGraph* graph = nullptr;
            TRGM* trg = createTrgmNFA(to_text(t), env.collation, &graph, CurrentMemoryContext);
            if (!trg || entries_in_order(trg).empty()) {
                scan = true;
                return;
            }
            r.entries = entries_in_order(trg);
            g->groups.assign(graph->colorTrigramGroups, graph->colorTrigramGroups + graph->colorTrigramsCount);
            g->states.resize(size_t(graph->statesCount));
            for (int i = 0; i < graph->statesCount; i++) {
                const TrgmPackedState& st = graph->states[i];
                for (int a = 0; a < st.arcsCount; a++) g->states[size_t(i)].push_back({st.arcs[a].targetState, st.arcs[a].colorTrgm});
            }
        });
        if (!ok) return error_of(call.error());
        if (scan) {
            r.entries.clear();
            r.mode = GinQuery::Mode::scan;
            return r;
        }
        r.mode = GinQuery::Mode::graph;
        r.graph = std::move(g);
        return r;
    }
    const bool wild = s == GinStrategy::like || s == GinStrategy::ilike;
    {
        const pp::Env env = ctype_env();
        pp::Call call(env);
        const std::string_view t = q.s;
        bool ok = call.run([&] {
            r.entries = entries_of(wild ? generate_wildcard_trgm(t.data(), int(t.size()))
                                        : generate_trgm(const_cast<char*>(t.data()), int(t.size())));
        });
        if (!ok) return error_of(call.error());
    }
    const size_t n = r.entries.size();
    if (wild || s == GinStrategy::equal) {
        // Every extracted trigram (none: the full scan, rechecked).
        r.mode = n ? GinQuery::Mode::all : GinQuery::Mode::scan;
        return r;
    }
    // gin_trgm_consistent: ntrue / nkeys >= the strategy's threshold (as float4s);
    // no trigram: no row. GIN visits only rows of an entry: one at least.
    const auto& lim = limits(ctx);
    const double nlimit = s == GinStrategy::similarity ? lim[0] : s == GinStrategy::word_similarity ? lim[1] : lim[2];
    r.mode = GinQuery::Mode::none;
    for (size_t k = 1; k <= n; k++) {
        if (float4(k) / float4(n) >= nlimit) {
            r.mode = GinQuery::Mode::at_least;
            r.min_count = uint32_t(k);
            break;
        }
    }
    if (r.mode == GinQuery::Mode::none) r.entries.clear();
    return r;
}

Expected<Value> call(Fn fn, std::span<const Value> args, Ctx& ctx)
{
    const PGFunction f = function_of(fn);
    if (!f) return make_error(ErrorCode::INVALID_ARGUMENT, "not a pg_trgm function");
    pp::Env env;
    // L1: the database's ctype (C: ASCII's words; C.UTF-8: Unicode's).
    env.collation = default_ctype_collation();
    env.ctype_kind = env.collation == CollCUtf8 ? 1 : 0;   // pgre_raw::CtypePosix
    std::vector<pp::Report> notices;
    env.notices = &notices;
    env.float4_out = [](float x) { return format(Value::of_float(TypeId::float4, double(x))).value_or(""); };
    std::optional<Error> set_error;
    env.set_setting = [&](std::string_view name, std::string_view value) {
        if (!ctx.session) return;
        ctx.trgm_limits_read = false;
        auto r = ctx.session->set_config(name, value, false);
        if (!r) {
            if (!set_error) set_error = std::move(r.error());
            return;
        }
        // The setting's assign hook: the variable now (set_limit returns it).
        double d = 0;
        if (std::from_chars(value.data(), value.data() + value.size(), d).ec != std::errc{}) return;
        if (name == "pg_trgm.similarity_threshold") similarity_threshold = d;
        else if (name == "pg_trgm.word_similarity_threshold") word_similarity_threshold = d;
        else if (name == "pg_trgm.strict_word_similarity_threshold") strict_word_similarity_threshold = d;
    };
    // The session's thresholds (PostgreSQL's GUC variables, the thread's here).
    const auto& lim = limits(ctx);
    similarity_threshold = lim[0];
    word_similarity_threshold = lim[1];
    strict_word_similarity_threshold = lim[2];

    pp::Call call(env);
    FunctionCallInfoBaseData fc{};
    fc.fncollation = DEFAULT_COLLATION_OID;
    Datum result = 0;
    bool ok = call.run([&] {
        fc.nargs = short(args.size());
        for (size_t i = 0; i < args.size() && i < FUNC_MAX_ARGS; i++) {
            if (args[i].type == TypeId::float4 || args[i].type == TypeId::float8) {
                fc.args[i].value = Float4GetDatum(float4(args[i].f));
            }
            else {
                fc.args[i].value = PointerGetDatum(to_text(args[i].s));
            }
        }
        result = f(&fc);
    });
    if (!ok) return error_of(call.error());
    if (set_error) return Unexpected(std::move(*set_error));
    if (ctx.notices) {
        for (auto& n: notices) {
            ctx.notices->push_back(Notice{n.elevel == pp::Warning ? "WARNING" : "NOTICE", std::move(n.sqlstate), std::move(n.message),
                                          std::move(n.detail), {}, std::move(n.hint)});
        }
    }
    switch (fn) {
        case Fn::trgm_similarity_op: case Fn::trgm_word_similarity_op: case Fn::trgm_word_similarity_commutator_op:
        case Fn::trgm_strict_word_similarity_op: case Fn::trgm_strict_word_similarity_commutator_op:
            return Value::of_bool(DatumGetBool(result));
        case Fn::trgm_show: {
            auto* a = reinterpret_cast<ArrayType*>(DatumGetPointer(result));
            ArrayBuilder b(TypeId::text);
            for (int i = 0; i < a->nelems; i++) {
                const auto* t = reinterpret_cast<const text*>(DatumGetPointer(a->elems[i]));
                b.push(Value::of_text(TypeId::text, ctx.pool.keep(std::string(VARDATA_ANY(t), size_t(VARSIZE_ANY_EXHDR(t))))));
            }
            return std::move(b).value(ctx.pool);
        }
        default:
            return Value::of_float(TypeId::float4, double(DatumGetFloat4(result)));
    }
}

}
