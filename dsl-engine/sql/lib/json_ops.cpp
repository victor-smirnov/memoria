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

// json's and jsonb's operators and functions, PostgreSQL's (docs/sql-json-design.md, J2).
// json: its text parsed into a tree of slices of it; jsonb: its Writ image read
// in place, a result a new image.

#include "json_ops.hpp"
#include "jsonb_writ.hpp"
#include "formatting.hpp"
#include "jsonpath.hpp"

#include <memoria/sql/array.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/record.hpp>

#include "engine.hpp"

#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <format>
#include <optional>
#include <set>
#include <string>

namespace memoria::sql {

namespace {

Unexpected param_error(std::string msg)
{
    return sql_error("22023", std::move(msg));
}

// A path's elements (a text[]); nullopt for a NULL element.
std::vector<std::optional<std::string_view>> path_of(const Value& v)
{
    std::vector<std::optional<std::string_view>> r;
    if (auto a = ArrayView::of(v.s)) {
        for (Value e: *a) {
            if (e.null) r.emplace_back();
            else r.emplace_back(e.s);
        }
    }
    return r;
}

// PostgreSQL's strtoint of a path element: the whole text an int4.
std::optional<int32_t> index_of(std::string_view s)
{
    const std::string c(s);
    char* end = nullptr;
    errno = 0;
    const long x = std::strtol(c.c_str(), &end, 10);
    if (end == c.c_str() || *end != '\0' || errno != 0 || x < INT32_MIN || x > INT32_MAX) return std::nullopt;
    return int32_t(x);
}

// An index from the end when negative; nullopt when out of the array.
std::optional<size_t> position(int64_t i, size_t n)
{
    if (i < 0) i += int64_t(n);
    if (i < 0 || uint64_t(i) >= n) return std::nullopt;
    return size_t(i);
}

bool is_text_fn(JsonFn fn)
{
    return fn == JsonFn::field_text || fn == JsonFn::element_text || fn == JsonFn::path_text;
}

// ---------------------------------------------------------------- json

// json's text as a tree: a node per value, its text as written.
struct JNode {
    enum K: uint8_t { object, array, string, number, true_, false_, null } k;
    std::string_view raw;
    std::string str;   // a string's value, unescaped
    std::vector<uint32_t> kids;
    std::vector<std::string> keys;   // an object's, the kids' (duplicates kept)
};

class JTree final: public JsonEvents {
public:
    std::vector<JNode> nodes;

    Expected<void> object_start() override { return open(JNode::object); }
    Expected<void> array_start() override { return open(JNode::array); }
    Expected<void> object_end() override { return close(); }
    Expected<void> array_end() override { return close(); }

    Expected<void> key(std::string_view k) override
    {
        nodes[stack_.back()].keys.emplace_back(k);
        return {};
    }

    Expected<void> scalar(JsonScalar t, std::string_view text) override
    {
        JNode::K k{};
        switch (t) {
            case JsonScalar::string: k = JNode::string; break;
            case JsonScalar::number: k = JNode::number; break;
            case JsonScalar::true_: k = JNode::true_; break;
            case JsonScalar::false_: k = JNode::false_; break;
            case JsonScalar::null: k = JNode::null; break;
        }
        last_ = add(k);
        if (k == JNode::string) nodes[last_].str = std::string(text);
        return {};
    }

    bool wants_raw() const override { return true; }

    Expected<void> raw(std::string_view s) override
    {
        nodes[last_].raw = s;
        return {};
    }

private:
    uint32_t add(JNode::K k)
    {
        const uint32_t i = uint32_t(nodes.size());
        nodes.push_back(JNode{k, {}, {}, {}, {}});
        if (!stack_.empty()) nodes[stack_.back()].kids.push_back(i);
        return i;
    }

    Expected<void> open(JNode::K k)
    {
        stack_.push_back(add(k));
        return {};
    }

    Expected<void> close()
    {
        last_ = stack_.back();
        stack_.pop_back();
        return {};
    }

