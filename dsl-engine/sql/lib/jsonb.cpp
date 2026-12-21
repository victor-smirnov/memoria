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

// jsonb as a Writ document's image (docs/sql-json-design.md, R2–R4).

#include <memoria/sql/json.hpp>
#include <memoria/sql/dense_key.hpp>
#include <memoria/sql/numeric.hpp>
#include <memoria/sql/text_pool.hpp>

#include "engine.hpp"

#include <memoria/core/tools/writ_datatypes.hpp>
#include <memoria/core/tools/writ_documents.hpp>

#include <logos/writ/arena_string.hpp>
#include <logos/writ/document.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/type_codes.hpp>
#include <logos/writ/user_datatype.hpp>
#include <logos/writ/view.hpp>
#if defined(LOGOS_WRIT_ORDERED_MAP)
#include <logos/writ/ordered_map.hpp>
#endif

#include "jsonb_writ.hpp"

#include <mutex>
#include <vector>

namespace memoria::sql {

#if defined(LOGOS_WRIT_ORDERED_MAP) && defined(LOGOS_WRIT_VARIABLE_USER_DATATYPES)

namespace lw = logos::writ;

namespace {

void numeric_text(const uint8_t* v, uint32_t len, std::string& out)
{
    out += numeric_of_writ(v, len).text();
}

int numeric_compare(const uint8_t* a, uint32_t alen, const uint8_t* b, uint32_t blen)
{
    return compare(numeric_of_writ(a, alen), numeric_of_writ(b, blen));
}

uint64_t numeric_hash(const uint8_t* v, uint32_t len)
{
    return hash(numeric_of_writ(v, len));
}

}

bool jsonb_supported() noexcept { return true; }

Expected<void> register_writ_numeric()
{
    static std::once_flag once;
    static std::string failure;
    std::call_once(once, [] {
        if (lw::find_user_datatype(WritNumericCode)) return;
        const lw::UserDatatype dt{.code = WritNumericCode, .name = "memoria::sql::Numeric", .size = 0,
                                  .to_text = numeric_text, .check = numeric_writ_check, .compare = numeric_compare,
                                  .hash = numeric_hash};
        if (auto r = lw::register_user_datatype(dt); !r) failure = r.error();
    });
    if (!failure.empty()) return sql_error("XX000", "the Writ numeric is not registered: " + failure);
    return {};
}

namespace {

// jsonb_in's builder: the values as they complete, objects built canonical.
class Builder final: public JsonEvents {
public:
    explicit Builder(lw::Arena& arena): arena_(arena) {}

    // A Writ document nests to DeepCopyState::kCopyMaxDepth (its copies and
    // compaction recurse); PostgreSQL's limit is its stack's. Past it 54001, as
    // PostgreSQL's (Q-R23: XX000 "writ::too_deep" from the image).
    Expected<void> deeper() const
    {
        if (frames_.size() >= size_t(lw::DeepCopyState::kCopyMaxDepth)) {
            return sql_error_detail("54001", "stack depth limit exceeded",
                                         std::format("jsonb nests at most {} levels.", lw::DeepCopyState::kCopyMaxDepth));
        }
        return {};
    }

    Expected<void> object_start() override
    {
        LOGOS_TRY_VOID(deeper());
        frames_.push_back(Frame{true, {}, {}});
        return {};
    }

    Expected<void> object_end() override
    {
        Frame f = std::move(frames_.back());
        frames_.pop_back();
        std::vector<std::pair<std::string_view, lw::AnyVal>> pairs;
        pairs.reserve(f.vals.size());
        for (size_t i = 0; i < f.vals.size(); i++) pairs.emplace_back(f.keys[i], f.vals[i]);
        LOGOS_TRY(auto* m, lw::OrderedMap::build(arena_, pairs, lw::OrderedMap::Build::PG_CANONICAL));
        lw::AnyVal v;
        v.set_ref(m);
        return add(v);
    }

    Expected<void> array_start() override
    {
        LOGOS_TRY_VOID(deeper());
        frames_.push_back(Frame{false, {}, {}});
        return {};
    }

    Expected<void> array_end() override
    {
        Frame f = std::move(frames_.back());
        frames_.pop_back();
        LOGOS_TRY(auto* a, lw::ObjectArray::create(arena_, std::max<size_t>(f.vals.size(), 1)));
        for (const auto& x: f.vals) {
            LOGOS_TRY_VOID(a->push_back(x, arena_));
        }
        lw::AnyVal v;
        v.set_ref(a);
        return add(v);
    }

