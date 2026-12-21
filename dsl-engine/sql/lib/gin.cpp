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

#include "gin.hpp"
#include "jsonb_writ.hpp"
#include "jsonpath.hpp"
#include "pg_trgm.hpp"
#include "pg_tsearch.hpp"

#include <memoria/sql/array.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/dense_key.hpp>

#include <algorithm>

namespace memoria::sql {

std::optional<GinOpclass> gin_opclass(std::string_view name, TypeId column)
{
    if (name.empty()) {
        if (column == TypeId::jsonb) return GinOpclass::jsonb_ops;
        if (column == TypeId::array) return GinOpclass::array_ops;
        if (column == TypeId::tsvector) return GinOpclass::tsvector_ops;   // FTS4
        if (column == TypeId::tsquery) return GinOpclass::tsquery_ops;
        return std::nullopt;
    }
    if (name == "jsonb_ops") return GinOpclass::jsonb_ops;
    if (name == "jsonb_path_ops") return GinOpclass::jsonb_path_ops;
    if (name == "array_ops") return GinOpclass::array_ops;
    if (name == "gin_trgm_ops" || name == "gist_trgm_ops") return GinOpclass::trgm_ops;
    if (name == "tsvector_ops") return GinOpclass::tsvector_ops;
    if (name == "tsquery_ops") return GinOpclass::tsquery_ops;
    return std::nullopt;
}

std::string_view gin_opclass_name(GinOpclass c) noexcept
{
    switch (c) {
        case GinOpclass::jsonb_ops: return "jsonb_ops";
        case GinOpclass::jsonb_path_ops: return "jsonb_path_ops";
        case GinOpclass::array_ops: return "array_ops";
        case GinOpclass::trgm_ops: return "gin_trgm_ops";
        case GinOpclass::tsvector_ops: return "tsvector_ops";
        case GinOpclass::tsquery_ops: return "tsquery_ops";
    }
    return "";
}

// contrib/pg_trgm/trgm_regexp.c's trigramsMatchGraph (PostgreSQL 19.0; its
// license lib/pg_port/COPYRIGHT): a color trigram is present when one of its
// trigrams is; a breadth-first search from the initial state (0) for the
// final one (1) over the arcs of present color trigrams.
bool GinGraph::matches(std::span<const uint8_t> has, Scratch& w) const
{
    if (states.empty()) return false;
    w.active.assign(groups.size(), 0);
    size_t j = 0;
    for (size_t i = 0; i < groups.size(); i++) {
        const size_t end = std::min(j + size_t(groups[i]), has.size());
        for (size_t k = j; k < end; k++) {
            if (has[k]) {
                w.active[i] = 1;
                break;
            }
        }
        j += size_t(groups[i]);
    }
    w.seen.assign(states.size(), 0);
    w.queue.clear();
    w.seen[0] = 1;
    w.queue.push_back(0);
    for (size_t q = 0; q < w.queue.size(); q++) {
        for (const Arc& a: states[size_t(w.queue[q])]) {
            if (!w.active[size_t(a.color)]) continue;
            if (a.target == 1) return true;
            if (!w.seen[size_t(a.target)]) {
                w.seen[size_t(a.target)] = 1;
                w.queue.push_back(a.target);
            }
        }
    }
    return false;
}

bool gin_supports(GinOpclass c, GinStrategy s) noexcept
{
    switch (c) {
        case GinOpclass::jsonb_ops:
            return s == GinStrategy::contains || s == GinStrategy::exists || s == GinStrategy::exists_any || s == GinStrategy::exists_all
                   || s == GinStrategy::path_exists || s == GinStrategy::path_match;
        case GinOpclass::jsonb_path_ops:
            return s == GinStrategy::contains || s == GinStrategy::path_exists || s == GinStrategy::path_match;
        case GinOpclass::array_ops: return s == GinStrategy::contains || s == GinStrategy::overlap || s == GinStrategy::equal;
        case GinOpclass::trgm_ops:
            return s == GinStrategy::similarity || s == GinStrategy::word_similarity || s == GinStrategy::strict_word_similarity
                   || s == GinStrategy::like || s == GinStrategy::ilike || s == GinStrategy::equal
                   || s == GinStrategy::regex || s == GinStrategy::iregex;
        case GinOpclass::tsvector_ops: return s == GinStrategy::ts_match;
        case GinOpclass::tsquery_ops: return s == GinStrategy::contains || s == GinStrategy::contained;
    }
    return false;
}

std::string_view gin_strategy_op(GinStrategy s) noexcept
{
    switch (s) {
        case GinStrategy::contains: return "@>";
        case GinStrategy::exists: return "?";
        case GinStrategy::exists_any: return "?|";
        case GinStrategy::exists_all: return "?&";
        case GinStrategy::overlap: return "&&";
        case GinStrategy::equal: return "=";
        case GinStrategy::path_exists: return "@?";
        case GinStrategy::path_match: return "@@";
        case GinStrategy::similarity: return "%";
        case GinStrategy::word_similarity: return "%>";
        case GinStrategy::strict_word_similarity: return "%>>";
        case GinStrategy::like: return "~~";
        case GinStrategy::ilike: return "~~*";
        case GinStrategy::regex: return "~";
        case GinStrategy::iregex: return "~*";
        case GinStrategy::ts_match: return "@@";
        case GinStrategy::contained: return "<@";
    }
    return "";
}

namespace {

void sort_unique(std::vector<std::string>& v)
{
    std::ranges::sort(v);
    v.erase(std::unique(v.begin(), v.end()), v.end());
}

// jsonb_ops' flags (PostgreSQL's JGINFLAG_*).
constexpr char FlagKey = 0x01, FlagNull = 0x02, FlagBool = 0x03, FlagNum = 0x04, FlagStr = 0x05;
// jsonb_ops: a key's or a string's text too long for the index is its hash, the
// flag marked (make_text_key's JGINFLAG_HASHED; Q-R25: they were refused by the
// container, 54000). The rows found are rechecked. PostgreSQL hashes past 125
// bytes; here past the length no entry had (an index key's largest, 1720 bytes,
// less a RID's byte and the string's end): the entries stored before are
// unchanged.
constexpr char FlagHashed = 0x10;
constexpr size_t MaxTextEntry = 1717;

#if defined(LOGOS_WRIT_ORDERED_MAP) && defined(LOGOS_WRIT_VARIABLE_USER_DATATYPES)

using namespace jsonb_writ;

// A number's text as numeric_normalize's: no trailing zeros after the point, so
// equal numbers are one entry.
std::string normalized(const Numeric& n)
{
    auto t = format(Value::of_numeric(n)).value_or("");
    if (t.find('.') != std::string::npos) {
        while (!t.empty() && t.back() == '0') t.pop_back();
        if (!t.empty() && t.back() == '.') t.pop_back();
    }
    return t;
}

uint64_t hash_bytes(std::string_view s) noexcept;   // FNV-1a: stable, the entries are stored

// jsonb_ops's entry of a key or a string: a long text its 8-byte hash.
std::string text_entry(std::string e)
{
    if (e.size() <= 1 + MaxTextEntry || (e[0] != FlagKey && e[0] != FlagStr)) return e;
    const uint64_t h = hash_bytes(std::string_view(e).substr(1));
    std::string r(9, '\0');
    r[0] = char(e[0] | FlagHashed);
    for (int i = 0; i < 8; i++) r[size_t(1 + i)] = char(h >> (56 - 8 * i));
    return r;
}

// A scalar's entry (make_scalar_key): a string flagged as a key when it is an
// array's element (`?` finds it).
std::string scalar_entry(lw::AnyVal v, bool as_key)
{
    switch (kind_of(v)) {
        case Kind::null: return std::string(1, FlagNull);
        case Kind::boolean: return std::string{FlagBool, v.as_bool() ? 't' : 'f'};
        case Kind::number: return FlagNum + normalized(num_of(v));
        case Kind::string: return (as_key ? FlagKey : FlagStr) + std::string(str_of(v));
        default: return {};
    }
}

bool scalar(lw::AnyVal v)
{
    const Kind k = kind_of(v);
    return k != Kind::array && k != Kind::object;
}

// gin_extract_jsonb: the keys, the array elements (strings as keys), the values.
void jsonb_ops_entries(lw::AnyVal v, std::vector<std::string>& out)
{
    if (kind_of(v) == Kind::object) {
        const auto* m = map_of(v);
        for (uint64_t i = 0; i < m->size(); i++) {
            out.push_back(FlagKey + std::string(m->key_at(i)));
            const auto x = m->val_at(i);
            if (scalar(x)) out.push_back(scalar_entry(x, false));
            else jsonb_ops_entries(x, out);
        }
        return;
    }
    if (kind_of(v) == Kind::array) {
        const auto* a = arr_of(v);
        for (uint64_t i = 0; i < a->size(); i++) {
            const auto x = a->get(i);
            if (scalar(x)) out.push_back(scalar_entry(x, true));
            else jsonb_ops_entries(x, out);
        }
        return;
    }
    out.push_back(scalar_entry(v, true));   // a raw scalar: an array's element
}

uint64_t mix(uint64_t h, uint64_t x) noexcept
{
    h ^= x + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0xbf58476d1ce4e5b9ull;
}

uint64_t hash_bytes(std::string_view s) noexcept
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (char c: s) h = (h ^ uint8_t(c)) * 0x100000001b3ull;
    return h;
}

constexpr uint64_t PathSeed = 0x5bd1e995ull;

uint64_t path_step(uint64_t path, std::string_view key) noexcept { return mix(path, hash_bytes(key)); }

// A path's and a scalar's entry (the scalar's scalar_entry), 4 bytes.
std::string path_entry(uint64_t path, std::string_view scalar)
{
    const uint64_t h = mix(path, hash_bytes(scalar));
    const uint32_t h32 = uint32_t(h ^ (h >> 32));
    std::string e(4, '\0');
    for (int i = 0; i < 4; i++) e[size_t(i)] = char(h32 >> (24 - 8 * i));
    return e;
}

// gin_extract_jsonb_path: a scalar's entry the hash of its path's keys and its
// value (an array's element adds no key).
void jsonb_path_entries(lw::AnyVal v, uint64_t path, std::vector<std::string>& out)
{
    if (kind_of(v) == Kind::object) {
        const auto* m = map_of(v);
        for (uint64_t i = 0; i < m->size(); i++) jsonb_path_entries(m->val_at(i), path_step(path, m->key_at(i)), out);
        return;
    }
    if (kind_of(v) == Kind::array) {
        const auto* a = arr_of(v);
        for (uint64_t i = 0; i < a->size(); i++) jsonb_path_entries(a->get(i), path, out);
        return;
    }
    // Strings flagged alike wherever they are: a path's hash tells them apart.
    out.push_back(path_entry(path, scalar_entry(v, false)));
}

// ---- J5.3: a jsonpath's entries (jsonb_gin.c's extract_jsp_query)

// A path node: [type, operands...]; a chain [seq, items...] (lib/jsonpath_exec.cpp's Jsp).
struct Jp {
    lw::AnyVal node;
    const lw::ObjectArray* seq = nullptr;
    uint64_t at = 0;