    std::vector<uint32_t> stack_;
    uint32_t last_{};
};

// decode: the strings' escapes resolved, as PostgreSQL's need_escapes (Q-R23:
// json_typeof, json_array_length, json_array_elements, IS JSON and JSON() do
// not, and take a \u0000 or a lone surrogate).
Expected<JTree> tree_of(std::string_view text, bool decode = true)
{
    JTree t;
    LOGOS_TRY_VOID(json_parse(text, &t, decode));
    return t;
}

std::string_view jtype(const JNode& n)
{
    switch (n.k) {
        case JNode::object: return "object";
        case JNode::array: return "array";
        case JNode::string: return "string";
        case JNode::number: return "number";
        case JNode::true_: case JNode::false_: return "boolean";
        case JNode::null: return "null";
    }
    return "null";
}

// A node's value as json (its text) or as text (->>'s: a string unescaped, null NULL).
Value jvalue(const JNode& n, bool as_text, TextPool& pool)
{
    if (!as_text) return Value::of_text(TypeId::json, pool.keep(std::string(n.raw)));
    if (n.k == JNode::null) return Value::null_of(TypeId::text);
    if (n.k == JNode::string) return Value::of_text(TypeId::text, pool.keep(n.str));
    return Value::of_text(TypeId::text, pool.keep(std::string(n.raw)));
}

const JNode* jfield(const JTree& t, const JNode& n, std::string_view key)
{
    if (n.k != JNode::object) return nullptr;
    const JNode* r = nullptr;   // the last of equal keys, PostgreSQL's
    for (size_t i = 0; i < n.keys.size(); i++) {
        if (n.keys[i] == key) r = &t.nodes[n.kids[i]];
    }
    return r;
}

const JNode* jelement(const JTree& t, const JNode& n, int64_t i)
{
    if (n.k != JNode::array) return nullptr;
    const auto p = position(i, n.kids.size());
    return p ? &t.nodes[n.kids[*p]] : nullptr;
}

// json_strip_nulls: the text again without spaces, strings escaped anew.
void jstrip(const JTree& t, const JNode& n, bool in_arrays, std::string& out)
{
    switch (n.k) {
        case JNode::object: {
            out.push_back('{');
            bool first = true;
            for (size_t i = 0; i < n.kids.size(); i++) {
                const JNode& x = t.nodes[n.kids[i]];
                if (x.k == JNode::null) continue;
                if (!first) out.push_back(',');
                first = false;
                json_escape(out, n.keys[i]);
                out.push_back(':');
                jstrip(t, x, in_arrays, out);
            }
            out.push_back('}');
            break;
        }
        case JNode::array: {
            out.push_back('[');
            bool first = true;
            for (uint32_t k: n.kids) {
                const JNode& x = t.nodes[k];
                if (in_arrays && x.k == JNode::null) continue;
                if (!first) out.push_back(',');
                first = false;
                jstrip(t, x, in_arrays, out);
            }
            out.push_back(']');
            break;
        }
        case JNode::string: json_escape(out, n.str); break;
        default: out += n.raw; break;
    }
}

Expected<Value> json_call_json(JsonFn fn, std::span<const Value> args, SqlType result, TextPool& pool)
{
    LOGOS_TRY(auto t, tree_of(args[0].s, fn != JsonFn::typeof_ && fn != JsonFn::array_length));
    const JNode& root = t.nodes[0];
    const bool as_text = is_text_fn(fn);
    auto out = [&](const JNode* n) -> Value {
        if (!n) return Value::null_of(result.id);
        return jvalue(*n, as_text, pool);
    };
    switch (fn) {
        case JsonFn::field: case JsonFn::field_text: return out(jfield(t, root, args[1].s));
        case JsonFn::element: case JsonFn::element_text: return out(jelement(t, root, args[1].i));
        case JsonFn::path: case JsonFn::path_text: {
            const JNode* n = &root;
            for (const auto& p: path_of(args[1])) {
                if (!p) return Value::null_of(result.id);
                if (n->k == JNode::object) n = jfield(t, *n, *p);
                else if (n->k == JNode::array) {
                    const auto i = index_of(*p);
                    n = i ? jelement(t, *n, *i) : nullptr;
                }
                else n = nullptr;
                if (!n) return Value::null_of(result.id);
            }
            return out(n);
        }
        case JsonFn::typeof_: return Value::of_text(TypeId::text, jtype(root));
        case JsonFn::strip_nulls: {
            std::string r;
            jstrip(t, root, args.size() > 1 && args[1].b, r);
            return Value::of_text(TypeId::json, pool.keep(std::move(r)));
        }
        case JsonFn::array_length:
            if (root.k == JNode::array) return Value::of_int(TypeId::int4, int64_t(root.kids.size()));
            if (root.k == JNode::object) return param_error("cannot get array length of a non-array");
            return param_error("cannot get array length of a scalar");
        default: break;
    }
    return sql_error("XX000", "a jsonb operation on json");
}

Expected<std::vector<std::vector<Value>>> json_rows_json(JsonSrf fn, const Value& arg, TextPool& pool)
{
    LOGOS_TRY(auto t, tree_of(arg.s, fn != JsonSrf::array_elements));
    const JNode& root = t.nodes[0];
    std::vector<std::vector<Value>> rows;
    const std::string_view name = json_srf_name(fn, TypeId::json);
    switch (fn) {
        case JsonSrf::each: case JsonSrf::each_text:
            if (root.k == JNode::array) return param_error("cannot deconstruct an array as an object");
            if (root.k != JNode::object) return param_error("cannot deconstruct a scalar");
            for (size_t i = 0; i < root.kids.size(); i++) {
                rows.push_back({Value::of_text(TypeId::text, pool.keep(root.keys[i])),
                                jvalue(t.nodes[root.kids[i]], fn == JsonSrf::each_text, pool)});
            }
            break;
        case JsonSrf::object_keys:
            if (root.k == JNode::array) return param_error(std::format("cannot call {} on an array", name));
            if (root.k != JNode::object) return param_error(std::format("cannot call {} on a scalar", name));
            for (const auto& k: root.keys) rows.push_back({Value::of_text(TypeId::text, pool.keep(k))});
            break;
        case JsonSrf::array_elements: case JsonSrf::array_elements_text:
            if (root.k == JNode::object) return param_error(std::format("cannot call {} on a non-array", name));
            if (root.k != JNode::array) return param_error(std::format("cannot call {} on a scalar", name));
            for (uint32_t k: root.kids) rows.push_back({jvalue(t.nodes[k], fn == JsonSrf::array_elements_text, pool)});
            break;
    }
    return rows;
}

#if defined(LOGOS_WRIT_ORDERED_MAP) && defined(LOGOS_WRIT_VARIABLE_USER_DATATYPES)

// ---------------------------------------------------------------- jsonb

using namespace jsonb_writ;

bool is_container(lw::AnyVal v) noexcept
{
    const Kind k = kind_of(v);
    return k == Kind::array || k == Kind::object;
}

std::string_view btype(lw::AnyVal v)
{
    switch (kind_of(v)) {
        case Kind::object: return "object";
        case Kind::array: return "array";
        case Kind::string: return "string";
        case Kind::number: return "number";
        case Kind::boolean: return "boolean";
        case Kind::null: return "null";
    }
    return "null";
}

// A value as jsonb (a new image) or as text (->>'s).
Expected<Value> bvalue(lw::AnyVal v, bool as_text, TextPool& pool)
{
    if (!as_text) {
        LOGOS_TRY(auto image, image_of(v));
        return Value::of_text(TypeId::jsonb, pool.keep(std::move(image)));
    }
    switch (kind_of(v)) {
        case Kind::null: return Value::null_of(TypeId::text);
        case Kind::string: return Value::of_text(TypeId::text, pool.keep(std::string(str_of(v))));
        default: {
            std::string s;
            out_value(s, v);
            return Value::of_text(TypeId::text, pool.keep(std::move(s)));
        }
    }
}

std::optional<lw::AnyVal> bfield(lw::AnyVal v, std::string_view key)
{
    if (kind_of(v) != Kind::object) return std::nullopt;
    const auto* m = map_of(v);
    const uint64_t i = m->find(key);
    if (i >= m->size()) return std::nullopt;
    return m->val_at(i);
}

std::optional<lw::AnyVal> belement(lw::AnyVal v, int64_t i)
{
    if (kind_of(v) != Kind::array) return std::nullopt;
    const auto* a = arr_of(v);
    const auto p = position(i, a->size());
    if (!p) return std::nullopt;
    return a->get(*p);
}

bool scalar_equal(lw::AnyVal a, lw::AnyVal b) noexcept
{
    const Kind k = kind_of(a);
    if (k != kind_of(b)) return false;
    switch (k) {
        case Kind::null: return true;
        case Kind::boolean: return a.as_bool() == b.as_bool();
        case Kind::string: return str_of(a) == str_of(b);
        case Kind::number: return compare(num_of(a), num_of(b)) == 0;
        default: return false;
    }
}

// JsonbDeepContains: `c`'s structure within `v`'s. `raw_*`: a top-level scalar,
// PostgreSQL's array of one.
bool contains(lw::AnyVal v, bool raw_v, lw::AnyVal c, bool raw_c);

// A container's elements; a raw scalar is its own one.
std::vector<lw::AnyVal> elements(lw::AnyVal v, bool raw)
{
    std::vector<lw::AnyVal> r;
    if (raw) {
        r.push_back(v);
        return r;
    }
    const auto* a = arr_of(v);
    r.reserve(a->size());
    for (uint64_t i = 0; i < a->size(); i++) r.push_back(a->get(i));
    return r;
}

bool contains(lw::AnyVal v, bool raw_v, lw::AnyVal c, bool raw_c)
{
    const bool vo = !raw_v && kind_of(v) == Kind::object, co = !raw_c && kind_of(c) == Kind::object;
    if (vo != co) return false;
    if (vo) {
        const auto *mv = map_of(v), *mc = map_of(c);
        if (mv->size() < mc->size()) return false;
        for (uint64_t i = 0; i < mc->size(); i++) {
            const uint64_t j = mv->find(mc->key_at(i));
            if (j >= mv->size()) return false;
            const lw::AnyVal lv = mv->val_at(j), cv = mc->val_at(i);
            if (is_container(lv) != is_container(cv)) return false;
            if (!is_container(lv)) {
                if (!scalar_equal(lv, cv)) return false;
            }
            else if (!contains(lv, false, cv, false)) return false;
        }
        return true;
    }
    if (raw_v && !raw_c) return false;
    const auto vs = elements(v, raw_v);
    for (const lw::AnyVal x: elements(c, raw_c)) {
        bool found = false;
        if (!is_container(x)) {
            for (const lw::AnyVal y: vs) {
                if (!is_container(y) && scalar_equal(y, x)) {
                    found = true;
                    break;
                }
            }
        }
        else {
            for (const lw::AnyVal y: vs) {
                if (is_container(y) && contains(y, false, x, false)) {
                    found = true;
                    break;
                }
            }
        }
        if (!found) return false;
    }
    return true;
}

bool root_contains(lw::AnyVal a, lw::AnyVal b)
{
    const bool ra = !is_container(a), rb = !is_container(b);
    if ((!ra && kind_of(a) == Kind::object) != (!rb && kind_of(b) == Kind::object)) return false;
    return contains(a, ra, b, rb);
}

// ?: a key of an object or a string element of an array (a raw scalar's too).
bool exists(lw::AnyVal v, std::string_view key)
{
    const Kind k = kind_of(v);
    if (k == Kind::object) return map_of(v)->find(key) < map_of(v)->size();
    if (k == Kind::string) return str_of(v) == key;
    if (k != Kind::array) return false;
    const auto* a = arr_of(v);
    for (uint64_t i = 0; i < a->size(); i++) {
        const lw::AnyVal x = a->get(i);
        if (kind_of(x) == Kind::string && str_of(x) == key) return true;
    }
    return false;
}

Expected<Value> image_value(Writer& w, lw::AnyVal root, TextPool& pool)
{
    LOGOS_TRY(auto image, w.image(root));
    return Value::of_text(TypeId::jsonb, pool.keep(std::move(image)));
}

// ||: objects merged (the right's keys win), else arrays (a scalar one's own,
// an object one's own) concatenated.
Expected<Value> concat(lw::AnyVal a, lw::AnyVal b, size_t capacity, TextPool& pool)
{
    LOGOS_TRY(auto w, Writer::make(capacity));
    if (kind_of(a) == Kind::object && kind_of(b) == Kind::object) {
        std::vector<std::pair<std::string_view, lw::AnyVal>> pairs;
        for (const lw::AnyVal o: {a, b}) {
            const auto* m = map_of(o);
            for (uint64_t i = 0; i < m->size(); i++) {
                LOGOS_TRY(auto c, w.copy(m->val_at(i)));
                pairs.emplace_back(m->key_at(i), c);
            }
        }
        LOGOS_TRY(auto r, w.object(pairs));
        return image_value(w, r, pool);
    }
    std::vector<lw::AnyVal> xs;
    for (const lw::AnyVal o: {a, b}) {
        if (kind_of(o) == Kind::object) {
            LOGOS_TRY(auto c, w.copy(o));
            xs.push_back(c);
            continue;
        }
        for (const lw::AnyVal x: elements(o, kind_of(o) != Kind::array)) {
            LOGOS_TRY(auto c, w.copy(x));
            xs.push_back(c);
        }
    }
    LOGOS_TRY(auto r, w.array(xs));
    return image_value(w, r, pool);
}

// A container without some of its entries: `drop(i)` of an object's keys or of
// an array's elements.
template <typename Drop>
Expected<Value> without(lw::AnyVal v, size_t capacity, TextPool& pool, Drop&& drop)
{
    LOGOS_TRY(auto w, Writer::make(capacity));
    if (kind_of(v) == Kind::object) {
        const auto* m = map_of(v);
        std::vector<std::pair<std::string_view, lw::AnyVal>> pairs;
        for (uint64_t i = 0; i < m->size(); i++) {
            if (drop(i, m->key_at(i))) continue;
            LOGOS_TRY(auto c, w.copy(m->val_at(i)));
            pairs.emplace_back(m->key_at(i), c);
        }
        LOGOS_TRY(auto r, w.object(pairs));
        return image_value(w, r, pool);
    }
    const auto* a = arr_of(v);
    std::vector<lw::AnyVal> xs;
    for (uint64_t i = 0; i < a->size(); i++) {
        const lw::AnyVal x = a->get(i);
        if (drop(i, kind_of(x) == Kind::string ? std::optional(str_of(x)) : std::nullopt)) continue;
        LOGOS_TRY(auto c, w.copy(x));
        xs.push_back(c);
    }
    LOGOS_TRY(auto r, w.array(xs));
    return image_value(w, r, pool);
}

// PostgreSQL's setPath's operations (jsonfuncs.c, JB_PATH_*).
enum PathOp: unsigned { CREATE = 1, DELETE = 2, REPLACE = 4, INSERT_BEFORE = 8, INSERT_AFTER = 16 };
constexpr unsigned CREATE_OR_INSERT = CREATE | INSERT_BEFORE | INSERT_AFTER;

// setPath: `v` with `nv` (a value of `w`'s) set, inserted or deleted (`op`) at
// `path[level..]`; nothing changes where the path leaves the value.
Expected<lw::AnyVal> set_path(Writer& w, lw::AnyVal v, std::span<const std::optional<std::string_view>> path,
                              size_t level, lw::AnyVal nv, unsigned op)
{
    if (!path[level]) return sql_error("22004", std::format("path element at position {} is null", level + 1));
    const bool last = level + 1 == path.size();
    const std::string_view key = *path[level];
    auto down = [&](lw::AnyVal x) -> Expected<lw::AnyVal> {
        if (is_container(x)) return set_path(w, x, path, level + 1, nv, op);
        return w.copy(x);
    };
    if (kind_of(v) == Kind::object) {
        const auto* m = map_of(v);
        std::vector<std::pair<std::string_view, lw::AnyVal>> pairs;
        bool done = false;
        if (m->size() == 0 && (op & CREATE_OR_INSERT) && last) pairs.emplace_back(key, nv);
        for (uint64_t i = 0; i < m->size(); i++) {
            const lw::AnyVal x = m->val_at(i);
            if (!done && m->key_at(i) == key) {
                done = true;
                if (last) {
                    if (op & (INSERT_BEFORE | INSERT_AFTER)) {
                        return sql_error_detail_hint("22023", "cannot replace existing key", "",
                                                     "Try using the function jsonb_set to replace key value.");
                    }
                    if (!(op & DELETE)) pairs.emplace_back(m->key_at(i), nv);
                    continue;
                }
                LOGOS_TRY(auto c, down(x));
                pairs.emplace_back(m->key_at(i), c);
                continue;
            }
            if ((op & CREATE_OR_INSERT) && !done && last && i + 1 == m->size()) pairs.emplace_back(key, nv);
            LOGOS_TRY(auto c, w.copy(x));
            pairs.emplace_back(m->key_at(i), c);
        }
        return w.object(pairs);
    }
    if (kind_of(v) != Kind::array) return w.copy(v);
    const auto* a = arr_of(v);
    const int64_t n = int64_t(a->size());
    const auto parsed = index_of(key);
    if (!parsed) {
        return sql_error("22P02", std::format("path element at position {} is not an integer: \"{}\"", level + 1, key));
    }
    int64_t idx = *parsed;
    const bool before_all = idx < 0 && -idx > n;   // PostgreSQL's INT_MIN: before the first
    if (idx < 0 && !before_all) idx += n;
    if (idx > n) idx = n;
    std::vector<lw::AnyVal> xs;
    bool done = false;
    if ((before_all || n == 0) && last && (op & CREATE_OR_INSERT)) {
        xs.push_back(nv);
        done = true;
    }
    for (int64_t i = 0; i < n; i++) {
        const lw::AnyVal x = a->get(uint64_t(i));
        if (!before_all && i == idx) {
            done = true;
            if (last) {
                if (op & (INSERT_BEFORE | CREATE)) xs.push_back(nv);
                if (op & (INSERT_AFTER | INSERT_BEFORE)) {
                    LOGOS_TRY(auto c, w.copy(x));
                    xs.push_back(c);
                }
                if (op & (INSERT_AFTER | REPLACE)) xs.push_back(nv);
                continue;
            }
            LOGOS_TRY(auto c, down(x));
            xs.push_back(c);
            continue;
        }
        LOGOS_TRY(auto c, w.copy(x));
        xs.push_back(c);
    }
    if ((op & CREATE_OR_INSERT) && !done && last) xs.push_back(nv);
    return w.array(xs);
}

// json(b)_strip_nulls: objects' null fields removed, arrays' null elements too
// when `in_arrays`.
Expected<lw::AnyVal> strip(Writer& w, lw::AnyVal v, bool in_arrays)
{
    if (kind_of(v) == Kind::object) {
        const auto* m = map_of(v);
        std::vector<std::pair<std::string_view, lw::AnyVal>> pairs;
        for (uint64_t i = 0; i < m->size(); i++) {
            if (kind_of(m->val_at(i)) == Kind::null) continue;
            LOGOS_TRY(auto c, strip(w, m->val_at(i), in_arrays));
            pairs.emplace_back(m->key_at(i), c);
        }
        return w.object(pairs);
    }
    if (kind_of(v) == Kind::array) {
        const auto* a = arr_of(v);
        std::vector<lw::AnyVal> xs;
        for (uint64_t i = 0; i < a->size(); i++) {
            if (in_arrays && kind_of(a->get(i)) == Kind::null) continue;
            LOGOS_TRY(auto c, strip(w, a->get(i), in_arrays));
            xs.push_back(c);
        }
        return w.array(xs);
    }
    return w.copy(v);
}

// jsonb_pretty's text: four spaces a level.
void pretty(std::string& out, lw::AnyVal v, int level)
{
    const Kind k = kind_of(v);
    if (k != Kind::object && k != Kind::array) {
        out_value(out, v);
        return;
    }
    const bool obj = k == Kind::object;
    const uint64_t n = obj ? map_of(v)->size() : arr_of(v)->size();
    out.push_back(obj ? '{' : '[');
    out.push_back('\n');
    for (uint64_t i = 0; i < n; i++) {
        out.append(size_t(4 * (level + 1)), ' ');
        if (obj) {
            json_escape(out, map_of(v)->key_at(i));
            out += ": ";
        }
        pretty(out, obj ? map_of(v)->val_at(i) : arr_of(v)->get(i), level + 1);
        out += i + 1 < n ? ",\n" : "\n";
    }
    out.append(size_t(4 * level), ' ');
    out.push_back(obj ? '}' : ']');
}

Expected<Value> json_call_jsonb(JsonFn fn, std::span<const Value> args, SqlType result, TextPool& pool)
{
    std::vector<uint64_t> buffer, buffer2;
    LOGOS_TRY(auto root, root_of(args[0].s, buffer));
    const bool as_text = is_text_fn(fn);
    auto out = [&](std::optional<lw::AnyVal> v) -> Expected<Value> {
        if (!v) return Value::null_of(result.id);
        return bvalue(*v, as_text, pool);
    };
    const size_t capacity = args[0].s.size() + (args.size() > 1 ? args[1].s.size() : 0);
    auto keys_of = [&](const Value& arr) {
        std::vector<std::string_view> r;
        for (const auto& p: path_of(arr)) {
            if (p) r.push_back(*p);
        }
        return r;
    };
    switch (fn) {
        case JsonFn::field: case JsonFn::field_text: return out(bfield(root, args[1].s));
        case JsonFn::element: case JsonFn::element_text: {
            // A top-level scalar is PostgreSQL's one-element raw array: -> 0
            // and -> -1 are it (Q-R23; #>'s path is not).
            const Kind k = kind_of(root);
            if (k != Kind::array && k != Kind::object) {
                return out(args[1].i == 0 || args[1].i == -1 ? std::optional<lw::AnyVal>(root) : std::nullopt);
            }
            return out(belement(root, args[1].i));
        }
        case JsonFn::path: case JsonFn::path_text: {
            std::optional<lw::AnyVal> n = root;
            for (const auto& p: path_of(args[1])) {
                if (!p) return Value::null_of(result.id);
                if (kind_of(*n) == Kind::object) n = bfield(*n, *p);
                else if (kind_of(*n) == Kind::array) {
                    const auto i = index_of(*p);
                    n = i ? belement(*n, *i) : std::nullopt;
                }
                else n = std::nullopt;
                if (!n) return Value::null_of(result.id);
            }
            return out(n);
        }
        case JsonFn::typeof_: return Value::of_text(TypeId::text, btype(root));
        case JsonFn::array_length:
            if (kind_of(root) == Kind::array) return Value::of_int(TypeId::int4, int64_t(arr_of(root)->size()));
            if (kind_of(root) == Kind::object) return param_error("cannot get array length of a non-array");
            return param_error("cannot get array length of a scalar");
        case JsonFn::contains: case JsonFn::contained: {
            LOGOS_TRY(auto other, root_of(args[1].s, buffer2));
            return Value::of_bool(fn == JsonFn::contains ? root_contains(root, other) : root_contains(other, root));
        }
        case JsonFn::exists: return Value::of_bool(exists(root, args[1].s));
        case JsonFn::exists_any: case JsonFn::exists_all: {
            const bool all = fn == JsonFn::exists_all;
            for (const auto k: keys_of(args[1])) {
                if (exists(root, k) != all) return Value::of_bool(!all);
            }
            return Value::of_bool(all);
        }
        case JsonFn::concat: {
            LOGOS_TRY(auto other, root_of(args[1].s, buffer2));
            return concat(root, other, capacity, pool);
        }
        case JsonFn::delete_key: case JsonFn::delete_keys: {
            if (!is_container(root)) return param_error("cannot delete from scalar");
            std::vector<std::string_view> keys;
            if (fn == JsonFn::delete_key) keys.push_back(args[1].s);
            else keys = keys_of(args[1]);
            auto hit = [&](std::optional<std::string_view> k) {
                if (!k) return false;
                for (const auto x: keys) {
                    if (x == *k) return true;
                }
                return false;
            };
            return without(root, capacity, pool, [&](uint64_t, std::optional<std::string_view> k) { return hit(k); });
        }
        case JsonFn::delete_index: {
            if (!is_container(root)) return param_error("cannot delete from scalar");
            if (kind_of(root) == Kind::object) return param_error("cannot delete from object using integer index");
            const auto at = position(args[1].i, arr_of(root)->size());
            return without(root, capacity, pool,
                           [&](uint64_t i, std::optional<std::string_view>) { return at && i == *at; });
        }
        case JsonFn::delete_path: {
            if (!is_container(root)) return param_error("cannot delete path in scalar");
            const auto path = path_of(args[1]);
            const bool empty = kind_of(root) == Kind::array ? arr_of(root)->size() == 0 : map_of(root)->size() == 0;
            if (empty || path.empty()) return args[0];
            LOGOS_TRY(auto w, Writer::make(capacity));
            LOGOS_TRY(auto r, set_path(w, root, path, 0, lw::AnyVal{}, DELETE));
            return image_value(w, r, pool);
        }
        case JsonFn::set: case JsonFn::insert: case JsonFn::set_lax: {
            // set_lax comes here with its new value (or JSON null) and create.
            const bool flag = args[3].b;
            if (!is_container(root)) return param_error("cannot set path in scalar");
            const auto path = path_of(args[1]);
            const bool empty = kind_of(root) == Kind::array ? arr_of(root)->size() == 0 : map_of(root)->size() == 0;
            if (path.empty() || (fn != JsonFn::insert && empty && !flag)) return args[0];
            LOGOS_TRY(auto w, Writer::make(capacity + args[2].s.size()));
            lw::AnyVal nv{};
            if (!args[2].null) {
                LOGOS_TRY(auto nroot, root_of(args[2].s, buffer2));
                LOGOS_TRY(nv, w.copy(nroot));
            }
            const unsigned op = fn == JsonFn::insert ? (flag ? INSERT_AFTER : INSERT_BEFORE) : (flag ? CREATE : REPLACE);
            LOGOS_TRY(auto r, set_path(w, root, path, 0, nv, op));
            return image_value(w, r, pool);
        }
        case JsonFn::strip_nulls: {
            LOGOS_TRY(auto w, Writer::make(capacity));
            LOGOS_TRY(auto r, strip(w, root, args.size() > 1 && args[1].b));
            return image_value(w, r, pool);
        }
        case JsonFn::pretty: {
            std::string out;
            pretty(out, root, 0);
            return Value::of_text(TypeId::text, pool.keep(std::move(out)));
        }
    }
    return sql_error("XX000", "an unknown jsonb operation");
}

Expected<std::vector<std::vector<Value>>> json_rows_jsonb(JsonSrf fn, const Value& arg, TextPool& pool)
{
    std::vector<uint64_t> buffer;
    LOGOS_TRY(auto root, root_of(arg.s, buffer));
    const Kind k = kind_of(root);
    const std::string_view name = json_srf_name(fn, TypeId::jsonb);
    std::vector<std::vector<Value>> rows;
    switch (fn) {
        case JsonSrf::each: case JsonSrf::each_text: {
            if (k != Kind::object) return param_error(std::format("cannot call {} on a non-object", name));
            const auto* m = map_of(root);
            for (uint64_t i = 0; i < m->size(); i++) {
                LOGOS_TRY(auto v, bvalue(m->val_at(i), fn == JsonSrf::each_text, pool));
                rows.push_back({Value::of_text(TypeId::text, pool.keep(std::string(m->key_at(i)))), v});
            }
            break;
        }
        case JsonSrf::object_keys: {
            if (k == Kind::array) return param_error(std::format("cannot call {} on an array", name));
            if (k != Kind::object) return param_error(std::format("cannot call {} on a scalar", name));
            const auto* m = map_of(root);
            for (uint64_t i = 0; i < m->size(); i++) {
                rows.push_back({Value::of_text(TypeId::text, pool.keep(std::string(m->key_at(i))))});
            }
            break;
        }
        case JsonSrf::array_elements: case JsonSrf::array_elements_text: {
            if (k == Kind::object) return param_error("cannot extract elements from an object");
            if (k != Kind::array) return param_error("cannot extract elements from a scalar");
            const auto* a = arr_of(root);
            for (uint64_t i = 0; i < a->size(); i++) {
                LOGOS_TRY(auto v, bvalue(a->get(i), fn == JsonSrf::array_elements_text, pool));
                rows.push_back({v});
            }
            break;
        }
    }
    return rows;
}

#else

Unexpected no_jsonb()
{
    return sql_error("0A000", "jsonb needs a newer Logos (the ordered Writ map and variable-size user datatypes)");
}

Expected<Value> json_call_jsonb(JsonFn, std::span<const Value>, SqlType, TextPool&) { return no_jsonb(); }
Expected<std::vector<std::vector<Value>>> json_rows_jsonb(JsonSrf, const Value&, TextPool&) { return no_jsonb(); }

#endif

// ---------------------------------------------------------------- constructors

// IsValidJsonNumber: a number's text JSON's own.
bool json_number(std::string_view s) noexcept
{
    size_t i = 0;
    if (i < s.size() && s[i] == '-') i++;
    const size_t d0 = i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') i++;
    if (i == d0) return false;
    if (i < s.size() && s[i] == '.') {
        const size_t f0 = ++i;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') i++;
        if (i == f0) return false;
    }
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (i < s.size() && (s[i] == '+' || s[i] == '-')) i++;
        const size_t e0 = i;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') i++;
        if (i == e0) return false;
    }
    return i == s.size();
}

// A JSON text as the result's type: json's as it is, jsonb's parsed.
Expected<Value> json_result_of(std::string text, TypeId t, TextPool& pool)
{
    if (t == TypeId::jsonb) {
        LOGOS_TRY(auto image, jsonb_in(text));
        return Value::of_text(TypeId::jsonb, pool.keep(std::move(image)));
    }
    return Value::of_text(TypeId::json, pool.keep(std::move(text)));
}

}

