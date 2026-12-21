// The port of PostgreSQL's full text search (docs/sql-fts-extensions-design.md,
// FTS2): utils/cache/ts_cache.c's lookups written for the engine. The objects
// are lib/ts_objects.hpp's; a dictionary's state (its template's init: a
// stop word list, a stemmer's environment, which its lexize changes) lives in
// a memory context of its own, a thread's (msqld's threads share no
// dictionary), made at its first use; a configuration's map and the parser's
// methods are set up the same way. The current configuration is the
// session's default_text_search_config.

// The engine's headers first: the port's macros after them.
#include "pg_port.hpp"
#include "ts_objects.hpp"

#include <memory>
#include <string>
#include <algorithm>
#include <array>
#include <vector>
#include <unordered_map>

#include "postgres.h"
#include "fmgr.h"
#include "nodes/pg_list.h"
#include "utils/builtins.h"
#include "utils/memutils.h"
#include "catalog/namespace.h"
#include "commands/defrem.h"
#include "utils/regproc.h"
#include "tsearch/ts_cache.h"
#include "tsearch/ts_public.h"

namespace pp = memoria::sql::pg_port;
namespace ts = memoria::sql::tsearch;

// dict_snowball.c's, not in pg_proc.dat (snowball_func.sql.in makes them).
extern Datum dsnowball_init(PG_FUNCTION_ARGS);
extern Datum dsnowball_lexize(PG_FUNCTION_ARGS);

char* TSCurrentConfig = nullptr;

namespace {

PGFunction function_named(std::string_view name)
{
    // The methods of the built-in parser and templates.
    if (name == "prsd_start") return prsd_start;
    if (name == "prsd_nexttoken") return prsd_nexttoken;
    if (name == "prsd_end") return prsd_end;
    if (name == "prsd_headline") return prsd_headline;
    if (name == "prsd_lextype") return prsd_lextype;
    if (name == "dsimple_init") return dsimple_init;
    if (name == "dsimple_lexize") return dsimple_lexize;
    if (name == "dsnowball_init") return dsnowball_init;
    if (name == "dsnowball_lexize") return dsnowball_lexize;
    // FTS3b (pg_tsearch_dicts.cpp).
    if (name == "dsynonym_init") return dsynonym_init;
    if (name == "dsynonym_lexize") return dsynonym_lexize;
    if (name == "dispell_init") return dispell_init;
    if (name == "dispell_lexize") return dispell_lexize;
    if (name == "thesaurus_init") return thesaurus_init;
    if (name == "thesaurus_lexize") return thesaurus_lexize;
    return nullptr;
}

}

// FTS3: a parser's or template's function by name (verify_dictoptions' init).
PGFunction ts_function_named(std::string_view name) { return function_named(name); }

namespace {

void set_function(FmgrInfo& f, std::string_view name)
{
    f = FmgrInfo{};
    f.fn_addr = function_named(name);
    if (!f.fn_addr) {
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("text search function %.*s is not supported", int(name.size()), name.data())));
    }
}

// FTS3: a thread's entries by their object's definition (held: its address
// is not reused while the entry lives), not by OID: two databases on one thread
// have objects of one OID, a transaction's ALTER makes a definition its own.
// Each entry's memory is a context of its own. An entry whose definition no
// catalog holds any more (the cache's the one reference) is freed at a miss.
template <typename E>
struct Slot {
    std::shared_ptr<const ts::Object> def;
    E* entry{};
    MemoryContext ctx{};
    // FTS3b: the dictionaries its init looked up (a thesaurus's
    // subdictionary), each by its OID and the definition it had: another
    // definition now (an ALTER, a DROP) makes the entry again, as
    // PostgreSQL's invalidation of pg_ts_dict re-runs the thesaurus's init.
    std::vector<std::pair<Oid, std::shared_ptr<const ts::Object>>> deps;
};

// A built-in's entry by its OID without the database's view (a lookup a
// token: the built-ins are the most of them; their definitions live as long as
// the process, so the raw pointer is the key).
template <class Map>
auto builtin_hit(Map& m, const ts::Object* def) -> decltype(m.begin()->second.entry)
{
    if (!def) return nullptr;
    auto it = m.find(def);
    return it != m.end() ? it->second.entry : nullptr;
}

constexpr Oid FirstUserOid = 16384;