    jsonpath::Jpi type() const noexcept { return jsonpath::Jpi(arr_of(node)->get(0).as_value<int32_t>()); }
    lw::AnyVal operand(uint64_t i) const noexcept { return arr_of(node)->get(i + 1); }
    bool has_next() const noexcept { return seq && at + 1 < seq->size(); }
    Jp next() const noexcept { return Jp{seq->get(at + 1), seq, at + 1}; }
};

Jp jp_of(lw::AnyVal v) noexcept
{
    const auto* a = arr_of(v);
    if (jsonpath::Jpi(a->get(0).as_value<int32_t>()) == jsonpath::Jpi::seq) return Jp{a->get(1), a, 1};
    return Jp{v};
}

// The path so far (JsonPathGinPath): jsonb_ops' items (the keys, null for a
// wildcard; the last item's type), jsonb_path_ops' hash.
struct JpPath {
    std::vector<std::optional<std::string>> keys;
    jsonpath::Jpi last = jsonpath::Jpi::root;
    bool rooted = true;     // no item yet
    uint64_t hash = PathSeed;
};

class JpExtract {
public:
    JpExtract(GinOpclass c, bool lax, GinQuery& q): c_(c), lax_(lax), q_(q) {}

    using N = std::optional<uint32_t>;

    // extract_jsp_path_expr: EXISTS(jsp), or jsp == scalar.
    N path_expr(JpPath path, Jp jsp, const std::optional<std::string>& scalar)
    {
        std::vector<uint32_t> nodes;
        bool supported = true;
        for (;;) {
            using jsonpath::Jpi;
            const Jpi t = jsp.type();
            if (t == Jpi::current) {}
            else if (t == Jpi::filter) {
                if (auto f = bool_expr(path, jp_of(jsp.operand(0)), false)) nodes.push_back(*f);
            }
            else if (!add_path_item(path, jsp)) {
                supported = false;
                break;
            }
            if (!jsp.has_next()) break;
            jsp = jsp.next();
        }
        if (supported) extract_nodes(path, scalar, nodes);
        if (nodes.empty()) return std::nullopt;
        if (nodes.size() == 1) return nodes[0];
        return node(GinQuery::Node::Kind::and_, std::move(nodes));
    }