Expected<void> json_text_of(std::string& out, const Value& v, SqlType t, bool pretty)
{
    if (v.null) {
        out += "null";
        return {};
    }
    const TypeId id = v.type;
    if (id == TypeId::record) {
        const auto fields = record_fields(v.s);
        const auto shape = record_shape_fields(t.id == TypeId::record ? t.mod : -1);
        out.push_back('{');
        for (size_t i = 0; i < fields.size(); i++) {
            if (i) out += pretty ? ",\n " : ",";
            json_escape(out, i < shape.size() ? std::string_view(shape[i].name) : std::string_view(std::format("f{}", i + 1)));
            out.push_back(':');
            LOGOS_TRY_VOID(json_text_of(out, fields[i], i < shape.size() ? shape[i].type : SqlType{fields[i].type}));
        }
        out.push_back('}');
        return {};
    }
    if (id == TypeId::array) {
        auto a = ArrayView::of(v.s);
        if (a && a->ndim() > 1) {
            // G12: nested arrays by dimension (array_dim_to_json's; a line
            // between the outer dimension's when pretty).
            const SqlType et = t.id == TypeId::array ? t.element() : SqlType{a->elem()};
            const ArrayShape sh = a->shape();
            uint32_t at[MaxArrayDims]{};
            for (int d = 0; d < sh.ndim; d++) out.push_back('[');
            for (Value x: *a) {
                LOGOS_TRY_VOID(json_text_of(out, x, et));
                int d = sh.ndim - 1;
                while (d >= 0 && ++at[d] == sh.dims[d]) {
                    at[d] = 0;
                    out.push_back(']');
                    d--;
                }
                if (d < 0) break;
                out += pretty && d == 0 ? ",\n " : ",";
                for (int e = d + 1; e < sh.ndim; e++) out.push_back('[');
            }
            return {};
        }
        out.push_back('[');
        size_t i = 0;
        if (a) {
            const SqlType et = t.id == TypeId::array ? t.element() : SqlType{a->elem()};
            for (Value x: *a) {
                if (i++) out += pretty ? ",\n " : ",";
                LOGOS_TRY_VOID(json_text_of(out, x, et));
            }
        }
        out.push_back(']');
        return {};
    }
    if (id == TypeId::boolean) {
        out += v.b ? "true" : "false";
        return {};
    }
    auto text = format(v);
    if (!text) return sql_error("XX000", "a value without its text");
    switch (id) {
        case TypeId::json: case TypeId::jsonb: out += *text; return {};
        case TypeId::int2: case TypeId::int4: case TypeId::int8: case TypeId::float4: case TypeId::float8:
        case TypeId::numeric:
            if (json_number(*text)) out += *text;
            else json_escape(out, *text);
            return {};
        case TypeId::timestamp: case TypeId::timestamptz: {
            // JsonEncodeDateTime: ISO 8601, a T between the date and the time,
            // an offset's minutes always.
            std::string x = *text;
            if (const auto sp = x.find(' '); sp != std::string::npos && x.find("BC") == std::string::npos) x[sp] = 'T';
            if (id == TypeId::timestamptz && x.size() > 3) {
                const size_t n = x.size();
                if ((x[n - 3] == '+' || x[n - 3] == '-') && std::isdigit(uint8_t(x[n - 2])) && std::isdigit(uint8_t(x[n - 1]))) {
                    x += ":00";
                }
            }
            json_escape(out, x);
            return {};
        }
        default: json_escape(out, *text); return {};
    }
}