// The built-ins' entries by OID, direct-mapped (a built-in's entry is never
// freed: a slot stays valid; a collision falls back to the map).
template <class E>
struct Recent {
    std::array<std::pair<Oid, E*>, 64> slots{};
    E* get(Oid oid) const
    {
        const auto& s = slots[oid & 63];
        return s.first == oid ? s.second : nullptr;
    }
    void put(Oid oid, E* e) { slots[oid & 63] = {oid, e}; }
};

struct Caches {
    std::unordered_map<const ts::Object*, Slot<TSParserCacheEntry>> parsers;
    std::unordered_map<const ts::Object*, Slot<TSDictionaryCacheEntry>> dicts;
    std::unordered_map<const ts::Object*, Slot<TSConfigCacheEntry>> configs;
    Recent<TSParserCacheEntry> recent_parsers;
    Recent<TSDictionaryCacheEntry> recent_dicts;
    Recent<TSConfigCacheEntry> recent_configs;
    // The lookups a dictionary's init makes, by the context it is made in
    // (the current one while it runs). A failed init leaves its key: a context
    // made at its address later starts it anew.
    std::unordered_map<MemoryContext, std::vector<std::pair<Oid, std::shared_ptr<const ts::Object>>>> building;
    std::string current_name;
    Oid current_oid{InvalidOid};
};

Caches& caches()
{
    thread_local Caches c;
    return c;
}

template <typename M>
void sweep_map(M& m)
{
    for (auto it = m.begin(); it != m.end();) {
        // A built-in's pointer owns nothing (use_count 0): kept.
        if (it->second.def.use_count() == 1) {
            MemoryContextDelete(it->second.ctx);
            it = m.erase(it);
        }
        else ++it;
    }
}

// At a miss: the entries no catalog's definition is any more.
void sweep()
{
    auto& c = caches();
    sweep_map(c.parsers);
    sweep_map(c.dicts);
    sweep_map(c.configs);
}

const ts::Objects* objects_seen()
{
    const auto* env = pp::current_env();
    return env ? env->ts_objects : nullptr;
}

}

TSParserCacheEntry* lookup_ts_parser_cache(Oid prsId)
{
    auto& c = caches();
    if (prsId < FirstUserOid) {
        if (auto* e = c.recent_parsers.get(prsId)) return e;
        if (auto* e = builtin_hit(c.parsers, ts::parser(prsId))) {
            c.recent_parsers.put(prsId, e);
            return e;
        }
    }
    auto p = ts::parser_of(objects_seen(), prsId);
    if (!p) elog(ERROR, "cache lookup failed for text search parser %u", prsId);
    if (auto it = c.parsers.find(p.get()); it != c.parsers.end()) return it->second.entry;
    sweep();
    MemoryContext ctx = AllocSetContextCreate(nullptr, "TS parser", ALLOCSET_SMALL_SIZES);
    auto* e = static_cast<TSParserCacheEntry*>(MemoryContextAllocZero(ctx, sizeof(TSParserCacheEntry)));
    e->prsId = prsId;
    e->isvalid = true;
    e->startOid = ts::function_oid(p->start);
    e->tokenOid = ts::function_oid(p->token);
    e->endOid = ts::function_oid(p->end);
    e->headlineOid = p->headline.empty() ? InvalidOid : ts::function_oid(p->headline);
    e->lextypeOid = ts::function_oid(p->lextype);
    set_function(e->prsstart, p->start);
    set_function(e->prstoken, p->token);
    set_function(e->prsend, p->end);
    if (!p->headline.empty()) set_function(e->prsheadline, p->headline);
    c.parsers.emplace(p.get(), Slot<TSParserCacheEntry>{p, e, ctx});
    return e;
}