    // extract_jsp_bool_expr.
    N bool_expr(const JpPath& path, Jp jsp, bool negated)
    {
        using jsonpath::Jpi;
        switch (jsp.type()) {
            case Jpi::and_: case Jpi::or_: {
                const bool is_and = negated ^ (jsp.type() == Jpi::and_);
                const N l = bool_expr(path, jp_of(jsp.operand(0)), negated);
                const N r = bool_expr(path, jp_of(jsp.operand(1)), negated);
                if (!l || !r) {
                    // An or needs both; an and's other arm is the recheck's.
                    if (!is_and) return std::nullopt;
                    return l ? l : r;
                }
                return node(is_and ? GinQuery::Node::Kind::and_ : GinQuery::Node::Kind::or_, {*l, *r});
            }
            case Jpi::not_: return bool_expr(path, jp_of(jsp.operand(0)), !negated);
            case Jpi::exists:
                if (negated) return std::nullopt;
                return path_expr(path, jp_of(jsp.operand(0)), std::nullopt);
            case Jpi::equal: {
                if (negated) return std::nullopt;
                const Jp l = jp_of(jsp.operand(0)), r = jp_of(jsp.operand(1));
                const Jp* sc;
                const Jp* pa;
                if (is_scalar(l) && !l.has_next()) { sc = &l; pa = &r; }
                else if (is_scalar(r) && !r.has_next()) { sc = &r; pa = &l; }
                else return std::nullopt;
                return path_expr(path, *pa, literal(*sc));
            }
            default: return std::nullopt;
        }
    }

private:
    GinOpclass c_;
    bool lax_;
    GinQuery& q_;