void json_agg_step(std::string& acc, const Value& v, bool structured, bool strict)
{
    if (acc.empty()) acc = "[";
    if (strict && v.null) return;
    const bool first = acc.size() == 1;
    if (!first) acc += ", ";
    if (!first && structured && !v.null) acc += "\n ";
    acc += v.null ? std::string_view("null") : v.s;
}

Expected<void> json_object_agg_step(std::string& acc, const Value& key, const Value& v, bool strict, bool jsonb,
                                    std::string* skipped)
{
    if (key.null) {
        if (jsonb) return sql_error("22023", "field name must not be null");
        return sql_error("22004", "null value not allowed for object key");
    }
    if (acc.empty()) acc = "{ ";
    if (strict && v.null) {
        if (skipped) {
            *skipped += key.s;
            skipped->push_back('\0');
        }
        return {};
    }
    if (acc.size() > 2) acc += ", ";
    json_escape(acc, key.s);
    acc += " : ";
    acc += v.null ? std::string_view("null") : v.s;
    return {};
}

Expected<Value> json_agg_result(std::string_view acc, bool object, bool unique, TypeId t, TextPool& pool,
                                std::string_view skipped)
{
    std::string text = std::string(acc) + (object ? " }" : "]");
    if (unique) {
        LOGOS_TRY(auto tree, tree_of(text));
        std::set<std::string_view> seen;
        auto dup = [&](std::string_view k) {
            if (t == TypeId::jsonb) return sql_error("22030", "duplicate JSON object key value");
            std::string q;
            json_escape(q, k);
            return sql_error("22030", std::format("duplicate JSON object key value: {}", q));
        };
        for (const auto& k: tree.nodes[0].keys) {
            if (!seen.insert(k).second) return dup(k);
        }
        for (size_t p = 0; p < skipped.size();) {
            const size_t e = skipped.find('\0', p);
            const auto k = skipped.substr(p, e - p);
            if (!seen.insert(k).second) return dup(k);
            p = e + 1;
        }
    }
    return json_result_of(std::move(text), t, pool);
}

