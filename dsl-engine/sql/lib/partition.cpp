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

// Partitions (docs/sql-fts-extensions-design.md, P1b): a partitioned table's
// tree made from the catalog, a row's partition (PostgreSQL's
// get_partition_for_tuple), the texts PostgreSQL shows of a key and a bound.

#include "engine.hpp"

#include <memoria/sql/dense_key.hpp>
#include <memoria/sql/parser.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <optional>
#include <unordered_map>
#include <limits>

namespace memoria::sql {

namespace {

// PostgreSQL's partition hashing (partbounds.c, hashfn.h).
constexpr uint64_t HashPartitionSeed = 0x7A5B22367996DCFDull;

uint64_t hash_combine64(uint64_t a, uint64_t b) noexcept
{
    a ^= b + 0x49a0f4dd15e5a8e3ull + (a << 54) + (a >> 7);
    return a;
}

uint64_t hash_int8(int64_t v, uint64_t seed) noexcept
{
    // hashint8extended: the halves folded, the sign's way.
    uint32_t lo = uint32_t(v);
    const uint32_t hi = uint32_t(uint64_t(v) >> 32);
    lo ^= v >= 0 ? hi : ~hi;
    return pg_hash_uint32_extended(lo, seed);
}

uint64_t hash_float8(double d, uint64_t seed) noexcept
{
    // hashfloat8extended: 0 and -0 the seed, every NaN one.
    if (d == 0.0) return seed;
    if (std::isnan(d)) d = std::numeric_limits<double>::quiet_NaN();
    char b[sizeof(double)];
    std::memcpy(b, &d, sizeof d);
    return pg_hash_any_extended(std::string_view(b, sizeof b), seed);
}

// A key value's extended hash by its type's hash operator class.
Expected<uint64_t> key_hash(const Value& v, uint64_t seed)
{
    switch (v.type) {
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::date:
            return pg_hash_uint32_extended(uint32_t(int32_t(v.i)), seed);
        case TypeId::oid:
            return pg_hash_uint32_extended(uint32_t(v.i), seed);
        case TypeId::boolean:
            return pg_hash_uint32_extended(uint32_t(int32_t(v.b ? 1 : 0)), seed);
        case TypeId::int8:
        case TypeId::timestamp:
        case TypeId::timestamptz:
        case TypeId::time:
            return hash_int8(v.i, seed);
        case TypeId::float4:
        case TypeId::float8:
            return hash_float8(v.f, seed);
        case TypeId::text:
        case TypeId::varchar:
        case TypeId::name:
        case TypeId::bytea:
        case TypeId::uuid:
            return pg_hash_any_extended(v.s, seed);
        case TypeId::bpchar: {
            std::string_view s = v.s;   // bcTruelen: without its trailing spaces
            while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
            return pg_hash_any_extended(s, seed);
        }
        default:
            return sql_error("0A000", std::format("hash partitioning of type {} is not supported", type_name(SqlType{v.type})));
    }
}

// The sign of (bound - key) over the key's columns (partition_rbound_datum_cmp).
int range_cmp(const std::vector<PartDatum>& bound, std::span<const Value> keys) noexcept
{
    for (size_t i = 0; i < bound.size() && i < keys.size(); i++) {
        if (bound[i].kind == 'n') return -1;
        if (bound[i].kind == 'x') return 1;
        const int c = compare(bound[i].value, keys[i]);
        if (c) return c < 0 ? -1 : 1;
    }
    return 0;
}

// A bound's value of an expression as stored (a literal, a signed number,
// MINVALUE, MAXVALUE) of the key's type.
Expected<PartDatum> datum_of(const ast::Expr& e, const SqlType& type, TextPool& pool)
{
    PartDatum d;
    if (e.kind == ast::EK::column && e.qual.empty()) {
        if (e.text == "minvalue") {
            d.kind = 'n';
            return d;
        }
        if (e.text == "maxvalue") {
            d.kind = 'x';
            return d;
        }
    }
    std::string text;
    if (e.kind == ast::EK::literal) {
        if (e.lit == ast::Lit::null) {
            d.null = true;
            return d;
        }
        text = e.text;
    }
    else if (e.kind == ast::EK::unary && e.op == "-" && e.args.size() == 1 && e.args[0]->kind == ast::EK::literal) {
        text = "-" + e.args[0]->text;
    }
    else {
        return sql_error("XX000", "a partition bound's value is not a literal");
    }
    // The value's text in the pool (parse_value's text may be a view of it).
    LOGOS_TRY(d.value, parse_value(pool.keep(std::move(text)), type, pool));
    d.text = format(d.value).value_or("");
    dense::key_append(d.value, d.bytes);
    return d;
}

struct Builder {
    Storage& st;
    Storage::Contents c;
    std::shared_ptr<const Table> root;
    std::shared_ptr<TextPool> pool = std::make_shared<TextPool>();
    std::shared_ptr<PartTree> tree = std::make_shared<PartTree>();
    std::vector<SqlType> pts;