    Expected<void> key(std::string_view k) override
    {
        frames_.back().keys.emplace_back(k);
        return {};
    }

    Expected<void> scalar(JsonScalar t, std::string_view text) override
    {
        switch (t) {
            case JsonScalar::null: return add(lw::AnyVal{});
            case JsonScalar::true_: return add(lw::AnyVal::pod_bool(true, uint8_t(lw::tc::WA_BOOL)));
            case JsonScalar::false_: return add(lw::AnyVal::pod_bool(false, uint8_t(lw::tc::WA_BOOL)));
            case JsonScalar::string: {
                LOGOS_TRY(auto* str, lw::ArenaString::create(arena_, text));
                lw::AnyVal v;
                v.set_ref(str);
                return add(v);
            }
            case JsonScalar::number: {
                LOGOS_TRY(auto n, Numeric::parse(text, pool_));
                bytes_.clear();
                numeric_writ_bytes(n, bytes_);
                LOGOS_TRY(auto v, lw::new_user_value(arena_, WritNumericCode, bytes_.data(), uint32_t(bytes_.size())));
                return add(v);
            }
        }
        return {};
    }

    lw::AnyVal root() const noexcept { return root_; }

private:
    struct Frame {
        bool object;
        std::vector<lw::AnyVal> vals;
        std::vector<std::string> keys;
    };

    Expected<void> add(lw::AnyVal v)
    {
        if (frames_.empty()) root_ = v;
        else frames_.back().vals.push_back(v);
        return {};
    }