namespace {

// Every object's keys distinct (json_validate's check_unique_keys).
bool unique_keys(const JTree& t)
{
    for (const auto& n: t.nodes) {
        if (n.k != JNode::object) continue;
        std::set<std::string_view> seen;
        for (const auto& k: n.keys) {
            if (!seen.insert(k).second) return false;
        }
    }
    return true;
}

bool valid_utf8(std::string_view s)
{
    size_t i = 0;
    while (i < s.size()) {
        const auto c = uint8_t(s[i]);
        size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!n || i + n > s.size() || (n == 1 && c == 0)) return false;
        for (size_t j = 1; j < n; j++) {
            if ((uint8_t(s[i + j]) >> 6) != 2) return false;
        }
        i += n;
    }
    return true;
}

Expected<Value> json_construct(JsonFn fn, std::span<const Value> args, SqlType result, TextPool& pool)
{
    std::string out;
    switch (fn) {
        case JsonFn::to_json: {
            LOGOS_TRY_VOID(json_text_of(out, args[0], SqlType{args[0].type, int32_t(args[1].i)}));
            break;
        }
        case JsonFn::row_to_json: {
            LOGOS_TRY_VOID(json_text_of(out, args[0], SqlType{args[0].type, int32_t(args[1].i)}, args[2].b));
            break;
        }
        case JsonFn::build_object: {
            if (args.size() % 2) {
                const auto name = result.id == TypeId::jsonb ? "jsonb_build_object" : "json_build_object";
                return sql_error_detail_hint("22023", "argument list must have even number of elements", "",
                                             std::format("The arguments of {}() must consist of alternating keys and values.", name));
            }
            out.push_back('{');
            for (size_t i = 0; i < args.size(); i += 2) {
                if (args[i].null) {
                    if (result.id == TypeId::jsonb) {
                        return sql_error("22023", std::format("argument {}: key must not be null", i + 1));
                    }
                    return sql_error("22004", "null value not allowed for object key");
                }
                if (i) out += ", ";
                json_escape(out, args[i].s);
                out += " : ";
                out += args[i + 1].null ? std::string_view("null") : args[i + 1].s;
            }
            out.push_back('}');
            break;
        }
        case JsonFn::build_array: {
            out.push_back('[');
            for (size_t i = 0; i < args.size(); i++) {
                if (i) out += ", ";
                out += args[i].null ? std::string_view("null") : args[i].s;
            }
            out.push_back(']');
            break;
        }
        case JsonFn::object: {
            // json_object(text[]): keys and values alternating; (text[], text[]): apart.
            std::vector<Value> ks, vs;
            if (auto a = ArrayView::of(args[0].s)) {
                // G12: one dimension, or two of two columns (json_object's).
                const ArrayShape sh = a->shape();
                if (args.size() == 1 && sh.ndim == 2 && sh.dims[1] != 2) return sql_error("2202E", "array must have two columns");
                if (sh.ndim > (args.size() == 1 ? 2 : 1)) return sql_error("2202E", "wrong number of array subscripts");
                for (Value x: *a) ks.push_back(x);
            }
            if (args.size() > 1) {
                if (auto a = ArrayView::of(args[1].s)) {
                    if (a->ndim() > 1) return sql_error("2202E", "wrong number of array subscripts");
                    for (Value x: *a) vs.push_back(x);
                }
                // An empty array has no dimensions (PostgreSQL's ndims 0).
                if (ks.empty() != vs.empty()) return sql_error("2202E", "wrong number of array subscripts");
                if (ks.size() != vs.size()) return sql_error("2202E", "mismatched array dimensions");
            }
            else {
                if (ks.size() % 2) return sql_error("2202E", "array must have even number of elements");
                std::vector<Value> k2;
                for (size_t i = 0; i < ks.size(); i += 2) {
                    k2.push_back(ks[i]);
                    vs.push_back(ks[i + 1]);
                }
                ks = std::move(k2);
            }
            out.push_back('{');
            for (size_t i = 0; i < ks.size(); i++) {
                if (ks[i].null) return sql_error("22004", "null value not allowed for object key");
                if (i) out += ", ";
                json_escape(out, ks[i].s);
                out += " : ";
                if (vs[i].null) out += "null";
                else json_escape(out, vs[i].s);
            }
            out.push_back('}');
            break;
        }
        case JsonFn::sql_object: {
            // json(b)_build_object_worker: a key skipped (ABSENT ON NULL) still
            // checked for uniqueness; jsonb's error names no key.
            const bool absent = args[0].b, unique = args[1].b, jsonb = result.id == TypeId::jsonb;
            std::set<std::string_view> seen;
            out.push_back('{');
            bool first = true;
            for (size_t i = 2; i + 1 < args.size(); i += 2) {
                if (args[i].null) {
                    if (jsonb) return sql_error("22023", std::format("argument {}: key must not be null", i - 1));
                    return sql_error("22004", "null value not allowed for object key");
                }
                const bool skip = absent && args[i + 1].null;
                if (unique && !seen.insert(args[i].s).second) {
                    if (jsonb) return sql_error("22030", "duplicate JSON object key value");
                    std::string k;
                    json_escape(k, args[i].s);
                    return sql_error("22030", std::format("duplicate JSON object key value: {}", k));
                }
                if (skip) continue;
                if (!first) out += ", ";
                first = false;
                json_escape(out, args[i].s);
                out += " : ";
                out += args[i + 1].null ? std::string_view("null") : args[i + 1].s;
            }
            out.push_back('}');
            break;
        }
        case JsonFn::sql_array: {
            const bool absent = args[0].b;
            out.push_back('[');
            bool first = true;
            for (size_t i = 1; i < args.size(); i++) {
                if (absent && args[i].null) continue;
                if (!first) out += ", ";
                first = false;
                out += args[i].null ? std::string_view("null") : args[i].s;
            }
            out.push_back(']');
            break;
        }
        case JsonFn::parse: {
            // JSON(text [WITH UNIQUE KEYS]): json_in's check; every object's keys
            // unique when asked (json_validate's).
            if (args[0].null) return Value::null_of(result.id);
            LOGOS_TRY(auto tree, tree_of(args[0].s, args[1].b));
            if (args[1].b && !unique_keys(tree)) return sql_error("22030", "duplicate JSON object key value");
            return json_result_of(std::string(args[0].s), result.id, pool);
        }
        case JsonFn::is_json: {
            // JsonIsPredicate: a text that is not JSON false, not an error.
            if (args[0].null) return Value::null_of(TypeId::boolean);
            const int64_t kind = args[1].i;
            const bool unique = args[2].b;
            int k;   // 0 scalar, 1 array, 2 object
            if (args[0].type == TypeId::jsonb) {
                std::vector<uint64_t> buffer;
                LOGOS_TRY(auto root, root_of(args[0].s, buffer));
                k = kind_of(root) == Kind::object ? 2 : kind_of(root) == Kind::array ? 1 : 0;
            }
            else {
                auto tree = tree_of(args[0].s, unique);
                if (!tree) return Value::of_bool(false);
                const auto rk = tree->nodes[0].k;
                k = rk == JNode::object ? 2 : rk == JNode::array ? 1 : 0;
                if (unique && !unique_keys(*tree)) return Value::of_bool(false);
            }
            const bool ok = kind == 0 || (kind == 1 && k == 0) || (kind == 2 && k == 1) || (kind == 3 && k == 2);
            return Value::of_bool(ok);
        }
        case JsonFn::to_bytes: return Value::of_text(TypeId::bytea, args[0].s);
        case JsonFn::from_bytes: {
            if (!valid_utf8(args[0].s)) {
                std::string bytes;
                for (size_t i = 0; i < args[0].s.size() && i < 2; i++) bytes += std::format("{}0x{:02x}", i ? " " : "", uint8_t(args[0].s[i]));
                return sql_error("22021", std::format("invalid byte sequence for encoding \"UTF8\": {}", bytes));
            }
            return Value::of_text(TypeId::text, args[0].s);
        }
        default: return sql_error("XX000", "not a JSON constructor");
    }
    return json_result_of(std::move(out), result.id, pool);
}

}