    static bool is_scalar(const Jp& j) noexcept
    {
        using jsonpath::Jpi;
        const Jpi t = j.type();
        return t == Jpi::null_ || t == Jpi::string || t == Jpi::numeric || t == Jpi::boolean;
    }

    // A literal's scalar_entry as a value (FlagStr for a string: as a key decided later).
    static std::string literal(const Jp& j)
    {
        using jsonpath::Jpi;
        switch (j.type()) {
            case Jpi::null_: return std::string(1, FlagNull);
            case Jpi::boolean: return std::string{FlagBool, j.operand(0).as_bool() ? 't' : 'f'};
            default: return scalar_entry(j.operand(0), false);
        }
    }

    uint32_t node(GinQuery::Node::Kind k, std::vector<uint32_t> args)
    {
        q_.nodes.push_back(GinQuery::Node{k, 0, std::move(args)});
        return uint32_t(q_.nodes.size() - 1);
    }

    uint32_t entry(std::string e)
    {
        if (c_ == GinOpclass::jsonb_ops) e = text_entry(std::move(e));
        auto it = std::ranges::find(q_.entries, e);
        const uint32_t i = uint32_t(it - q_.entries.begin());
        if (it == q_.entries.end()) q_.entries.push_back(std::move(e));
        q_.nodes.push_back(GinQuery::Node{GinQuery::Node::Kind::entry, i, {}});
        return uint32_t(q_.nodes.size() - 1);
    }