    lw::Arena& arena_;
    std::vector<Frame> frames_;
    lw::AnyVal root_;
    TextPool pool_;
    std::string bytes_;
};

}

namespace jsonb_writ {

Kind kind_of(lw::AnyVal v) noexcept
{
    if (v.is_null()) return Kind::null;
    if (v.is_pod()) return Kind::boolean;
    const uint64_t c = lw::kind_code(v);
    if (c == lw::tc::STRING) return Kind::string;
    if (c == lw::tc::ARRAY) return Kind::array;
    if (c == lw::tc::ORDMAP) return Kind::object;
    return Kind::number;
}

std::string_view str_of(lw::AnyVal v) noexcept
{
    return reinterpret_cast<const lw::ArenaString*>(v.resolve())->view();
}

const lw::ObjectArray* arr_of(lw::AnyVal v) noexcept
{
    return reinterpret_cast<const lw::ObjectArray*>(v.resolve());
}

const lw::OrderedMap* map_of(lw::AnyVal v) noexcept
{
    return reinterpret_cast<const lw::OrderedMap*>(v.resolve());
}

Numeric num_of(lw::AnyVal v) noexcept
{
    const auto u = lw::user_value(v);
    return u ? numeric_of_writ(u->data, u->len) : Numeric::nan();
}

void out_value(std::string& out, lw::AnyVal v)
{
    switch (kind_of(v)) {
        case Kind::null: out += "null"; break;
        case Kind::boolean: out += v.as_bool() ? "true" : "false"; break;
        case Kind::string: json_escape(out, str_of(v)); break;
        case Kind::number: out += num_of(v).text(); break;
        case Kind::array: {
            const auto* a = arr_of(v);
            out.push_back('[');
            for (uint64_t i = 0; i < a->size(); i++) {
                if (i) out += ", ";
                out_value(out, a->get(i));
            }
            out.push_back(']');
            break;
        }
        case Kind::object: {
            const auto* m = map_of(v);
            out.push_back('{');
            for (uint64_t i = 0; i < m->size(); i++) {
                if (i) out += ", ";
                json_escape(out, m->key_at(i));
                out += ": ";
                out_value(out, m->val_at(i));
            }
            out.push_back('}');
            break;
        }
    }
}

// The root of a jsonb's image; `buffer` holds it when not 8-aligned.
Expected<lw::AnyVal> root_of(std::string_view image, std::vector<uint64_t>& buffer)
{
    // A stored image's numbers need their datatype in this process too (Q-R23:
    // a fresh process read them as "a datatype that is not registered",
    // compared them equal and keyed them empty, until a jsonb was parsed).
    LOGOS_TRY_VOID(register_writ_numeric());
    const std::span<const uint64_t> words(reinterpret_cast<const uint64_t*>(image.data()), image.size() / 8);
    return writ_image_root(writ_image_aligned(words, buffer));
}

Expected<Writer> Writer::make(size_t capacity)
{
    LOGOS_TRY_VOID(register_writ_numeric());
    LOGOS_TRY(auto doc, lw::WritCtr::make(std::max<size_t>(256, capacity)));
    return Writer(std::move(doc));
}

Writer::Writer(lw::WritCtr&& doc): doc_(std::move(doc)), st_(std::make_unique<lw::DeepCopyState>(doc_.holder())) {}

Expected<lw::AnyVal> Writer::copy(lw::AnyVal src)
{
    if (!src.is_ref()) return src;
    const lw::AnyVal r = lw::deep_copy_anyval(src, *st_);
    if (r.is_null() || st_->failed) return sql_error("54000", "a jsonb value too large or too deep to copy");
    return r;
}

Expected<lw::AnyVal> Writer::string(std::string_view s)
{
    LOGOS_TRY(auto* str, lw::ArenaString::create(doc_.arena(), s));
    lw::AnyVal v;
    v.set_ref(str);
    return v;
}

Expected<lw::AnyVal> Writer::number(const Numeric& n)
{
    bytes_.clear();
    numeric_writ_bytes(n, bytes_);
    LOGOS_TRY(auto v, lw::new_user_value(doc_.arena(), WritNumericCode, bytes_.data(), uint32_t(bytes_.size())));
    return v;
}

lw::AnyVal Writer::boolean(bool b) noexcept
{
    return lw::AnyVal::pod_bool(b, uint8_t(lw::tc::WA_BOOL));
}

Expected<lw::AnyVal> Writer::array(std::span<const lw::AnyVal> xs)
{
    LOGOS_TRY(auto* a, lw::ObjectArray::create(doc_.arena(), std::max<size_t>(xs.size(), 1)));
    for (const auto& x: xs) {
        LOGOS_TRY_VOID(a->push_back(x, doc_.arena()));
    }
    lw::AnyVal v;
    v.set_ref(a);
    return v;
}

Expected<lw::AnyVal> Writer::object(std::span<const std::pair<std::string_view, lw::AnyVal>> pairs)
{
    LOGOS_TRY(auto* m, lw::OrderedMap::build(doc_.arena(), pairs, lw::OrderedMap::Build::PG_CANONICAL));
    lw::AnyVal v;
    v.set_ref(m);
    return v;
}

Expected<std::string> Writer::image(lw::AnyVal root)
{
    doc_.set_root(root);
    LOGOS_TRY(auto image, writ_image(doc_, WritImageMode::COMPACT));
    const auto bytes = writ_image_bytes(image);
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

Expected<std::string> image_of(lw::AnyVal v)
{
    LOGOS_TRY(auto w, Writer::make(256));
    LOGOS_TRY(auto c, w.copy(v));
    return w.image(c);
}

}

using namespace jsonb_writ;

namespace {

// compareJsonbContainers: the values' tokens in step. A top-level scalar is
// PostgreSQL's raw-scalar array of one element.
struct Token {
    enum T: uint8_t { begin_array, begin_object, key, value, element, end_array, end_object, done } t;
    lw::AnyVal v;
    bool raw{};
    std::string_view name{};
};

class Walker {
public:
    explicit Walker(lw::AnyVal root): root_(root) {}

    Token next()
    {
        if (!started_) {
            started_ = true;
            const Kind k = kind_of(root_);
            if (k == Kind::array || k == Kind::object) return open(root_);
            // A raw scalar: an array of one.
            frames_.push_back(Frame{root_, false, true, 0, false});
            return Token{Token::begin_array, root_, true};
        }
        while (!frames_.empty()) {
            Frame& f = frames_.back();
            if (f.raw) {
                if (f.i == 0) {
                    f.i = 1;
                    return Token{Token::element, f.c};
                }
                frames_.pop_back();
                return Token{Token::end_array, {}};
            }
            if (!f.object) {
                const auto* a = arr_of(f.c);
                if (f.i < a->size()) {
                    const lw::AnyVal x = a->get(f.i++);
                    const Kind k = kind_of(x);
                    if (k == Kind::array || k == Kind::object) return open(x);
                    return Token{Token::element, x};
                }
                frames_.pop_back();
                return Token{Token::end_array, {}};
            }
            const auto* m = map_of(f.c);
            if (f.i < m->size()) {
                if (!f.value_next) {
                    f.value_next = true;
                    return Token{Token::key, {}, false, m->key_at(f.i)};
                }
                f.value_next = false;
                const lw::AnyVal x = m->val_at(f.i++);
                const Kind k = kind_of(x);
                if (k == Kind::array || k == Kind::object) return open(x);
                return Token{Token::value, x};
            }
            frames_.pop_back();
            return Token{Token::end_object, {}};
        }
        return Token{Token::done, {}};
    }