namespace {

// jsonb_path_*'s and @?'s, @@'s (PostgreSQL's jsonb_path_*_internal): two arguments
// the operators' (no vars, silent).
Expected<jsonpath::Run> path_run(std::span<const Value> args, jsonpath::Want want, bool& silent, const JsonEnv& env)
{
    const bool op = args.size() == 2;
    silent = op || args[3].b;
    jsonpath::Env e;
    e.zone = env.zone;
    e.use_tz = args.size() > 4 && args[4].b;
    e.notices = env.notices;
    return jsonpath::run(args[0].s, args[1].s, op ? std::string_view{} : args[2].s, !silent, want, e);
}

Expected<Value> path_call(JsonFn fn, std::span<const Value> args, TextPool& pool, const JsonEnv& env)
{
    using jsonpath::Run;
    using jsonpath::Want;
    bool silent;
    switch (fn) {
        case JsonFn::path_exists: {
            LOGOS_TRY(auto r, path_run(args, Want::status, silent, env));
            if (r.status == Run::Status::error) return Value::null_of(TypeId::boolean);
            return Value::of_bool(r.status == Run::Status::ok);
        }
        case JsonFn::path_match: {
            LOGOS_TRY(auto r, path_run(args, Want::items, silent, env));
            if (r.single_bool && *r.single_bool >= 0) return Value::of_bool(*r.single_bool == 1);
            if (!r.single_bool && !silent) return sql_error("22038", "single boolean result is expected");
            return Value::null_of(TypeId::boolean);
        }
        case JsonFn::path_query_array: {
            LOGOS_TRY(auto r, path_run(args, Want::array, silent, env));
            return Value::of_text(TypeId::jsonb, pool.keep(std::move(r.items[0])));
        }
        default: {
            LOGOS_TRY(auto r, path_run(args, Want::items, silent, env));
            if (r.items.empty()) return Value::null_of(TypeId::jsonb);
            return Value::of_text(TypeId::jsonb, pool.keep(std::move(r.items[0])));
        }
    }
}

}

Expected<Value> json_call(JsonFn fn, std::span<const Value> args, SqlType result, TextPool& pool, const JsonEnv& env)
{
    if (fn == JsonFn::populate_record) [[unlikely]] {
        // populate_record_worker: a NULL json is the base.
        if (args[1].null) return args[0].null ? Value::null_of(TypeId::record) : args[0];
        std::vector<Value> base;
        if (!args[0].null) base = record_fields(args[0].s);
        std::span<const RecordField> fields = record_shape_fields(result.mod);
        std::vector<RecordField> own;
        if (!args[0].null && !record_shape_name(result.mod) && base.size() != fields.size()) {
            own = record_value_fields(base, result.mod);   // a ROW(...) of another shape than the column's first
            fields = own;
        }
        LOGOS_TRY(auto rows, json_populate(args[1], fields, args[0].null ? nullptr : &base, false,
                                           args[1].type == TypeId::jsonb ? "jsonb_populate_record" : "json_populate_record", pool));
        return Value::of_text(TypeId::record, pool.keep(make_record(rows[0])));
    }
    if (fn >= JsonFn::path_exists && fn <= JsonFn::path_query_first) return path_call(fn, args, pool, env);
    if (fn >= JsonFn::to_json) return json_construct(fn, args, result, pool);
    if (fn == JsonFn::set_lax) {
        // PostgreSQL's jsonb_set_lax: not strict, a NULL new value as the treatment says.
        static constexpr std::string_view must =
            "null_value_treatment must be \"delete_key\", \"return_target\", \"use_json_null\", or \"raise_exception\"";
        if (args[4].null) return sql_error("22004", std::string(must));
        if (args[0].null || args[1].null || args[3].null) return Value::null_of(TypeId::jsonb);
        if (!args[2].null) return json_call_jsonb(JsonFn::set_lax, args, result, pool);
        const std::string_view tr = args[4].s;
        if (tr == "raise_exception") {
            return sql_error_detail_hint("22004", "JSON value must not be null",
                                         "Exception was raised because null_value_treatment is \"raise_exception\".",
                                         "To avoid, either change the null_value_treatment argument or ensure that an SQL NULL is not passed.");
        }
        if (tr == "return_target") return args[0];
        if (tr == "delete_key") {
            const Value xs[2] = {args[0], args[1]};
            return json_call_jsonb(JsonFn::delete_path, xs, result, pool);
        }
        if (tr == "use_json_null") return json_call_jsonb(JsonFn::set_lax, args, result, pool);
        return sql_error("22023", std::string(must));
    }
    if (args[0].type == TypeId::json) return json_call_json(fn, args, result, pool);
    return json_call_jsonb(fn, args, result, pool);
}

namespace {

JsonExprOut soft(Error&& e)
{
    JsonExprOut r;
    r.k = JsonExprOut::K::error;
    r.error = std::move(e);
    return r;
}

JsonExprOut value_out(Value v)
{
    JsonExprOut r;
    r.v = v;
    return r;
}

// A text as `ret` by its input (a failure soft).
JsonExprOut input_as(std::string_view text, SqlType ret, TextPool& pool)
{
    if (ret.id == TypeId::text && ret.mod < 0) return value_out(Value::of_text(TypeId::text, pool.keep(std::string(text))));
    if (ret.id == TypeId::json) {
        auto t = tree_of(text, false);
        if (!t) return soft(std::move(t.error()));
        return value_out(Value::of_text(TypeId::json, pool.keep(std::string(text))));
    }
    if (is_string(ret.id) && ret.mod >= 0) {
        // The type's input: a value past char(n)'s, varchar(n)'s length an error.
        auto v = cast(Value::of_text(TypeId::text, pool.keep(std::string(text))), ret, pool, true);
        if (!v) return soft(std::move(v.error()));
        return value_out(*v);
    }
    // The input of text-like types is a view of its text: kept (Q-R24: a
    // view of the caller's temporary, read after it was freed). bytea's is
    // its input's (\x...), not the text's bytes.
    auto v = parse_value(pool.keep(std::string(text)), ret, pool);
    if (!v) return soft(std::move(v.error()));
    return value_out(*v);
}

// A datetime item as its SQL type's value (timetz's, not one of Memoria's types, its text).
Value datetime_value(const jsonpath::Run::Datetime& d, std::string_view text, TextPool& pool)
{
    using T = dch::Datetime::Type;
    switch (T(d.type)) {
        case T::date: return Value::of_int(TypeId::date, d.value);
        case T::time: return Value::of_int(TypeId::time, d.value);
        case T::timestamp: return Value::of_int(TypeId::timestamp, d.value);
        case T::timestamptz: return Value::of_int(TypeId::timestamptz, d.value);
        case T::timetz: break;
    }
    return Value::of_text(TypeId::text, pool.keep(std::string(text)));
}

}

JsonExprOut json_bool_as(bool b, SqlType ret, TextPool& pool)
{
    // JSON_EXISTS' RETURNING (transformJsonFuncExpr): boolean's casts to int4 and the
    // strings; any other type its input of "true", "false".
    if (ret.id == TypeId::boolean) return value_out(Value::of_bool(b));
    if (ret.id == TypeId::int4) return value_out(Value::of_int(TypeId::int4, b ? 1 : 0));
    return input_as(b ? "true" : "false", ret, pool);
}

Expected<JsonExprOut> json_expr_coerce(std::string_view image, bool omit_quotes, SqlType ret, TextPool& pool)
{
    std::vector<uint64_t> buffer;
    LOGOS_TRY(auto root, root_of(image, buffer));
    if (ret.id == TypeId::jsonb && !omit_quotes) return value_out(Value::of_text(TypeId::jsonb, pool.keep(std::string(image))));
    const Kind k = kind_of(root);
    if (omit_quotes && k == Kind::string) {
        const auto str = str_of(root);
        if (ret.id == TypeId::jsonb) {
            auto b = jsonb_in(std::string(str));
            if (!b) return soft(std::move(b.error()));
            return value_out(Value::of_text(TypeId::jsonb, pool.keep(std::move(*b))));
        }
        return input_as(str, ret, pool);
    }
    if (ret.id == TypeId::array) {
        // populate_array: of a JSON array, its elements' (strings' unquoted).
        if (k != Kind::array) return soft(sql_error("22P02", "expected JSON array").error());
        std::string text = "{";
        const auto* a = arr_of(root);
        for (size_t i = 0; i < a->size(); i++) {
            if (i) text += ",";
            const auto x = a->get(i);
            const Kind xk = kind_of(x);
            if (xk == Kind::null) {
                text += "NULL";
                continue;
            }
            std::string elem;
            if (xk == Kind::string) elem = std::string(str_of(x));
            else out_value(elem, x);
            text += '"';
            for (char c: elem) {
                if (c == '"' || c == '\\') text += '\\';
                text += c;
            }
            text += '"';
        }
        text += "}";
        return input_as(text, ret, pool);
    }
    std::string text;
    out_value(text, root);
    return input_as(text, ret, pool);
}