TSDictionaryCacheEntry* lookup_ts_dictionary_cache(Oid dictId)
{
    auto& c = caches();
    if (dictId < FirstUserOid) {
        if (auto* e = c.recent_dicts.get(dictId)) return e;
        if (auto* e = builtin_hit(c.dicts, ts::dict(dictId))) {
            c.recent_dicts.put(dictId, e);
            return e;
        }
    }
    auto d = ts::dict_of(objects_seen(), dictId);
    if (!d) elog(ERROR, "cache lookup failed for text search dictionary %u", dictId);
    // A dictionary's init looking this one up (a thesaurus's): its dependency.
    if (auto b = c.building.find(CurrentMemoryContext); b != c.building.end()) b->second.emplace_back(dictId, d);
    if (auto it = c.dicts.find(d.get()); it != c.dicts.end()) {
        const auto& deps = it->second.deps;
        const bool current = std::ranges::all_of(deps, [](const auto& x) { return ts::dict_of(objects_seen(), x.first) == x.second; });
        if (current) return it->second.entry;
        MemoryContextDelete(it->second.ctx);
        c.dicts.erase(it);
    }
    sweep();
    auto t = ts::template_of(objects_seen(), d->tmpl);
    if (!t) elog(ERROR, "cache lookup failed for text search template %u", d->tmpl);
    // The dictionary's context: its options, its init's state. Made under the
    // current one (the call's or, for a thesaurus's subdictionary, the
    // thesaurus's being made) until the init returns: an init that fails
    // jumps out and the context goes with the call's.
    MemoryContext ctx = AllocSetContextCreate(CurrentMemoryContext, "TS dictionary", ALLOCSET_SMALL_SIZES);
    c.building[ctx].clear();
    MemoryContext old = MemoryContextSwitchTo(ctx);
    auto* e = static_cast<TSDictionaryCacheEntry*>(palloc0(sizeof(TSDictionaryCacheEntry)));
    e->dictId = dictId;
    e->isvalid = true;
    e->dictCtx = ctx;
    e->lexizeOid = ts::function_oid(t->lexize);
    set_function(e->lexize, t->lexize);
    if (!t->init.empty()) {
        FmgrInfo init;
        set_function(init, t->init);
        // dictinitoption read back as PostgreSQL's ts_cache.c does: a number
        // an Integer or a Float again.
        List* options = NIL;
        if (!d->options.empty()) {
            options = deserialize_deflist(PointerGetDatum(cstring_to_text(ts::options_text(d->options).c_str())));
        }
        e->dictData = DatumGetPointer(FunctionCall1(&init, PointerGetDatum(options)));
    }
    MemoryContextSwitchTo(old);
    MemoryContextSetParent(ctx, nullptr);
    auto deps = std::move(c.building[ctx]);
    c.building.erase(ctx);
    c.dicts.emplace(d.get(), Slot<TSDictionaryCacheEntry>{d, e, ctx, std::move(deps)});
    return e;
}

TSConfigCacheEntry* lookup_ts_config_cache(Oid cfgId)
{
    auto& c = caches();
    if (cfgId < FirstUserOid) {
        if (auto* e = c.recent_configs.get(cfgId)) return e;
        if (auto* e = builtin_hit(c.configs, ts::config(cfgId))) {
            c.recent_configs.put(cfgId, e);
            return e;
        }
    }
    auto cfg = ts::config_of(objects_seen(), cfgId);
    if (!cfg) elog(ERROR, "cache lookup failed for text search configuration %u", cfgId);
    if (auto it = c.configs.find(cfg.get()); it != c.configs.end()) return it->second.entry;
    sweep();
    MemoryContext ctx = AllocSetContextCreate(nullptr, "TS configuration", ALLOCSET_SMALL_SIZES);
    auto* e = static_cast<TSConfigCacheEntry*>(MemoryContextAllocZero(ctx, sizeof(TSConfigCacheEntry)));
    e->cfgId = cfgId;
    e->isvalid = true;
    e->prsId = cfg->parser;
    // map[token type]: its dictionaries (ts_cache.c's: lenmap one past the greatest).
    int lenmap = 0;
    for (const auto& m: cfg->map) lenmap = std::max(lenmap, m.token + 1);
    e->lenmap = lenmap;
    e->map = static_cast<ListDictionary*>(MemoryContextAllocZero(ctx, sizeof(ListDictionary) * size_t(lenmap > 0 ? lenmap : 1)));
    for (const auto& m: cfg->map) {
        ListDictionary& l = e->map[m.token];
        l.len = int(m.dicts.size());
        l.dictIds = static_cast<Oid*>(MemoryContextAlloc(ctx, sizeof(Oid) * (m.dicts.empty() ? 1 : m.dicts.size())));
        for (size_t i = 0; i < m.dicts.size(); i++) l.dictIds[i] = m.dicts[i];
    }
    c.configs.emplace(cfg.get(), Slot<TSConfigCacheEntry>{cfg, e, ctx});
    return e;
}