    static uint64_t count(lw::AnyVal c) noexcept
    {
        return kind_of(c) == Kind::array ? arr_of(c)->size() : kind_of(c) == Kind::object ? map_of(c)->size() : 1;
    }

private:
    struct Frame {
        lw::AnyVal c;
        bool object;
        bool raw;
        uint64_t i;
        bool value_next;
    };

    Token open(lw::AnyVal c)
    {
        const bool object = kind_of(c) == Kind::object;
        frames_.push_back(Frame{c, object, false, 0, false});
        return Token{object ? Token::begin_object : Token::begin_array, c};
    }

    lw::AnyVal root_;
    bool started_{};
    std::vector<Frame> frames_;
};

int compare_bytes(std::string_view a, std::string_view b) noexcept
{
    const int c = std::memcmp(a.data(), b.data(), std::min(a.size(), b.size()));
    if (c) return c < 0 ? -1 : 1;
    return a.size() < b.size() ? -1 : a.size() > b.size();
}

int compare_scalars(lw::AnyVal a, lw::AnyVal b) noexcept
{
    switch (kind_of(a)) {
        case Kind::null: return 0;
        case Kind::boolean: return int(a.as_bool()) - int(b.as_bool());
        case Kind::string: return compare_bytes(str_of(a), str_of(b));
        case Kind::number: return compare(num_of(a), num_of(b));
        default: return 0;
    }
}

// PostgreSQL's type of a token's value: its container's for a begin.
int type_rank(const Token& t) noexcept
{
    if (t.t == Token::key) return int(Kind::string);
    if (t.t == Token::begin_array) return 0x10;
    if (t.t == Token::begin_object) return 0x11;
    return int(kind_of(t.v));
}

int compare_roots(lw::AnyVal a, lw::AnyVal b) noexcept
{
    Walker wa(a), wb(b);
    int res = 0;
    do {
        const Token ta = wa.next(), tb = wb.next();
        if (ta.t == tb.t) {
            if (ta.t == Token::done) break;
            if (ta.t == Token::end_array || ta.t == Token::end_object) continue;
            if (ta.t == Token::key) {
                res = compare_bytes(ta.name, tb.name);
            }
            else if (ta.t == Token::begin_array) {
                if (ta.raw != tb.raw) res = ta.raw ? -1 : 1;
                const uint64_t na = ta.raw ? 1 : Walker::count(ta.v), nb = tb.raw ? 1 : Walker::count(tb.v);
                if (na != nb) res = na > nb ? 1 : -1;
            }
            else if (ta.t == Token::begin_object) {
                const uint64_t na = Walker::count(ta.v), nb = Walker::count(tb.v);
                if (na != nb) res = na > nb ? 1 : -1;
            }
            else {
                const int ra = type_rank(ta), rb = type_rank(tb);
                res = ra == rb ? compare_scalars(ta.v, tb.v) : (ra > rb ? 1 : -1);
            }
        }
        else {
            const int ra = type_rank(ta), rb = type_rank(tb);
            res = ra > rb ? 1 : -1;
        }
    }
    while (res == 0);
    return res < 0 ? -1 : res > 0;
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

uint64_t hash_value(lw::AnyVal v) noexcept
{
    switch (kind_of(v)) {
        case Kind::null: return 0x6e756c6cull;
        case Kind::boolean: return v.as_bool() ? 0x74727565ull : 0x66616c73ull;
        case Kind::string: return mix(1, hash_bytes(str_of(v)));
        case Kind::number: return mix(2, hash(num_of(v)));
        case Kind::array: {
            const auto* a = arr_of(v);
            uint64_t h = mix(3, a->size());
            for (uint64_t i = 0; i < a->size(); i++) h = mix(h, hash_value(a->get(i)));
            return h;
        }
        case Kind::object: {
            const auto* m = map_of(v);
            uint64_t h = mix(4, m->size());
            for (uint64_t i = 0; i < m->size(); i++) {
                h = mix(h, hash_bytes(m->key_at(i)));
                h = mix(h, hash_value(m->val_at(i)));
            }
            return h;
        }
    }
    return 0;
}

}

Expected<std::string> jsonb_in(std::string_view text)
{
    LOGOS_TRY_VOID(register_writ_numeric());
    LOGOS_TRY(auto doc, lw::WritCtr::make(std::max<size_t>(256, text.size() * 2)));
    Builder b(doc.arena());
    LOGOS_TRY_VOID(json_parse(text, &b, true));
    doc.set_root(b.root());
    LOGOS_TRY(auto image, writ_image(doc, WritImageMode::COMPACT));
    const auto bytes = writ_image_bytes(image);
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

Expected<std::string> jsonb_out(std::string_view image)
{
    std::vector<uint64_t> buffer;
    LOGOS_TRY(auto root, root_of(image, buffer));
    std::string out;
    out_value(out, root);
    return out;
}

int jsonb_compare(std::string_view a, std::string_view b) noexcept
{
    std::vector<uint64_t> ba, bb;
    auto ra = root_of(a, ba);
    auto rb = root_of(b, bb);
    if (!ra || !rb) return int(bool(ra)) - int(bool(rb));
    return compare_roots(*ra, *rb);
}

void jsonb_key_append(std::string_view image, std::string& out)
{
    std::vector<uint64_t> buffer;
    auto r = root_of(image, buffer);
    if (!r) return;
    auto scalar = [&](lw::AnyVal v) {
        switch (kind_of(v)) {
            case Kind::null: out.push_back(char(0x80)); break;
            case Kind::string:
                out.push_back(char(0x82));
                dense::key_append(Value::of_text(TypeId::text, str_of(v)), out);
                break;
            case Kind::number:
                out.push_back(char(0x83));
                dense::key_append(Value::of_numeric(num_of(v)), out);
                break;
            case Kind::boolean:
                out.push_back(char(0x84));
                out.push_back(char(v.as_bool() ? 1 : 0));
                break;
            default: break;
        }
    };
    Walker w(*r);
    while (true) {
        const Token t = w.next();
        switch (t.t) {
            case Token::done: return;
            case Token::end_array: case Token::end_object: break;
            case Token::begin_array:
                // The count first: compareJsonbContainers' count decides over the raw flag.
                out.push_back(char(0x90));
                dense::key_append_int(t.raw ? 1 : __int128(Walker::count(t.v)), out);
                out.push_back(char(t.raw ? 0 : 1));
                break;
            case Token::begin_object:
                out.push_back(char(0x91));
                dense::key_append_int(__int128(Walker::count(t.v)), out);
                break;
            case Token::key:
                out.push_back(char(0x82));
                dense::key_append(Value::of_text(TypeId::text, t.name), out);
                break;
            case Token::value: case Token::element: scalar(t.v); break;
        }
    }
}

uint64_t jsonb_hash(std::string_view a) noexcept
{
    std::vector<uint64_t> buffer;
    auto r = root_of(a, buffer);
    return r ? hash_value(*r) : 0;
}

Expected<JsonbScalar> jsonb_scalar(std::string_view image, TextPool& pool)
{
    std::vector<uint64_t> buffer;
    LOGOS_TRY(auto root, root_of(image, buffer));
    JsonbScalar s;
    switch (kind_of(root)) {
        case Kind::null: s.kind = "null"; break;
        case Kind::string: s.kind = "string"; break;
        case Kind::boolean: s.kind = "boolean"; s.b = root.as_bool(); break;
        case Kind::number: s.kind = "numeric"; s.n = own(num_of(root), pool); break;
        case Kind::array: s.kind = "array"; break;
        case Kind::object: s.kind = "object"; break;
    }
    return s;
}

#else

bool jsonb_supported() noexcept { return false; }

namespace {
Unexpected unsupported()
{
    return sql_error("0A000", "jsonb needs a newer Logos (the ordered Writ map and variable-size user datatypes)");
}
}

Expected<void> register_writ_numeric() { return unsupported(); }
Expected<std::string> jsonb_in(std::string_view) { return unsupported(); }
Expected<std::string> jsonb_out(std::string_view) { return unsupported(); }
int jsonb_compare(std::string_view a, std::string_view b) noexcept { return a.compare(b); }
uint64_t jsonb_hash(std::string_view) noexcept { return 0; }
void jsonb_key_append(std::string_view image, std::string& out) { out.append(image); }
Expected<JsonbScalar> jsonb_scalar(std::string_view, TextPool&) { return unsupported(); }

#endif

}