    Expected<std::shared_ptr<PartNode>> node(uint64_t oid, const std::string& key, const ast::PartSpecDef& spec)
    {
        auto n = std::make_shared<PartNode>();
        n->oid = oid;
        n->key = key;
        n->strategy = spec.strategy == "list" ? 'l' : spec.strategy == "range" ? 'r' : 'h';
        for (const auto& k: spec.keys) {
            PartKey pk;
            pk.collation = k.collation;
            pk.opclass = k.opclass;
            if (!k.col.empty()) {
                pk.col = root->find(k.col);
                if (pk.col < 0) return sql_error("XX000", std::format("a partition key's column \"{}\" is not the table's", k.col));
                pk.type = root->cols[size_t(pk.col)].type;
                pk.name = root->cols[size_t(pk.col)].name;
            }
            else {
                pk.expr = k.expr;
                Binder b(st, *pool, pts);
                LOGOS_TRY(pk.bound, b.bind_over_table(*k.expr, *root, root->name, nullptr, "PARTITION BY"));
                pk.type = pk.bound->type;
            }
            if (!pk.collation.empty()) {
                // pg_get_partkeydef: a collation not the key's own, its name quoted.
                auto id = collation_named(pk.collation);
                if (id && *id == pk.type.coll) pk.collation.clear();
                else if (pk.collation.find('.') == std::string::npos) pk.collation = quote_ident_text(pk.collation);
            }
            n->keys.push_back(std::move(pk));
        }
        std::vector<const Table*> parts;
        for (const auto& t: c.tables) {
            if (t->part_parent == oid) parts.push_back(t.get());
        }
        std::ranges::sort(parts, {}, &Table::oid);
        for (const auto* v: parts) {
            // E4: a partition of another column order than the root's.
            {
                std::vector<int> at(v->cols.size(), -1);
                bool same = v->cols.size() == root->cols.size();
                for (size_t i = 0; i < v->cols.size(); i++) {
                    at[i] = column_at(*root, attnum_of(*v, i));
                    same &= at[i] == int(i);
                }
                if (!same) {
                    std::vector<int> inv(root->cols.size(), -1);
                    for (size_t i = 0; i < at.size(); i++) {
                        if (at[i] >= 0) inv[size_t(at[i])] = int(i);
                    }
                    tree->inverse.insert_or_assign(v->oid, std::move(inv));
                    tree->orders.insert_or_assign(v->oid, std::move(at));
                }
            }
            PartChild ch;
            ch.oid = v->oid;
            ch.key = rel_key(v->schema, v->name);
            const auto& b = *v->part_bound;
            ch.kind = b.kind;
            auto datums = [&](const std::vector<ast::ExprP>& es, std::vector<PartDatum>& out, bool one_key) -> Expected<void> {
                for (size_t i = 0; i < es.size(); i++) {
                    const auto& t = n->keys[one_key ? 0 : std::min(i, n->keys.size() - 1)].type;
                    LOGOS_TRY(auto d, datum_of(*es[i], t, *pool));
                    out.push_back(std::move(d));
                }
                return {};
            };
            LOGOS_TRY_VOID(datums(b.values, ch.values, true));
            LOGOS_TRY_VOID(datums(b.lower, ch.lower, false));
            LOGOS_TRY_VOID(datums(b.upper, ch.upper, false));
            for (const auto& [name, val]: b.hash) {
                if (name == "modulus") ch.modulus = val.first;
                else if (name == "remainder") ch.remainder = val.first;
            }
            if (v->part_spec) {
                LOGOS_TRY(auto sub, node(v->oid, ch.key, *v->part_spec));
                ch.sub = std::move(sub);
            }
            else {
                // A leaf: its NOT NULLs and CHECKs (its table's), bound over its row.
                PartRel rel;
                rel.name = v->name;
                rel.key = ch.key;
                rel.table = st.table(ch.key);
                rel.not_null.resize(v->cols.size());
                for (size_t i = 0; i < v->cols.size(); i++) rel.not_null[i] = v->cols[i].not_null;
                for (const auto& ck: v->checks) {
                    Binder b(st, *pool, pts);
                    LOGOS_TRY(auto e, b.bind_check_over(*ck.expr, *v));
                    rel.checks.emplace_back(ck.name, std::move(e));
                }
                std::ranges::stable_sort(rel.checks, {}, &std::pair<std::string, std::shared_ptr<BExpr>>::first);
                tree->rels.insert_or_assign(v->oid, std::move(rel));
            }
            n->children.push_back(std::move(ch));
        }
        // The routing tables.
        int64_t greatest = 0;
        n->int_list = n->strategy == 'l' && !n->keys.empty()
                      && (n->keys[0].type.id == TypeId::int2 || n->keys[0].type.id == TypeId::int4 || n->keys[0].type.id == TypeId::int8);
        for (size_t i = 0; i < n->children.size(); i++) {
            const auto& ch = n->children[i];
            if (ch.kind == 'd') n->def = int(i);
            else if (ch.kind == 'l') {
                for (const auto& d: ch.values) {
                    if (d.null) n->list_null = int(i);
                    else {
                        n->list.emplace(d.bytes, i);
                        if (n->int_list) n->list_ints.emplace(d.value.i, i);
                    }
                }
            }
            else if (ch.kind == 'r') n->ranges.push_back(i);
            else if (ch.kind == 'h') greatest = std::max(greatest, ch.modulus);
        }
        std::ranges::sort(n->ranges, [&](size_t a, size_t b) {
            const auto& la = n->children[a].lower;
            const auto& lb = n->children[b].lower;
            for (size_t k = 0; k < la.size() && k < lb.size(); k++) {
                if (la[k].kind != lb[k].kind) {
                    auto rank = [](char x) { return x == 'n' ? 0 : x == 'v' ? 1 : 2; };
                    return rank(la[k].kind) < rank(lb[k].kind);
                }
                if (la[k].kind != 'v') continue;
                const int r = compare(la[k].value, lb[k].value);
                if (r) return r < 0;
            }
            return false;
        });
        // PostgreSQL's partition-bound order (partition_bounds_create's).
        if (n->strategy == 'r') n->order = n->ranges;
        else if (n->strategy == 'h') {
            for (size_t i = 0; i < n->children.size(); i++) {
                if (n->children[i].kind == 'h') n->order.push_back(i);
            }
            std::ranges::stable_sort(n->order, [&](size_t a, size_t b) {
                const auto& x = n->children[a];
                const auto& y = n->children[b];
                return x.modulus != y.modulus ? x.modulus < y.modulus : x.remainder < y.remainder;
            });
        }
        else {
            // LIST: the values sorted, a child at its least; the NULL's then.
            std::vector<std::pair<const PartDatum*, size_t>> vals;
            for (size_t i = 0; i < n->children.size(); i++) {
                for (const auto& d: n->children[i].values) {
                    if (!d.null) vals.emplace_back(&d, i);
                }
            }
            std::ranges::stable_sort(vals, [](const auto& a, const auto& b) { return compare(a.first->value, b.first->value) < 0; });
            std::vector<uint8_t> placed(n->children.size());
            for (const auto& [d, i]: vals) {
                if (!placed[i]) {
                    placed[i] = 1;
                    n->order.push_back(i);
                }
            }
            if (n->list_null >= 0 && !placed[size_t(n->list_null)]) n->order.push_back(size_t(n->list_null));
        }
        if (n->def >= 0) n->order.push_back(size_t(n->def));
        if (greatest > 0) {
            n->hash.assign(size_t(greatest), -1);
            for (size_t i = 0; i < n->children.size(); i++) {
                const auto& ch = n->children[i];
                if (ch.kind != 'h' || ch.modulus <= 0) continue;
                for (int64_t r = ch.remainder; r < greatest; r += ch.modulus) n->hash[size_t(r)] = int(i);
            }
        }
        return n;
    }