Expected<JsonPathVars> json_path_vars(std::span<const std::string> names, std::span<const Value> vars)
{
    // PASSING: a datetime's an item of its own; any other value its JSON (to_json's).
    JsonPathVars r;
    std::string vtext;
    for (size_t i = 0; i < names.size(); i++) {
        // A name passed twice: its first value, PostgreSQL's (Q-R24).
        if (std::find(names.begin(), names.begin() + i, names[i]) != names.begin() + i) continue;
        const Value& v = vars[i];
        using T = dch::Datetime::Type;
        std::optional<T> dt;
        switch (v.type) {
            case TypeId::date: dt = T::date; break;
            case TypeId::time: dt = T::time; break;
            case TypeId::timestamp: dt = T::timestamp; break;
            case TypeId::timestamptz: dt = T::timestamptz; break;
            default: break;
        }
        if (dt && !v.null) {
            r.datetimes.push_back(jsonpath::DatetimeVar{names[i], jsonpath::Run::Datetime{uint8_t(*dt), v.i, 0}});
            continue;
        }
        vtext += vtext.empty() ? "{" : ", ";
        json_escape(vtext, names[i]);
        vtext += ": ";
        if (v.null) vtext += "null";
        else if (v.type == TypeId::json || v.type == TypeId::jsonb) {
            if (v.type == TypeId::json) vtext += v.s;
            else {
                std::vector<uint64_t> b;
                LOGOS_TRY(auto root, root_of(v.s, b));
                out_value(vtext, root);
            }
        }
        else {
            LOGOS_TRY_VOID(json_text_of(vtext, v, SqlType{v.type}));
        }
    }
    if (!vtext.empty()) {
        vtext += "}";
        LOGOS_TRY(r.image, jsonb_in(vtext));
    }
    return r;
}

Expected<JsonExprOut> json_expr_run(uint8_t op, uint8_t wrapper, bool omit_quotes, bool throw_errors, const Value& item,
                                    const Value& path, std::span<const std::string> names, std::span<const Value> vars,
                                    SqlType ret, TextPool& pool, const JsonEnv& env, std::string_view column)
{
    LOGOS_TRY(auto pv, json_path_vars(names, vars));
    auto& dvars = pv.datetimes;
    const std::string& vimage = pv.image;
    jsonpath::Env penv;
    penv.zone = env.zone;
    penv.notices = env.notices;
    penv.datetime_vars = &dvars;
    penv.use_tz = true;   // PostgreSQL's SQL/JSON functions run with useTz (Q-R24)
    const auto want = op == 0 ? jsonpath::Want::status : jsonpath::Want::items;
    auto run = jsonpath::run(item.s, path.s, vimage, throw_errors, want, penv);
    if (!run) return Unexpected(std::move(run.error()));
    if (run->status == jsonpath::Run::Status::error) {
        return soft(sql_error("22000", "jsonpath error").error());
    }
    if (op == 0) return json_bool_as(run->status == jsonpath::Run::Status::ok, ret, pool);
    auto& items = run->items;
    if (items.empty()) {
        JsonExprOut r;
        r.k = JsonExprOut::K::empty;
        return r;
    }
    auto hard_or_soft = [&](Unexpected e) -> Expected<JsonExprOut> {
        if (throw_errors) return e;
        return soft(std::move(e.error()));
    };
    if (op == 1) {
        // JsonPathValue: one scalar; its text, a datetime's its type's.
        const std::string single = column.empty() ? std::string("JSON path expression in JSON_VALUE must return single scalar item")
                                                  : std::format("JSON path expression for column \"{}\" must return single scalar item", column);
        if (items.size() > 1) return hard_or_soft(sql_error("22034", single));
        std::vector<uint64_t> b;
        LOGOS_TRY(auto root, root_of(items[0], b));
        const Kind k = kind_of(root);
        if (k == Kind::array || k == Kind::object) {
            return hard_or_soft(sql_error("2203F", single));
        }
        if (k == Kind::null) return value_out(Value::null_of(ret.id));
        if (ret.id == TypeId::json || ret.id == TypeId::jsonb) {
            std::string t;
            out_value(t, root);
            return input_as(t, ret, pool);
        }
        if (run->datetimes.size() == 1 && run->datetimes[0]) {
            const Value dv = datetime_value(*run->datetimes[0], str_of(root), pool);
            if (dv.type == ret.id) return value_out(dv);
            auto t = format(dv);
            return input_as(t ? *t : std::string(), ret, pool);
        }
        if (k == Kind::string) return input_as(str_of(root), ret, pool);
        // ExecGetJsonValueItemString: a boolean's boolout's text.
        if (k == Kind::boolean) return input_as(root.as_bool() ? "t" : "f", ret, pool);
        std::string t;
        out_value(t, root);
        return input_as(t, ret, pool);
    }
    // JsonPathQuery: the items wrapped as the wrapper says, else one.
    const bool wrap = wrapper == 1 || (wrapper == 2 && items.size() > 1);
    std::string image;
    if (wrap) {
        std::string t = "[";
        for (size_t i = 0; i < items.size(); i++) {
            std::vector<uint64_t> b;
            LOGOS_TRY(auto root, root_of(items[i], b));
            if (i) t += ", ";
            out_value(t, root);
        }
        t += "]";
        LOGOS_TRY(image, jsonb_in(t));
    }
    else {
        if (items.size() > 1) {
            auto e = sql_error_detail_hint("22034",
                                           column.empty() ? std::string("JSON path expression in JSON_QUERY must return single item when no wrapper is requested")
                                                          : std::format("JSON path expression for column \"{}\" must return single item when no wrapper is requested", column),
                                           "",
                                           "Use the WITH WRAPPER clause to wrap SQL/JSON items into an array.");
            return hard_or_soft(std::move(e));
        }
        image = std::move(items[0]);
    }
    return json_expr_coerce(image, omit_quotes, ret, pool);
}

Expected<std::vector<std::vector<Value>>> json_rows(JsonSrf fn, std::span<const Value> args, TextPool& pool,
                                                   const JsonEnv& env)
{
    if (fn == JsonSrf::path_query) {
        bool silent;
        LOGOS_TRY(auto r, path_run(args, jsonpath::Want::items, silent, env));
        std::vector<std::vector<Value>> rows;
        for (auto& image: r.items) rows.push_back({Value::of_text(TypeId::jsonb, pool.keep(std::move(image)))});
        return rows;
    }
    const Value& arg = args[0];
    if (arg.type == TypeId::json) return json_rows_json(fn, arg, pool);
    return json_rows_jsonb(fn, arg, pool);
}

namespace {

// PB1 (docs/sql-pgboss-design.md): PostgreSQL's jsonfuncs.c populate_record,
// over a JTree (a jsonb's text parsed: its keys unique, its numbers its own
// output's).
struct Populate {
    const JTree& t;
    bool jsonb;   // the input's type (a json column's text: jsonb_out's then)
    TextPool& pool;

    // A key's node: the last of equal keys (json's hash, jsonb's own).
    const JNode* field(const JNode& obj, std::string_view k) const
    {
        for (size_t i = obj.keys.size(); i-- > 0;) {
            if (obj.keys[i] == k) return &t.nodes[obj.kids[i]];
        }
        return nullptr;
    }

    // populate_scalar: the type's input of the node's text.
    Expected<Value> scalar(const JNode& n, SqlType type) const
    {
        std::string text;
        if (type.id == TypeId::json || type.id == TypeId::jsonb) {
            if (n.k == JNode::string) json_escape(text, n.str);
            else text = std::string(n.raw);
            const Value j = Value::of_text(TypeId::json, pool.keep(std::move(text)));
            if (type.id == TypeId::json) return j;
            return cast(j, type, pool, true);
        }
        text = n.k == JNode::string ? n.str : std::string(n.raw);
        return cast(Value::of_text(TypeId::text, pool.keep(std::move(text))), type, pool, true);
    }

    // populate_array: dimensions as populate_array_dim_jsonb finds them.
    struct Dims {
        int ndims = 0;
        int dims[MaxArrayDims]{};
        int sizes[MaxArrayDims]{};
    };

    Unexpected expected_array(const Dims& d, int ndim, std::string_view col) const
    {
        Error e = sql_error("22P02", "expected JSON array").error();
        if (ndim <= 0) {
            if (!col.empty()) e = sql_error_fields("22P02", "expected JSON array", "", std::format("See the value of key \"{}\".", col), "").error();
            return Unexpected(std::move(e));
        }
        std::string idx;
        for (int i = 0; i < ndim; i++) idx += std::format("[{}]", d.sizes[i]);
        return sql_error_fields("22P02", "expected JSON array", "",
                                col.empty() ? std::format("See the array element {}.", idx)
                                            : std::format("See the array element {} of key \"{}\".", idx, col), "");
    }

    Expected<void> assign_ndims(Dims& d, int ndims, std::string_view col) const
    {
        if (ndims <= 0) return expected_array(d, ndims, col);
        if (ndims > int(MaxArrayDims)) {
            return sql_error("54000", std::format("number of array dimensions ({}) exceeds the maximum allowed ({})", ndims, MaxArrayDims));
        }
        d.ndims = ndims;
        for (int i = 0; i < ndims; i++) d.dims[i] = -1, d.sizes[i] = 0;
        return {};
    }

    Expected<void> check_dimension(Dims& d, int ndim) const
    {
        const int dim = d.sizes[ndim];
        if (d.dims[ndim] == -1) d.dims[ndim] = dim;
        else if (d.dims[ndim] != dim) {
            return sql_error_detail("22P02", "malformed JSON array", "Multidimensional arrays must have sub-arrays with matching dimensions.");
        }
        d.sizes[ndim] = 0;
        if (ndim > 0) d.sizes[ndim - 1]++;
        return {};
    }