    bool add_path_item(JpPath& path, const Jp& jsp)
    {
        using jsonpath::Jpi;
        const Jpi t = jsp.type();
        if (c_ == GinOpclass::jsonb_ops) {
            switch (t) {
                case Jpi::root: path.keys.clear(); path.rooted = true; path.last = t; return true;
                case Jpi::key: path.keys.emplace_back(std::string(str_of(jsp.operand(0)))); break;
                case Jpi::any: case Jpi::any_key: case Jpi::any_array: case Jpi::index_array: path.keys.emplace_back(); break;
                default: return false;
            }
            path.rooted = false;
            path.last = t;
            return true;
        }
        switch (t) {
            case Jpi::root: path.hash = PathSeed; return true;
            case Jpi::key: path.hash = path_step(path.hash, str_of(jsp.operand(0))); return true;
            case Jpi::index_array: case Jpi::any_array: return true;
            default: return false;
        }
    }

    // jsonb_ops__extract_nodes, jsonb_path_ops__extract_nodes: an EXISTS adds
    // nothing; an equality its path's keys and its value.
    void extract_nodes(const JpPath& path, const std::optional<std::string>& scalar, std::vector<uint32_t>& nodes)
    {
        if (!scalar) return;
        if (c_ == GinOpclass::jsonb_path_ops) {
            nodes.push_back(entry(path_entry(path.hash, *scalar)));
            return;
        }
        for (const auto& k: path.keys) {
            if (k) nodes.push_back(entry(FlagKey + *k));
        }
        if ((*scalar)[0] != FlagStr) {
            nodes.push_back(entry(*scalar));
            return;
        }
        // A string an array's element is a key's entry: which one is known only when
        // the path ends in an array's item, or at the root (a raw scalar).
        using jsonpath::Jpi;
        enum { no, yes, maybe } as_key;
        if (lax_) as_key = maybe;
        else if (path.rooted) as_key = yes;
        else if (path.last == Jpi::any_array || path.last == Jpi::index_array) as_key = yes;
        else if (path.last == Jpi::any) as_key = maybe;
        else as_key = no;
        const std::string key = FlagKey + scalar->substr(1);
        if (as_key == maybe) nodes.push_back(node(GinQuery::Node::Kind::or_, {entry(key), entry(*scalar)}));
        else nodes.push_back(entry(as_key == yes ? key : *scalar));
    }
};

Expected<void> jsonpath_query(GinOpclass c, GinStrategy s, std::string_view image, GinQuery& q)
{
    std::vector<uint64_t> buffer;
    LOGOS_TRY(auto root, root_of(image, buffer));
    const auto* top = arr_of(root);
    const bool lax = !top->get(0).as_bool();
    JpExtract x(c, lax, q);
    const Jp jsp = jp_of(top->get(1));
    const auto n = s == GinStrategy::path_exists ? x.path_expr(JpPath{}, jsp, std::nullopt) : x.bool_expr(JpPath{}, jsp, false);
    if (!n || q.entries.empty()) {
        // No entry: every row (GIN_SEARCH_MODE_ALL).
        q.entries.clear();
        q.nodes.clear();
        q.mode = GinQuery::Mode::scan;
        return {};
    }
    // The root last.
    if (*n + 1 != q.nodes.size()) q.nodes.push_back(GinQuery::Node{GinQuery::Node::Kind::and_, 0, {*n}});
    q.mode = GinQuery::Mode::tree;
    return {};
}

Expected<std::vector<std::string>> jsonb_entries(GinOpclass c, std::string_view image)
{
    std::vector<uint64_t> buffer;
    LOGOS_TRY(auto root, root_of(image, buffer));
    std::vector<std::string> out;
    if (c == GinOpclass::jsonb_ops) {
        jsonb_ops_entries(root, out);
        for (auto& e: out) e = text_entry(std::move(e));
    }
    else jsonb_path_entries(root, PathSeed, out);
    sort_unique(out);
    return out;
}

#else

Expected<void> jsonpath_query(GinOpclass, GinStrategy, std::string_view, GinQuery&)
{
    return sql_error("0A000", "jsonb needs a newer Logos (the ordered Writ map and variable-size user datatypes)");
}

Expected<std::vector<std::string>> jsonb_entries(GinOpclass, std::string_view)
{
    return sql_error("0A000", "jsonb needs a newer Logos (the ordered Writ map and variable-size user datatypes)");
}

#endif

}