    void index(const PartNode& n)
    {
        tree->nodes.emplace(n.oid, &n);
        const auto first = uint32_t(tree->leaves.size());
        for (size_t i = 0; i < n.children.size(); i++) tree->parent.emplace(n.children[i].oid, std::make_pair(&n, i));
        for (size_t i: n.order) {
            const auto& ch = n.children[i];
            if (ch.sub) index(*ch.sub);
            else {
                tree->leaves.push_back(ch.oid);
                tree->tags.emplace(ch.oid, uint32_t(tree->leaves.size()));
                if (auto r = tree->rels.find(ch.oid); r != tree->rels.end()) r->second.tag = uint32_t(tree->leaves.size());
            }
        }
        tree->spans.emplace(n.oid, std::make_pair(first, uint32_t(tree->leaves.size())));
    }
};

}   // namespace

Expected<std::shared_ptr<const PartTree>> partition_tree(Storage& st, uint64_t oid)
{
    auto& cache = st.part_trees_;
    if (cache.version != st.version()) {
        cache.by_oid.clear();
        cache.version = st.version();
    }
    if (auto it = cache.by_oid.find(oid); it != cache.by_oid.end()) return it->second;
    Builder b{st, st.contents(), {}};
    // The root: up the partitions' parents to a table.
    uint64_t r = oid;
    for (int depth = 0; depth < 1000; depth++) {
        const Table* up = nullptr;
        for (const auto& t: b.c.tables) {
            if (t->oid == r && t->partition()) up = t.get();
        }
        if (!up) break;
        r = up->part_parent;
    }
    for (const auto& t: b.c.tables) {
        if (t->oid == r && t->part_spec) b.root = t;
    }
    if (!b.root) {
        cache.by_oid.emplace(oid, nullptr);
        return std::shared_ptr<const PartTree>();
    }
    LOGOS_TRY(auto root, b.node(b.root->oid, rel_key(b.root->schema, b.root->name), *b.root->part_spec));
    b.tree->root = std::move(root);
    b.tree->pool = b.pool;
    b.tree->root_cols = b.root->cols.size();
    b.index(*b.tree->root);
    std::shared_ptr<const PartTree> t = b.tree;
    cache.by_oid[b.root->oid] = t;
    for (const auto& [o, _]: t->parent) cache.by_oid[o] = t;
    return t;
}

Expected<int> partition_child(const PartNode& n, std::span<const Value> keys)
{
    switch (n.strategy) {
        case 'l': {
            if (keys[0].null) return n.list_null >= 0 ? n.list_null : n.def;
            if (n.int_list) {
                auto it = n.list_ints.find(keys[0].i);
                return it != n.list_ints.end() ? int(it->second) : n.def;
            }
            std::string b;
            dense::key_append(keys[0], b);
            if (auto it = n.list.find(b); it != n.list.end()) return int(it->second);
            return n.def;
        }
        case 'r': {
            // A NULL in a range key: the DEFAULT's (PostgreSQL's).
            for (const auto& k: keys) {
                if (k.null) return n.def;
            }
            // The last child whose lower bound is at or below the key.
            size_t lo = 0, hi = n.ranges.size();
            while (lo < hi) {
                const size_t mid = (lo + hi) / 2;
                if (range_cmp(n.children[n.ranges[mid]].lower, keys) <= 0) lo = mid + 1;
                else hi = mid;
            }
            if (lo > 0) {
                const auto& ch = n.children[n.ranges[lo - 1]];
                if (range_cmp(ch.upper, keys) > 0) return int(n.ranges[lo - 1]);
            }
            return n.def;
        }
        default: {
            if (n.hash.empty()) return -1;
            LOGOS_TRY(const uint64_t h, partition_row_hash(keys));
            return n.hash[size_t(h % uint64_t(n.hash.size()))];
        }
    }
}

Expected<uint64_t> partition_row_hash(std::span<const Value> keys)
{
    uint64_t h = 0;
    for (const auto& k: keys) {
        if (k.null) continue;
        LOGOS_TRY(auto kh, key_hash(k, HashPartitionSeed));
        h = hash_combine64(h, kh);
    }
    return h;
}

Expected<void> partition_keys(const PartNode& n, const Row& row, Ctx& ctx, std::vector<Value>& keys)
{
    keys.clear();
    for (const auto& k: n.keys) {
        if (k.col >= 0) keys.push_back(row[size_t(k.col)]);
        else {
            LOGOS_TRY(auto v, eval(*k.bound, row, ctx));
            keys.push_back(v);
        }
    }
    return {};
}

Expected<uint64_t> partition_route(const PartTree& tree, const Row& row, Ctx& ctx, const PartNode** failed)
{
    const PartNode* n = tree.root.get();
    // A level's keys on the stack (a vector a row cost an allocation: 10 % of
    // an INSERT's routing).
    Value kv[8];
    std::vector<Value> more;
    for (int depth = 0; n && depth < 1000; depth++) {
        const size_t nk = n->keys.size();
        Value* keys = kv;
        if (nk > std::size(kv)) {
            more.resize(nk);
            keys = more.data();
        }
        for (size_t k = 0; k < nk; k++) {
            const auto& key = n->keys[k];
            if (key.col >= 0) keys[k] = row[size_t(key.col)];
            else {
                LOGOS_TRY(keys[k], eval(*key.bound, row, ctx));
            }
        }
        LOGOS_TRY(const int i, partition_child(*n, std::span<const Value>(keys, nk)));
        if (i < 0) {
            if (failed) *failed = n;
            return uint64_t(0);
        }
        const auto& ch = n->children[size_t(i)];
        if (!ch.sub) return ch.oid;
        n = ch.sub.get();
    }
    if (failed) *failed = n;
    return uint64_t(0);
}

Expected<bool> partition_row_in(const PartTree& tree, const Row& row, Ctx& ctx, uint64_t oid)
{
    const PartNode* failed = nullptr;
    LOGOS_TRY(uint64_t leaf, partition_route(tree, row, ctx, &failed));
    for (uint64_t o = leaf ? leaf : failed ? failed->oid : 0; o;) {
        if (o == oid) return true;
        auto it = tree.parent.find(o);
        o = it == tree.parent.end() ? 0 : it->second.first->oid;
    }
    return false;
}

std::vector<uint64_t> partition_subtree(const PartTree& tree, uint64_t oid)
{
    std::vector<uint64_t> r;
    auto it = tree.nodes.find(oid);
    if (it == tree.nodes.end()) return r;
    for (const auto& c: it->second->children) {
        r.push_back(c.oid);
        auto sub = partition_subtree(tree, c.oid);
        r.insert(r.end(), sub.begin(), sub.end());
    }
    return r;
}

std::string partition_value_text(const PartDatum& d, const SqlType& type)
{
    if (d.kind == 'n') return "MINVALUE";
    if (d.kind == 'x') return "MAXVALUE";
    if (d.null) return "NULL";
    const std::string& v = d.text;
    switch (type.id) {
        case TypeId::int4:
            if (!v.empty() && v[0] != '-') return v;
            break;
        case TypeId::numeric:
            if (!v.empty() && std::isdigit(uint8_t(v[0])) && v.find_first_of("eE.") != std::string::npos) return v;
            break;
        case TypeId::boolean:
            return v == "t" || v == "true" ? "true" : "false";
        default:
            break;
    }
    std::string r = "'";
    for (char ch: v) {
        if (ch == '\'') r += '\'';
        r += ch;
    }
    return r + "'";
}

std::string partition_bound_text(const PartChild& c, const PartNode& parent)
{
    auto list = [&](const std::vector<PartDatum>& ds, bool one_key) {
        std::string r;
        for (size_t i = 0; i < ds.size(); i++) {
            r += (i ? ", " : "") + partition_value_text(ds[i], parent.keys[one_key ? 0 : std::min(i, parent.keys.size() - 1)].type);
        }
        return r;
    };
    switch (c.kind) {
        case 'l': return "FOR VALUES IN (" + list(c.values, true) + ")";
        case 'r': return "FOR VALUES FROM (" + list(c.lower, false) + ") TO (" + list(c.upper, false) + ")";
        case 'h': return std::format("FOR VALUES WITH (modulus {}, remainder {})", c.modulus, c.remainder);
        default: return "DEFAULT";
    }
}

std::string partition_key_text(const PartNode& n)
{
    std::string r = n.strategy == 'l' ? "LIST (" : n.strategy == 'r' ? "RANGE (" : "HASH (";
    for (size_t i = 0; i < n.keys.size(); i++) {
        const auto& k = n.keys[i];
        if (i) r += ", ";
        if (k.expr) {
            // pg_get_partkeydef: a call as it is, another expression in parentheses.
            const auto t = expr_sql_text(*k.expr);
            r += k.expr->kind == ast::EK::func ? t : "(" + t + ")";
        }
        else {
            r += quote_ident_text(k.name);
        }
        if (!k.collation.empty()) r += " COLLATE " + k.collation;
        if (!k.opclass.empty()) r += " " + k.opclass;
    }
    return r + ")";
}

namespace {

// get_const_expr's (showtype 0): a value and its type's label unless an int4,
// a numeric that looks like one, a boolean.
std::string const_expr(const PartDatum& d, const SqlType& type)
{
    std::string r = partition_value_text(d, type);
    bool label = true;
    if (type.id == TypeId::boolean) label = false;
    else if (type.id == TypeId::int4) label = r.starts_with('\'');
    else if (type.id == TypeId::numeric) label = r.starts_with('\'') || type.mod >= 0;
    if (label) r += "::" + type_name(type);
    return r;
}

std::string key_text(const PartKey& k)
{
    return k.expr ? expr_sql_text(*k.expr) : quote_ident_text(k.name);
}

std::string and_of(const std::vector<std::string>& xs)
{
    if (xs.size() == 1) return xs[0];
    std::string r = "(";
    for (size_t i = 0; i < xs.size(); i++) r += (i ? " AND " : "") + xs[i];
    return r + ")";
}

std::string or_of(const std::vector<std::string>& xs)
{
    if (xs.size() == 1) return xs[0];
    std::string r = "(";
    for (size_t i = 0; i < xs.size(); i++) r += (i ? " OR " : "") + xs[i];
    return r + ")";
}

std::vector<std::string> range_nulltests(const PartNode& n)
{
    std::vector<std::string> r;
    for (const auto& k: n.keys) r.push_back("(" + key_text(k) + " IS NOT NULL)");
    return r;
}

// get_qual_for_range's list (for_default: no null tests).
std::vector<std::string> range_quals(const PartNode& n, const PartChild& c, bool for_default)
{
    std::vector<std::string> result;
    if (!for_default) result = range_nulltests(n);
    auto op = [&](size_t i, const char* o, const PartDatum& d) {
        return "(" + key_text(n.keys[i]) + " " + o + " " + const_expr(d, n.keys[i].type) + ")";
    };
    const size_t nk = n.keys.size();
    size_t i = 0;
    for (; i < nk; i++) {
        const auto& l = c.lower[i];
        const auto& u = c.upper[i];
        if (l.kind != 'v' || u.kind != 'v') break;
        if (compare(l.value, u.value) != 0) break;
        if (i == nk - 1) break;   // an invalid bound (an empty range)
        result.push_back(op(i, "=", l));
    }
    std::vector<std::string> lower_arms, upper_arms;
    bool need_lower = true, need_upper = true;
    for (size_t arm = 0; arm < nk - i; arm++) {
        std::vector<std::string> la, ua;
        for (size_t j = i; j < nk; j++) {
            const auto& l = c.lower[j];
            const auto& u = c.upper[j];
            const PartDatum* ln = j + 1 < nk ? &c.lower[j + 1] : nullptr;
            const PartDatum* un = j + 1 < nk ? &c.upper[j + 1] : nullptr;
            if (need_lower && l.kind == 'v') {
                const char* o = j - i < arm ? "=" : j == nk - 1 || (ln && ln->kind == 'n') ? ">=" : ">";
                la.push_back(op(j, o, l));
            }
            if (need_upper && u.kind == 'v') {
                const char* o = j - i < arm ? "=" : un && un->kind == 'x' ? "<=" : "<";
                ua.push_back(op(j, o, u));
            }
            if (j + 1 - i > arm) {
                if (l.kind != 'v' || !ln || ln->kind != 'v') need_lower = false;
                if (u.kind != 'v' || !un || un->kind != 'v') need_upper = false;
                break;
            }
        }
        if (!la.empty()) lower_arms.push_back(and_of(la));
        if (!ua.empty()) upper_arms.push_back(and_of(ua));
        if (!need_lower && !need_upper) break;
    }
    if (!lower_arms.empty()) result.push_back(or_of(lower_arms));
    if (!upper_arms.empty()) result.push_back(or_of(upper_arms));
    if (result.empty()) {
        if (for_default) return range_nulltests(n);
        return {"true"};
    }
    return result;
}

// A partition's own quals (get_qual_from_partbound).
std::vector<std::string> level_quals(Storage& st, const PartNode& n, const PartChild& c)
{
    switch (n.strategy) {
        case 'h': {
            std::string r = std::format("satisfies_hash_partition('{}'::oid, {}, {}", st.pg_oid(n.oid), c.modulus, c.remainder);
            for (const auto& k: n.keys) r += ", " + key_text(k);
            return {r + ")"};
        }
        case 'l': {
            const auto& k = n.keys[0];
            std::vector<const PartDatum*> vals;
            bool has_null = false;
            if (c.kind == 'd') {
                for (const auto& o: n.children) {
                    if (o.kind != 'l') continue;
                    for (const auto& d: o.values) {
                        if (d.null) has_null = true;
                        else vals.push_back(&d);
                    }
                }
                std::ranges::sort(vals, [](const PartDatum* a, const PartDatum* b) { return compare(a->value, b->value) < 0; });
            }
            else {
                for (const auto& d: c.values) {
                    if (d.null) has_null = true;
                    else vals.push_back(&d);
                }
            }
            if (c.kind == 'd' && vals.empty() && !has_null) return {};
            std::string opexpr;
            if (vals.size() == 1) opexpr = "(" + key_text(k) + " = " + const_expr(*vals[0], k.type) + ")";
            else if (!vals.empty() && k.type.id == TypeId::array) {
                // An array key: an equality a value, ORed (get_qual_for_list).
                opexpr = "(";
                for (size_t i = 0; i < vals.size(); i++) opexpr += (i ? " OR (" : "(") + key_text(k) + " = " + const_expr(*vals[i], k.type) + ")";
                opexpr += ")";
            }
            else if (!vals.empty()) {
                opexpr = "(" + key_text(k) + " = ANY (ARRAY[";
                for (size_t i = 0; i < vals.size(); i++) opexpr += (i ? ", " : "") + const_expr(*vals[i], k.type);
                opexpr += "]))";
            }
            std::vector<std::string> r;
            if (!has_null) {
                r.push_back("(" + key_text(k) + " IS NOT NULL)");
                if (!opexpr.empty()) r.push_back(opexpr);
            }
            else {
                r.push_back(opexpr.empty() ? "(" + key_text(k) + " IS NULL)" : "((" + key_text(k) + " IS NULL) OR " + opexpr + ")");
            }
            if (c.kind == 'd') return {"(NOT " + and_of(r) + ")"};
            return r;
        }
        default: {
            if (c.kind != 'd') return range_quals(n, c, false);
            std::vector<std::string> ors;
            for (size_t i: n.ranges) ors.push_back(and_of(range_quals(n, n.children[i], true)));   // the bounds' order
            if (ors.empty()) return {};
            auto parts = range_nulltests(n);
            parts.push_back(or_of(ors));
            return {"(NOT " + and_of(parts) + ")"};
        }
    }
}

std::vector<std::string> partition_quals(Storage& st, const PartTree& tree, uint64_t oid)
{
    auto it = tree.parent.find(oid);
    if (it == tree.parent.end()) return {};
    auto r = partition_quals(st, tree, it->second.first->oid);
    auto own = level_quals(st, *it->second.first, it->second.first->children[it->second.second]);
    r.insert(r.end(), own.begin(), own.end());
    return r;
}

}   // namespace

std::optional<std::string> partition_constraint_text(Storage& st, const PartTree& tree, uint64_t oid)
{
    auto qs = partition_quals(st, tree, oid);
    if (qs.empty()) return std::nullopt;
    return and_of(qs);
}

// P1e E2 (docs/sql-fts-extensions-design.md): a partitioned table's read.

namespace {

bool int_type(TypeId t) noexcept { return t == TypeId::int2 || t == TypeId::int4 || t == TypeId::int8; }

// Whether a key of the type is ordered as its bounds' compare() orders it, so
// `<` ... bounds prune a RANGE's or a LIST's children.
bool ordered_key(TypeId t) noexcept
{
    switch (t) {
        case TypeId::int2: case TypeId::int4: case TypeId::int8: case TypeId::date: case TypeId::time:
        case TypeId::timestamp: case TypeId::timestamptz: case TypeId::oid: case TypeId::float4:
        case TypeId::float8: case TypeId::numeric: case TypeId::boolean: case TypeId::text:
        case TypeId::varchar: case TypeId::name: case TypeId::bpchar:
            return true;
        default:
            return false;
    }
}

// A conjunct's value at a key's type: 'k' kept, 'n' no row holds (NULL, an
// integer beyond the type: for an equality), 'i' not comparable (ignored),
// 'l' below the type's least, 'g' above its greatest (an integer's).
char key_value(Value& v, TypeId key)
{
    if (v.null) return 'n';
    if (v.type == key) return 'k';
    if (!int_type(v.type) || !int_type(key)) return 'i';
    const int64_t lo = key == TypeId::int2 ? INT16_MIN : key == TypeId::int4 ? INT32_MIN : INT64_MIN;
    const int64_t hi = key == TypeId::int2 ? INT16_MAX : key == TypeId::int4 ? INT32_MAX : INT64_MAX;
    if (v.i < lo) return 'l';
    if (v.i > hi) return 'g';
    v.type = key;
    return 'k';
}

// A key column's conjuncts evaluated.
struct ColState {
    bool none{};                      // no row holds them
    bool has_vals{};
    std::vector<Value> vals;          // the values its equalities and IN lists allow
    std::optional<Value> lo, hi;
    bool lo_strict{}, hi_strict{};
    bool bounded() const noexcept { return has_vals || lo || hi; }
};

struct Pruner {
    const PartRead& r;
    std::unordered_map<uint32_t, ColState> cols;
    std::vector<uint8_t> marks;       // by leaf (r.leaves' index)
    bool nothing{};