    Expected<void> array_dim(const JNode& n, int ndim, Dims& d, SqlType elem, ArrayBuilder& out, std::string_view col, int depth) const
    {
        if (depth > 1000 || stack_too_deep()) return stack_depth_error();
        if (n.k != JNode::array) return expected_array(d, ndim - 1, col);
        const bool first_scalar = !n.kids.empty() && t.nodes[n.kids[0]].k != JNode::array;
        if (d.ndims <= 0 && (n.kids.empty() || first_scalar)) {
            LOGOS_TRY_VOID(assign_ndims(d, ndim, col));
        }
        for (uint32_t k: n.kids) {
            const JNode& x = t.nodes[k];
            if (d.ndims > 0 && ndim >= d.ndims) {
                LOGOS_TRY(auto v, field_value(x, elem, {}, nullptr, depth + 1));
                if (!v.null && (v.type != elem.id || elem.id == TypeId::array)) {
                    LOGOS_TRY(v, cast(v, elem, pool, true));
                }
                out.push(v);
                d.sizes[ndim - 1]++;
            }
            else {
                LOGOS_TRY_VOID(array_dim(x, ndim + 1, d, elem, out, col, depth + 1));
                LOGOS_TRY_VOID(check_dimension(d, ndim));
            }
        }
        return {};
    }

    Expected<Value> array(const JNode& n, SqlType type, std::string_view col, int depth) const
    {
        Dims d;
        const SqlType elem = type.element();
        ArrayBuilder out(elem.id);
        LOGOS_TRY_VOID(array_dim(n, 1, d, elem, out, col, depth));
        d.dims[0] = d.sizes[0];
        if (out.size() == 0) return Value::of_text(TypeId::array, pool.keep(empty_array(elem.id)));
        ArrayShape sh;
        sh.ndim = d.ndims;
        for (int i = 0; i < d.ndims; i++) sh.dims[i] = uint32_t(d.dims[i]), sh.lbs[i] = 1;
        out.set_shape(sh);
        return std::move(out).value(pool);
    }

    // populate_record_field: a column's value from its node (null: no key or
    // JSON null); `dflt` a composite column's base value.
    Expected<Value> field_value(const JNode& n, SqlType type, std::string_view col, const Value* dflt, int depth) const
    {
        if (n.k == JNode::null) return Value::null_of(type.id);
        const auto fields = type.id == TypeId::record ? record_shape_fields(type.mod) : std::span<const RecordField>{};
        if (n.k == JNode::string || (type.id != TypeId::array && fields.empty())) return scalar(n, type);
        if (type.id == TypeId::array) return array(n, type, col, depth);
        // A composite's object (JsValueToJsObject).
        if (n.k != JNode::object) return param_error(std::format("cannot call populate_composite on {}", n.k == JNode::array ? "an array" : "a scalar"));
        std::vector<Value> base;
        if (dflt && !dflt->null && dflt->type == TypeId::record) base = record_fields(dflt->s);
        LOGOS_TRY(auto row, record(n, fields, base.empty() ? nullptr : &base, depth + 1));
        return Value::of_text(TypeId::record, pool.keep(make_record(row)));
    }

    // populate_record: each column by its key, else the base's value.
    Expected<std::vector<Value>> record(const JNode& obj, std::span<const RecordField> fields, const std::vector<Value>* base, int depth) const
    {
        if (depth > 1000 || stack_too_deep()) return stack_depth_error();
        std::vector<Value> row;
        row.reserve(fields.size());
        for (size_t i = 0; i < fields.size(); i++) {
            const Value* dflt = base && i < base->size() ? &(*base)[i] : nullptr;
            const JNode* n = field(obj, fields[i].name);
            if (!n) {
                row.push_back(dflt ? *dflt : Value::null_of(fields[i].type.id));
                continue;
            }
            LOGOS_TRY(auto v, field_value(*n, fields[i].type, fields[i].name, dflt, depth));
            if (!v.null && (v.type != fields[i].type.id || v.type == TypeId::array)) {
                LOGOS_TRY(v, cast(v, fields[i].type, pool, true));
            }
            row.push_back(v);
        }
        return row;
    }
};

}

namespace {
constexpr std::string_view json_record_names[] = {"json_to_record", "jsonb_to_record", "json_to_recordset", "jsonb_to_recordset",
                                                  "json_populate_record", "jsonb_populate_record", "json_populate_recordset",
                                                  "jsonb_populate_recordset"};
}

std::vector<RecordField> record_value_fields(std::span<const Value> values, int32_t shape)
{
    const auto sf = record_shape_fields(shape);
    std::vector<RecordField> r;
    for (size_t j = 0; j < values.size(); j++) {
        if (sf.size() == values.size()) r.push_back(sf[j]);
        else r.push_back(RecordField{std::format("f{}", j + 1), SqlType{values[j].type}});
    }
    return r;
}

Expected<void> row_shape_matched(std::span<const RecordField> got, std::span<const RecordField> want)
{
    static constexpr std::string_view msg = "function return row and query-specified return row do not match";
    if (got.size() != want.size()) {
        return sql_error_detail("42804", std::string(msg),
                                std::format("Returned row contains {} attribute{}, but query expects {}.", got.size(), got.size() == 1 ? "" : "s",
                                            want.size()));
    }
    for (size_t i = 0; i < got.size(); i++) {
        if (got[i].type.id == want[i].type.id && got[i].type.elem == want[i].type.elem) continue;
        return sql_error_detail("42804", std::string(msg),
                                std::format("Returned type {} at ordinal position {}, but query expects {}.", type_name(unmodified(got[i].type)),
                                            i + 1, type_name(unmodified(want[i].type))));
    }
    return {};
}

int json_record_fn(std::string_view name) noexcept
{
    for (int i = 0; i < 8; i++) {
        if (json_record_names[i] == name) return i;
    }
    return -1;
}

std::string_view json_record_fn_name(int code) noexcept
{
    return code >= 0 && code < 8 ? json_record_names[code] : std::string_view();
}

Expected<std::vector<std::vector<Value>>> json_populate(const Value& json, std::span<const RecordField> fields, const std::vector<Value>* base,
                                                        bool set, std::string_view fname, TextPool& pool)
{
    std::vector<std::vector<Value>> rows;
    if (json.null) {
        // populate_record_worker: a NULL json is the base (or a row of NULLs);
        // populate_recordset_worker: no rows.
        if (set) return rows;
        std::vector<Value> row;
        for (size_t i = 0; i < fields.size(); i++) row.push_back(base && i < base->size() ? (*base)[i] : Value::null_of(fields[i].type.id));
        rows.push_back(std::move(row));
        return rows;
    }
    std::string text;
    const bool jsonb = json.type == TypeId::jsonb;
    if (jsonb) {
        LOGOS_TRY(auto t, cast(json, SqlType{TypeId::text}, pool, true));
        text = std::string(t.s);
    }
    LOGOS_TRY(auto t, tree_of(jsonb ? std::string_view(text) : json.s, true));
    Populate p{t, jsonb, pool};
    const JNode& root = t.nodes[0];
    if (!set) {
        if (root.k != JNode::object) return param_error(std::format("cannot call populate_composite on {}", root.k == JNode::array ? "an array" : "a scalar"));
        LOGOS_TRY(auto row, p.record(root, fields, base, 0));
        rows.push_back(std::move(row));
        return rows;
    }
    // N-R8: PostgreSQL 19's words (jsonfuncs.c): jsonb's any non-array, json's an object's.
    if (root.k != JNode::array && jsonb) return param_error(std::format("cannot call {} on a non-array", fname));
    if (root.k == JNode::object) return param_error(std::format("cannot call {} on an object", fname));
    if (root.k != JNode::array) return param_error(std::format("cannot call {} on a scalar", fname));
    for (uint32_t k: root.kids) {
        const JNode& x = t.nodes[k];
        if (x.k != JNode::object) {
            return param_error(std::format("argument of {} must be an array of objects", fname));
        }
        LOGOS_TRY(auto row, p.record(x, fields, base, 0));
        rows.push_back(std::move(row));
    }
    return rows;
}

std::optional<std::pair<JsonSrf, bool>> json_srf_of(std::string_view name) noexcept
{
    if (name == "jsonb_path_query" || name == "jsonb_path_query_tz") return std::pair{JsonSrf::path_query, true};
    static constexpr JsonSrf all[] = {JsonSrf::each, JsonSrf::each_text, JsonSrf::object_keys, JsonSrf::array_elements,
                                      JsonSrf::array_elements_text};
    for (const JsonSrf f: all) {
        if (name == json_srf_name(f, TypeId::json)) return std::pair{f, false};
        if (name == json_srf_name(f, TypeId::jsonb)) return std::pair{f, true};
    }
    return std::nullopt;
}

std::vector<RecordField> json_srf_columns(JsonSrf fn, SqlType jt)
{
    const SqlType text{TypeId::text};
    switch (fn) {
        case JsonSrf::each: return {{"key", text}, {"value", jt}};
        case JsonSrf::each_text: return {{"key", text}, {"value", text}};
        case JsonSrf::object_keys: return {{std::string(json_srf_name(fn, jt.id)), text}};
        case JsonSrf::array_elements: return {{"value", jt}};
        case JsonSrf::array_elements_text: return {{"value", text}};
        case JsonSrf::path_query: return {{"jsonb_path_query", jt}};
    }
    return {};
}

std::string_view json_srf_name(JsonSrf fn, TypeId t) noexcept
{
    const bool b = t == TypeId::jsonb;
    switch (fn) {
        case JsonSrf::each: return b ? "jsonb_each" : "json_each";
        case JsonSrf::each_text: return b ? "jsonb_each_text" : "json_each_text";
        case JsonSrf::object_keys: return b ? "jsonb_object_keys" : "json_object_keys";
        case JsonSrf::array_elements: return b ? "jsonb_array_elements" : "json_array_elements";
        case JsonSrf::array_elements_text: return b ? "jsonb_array_elements_text" : "json_array_elements_text";
        case JsonSrf::path_query: return "jsonb_path_query";
    }
    return "";
}

}