Expected<std::vector<std::string>> gin_entries(GinOpclass c, const Value& v)
{
    if (v.null) return std::vector<std::string>{};
    if (c == GinOpclass::trgm_ops) return trgm::gin_entries(v.s);
    if (c == GinOpclass::tsvector_ops) return tsearch::gin_vector_entries(v.s);   // FTS4
    if (c == GinOpclass::tsquery_ops) return tsearch::gin_query_lexemes(v.s);
    if (c == GinOpclass::array_ops) {
        // ginarrayextract: the distinct non-NULL elements, as their keys' bytes.
        std::vector<std::string> out;
        if (auto a = ArrayView::of(v.s)) {
            for (const Value& e: *a) {
                if (e.null) continue;
                std::string k;
                dense::key_append(e, k);
                // An element too long for the index: its hash, after a byte no
                // key starts with (Q-R25; rechecked, as jsonb_ops's).
                if (k.size() > 1 + MaxTextEntry) {
                    const uint64_t h = hash_bytes(k);
                    k.assign(1, '\xff');
                    for (int i = 0; i < 8; i++) k.push_back(char(h >> (56 - 8 * i)));
                }
                out.push_back(std::move(k));
            }
        }
        sort_unique(out);
        return out;
    }
    return jsonb_entries(c, v.s);
}

Expected<GinQuery> gin_query(GinOpclass c, GinStrategy s, const Value& q)
{
    GinQuery r;
    if (q.null) {
        r.mode = GinQuery::Mode::none;   // the operator is NULL: no row
        return r;
    }
    switch (s) {
        case GinStrategy::similarity: case GinStrategy::word_similarity: case GinStrategy::strict_word_similarity:
        case GinStrategy::like: case GinStrategy::ilike: case GinStrategy::regex: case GinStrategy::iregex:
            return make_error(ErrorCode::INVALID_ARGUMENT, "pg_trgm's queries are trgm::gin_query's (the session's thresholds)");
        case GinStrategy::exists:
            r.entries.push_back(text_entry(FlagKey + std::string(q.s)));
            return r;
        case GinStrategy::exists_any: case GinStrategy::exists_all: {
            // The text array's non-NULL elements as keys; ?| of none finds no row, ?& of
            // none every row.
            if (auto a = ArrayView::of(q.s)) {
                for (const Value& e: *a) {
                    if (!e.null) r.entries.push_back(text_entry(FlagKey + std::string(e.s)));
                }
            }
            sort_unique(r.entries);
            if (s == GinStrategy::exists_any) r.mode = r.entries.empty() ? GinQuery::Mode::none : GinQuery::Mode::any;
            else if (r.entries.empty()) r.mode = GinQuery::Mode::scan;
            return r;
        }
        case GinStrategy::path_exists: case GinStrategy::path_match: {
            LOGOS_TRY_VOID(jsonpath_query(c, s, q.s, r));
            return r;
        }
        case GinStrategy::ts_match: return tsearch::gin_match_query(q.s);   // FTS4
        case GinStrategy::contained:
            // tsquery col <@ x: col's lexemes among x's (none: every row); no
            // posting list says that: the scan.
            r.mode = GinQuery::Mode::scan;
            return r;
        case GinStrategy::contains: case GinStrategy::equal: case GinStrategy::overlap: {
            if (c == GinOpclass::trgm_ops) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "pg_trgm's queries are trgm::gin_query's");
            }
            LOGOS_TRY(r.entries, gin_entries(c, q));
            if (s == GinStrategy::overlap) r.mode = r.entries.empty() ? GinQuery::Mode::none : GinQuery::Mode::any;
            else if (r.entries.empty()) r.mode = GinQuery::Mode::scan;
            return r;
        }
    }
    return r;
}

}