    const ColState* state(int col) const
    {
        if (col < 0) return nullptr;
        auto it = cols.find(uint32_t(col));
        return it == cols.end() ? nullptr : &it->second;
    }

    Expected<void> eval_states(RowRef outer, Ctx& ctx)
    {
        // Each key column's type: the tree's keys' (a column of the root).
        auto key_type = [&](uint32_t col) -> std::optional<TypeId> {
            if (col < r.leaves.front().table->cols.size()) return r.leaves.front().table->cols[col].type.id;
            return std::nullopt;
        };
        auto intersect = [](ColState& s, std::vector<Value> vs) {
            if (!s.has_vals) {
                s.has_vals = true;
                s.vals = std::move(vs);
                return;
            }
            std::erase_if(s.vals, [&](const Value& a) { return std::ranges::none_of(vs, [&](const Value& b) { return compare(a, b) == 0; }); });
        };
        for (const auto& [col, e]: r.eqs) {
            auto kt = key_type(col);
            if (!kt) continue;
            LOGOS_TRY(Value v, eval(*e, outer, ctx));
            auto& s = cols[col];
            const char k = key_value(v, *kt);
            if (k == 'i') continue;
            if (k != 'k') {
                s.none = true;
                continue;
            }
            intersect(s, {v});
        }
        for (const auto& b: r.ranges) {
            auto kt = key_type(b.col);
            if (!kt) continue;
            auto& s = cols[b.col];
            if (!b.items.empty()) {
                std::vector<Value> vs;
                bool ignored = false;
                for (const auto& it: b.items) {
                    LOGOS_TRY(Value v, eval(*it, outer, ctx));
                    const char k = key_value(v, *kt);
                    if (k == 'i') ignored = true;
                    if (k == 'k') vs.push_back(std::move(v));
                }
                if (!ignored) intersect(s, std::move(vs));
                continue;
            }
            if (!ordered_key(*kt)) continue;
            LOGOS_TRY(Value v, eval(*b.val, outer, ctx));
            const char k = key_value(v, *kt);
            const bool lower = b.op == Fn::gt || b.op == Fn::ge;
            const bool strict = b.op == Fn::gt || b.op == Fn::lt;
            if (k == 'i') continue;
            if (k == 'n' || (lower && k == 'g') || (!lower && k == 'l')) {
                s.none = true;   // NULL, or beyond every value of the key's type
                continue;
            }
            if (k != 'k') continue;   // below the least (above the greatest): every value
            if (lower) {
                const int c = s.lo ? compare(v, *s.lo) : 1;
                if (c > 0 || (c == 0 && strict)) {
                    s.lo = std::move(v);
                    s.lo_strict = strict;
                }
            }
            else {
                const int c = s.hi ? compare(v, *s.hi) : -1;
                if (c < 0 || (c == 0 && strict)) {
                    s.hi = std::move(v);
                    s.hi_strict = strict;
                }
            }
        }
        for (auto& [col, s]: cols) {
            if (s.has_vals) {
                std::erase_if(s.vals, [&](const Value& v) { return !in_bounds(s, v); });
                if (s.vals.empty()) s.none = true;
            }
            else if (s.lo && s.hi) {
                const int c = compare(*s.lo, *s.hi);
                if (c > 0 || (c == 0 && (s.lo_strict || s.hi_strict))) s.none = true;
            }
            nothing = nothing || s.none;
        }
        return {};
    }