// default_text_search_config's configuration (a name, maybe qualified).
Oid getTSCurrentConfig(bool emitError)
{
    auto& c = caches();
    const auto* env = pp::current_env();
    std::string name = "pg_catalog.english";
    if (env && env->setting) {
        if (auto v = env->setting("default_text_search_config")) name = *v;
    }
    // A name in pg_catalog (the default's) is the built-ins' whatever the
    // database: kept; another is looked up by the statement's objects.
    if (name == c.current_name && c.current_oid != InvalidOid) return c.current_oid;
    std::string_view schema, base = name;
    if (const auto dot = name.find('.'); dot != std::string::npos) {
        schema = std::string_view(name).substr(0, dot);
        base = std::string_view(name).substr(dot + 1);
    }
    const auto oid = ts::oid_of(objects_seen(), 'c', schema, base);
    if (!oid) {
        if (!emitError) return InvalidOid;
        ereport(ERROR, (errcode(ERRCODE_UNDEFINED_OBJECT),
                        errmsg("text search configuration \"%s\" does not exist", name.c_str())));
    }
    if (schema == "pg_catalog") {
        c.current_name = name;
        c.current_oid = *oid;
    }
    return *oid;
}

// ---- FTS3b: names (the thesaurus's subdictionary)

// SplitIdentifierString's: identifiers separated by dots, a quoted one as
// written ("" a quote), another down-cased; 42602 a malformed name.
List* stringToQualifiedNameList(const char* string, Node* escontext)
{
    (void) escontext;
    List* result = NIL;
    std::string_view s(string);
    size_t i = 0;
    auto bad = [&] { ereport(ERROR, (errcode(ERRCODE_INVALID_NAME), errmsg("invalid name syntax"))); };
    auto space = [&] { while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++; };
    space();
    if (i == s.size()) bad();
    for (;;) {
        std::string part;
        if (i < s.size() && s[i] == '"') {
            i++;
            for (;;) {
                if (i >= s.size()) bad();
                if (s[i] == '"') {
                    if (i + 1 < s.size() && s[i + 1] == '"') {
                        part += '"';
                        i += 2;
                        continue;
                    }
                    i++;
                    break;
                }
                part += s[i++];
            }
            if (part.empty()) bad();
        }
        else {
            while (i < s.size() && s[i] != '.' && s[i] != ' ' && s[i] != '\t' && s[i] != '\n' && s[i] != '\r') {
                const char ch = s[i++];
                part += (ch >= 'A' && ch <= 'Z') ? char(ch - 'A' + 'a') : ch;
            }
            if (part.empty()) bad();
        }
        result = lappend(result, makeString(pstrdup(part.c_str())));
        space();
        if (i == s.size()) break;
        if (s[i] != '.') bad();
        i++;
        space();
    }
    return result;
}

namespace {

Oid ts_named_oid(char kind, const char* what, List* names, bool missing_ok)
{
    const int n = list_length(names);
    if (n < 1 || n > 2) {
        ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR), errmsg("improper qualified name (too many dotted names)")));
    }
    const char* schema = n == 2 ? strVal(linitial(names)) : nullptr;
    const char* name = strVal(llast(names));
    const auto* objs = objects_seen();
    if (schema && !(objs ? objs->schema_exists(schema) : std::string_view(schema) == "pg_catalog")) {
        if (missing_ok) return InvalidOid;
        ereport(ERROR, (errcode(ERRCODE_UNDEFINED_SCHEMA), errmsg("schema \"%s\" does not exist", schema)));
    }
    if (auto oid = ts::oid_of(objs, kind, schema ? schema : "", name)) return *oid;
    if (!missing_ok) {
        const std::string shown = schema ? std::string(schema) + "." + name : std::string(name);
        ereport(ERROR, (errcode(ERRCODE_UNDEFINED_OBJECT), errmsg("text search %s \"%s\" does not exist", what, shown.c_str())));
    }
    return InvalidOid;
}

}

Oid get_ts_dict_oid(List* names, bool missing_ok) { return ts_named_oid('d', "dictionary", names, missing_ok); }
Oid get_ts_config_oid(List* names, bool missing_ok) { return ts_named_oid('c', "configuration", names, missing_ok); }