    static bool in_bounds(const ColState& s, const Value& v)
    {
        if (s.lo) {
            const int c = compare(v, *s.lo);
            if (c < 0 || (c == 0 && s.lo_strict)) return false;
        }
        if (s.hi) {
            const int c = compare(v, *s.hi);
            if (c > 0 || (c == 0 && s.hi_strict)) return false;
        }
        return true;
    }

    // The children whose keys' combination of values each is (every key
    // column's values known, at most 64 combinations); false: not so.
    Expected<bool> by_values(const PartNode& n, std::vector<uint8_t>& take)
    {
        size_t combos = 1;
        std::vector<const ColState*> ss;
        for (const auto& k: n.keys) {
            const ColState* s = state(k.col);
            if (!s || !s->has_vals) return false;
            combos *= s->vals.size();
            if (combos > 64) return false;
            ss.push_back(s);
        }
        std::vector<Value> keys(ss.size());
        std::vector<size_t> at(ss.size(), 0);
        for (size_t c = 0; c < combos; c++) {
            for (size_t i = 0; i < ss.size(); i++) keys[i] = ss[i]->vals[at[i]];
            auto ch = partition_child(n, keys);
            if (!ch) return false;   // a type hashing does not take: not pruned
            if (*ch >= 0) take[size_t(*ch)] = 1;
            for (size_t i = ss.size(); i-- > 0;) {
                if (++at[i] < ss[i]->vals.size()) break;
                at[i] = 0;
            }
        }
        return true;
    }

    // A RANGE child's first column's range [lower, upper] meets the bounds.
    static bool range_meets(const PartNode& n, const PartChild& ch, const ColState& s)
    {
        std::optional<Value> lo = s.lo, hi = s.hi;
        bool lo_strict = s.lo_strict, hi_strict = s.hi_strict;
        if (s.has_vals) {
            // The values' least and greatest.
            lo = hi = s.vals.front();
            lo_strict = hi_strict = false;
            for (const auto& v: s.vals) {
                if (compare(v, *lo) < 0) lo = v;
                if (compare(v, *hi) > 0) hi = v;
            }
        }
        const PartDatum& l = ch.lower[0];
        const PartDatum& u = ch.upper[0];
        if (hi) {
            if (l.kind == 'x') return false;
            if (l.kind == 'v') {
                const int c = compare(l.value, *hi);
                if (c > 0 || (c == 0 && hi_strict)) return false;
            }
        }
        if (lo && u.kind == 'v') {
            // Of one column the upper bound is not in it; of more, its rows may
            // have the first column at it.
            const bool open = n.keys.size() == 1;
            const int c = compare(u.value, *lo);
            if (c < 0 || (c == 0 && (open || lo_strict))) return false;
        }
        if (lo && u.kind == 'n') return false;
        return true;
    }

    Expected<void> admit(const PartNode& n)
    {
        std::vector<uint8_t> take(n.children.size(), 0);
        bool all = true;
        const bool expr_key = std::ranges::any_of(n.keys, [](const PartKey& k) { return k.col < 0; });
        if (!expr_key) {
            LOGOS_TRY(bool exact, by_values(n, take));
            if (exact) all = false;
            else if (n.strategy == 'l' || n.strategy == 'r') {
                const ColState* s = state(n.keys[0].col);
                if (s && s->bounded() && ordered_key(n.keys[0].type.id)) {
                    all = false;
                    for (size_t i = 0; i < n.children.size(); i++) {
                        const auto& ch = n.children[i];
                        if (ch.kind == 'd') take[i] = 1;
                        else if (ch.kind == 'r') take[i] = range_meets(n, ch, *s);
                        else if (ch.kind == 'l') {
                            for (const auto& d: ch.values) {
                                if (d.null) continue;
                                if (s->has_vals ? std::ranges::any_of(s->vals, [&](const Value& v) { return compare(v, d.value) == 0; })
                                                : in_bounds(*s, d.value)) {
                                    take[i] = 1;
                                    break;
                                }
                            }
                        }
                        else take[i] = 1;
                    }
                }
            }
        }
        for (size_t i = 0; i < n.children.size(); i++) {
            if (!all && !take[i]) continue;
            const auto& ch = n.children[i];
            if (ch.sub) {
                LOGOS_TRY_VOID(admit(*ch.sub));
                continue;
            }
            auto t = r.tree->tags.find(ch.oid);
            if (t == r.tree->tags.end()) continue;
            const uint32_t at = t->second - 1 - r.first;
            if (at < marks.size()) marks[at] = 1;
        }
        return {};
    }
};

}   // namespace

int64_t table_rows(Storage& st, const Table& t)
{
    if (!t.part_spec) return std::max<int64_t>(1, t.size_hint - 1);
    auto tree = partition_tree(st, t.oid);
    if (!tree || !*tree) return 1;
    auto sp = (*tree)->spans.find(t.oid);
    if (sp == (*tree)->spans.end()) return 1;
    int64_t n = 0;
    for (uint32_t i = sp->second.first; i < sp->second.second; i++) {
        auto r = (*tree)->rels.find((*tree)->leaves[i]);
        if (r != (*tree)->rels.end() && r->second.table) n += std::max<int64_t>(0, r->second.table->size_hint - 1);
    }
    return std::max<int64_t>(1, n);
}

std::shared_ptr<const PartRead> choose_part_read(Storage& st, const Table& t, const std::vector<std::pair<uint32_t, BExprP>>& eqs,
                                                 size_t need_from, const std::vector<ColumnBound>& ranges)
{
    auto tree = partition_tree(st, t.oid);
    if (!tree || !*tree) return nullptr;
    auto r = std::make_shared<PartRead>();
    r->tree = *tree;
    auto nd = r->tree->nodes.find(t.oid);
    auto sp = r->tree->spans.find(t.oid);
    if (nd == r->tree->nodes.end() || sp == r->tree->spans.end() || sp->second.first >= sp->second.second) return nullptr;
    r->node = nd->second;
    r->first = sp->second.first;
    // E4: the conjuncts' columns are t's, the keys' the root's.
    const auto ord = r->tree->orders.find(t.oid);
    auto root_col = [&](uint32_t c) -> uint32_t {
        if (ord == r->tree->orders.end()) return c;
        return c < ord->second.size() && ord->second[c] >= 0 ? uint32_t(ord->second[c]) : UINT32_MAX;
    };
    // The keys' plain columns of the subtree.
    std::vector<uint8_t> key_cols(std::max(t.cols.size(), r->tree->root_cols), 0);
    std::function<void (const PartNode&)> keys_of = [&](const PartNode& n) {
        for (const auto& k: n.keys) {
            if (k.col >= 0 && size_t(k.col) < key_cols.size()) key_cols[size_t(k.col)] = 1;
        }
        for (const auto& ch: n.children) {
            if (ch.sub) keys_of(*ch.sub);
        }
    };
    keys_of(*r->node);
    bool prunes_joined = false;
    for (size_t i = 0; i < eqs.size(); i++) {
        const uint32_t c = root_col(eqs[i].first);
        if (c >= key_cols.size() || !key_cols[c]) continue;
        r->eqs.emplace_back(c, eqs[i].second);
        prunes_joined = prunes_joined || i >= need_from;
    }
    for (const auto& b: ranges) {
        const uint32_t c = root_col(uint32_t(b.col));
        if (c >= key_cols.size() || !key_cols[c]) continue;
        r->ranges.push_back(b);
        r->ranges.back().col = decltype(b.col)(c);
        prunes_joined = true;   // a nested loop's ranges are of the outer row's values
    }
    bool all_joined = true;
    int64_t est = 0;
    for (uint32_t i = sp->second.first; i < sp->second.second; i++) {
        auto rel = r->tree->rels.find(r->tree->leaves[i]);
        if (rel == r->tree->rels.end() || !rel->second.table) return nullptr;
        PartLeafRead lf;
        lf.tag = i + 1;
        lf.table = rel->second.table;
        const auto m = r->tree->orders.empty() ? ColMap{} : col_map(*r->tree, lf.table->oid, t.oid);
        if (m.same()) [[likely]] lf.ix = choose_index(st, *lf.table, eqs, need_from, ranges);
        else {
            // E4: the conjuncts' columns as the leaf's (m.at: t's column's position in the leaf).
            std::vector<std::pair<uint32_t, BExprP>> leqs;
            for (const auto& [c, e]: eqs) leqs.emplace_back(c < m.at.size() && m.at[c] >= 0 ? uint32_t(m.at[c]) : UINT32_MAX, e);
            std::vector<ColumnBound> lranges = ranges;
            for (auto& b: lranges) b.col = decltype(b.col)(size_t(b.col) < m.at.size() && m.at[size_t(b.col)] >= 0 ? m.at[size_t(b.col)] : -1);
            std::erase_if(lranges, [](const ColumnBound& b) { return int64_t(b.col) < 0 || b.col == decltype(b.col)(-1); });
            lf.ix = choose_index(st, *lf.table, leqs, need_from, lranges);
        }
        // choose_index's need_from: an equality of eqs[need_from..] among its columns.
        all_joined = all_joined && lf.ix.ctr && (eqs.size() > need_from || lf.ix.lo || lf.ix.hi || !lf.ix.in_items.empty());
        r->indexed = r->indexed || lf.ix.ctr;
        est += lf.ix.ctr ? lf.ix.est : std::max<int64_t>(1, lf.table->size_hint - 1);
        r->leaves.push_back(std::move(lf));
    }
    if (!r->indexed && r->eqs.empty() && r->ranges.empty()) return nullptr;
    // All of the root level's key columns equal to values: its children's share.
    bool exact = !r->node->keys.empty();
    for (const auto& k: r->node->keys) {
        exact = exact && k.col >= 0 && std::ranges::any_of(r->eqs, [&](const auto& e) { return e.first == uint32_t(k.col); });
    }
    if (exact) est = std::max<int64_t>(1, est / int64_t(std::max<size_t>(1, r->node->children.size())));
    else if (!r->ranges.empty()) est = std::max<int64_t>(1, est / 3);
    r->est = est;
    r->joined = all_joined || prunes_joined;
    r->ix_joined = all_joined;
    return r;
}

Expected<void> part_read_leaves(const PartRead& r, RowRef outer, Ctx& ctx, std::vector<uint32_t>& out)
{
    out.clear();
    if (!ctx.part_pruning) {
        bool on = true;
        if (ctx.session) {
            if (auto v = ctx.session->show("enable_partition_pruning")) on = *v != "off";
        }
        ctx.part_pruning = on;
    }
    if (!*ctx.part_pruning || (r.eqs.empty() && r.ranges.empty())) {
        for (uint32_t i = 0; i < r.leaves.size(); i++) out.push_back(i);
        return {};
    }
    Pruner p{r, {}, std::vector<uint8_t>(r.leaves.size(), 0), false};
    LOGOS_TRY_VOID(p.eval_states(outer, ctx));
    if (p.nothing) return {};
    LOGOS_TRY_VOID(p.admit(*r.node));
    for (uint32_t i = 0; i < r.leaves.size(); i++) {
        if (p.marks[i]) out.push_back(i);
    }
    return {};
}

Expected<std::vector<std::vector<Value>>> partition_srf_rows(int which, uint32_t rel, Ctx& ctx)
{
    Storage& st = *ctx.st;
    std::vector<std::vector<Value>> rows;
    auto rid = st.rid_of_pg_oid(rel);
    if (!rid) return rows;
    LOGOS_TRY(auto tree, partition_tree(st, *rid));
    if (!tree) return rows;
    auto oid_of = [&](uint64_t r) {
        auto v = reg_in(Value::of_int(TypeId::oid, int64_t(st.pg_oid(r))), TypeId::regclass, ctx);   // an OID's: no error
        return v ? *v : Value::null_of(TypeId::regclass);
    };
    auto parent_of = [&](uint64_t r) -> uint64_t {
        auto it = tree->parent.find(r);
        return it == tree->parent.end() ? 0 : it->second.first->oid;
    };
    if (which == 0) {   // pg_partition_ancestors
        for (uint64_t r = *rid; r; r = parent_of(r)) rows.push_back({oid_of(r)});
        return rows;
    }
    // pg_partition_tree: find_all_inheritors' order (by level, children by OID).
    std::vector<uint64_t> order{*rid};
    for (size_t i = 0; i < order.size(); i++) {
        auto nit = tree->nodes.find(order[i]);
        if (nit == tree->nodes.end()) continue;
        std::vector<uint64_t> kids;
        for (const auto& c: nit->second->children) kids.push_back(c.oid);
        std::ranges::sort(kids, {}, [&](uint64_t k) { return st.pg_oid(k); });
        order.insert(order.end(), kids.begin(), kids.end());
    }
    for (uint64_t r: order) {
        const uint64_t par = parent_of(r);
        int level = 0;
        if (r != *rid) {
            for (uint64_t a = par; a; a = parent_of(a)) {
                level++;
                if (a == *rid) break;
            }
        }
        rows.push_back({oid_of(r), par ? oid_of(par) : Value::null_of(TypeId::regclass),
                        Value::of_bool(!tree->nodes.contains(r)), Value::of_int(TypeId::int4, level)});
    }
    return rows;
}

std::vector<RecordField> partition_tree_columns()
{
    return {{"relid", SqlType{TypeId::regclass}}, {"parentrelid", SqlType{TypeId::regclass}}, {"isleaf", SqlType{TypeId::boolean}},
            {"level", SqlType{TypeId::int4}}};
}


}   // namespace memoria::sql
