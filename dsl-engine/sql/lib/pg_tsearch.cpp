// Full text search (docs/sql-fts-extensions-design.md, FTS1): the engine's
// side of tsvector and tsquery. PostgreSQL's functions are the port's
// (pg_tsearch_port.cpp: src/backend/utils/adt/ts*.c of PostgreSQL 19.0),
// called with Datums made of the engine's values; a value's bytes are
// PostgreSQL's image without the varlena header.

// The engine's headers first: the port's macros (Max, Assert, ERROR) after them.
#include "pg_tsearch.hpp"
#include "ts_objects.hpp"
#include "pg_port.hpp"
#include <cerrno>
#include <climits>
#include <memoria/sql/array.hpp>
#include <memoria/sql/collation.hpp>
#include <memoria/sql/record.hpp>
#include <memoria/sql/json.hpp>

#include <map>

#include <algorithm>
#include <cstring>

#include "postgres.h"
#include "fmgr.h"
#include "catalog/pg_type.h"
#include "catalog/pg_collation_d.h"
#include "lib/stringinfo.h"
#include "tsearch/ts_type.h"
#include "tsearch/ts_utils.h"
#include "tsearch/ts_cache.h"
#include "tsearch/ts_public.h"
#include "utils/array.h"
#include "utils/builtins.h"

// FTS3: pg_ts_cache.cpp's: a parser's or template's function by name.
PGFunction ts_function_named(std::string_view name);

namespace memoria::sql::tsearch {

namespace {

namespace pp = pg_port;

// ---- the signatures (Fn::ts_fn's first argument their index)

struct Entry {
    Signature sig;
    PGFunction fn;   // none: the engine's (ts_rewrite of a query)
};

const Entry Entries[] = {
    {{"length", "v", 'i'}, tsvector_length},
    {{"strip", "v", 'v'}, tsvector_strip},
    {{"setweight", "vc", 'v'}, tsvector_setweight},
    {{"setweight", "vcT", 'v'}, tsvector_setweight_by_filter},
    {{"tsvector_concat", "vv", 'v'}, tsvector_concat},
    {{"ts_delete", "vt", 'v'}, tsvector_delete_str},
    {{"ts_delete", "vT", 'v'}, tsvector_delete_arr},
    {{"tsvector_to_array", "v", 'T'}, tsvector_to_array},
    {{"array_to_tsvector", "T", 'v'}, array_to_tsvector},
    {{"ts_filter", "vC", 'v'}, tsvector_filter},
    {{"ts_match_vq", "vq", 'b'}, ts_match_vq},
    {{"ts_match_qv", "qv", 'b'}, ts_match_qv},
    {{"tsvector_lt", "vv", 'b'}, tsvector_lt},
    {{"tsvector_le", "vv", 'b'}, tsvector_le},
    {{"tsvector_eq", "vv", 'b'}, tsvector_eq},
    {{"tsvector_ne", "vv", 'b'}, tsvector_ne},
    {{"tsvector_ge", "vv", 'b'}, tsvector_ge},
    {{"tsvector_gt", "vv", 'b'}, tsvector_gt},
    {{"tsvector_cmp", "vv", 'i'}, tsvector_cmp},
    {{"tsquery_lt", "qq", 'b'}, tsquery_lt},
    {{"tsquery_le", "qq", 'b'}, tsquery_le},
    {{"tsquery_eq", "qq", 'b'}, tsquery_eq},
    {{"tsquery_ne", "qq", 'b'}, tsquery_ne},
    {{"tsquery_ge", "qq", 'b'}, tsquery_ge},
    {{"tsquery_gt", "qq", 'b'}, tsquery_gt},
    {{"tsquery_cmp", "qq", 'i'}, tsquery_cmp},
    {{"tsquery_and", "qq", 'q'}, tsquery_and},
    {{"tsquery_or", "qq", 'q'}, tsquery_or},
    {{"tsquery_phrase", "qq", 'q'}, tsquery_phrase},
    {{"tsquery_phrase", "qqi", 'q'}, tsquery_phrase_distance},
    {{"tsquery_not", "q", 'q'}, tsquery_not},
    {{"tsq_mcontains", "qq", 'b'}, tsq_mcontains},
    {{"tsq_mcontained", "qq", 'b'}, tsq_mcontained},
    {{"numnode", "q", 'i'}, tsquery_numnode},
    {{"querytree", "q", 't'}, tsquerytree},
    {{"ts_rewrite", "qqq", 'q'}, tsquery_rewrite},
    {{"ts_rewrite", "qt", 'q'}, nullptr},
    {{"ts_rank", "fvqi", 'r'}, ts_rank_wttf},
    {{"ts_rank", "fvq", 'r'}, ts_rank_wtt},
    {{"ts_rank", "vqi", 'r'}, ts_rank_ttf},
    {{"ts_rank", "vq", 'r'}, ts_rank_tt},
    {{"ts_rank_cd", "fvqi", 'r'}, ts_rankcd_wttf},
    {{"ts_rank_cd", "fvq", 'r'}, ts_rankcd_wtt},
    {{"ts_rank_cd", "vqi", 'r'}, ts_rankcd_ttf},
    {{"ts_rank_cd", "vq", 'r'}, ts_rankcd_tt},
    {{"tsvectorin", "s", 'v'}, tsvectorin},
    {{"tsvectorout", "v", 's'}, tsvectorout},
    {{"tsqueryin", "s", 'q'}, tsqueryin},
    {{"tsqueryout", "q", 's'}, tsqueryout},
    // FTS2: the parser's and the dictionaries' (to_tsany.c, ts_parse.c, dict.c, wparser.c)
    {{"ts_match_tt", "tt", 'b'}, ts_match_tt},
    {{"ts_match_tq", "tq", 'b'}, ts_match_tq},
    {{"to_tsvector", "t", 'v'}, to_tsvector},
    {{"to_tsvector", "gt", 'v'}, to_tsvector_byid},
    {{"to_tsvector", "j", 'v'}, json_string_to_tsvector},
    {{"to_tsvector", "gj", 'v'}, json_string_to_tsvector_byid},
    {{"to_tsvector", "J", 'v'}, jsonb_string_to_tsvector},
    {{"to_tsvector", "gJ", 'v'}, jsonb_string_to_tsvector_byid},
    {{"json_to_tsvector", "jJ", 'v'}, json_to_tsvector},
    {{"json_to_tsvector", "gjJ", 'v'}, json_to_tsvector_byid},
    {{"jsonb_to_tsvector", "JJ", 'v'}, jsonb_to_tsvector},
    {{"jsonb_to_tsvector", "gJJ", 'v'}, jsonb_to_tsvector_byid},
    {{"ts_headline", "tq", 't'}, ts_headline},
    {{"ts_headline", "tqt", 't'}, ts_headline_opt},
    {{"ts_headline", "gtq", 't'}, ts_headline_byid},
    {{"ts_headline", "gtqt", 't'}, ts_headline_byid_opt},
    {{"ts_headline", "jq", 'j'}, ts_headline_json},
    {{"ts_headline", "jqt", 'j'}, ts_headline_json_opt},
    {{"ts_headline", "gjq", 'j'}, ts_headline_json_byid},
    {{"ts_headline", "gjqt", 'j'}, ts_headline_json_byid_opt},
    {{"ts_headline", "Jq", 'J'}, ts_headline_jsonb},
    {{"ts_headline", "Jqt", 'J'}, ts_headline_jsonb_opt},
    {{"ts_headline", "gJq", 'J'}, ts_headline_jsonb_byid},
    {{"ts_headline", "gJqt", 'J'}, ts_headline_jsonb_byid_opt},
    {{"to_tsquery", "t", 'q'}, to_tsquery},
    {{"to_tsquery", "gt", 'q'}, to_tsquery_byid},
    {{"plainto_tsquery", "t", 'q'}, plainto_tsquery},
    {{"plainto_tsquery", "gt", 'q'}, plainto_tsquery_byid},
    {{"phraseto_tsquery", "t", 'q'}, phraseto_tsquery},
    {{"phraseto_tsquery", "gt", 'q'}, phraseto_tsquery_byid},
    {{"websearch_to_tsquery", "t", 'q'}, websearch_to_tsquery},
    {{"websearch_to_tsquery", "gt", 'q'}, websearch_to_tsquery_byid},
    {{"ts_lexize", "dt", 'T'}, ts_lexize},
    {{"get_current_ts_config", "", 'g'}, get_current_ts_config},
};

const std::vector<Signature>& all_signatures()
{
    static const std::vector<Signature> r = [] {
        std::vector<Signature> v;
        for (const auto& e: Entries) v.push_back(e.sig);
        return v;
    }();
    return r;
}

int index_of(std::string_view name, std::string_view args)
{
    for (size_t i = 0; i < std::size(Entries); i++) {
        if (Entries[i].sig.name == name && Entries[i].sig.args == args) return int(i);
    }
    return -1;
}

Unexpected error_of(const pp::Report& r)
{
    return sql_error_detail_hint(r.sqlstate, r.message, r.detail, r.hint);
}

// The call's world: the database's ctype (L1).
// ---- FTS2: json and jsonb for to_tsvector's and ts_headline's json forms
// (the port's iterate_json(b)_values, transform_json(b)_string_values): a
// value's text parsed (jsonb's as jsonb_out writes it, so in jsonb's order).

std::optional<std::string> json_text(std::string_view image, bool jsonb)
{
    if (!jsonb) return std::string(image);
    auto t = jsonb_out(image);
    if (!t) return std::nullopt;
    return std::move(*t);
}

// jsonfuncs.h's JsonToIndex
constexpr uint32_t JtiKey = 1, JtiString = 2, JtiNumeric = 4, JtiBool = 8;

std::optional<std::vector<std::string>> json_values(std::string_view image, bool jsonb, uint32_t flags)
{
    struct Gather: JsonEvents {
        uint32_t flags;
        std::vector<std::string> out;
        Expected<void> key(std::string_view k) override
        {
            if (flags & JtiKey) out.emplace_back(k);
            return {};
        }
        Expected<void> scalar(JsonScalar t, std::string_view v) override
        {
            if ((t == JsonScalar::string && (flags & JtiString)) || (t == JsonScalar::number && (flags & JtiNumeric))) out.emplace_back(v);
            else if ((t == JsonScalar::true_ || t == JsonScalar::false_) && (flags & JtiBool)) out.emplace_back(t == JsonScalar::true_ ? "true" : "false");
            return {};
        }
    } g;
    g.flags = flags;
    auto text = json_text(image, jsonb);
    if (!text || !json_parse(*text, &g, true)) return std::nullopt;
    return std::move(g.out);
}

std::optional<std::vector<std::optional<std::string>>> jsonb_flag_items(std::string_view image)
{
    // An array's elements, a scalar as an array of one; an element not a
    // string (a container among them) nullopt.
    struct Items: JsonEvents {
        int depth = 0;
        bool object_top = false;
        std::vector<std::optional<std::string>> out;
        Expected<void> object_start() override
        {
            if (depth == 0) object_top = true;
            else if (depth == 1) out.emplace_back();
            depth++;
            return {};
        }
        Expected<void> array_start() override
        {
            if (depth == 1) out.emplace_back();
            depth++;
            return {};
        }
        Expected<void> object_end() override { depth--; return {}; }
        Expected<void> array_end() override { depth--; return {}; }
        Expected<void> scalar(JsonScalar t, std::string_view v) override
        {
            if (depth <= 1) {
                if (t == JsonScalar::string) out.emplace_back(std::string(v));
                else out.emplace_back();
            }
            return {};
        }
    } it;
    auto text = json_text(image, true);
    if (!text || !json_parse(*text, &it, true) || it.object_top) return std::nullopt;
    return std::move(it.out);
}

std::optional<std::string> json_replace(std::string_view image, bool jsonb, const std::vector<std::string>& strings)
{
    // transform_json_string_values's text: no blanks, a string value the next
    // replacement (keys kept); jsonb's read back by jsonb_in.
    struct Rebuild: JsonEvents {
        const std::vector<std::string>* strings;
        size_t next = 0;
        std::string out;
        std::vector<char> stack;   // '{' or '['
        bool after_key = false;
        void element()
        {
            if (!stack.empty() && stack.back() == '[' && out.back() != '[') out += ',';
            after_key = false;
        }
        Expected<void> object_start() override { element(); out += '{'; stack.push_back('{'); return {}; }
        Expected<void> object_end() override { out += '}'; stack.pop_back(); return {}; }
        Expected<void> array_start() override { element(); out += '['; stack.push_back('['); return {}; }
        Expected<void> array_end() override { out += ']'; stack.pop_back(); return {}; }
        Expected<void> key(std::string_view k) override
        {
            if (out.back() != '{') out += ',';
            json_escape(out, k);
            out += ':';
            after_key = true;
            return {};
        }
        Expected<void> scalar(JsonScalar t, std::string_view v) override
        {
            element();
            if (t == JsonScalar::string) json_escape(out, next < strings->size() ? std::string_view((*strings)[next++]) : v);
            else out += v;
            return {};
        }
    } r;
    r.strings = &strings;
    auto text = json_text(image, jsonb);
    if (!text || !json_parse(*text, &r, true)) return std::nullopt;
    if (!jsonb) return std::move(r.out);
    auto b = jsonb_in(r.out);
    if (!b) return std::nullopt;
    return std::move(*b);
}

pp::Env ctype_env()
{
    pp::Env env;
    env.collation = default_ctype_collation();
    env.ctype_kind = env.collation == CollCUtf8 ? 1 : 0;   // pgre_raw::CtypePosix
    env.float4_out = [](float x) { return format(Value::of_float(TypeId::float4, double(x))).value_or(""); };
    env.json_values = json_values;
    env.jsonb_flag_items = jsonb_flag_items;
    env.json_replace = json_replace;
    return env;
}

// ---- values to Datums (in a call's arena) and back

varlena* varlena_of(std::string_view image)
{
    auto* p = static_cast<varlena*>(palloc(image.size() + VARHDRSZ));
    SET_VARSIZE(p, image.size() + VARHDRSZ);
    std::memcpy(VARDATA(p), image.data(), image.size());
    return p;
}

std::string image_of(const void* v)
{
    const auto* p = static_cast<const varlena*>(v);
    return std::string(VARDATA_ANY(p), size_t(VARSIZE_ANY_EXHDR(p)));
}

Datum array_datum(const Value& v, Oid elemtype)
{
    auto* a = static_cast<ArrayType*>(palloc0(sizeof(ArrayType)));
    a->elemtype = elemtype;
    auto av = ArrayView::of(v.s);
    if (!av) return PointerGetDatum(a);
    a->ndim = av->ndim();
    a->nelems = int(av->size());
    a->elems = static_cast<Datum*>(palloc0(sizeof(Datum) * size_t(a->nelems ? a->nelems : 1)));
    a->nulls = static_cast<bool*>(palloc0(sizeof(bool) * size_t(a->nelems ? a->nelems : 1)));
    int i = 0;
    for (Value e: *av) {
        if (e.null) a->nulls[i] = true;
        else if (elemtype == FLOAT4OID) a->elems[i] = Float4GetDatum(float4(e.f));
        else if (elemtype == CHAROID) a->elems[i] = CharGetDatum(e.s.empty() ? '\0' : e.s[0]);
        else a->elems[i] = PointerGetDatum(cstring_to_text_with_len(e.s.data(), int(e.s.size())));
        i++;
    }
    return PointerGetDatum(a);
}

Datum datum_of(char kind, const Value& v)
{
    switch (kind) {
        case 'v': case 'q': return PointerGetDatum(varlena_of(v.s));
        case 't': return PointerGetDatum(cstring_to_text_with_len(v.s.data(), int(v.s.size())));
        case 's': return CStringGetDatum(pnstrdup(v.s.data(), v.s.size()));
        case 'c': return CharGetDatum(v.s.empty() ? '\0' : v.s[0]);
        case 'i': return Int32GetDatum(int32(v.i));
        case 'g': case 'd': return ObjectIdGetDatum(reg_oid(v.s));
        case 'j': case 'J': return PointerGetDatum(varlena_of(v.s));
        case 'T': return array_datum(v, TEXTOID);
        case 'C': return array_datum(v, CHAROID);
        case 'f': return array_datum(v, FLOAT4OID);
        default: return 0;
    }
}

// After the call (its arena alive): the result as a value.
Value value_of(char kind, Datum d, TextPool& pool)
{
    switch (kind) {
        case 'v': return Value::of_text(TypeId::tsvector, pool.keep(image_of(DatumGetPointer(d))));
        case 'q': return Value::of_text(TypeId::tsquery, pool.keep(image_of(DatumGetPointer(d))));
        case 't': return Value::of_text(TypeId::text, pool.keep(image_of(DatumGetPointer(d))));
        case 's': return Value::of_text(TypeId::text, pool.keep(std::string(DatumGetCString(d))));
        case 'b': return Value::of_bool(DatumGetBool(d));
        case 'i': return Value::of_int(TypeId::int4, DatumGetInt32(d));
        case 'r': return Value::of_float(TypeId::float4, double(DatumGetFloat4(d)));
        case 'j': return Value::of_text(TypeId::json, pool.keep(image_of(DatumGetPointer(d))));
        case 'J': return Value::of_text(TypeId::jsonb, pool.keep(image_of(DatumGetPointer(d))));
        case 'g': {
            // FTS3: its name as the running call's objects show it.
            const Oid oid = DatumGetObjectId(d);
            const auto* env = pp::current_env();
            const auto* objs = env ? env->ts_objects : nullptr;
            std::string name;
            if (objs) name = objs->shown('c', oid);
            else if (const auto* c = config(oid)) name = sql_ident(c->name);
            else name = std::to_string(oid);
            return Value::of_text(TypeId::regconfig, pool.keep(make_reg(oid, name)));
        }
        case 'T': {
            const auto* a = reinterpret_cast<const ArrayType*>(DatumGetPointer(d));
            ArrayBuilder b(TypeId::text);
            for (int i = 0; i < a->nelems; i++) {
                if (a->nulls && a->nulls[i]) b.push(Value::null_of(TypeId::text));
                else b.push(Value::of_text(TypeId::text, pool.keep(image_of(DatumGetPointer(a->elems[i])))));
            }
            return std::move(b).value(pool);
        }
        default: return Value::null_of(TypeId::unknown);
    }
}

// One function of the port's on Datums: its result, or the call's error.
template <typename Make, typename Take>
Expected<void> run_port(std::vector<pp::Report>* notices, Make&& make, Take&& take, Ctx* ctx = nullptr)
{
    pp::Env env = ctype_env();
    env.notices = notices;
    if (ctx && ctx->st) env.ts_objects = &ctx->st->ts();   // FTS3: the database's objects
    if (ctx && ctx->session) {
        // getTSCurrentConfig's default_text_search_config, read when asked.
        env.setting = [s = ctx->session](std::string_view name) -> std::optional<std::string> {
            auto v = s->show(name);
            return v ? std::optional<std::string>(std::move(*v)) : std::nullopt;
        };
    }
    pp::Call call(env);
    Datum result = 0;
    bool isnull = false;
    if (!call.run([&] { result = make(isnull); })) return error_of(call.error());
    take(result, isnull);
    return {};
}

void put_notices(std::vector<pp::Report>& ns, Ctx& ctx)
{
    if (!ctx.notices) return;
    for (auto& n: ns) {
        ctx.notices->push_back(Notice{n.elevel == pp::Warning ? "WARNING" : "NOTICE", std::move(n.sqlstate), std::move(n.message),
                                      std::move(n.detail), {}, std::move(n.hint)});
    }
}

// fcinfo's call of `f` on Datums; `ctx` the soft error context.
Datum fcall(PGFunction f, std::initializer_list<Datum> args, bool& isnull, Node* context = nullptr)
{
    FunctionCallInfoBaseData fc{};
    fc.fncollation = DEFAULT_COLLATION_OID;
    fc.context = context;
    fc.nargs = short(args.size());
    int i = 0;
    for (Datum a: args) fc.args[i++].value = a;
    const Datum r = f(&fc);
    isnull = fc.isnull;
    return r;
}

Expected<std::string> io(PGFunction f, std::string_view arg, bool cstring_arg, bool cstring_result)
{
    std::string out;
    LOGOS_TRY_VOID(run_port(
        nullptr,
        [&](bool& isnull) {
            const Datum a = cstring_arg ? CStringGetDatum(pnstrdup(arg.data(), arg.size())) : PointerGetDatum(varlena_of(arg));
            return fcall(f, {a}, isnull);
        },
        [&](Datum r, bool) { out = cstring_result ? std::string(DatumGetCString(r)) : image_of(DatumGetPointer(r)); }));
    return out;
}

Expected<std::string> recv(PGFunction f, std::string_view bytes)
{
    std::string out;
    LOGOS_TRY_VOID(run_port(
        nullptr,
        [&](bool& isnull) {
            auto* buf = static_cast<StringInfo>(palloc0(sizeof(StringInfoData)));
            // Binary: not pnstrdup (it stops at a 0 byte; the count's first is
            // one, and the rest was read past the copy: PB3 found it).
            buf->data = static_cast<char*>(palloc(bytes.size() + 1));
            std::memcpy(buf->data, bytes.data(), bytes.size());
            buf->data[bytes.size()] = 0;
            buf->len = int(bytes.size());
            buf->maxlen = buf->len + 1;
            return fcall(f, {PointerGetDatum(buf)}, isnull);
        },
        [&](Datum r, bool) { out = image_of(DatumGetPointer(r)); }));
    return out;
}

// ---- keys: PostgreSQL's order as bytes' order

void put_u(std::string& out, uint64_t v, int bytes)
{
    for (int i = bytes - 1; i >= 0; i--) out.push_back(char(uint8_t(v >> (8 * i))));
}

// tsCompareString's order (bytes, a prefix first): the bytes, 0 escaped, then 0 0.
void put_string(std::string& out, const char* s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        out.push_back(s[i]);
        if (s[i] == 0) out.push_back(char(0xFF));
    }
    out.push_back(0);
    out.push_back(0);
}

// An image with its header, aligned for the port's structs.
struct Aligned {
    std::vector<uint64_t> own;
    std::vector<uint64_t>& words;
    explicit Aligned(std::string_view image) : Aligned(image, own) {}
    // Into `buffer` (a thread's, reused: the keys' allocations were half a sort's cost).
    Aligned(std::string_view image, std::vector<uint64_t>& buffer)
        : words(buffer)
    {
        words.assign((image.size() + VARHDRSZ + 7) / 8 + 1, 0);
        auto* p = reinterpret_cast<char*>(words.data());
        const uint32_t n = uint32_t(image.size() + VARHDRSZ);
        std::memcpy(p, &n, 4);
        std::memcpy(p + 4, image.data(), image.size());
    }
    template <typename T>
    T* as() { return reinterpret_cast<T*>(words.data()); }
};

thread_local std::vector<uint64_t> tl_key_image;
thread_local std::string tl_key_a, tl_key_b;

uint32_t load32(const char* p) noexcept
{
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

uint16_t load16(const char* p) noexcept
{
    uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}

uint64_t hash_bytes(std::string_view s) noexcept
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned char c: s) h = (h ^ c) * 0x100000001b3ull;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return h;
}

}

std::span<const Signature> signatures() { return all_signatures(); }

SqlType kind_type(char kind)
{
    switch (kind) {
        case 'v': return SqlType{TypeId::tsvector};
        case 'q': return SqlType{TypeId::tsquery};
        case 't': case 's': return SqlType{TypeId::text};
        case 'c': return SqlType{TypeId::char_};
        case 'T': return SqlType::array_of(SqlType{TypeId::text});
        case 'C': return SqlType::array_of(SqlType{TypeId::char_});
        case 'f': return SqlType::array_of(SqlType{TypeId::float4});
        case 'i': return SqlType{TypeId::int4};
        case 'b': return SqlType{TypeId::boolean};
        case 'r': return SqlType{TypeId::float4};
        case 'g': return SqlType{TypeId::regconfig};
        case 'd': return SqlType{TypeId::regdictionary};
        case 'j': return SqlType{TypeId::json};
        case 'J': return SqlType{TypeId::jsonb};
        default: return SqlType{TypeId::unknown};
    }
}

std::vector<int> signatures_of(std::string_view name)
{
    std::vector<int> r;
    for (size_t i = 0; i < std::size(Entries); i++) {
        if (Entries[i].sig.name == name) r.push_back(int(i));
    }
    return r;
}

bool immutable(int sig) noexcept
{
    const auto sigs = signatures();
    if (sig < 0 || size_t(sig) >= sigs.size()) return false;
    const Signature& s = sigs[size_t(sig)];
    const std::string_view n = s.name;
    if (n == "ts_match_tt" || n == "ts_match_tq" || n == "get_current_ts_config") return false;
    if (n == "ts_rewrite" && s.args == "qt") return false;
    const bool configured = !s.args.empty() && s.args[0] == 'g';
    if (!configured && (n == "to_tsvector" || n == "to_tsquery" || n == "plainto_tsquery" || n == "phraseto_tsquery"
                        || n == "websearch_to_tsquery" || n == "ts_headline" || n == "json_to_tsvector" || n == "jsonb_to_tsvector")) {
        return false;
    }
    return true;
}

int match_text_signature(bool text_text)
{
    return text_text ? index_of("ts_match_tt", "tt") : index_of("ts_match_tq", "tq");
}

int operator_signature(std::string_view op, TypeId a, TypeId b)
{
    const bool va = a == TypeId::tsvector, qa = a == TypeId::tsquery, vb = b == TypeId::tsvector, qb = b == TypeId::tsquery;
    if (op == "@@" || op == "@@@") {
        if (va && qb) return index_of("ts_match_vq", "vq");
        if (qa && vb) return index_of("ts_match_qv", "qv");
        return -1;
    }
    if (op == "||" && va && vb) return index_of("tsvector_concat", "vv");
    if (op == "!!" && qa && b == TypeId::unknown) return index_of("tsquery_not", "q");
    if (!qa || !qb) return -1;
    if (op == "||") return index_of("tsquery_or", "qq");
    if (op == "&&") return index_of("tsquery_and", "qq");
    if (op == "<->") return index_of("tsquery_phrase", "qq");
    if (op == "@>") return index_of("tsq_mcontains", "qq");
    if (op == "<@") return index_of("tsq_mcontained", "qq");
    return -1;
}

Expected<std::string> vector_in(std::string_view text) { return io(tsvectorin, text, true, false); }
Expected<std::string> vector_out(std::string_view image) { return io(tsvectorout, image, false, true); }
Expected<std::string> query_in(std::string_view text) { return io(tsqueryin, text, true, false); }
Expected<std::string> query_out(std::string_view image) { return io(tsqueryout, image, false, true); }
Expected<std::string> vector_send(std::string_view image) { return io(tsvectorsend, image, false, false); }
Expected<std::string> query_send(std::string_view image) { return io(tsquerysend, image, false, false); }
Expected<std::string> vector_recv(std::string_view bytes) { return recv(tsvectorrecv, bytes); }
Expected<std::string> query_recv(std::string_view bytes) { return recv(tsqueryrecv, bytes); }

void vector_key(std::string_view image, std::string& out)
{
    // silly_cmp_tsvector: the size, the entries' count; an entry's haspos (with
    // positions first), lexeme, its positions' count (more first), each
    // position's place and weight (greater first).
    Aligned a(image, tl_key_image);
    const TSVectorData* v = a.as<TSVectorData>();
    put_u(out, uint64_t(image.size()), 4);
    put_u(out, uint32_t(v->size), 4);
    const WordEntry* e = ARRPTR(v);
    for (int i = 0; i < v->size; i++, e++) {
        out.push_back(char(e->haspos ? 0 : 1));
        put_string(out, STRPTR(v) + e->pos, e->len);
        if (!e->haspos) continue;
        const int n = POSDATALEN(v, e);
        const WordEntryPos* p = POSDATAPTR(v, e);
        put_u(out, uint16_t(0xFFFF - n), 2);
        for (int j = 0; j < n; j++) {
            put_u(out, uint16_t(0x3FFF - WEP_GETPOS(p[j])), 2);
            out.push_back(char(3 - WEP_GETWEIGHT(p[j])));
        }
    }
}

void query_key(std::string_view image, std::string& out)
{
    // CompareTSQ: the items' count, the size; then QTNodeCompare over the tree
    // (QT2QTN's: child 0 the next item, child 1 at `left`): a node's type,
    // operator, children's count (greater first), its children, a phrase's
    // distance (greater first); an operand's valcrc (greater first) and lexeme.
    Aligned a(image, tl_key_image);
    const TSQueryData* q = a.as<TSQueryData>();
    put_u(out, uint32_t(q->size), 4);
    put_u(out, uint64_t(image.size()), 4);
    if (q->size == 0) return;
    const QueryItem* items = GETQUERY(q);
    const char* operand = GETOPERAND(q);
    // An explicit stack (a query's depth is its items'): an item to visit, or
    // a phrase's distance to emit after its children.
    struct Step {
        const QueryItem* item;
        int distance;   // >= 0: emit it
    };
    std::vector<Step> stack{{items, -1}};
    while (!stack.empty()) {
        const Step s = stack.back();
        stack.pop_back();
        if (s.distance >= 0) {
            put_u(out, uint16_t(0xFFFF - uint16_t(s.distance)), 2);
            continue;
        }
        const QueryItem* it = s.item;
        out.push_back(char(0xFF - uint8_t(it->type)));
        if (it->type == QI_OPR) {
            const QueryOperator& o = it->qoperator;
            out.push_back(char(0xFF - uint8_t(o.oper)));
            out.push_back(char(o.oper == OP_NOT ? 0xFE : 0xFD));
            if (o.oper == OP_PHRASE) stack.push_back({nullptr, int(uint16_t(o.distance))});
            if (o.oper != OP_NOT) stack.push_back({it + o.left, -1});
            stack.push_back({it + 1, -1});
        }
        else {
            const QueryOperand& o = it->qoperand;
            put_u(out, uint64_t(int64_t(INT32_MAX) - int64_t(o.valcrc)), 5);
            put_string(out, operand + o.distance, o.length);
        }
    }
}

int vector_compare(std::string_view a, std::string_view b) noexcept
{
    // silly_cmp_tsvector on the images in place (vector_key's order; the law
    // in tests/unit/sql_tsearch_test.cpp). The image: int32 size, the WordEntry
    // words (haspos bit 0, len bits 1..11, pos bits 12..31), the lexemes; an
    // entry's positions at its lexeme's end aligned to 2 (the varlena header
    // is 4: the image's offsets align as the struct's), a uint16 count and
    // WordEntryPos words (weight the top 2 bits, the place the 14 others).
    if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
    if (a.size() < 4) [[unlikely]] {   // not an image the port makes
        const int c = a.compare(b);
        return c < 0 ? -1 : c > 0;
    }
    const int32_t n = int32_t(load32(a.data())), nb = int32_t(load32(b.data()));
    if (n != nb) return n < nb ? -1 : 1;
    const size_t strs = 4 + 4 * size_t(n);
    for (int32_t i = 0; i < n; i++) {
        const uint32_t ea = load32(a.data() + 4 + 4 * size_t(i)), eb = load32(b.data() + 4 + 4 * size_t(i));
        const bool pa = ea & 1, pb = eb & 1;
        if (pa != pb) return pa ? -1 : 1;
        const uint32_t la = (ea >> 1) & 0x7FF, lb = (eb >> 1) & 0x7FF;
        const size_t oa = strs + (ea >> 12), ob = strs + (eb >> 12);
        if (const int c = std::memcmp(a.data() + oa, b.data() + ob, std::min(la, lb)); c != 0) return c < 0 ? -1 : 1;
        if (la != lb) return la < lb ? -1 : 1;
        if (!pa) continue;
        const size_t va = (oa + la + 1) & ~size_t(1), vb = (ob + lb + 1) & ~size_t(1);
        const uint16_t na = load16(a.data() + va), nb2 = load16(b.data() + vb);
        if (na != nb2) return na > nb2 ? -1 : 1;
        for (uint16_t j = 0; j < na; j++) {
            const uint16_t wa = load16(a.data() + va + 2 + 2 * size_t(j)), wb = load16(b.data() + vb + 2 + 2 * size_t(j));
            if ((wa & 0x3FFF) != (wb & 0x3FFF)) return (wa & 0x3FFF) > (wb & 0x3FFF) ? -1 : 1;
            if ((wa >> 14) != (wb >> 14)) return (wa >> 14) > (wb >> 14) ? -1 : 1;
        }
    }
    return 0;
}

int query_compare(std::string_view a, std::string_view b) noexcept
{
    tl_key_a.clear();
    tl_key_b.clear();
    query_key(a, tl_key_a);
    query_key(b, tl_key_b);
    const int c = tl_key_a.compare(tl_key_b);
    return c < 0 ? -1 : c > 0;
}

uint64_t vector_hash(std::string_view image) noexcept
{
    tl_key_a.clear();
    vector_key(image, tl_key_a);
    return hash_bytes(tl_key_a);
}

uint64_t query_hash(std::string_view image) noexcept
{
    tl_key_a.clear();
    query_key(image, tl_key_a);
    return hash_bytes(tl_key_a);
}

namespace {

Expected<Value> rewrite_by_query(const Value& query, std::string_view sql, Ctx& ctx)
{
    // tsquery_rewrite_query's: the query's rows, two tsquery columns.
    if (!ctx.session) return sql_error("0A000", "ts_rewrite of a query needs a session");
    {
        Aligned a(query.s);
        if (a.as<TSQueryData>()->size == 0) return query;
    }
    // SPI's: an error's position in the query (QUERY:).
    auto ns = ctx.session->nested_prepare(sql);
    if (!ns) return Unexpected(with_query(std::move(ns.error()), sql));
    auto rr = ctx.session->nested_run(**ns, nullptr, {}, {}, ctx, 0);
    if (!rr) return Unexpected(with_query(std::move(rr.error()), sql));
    auto& r = *rr;
    if (!r.query || r.types.size() != 2 || r.types[0].id != TypeId::tsquery || r.types[1].id != TypeId::tsquery) {
        return sql_error("22023", "ts_rewrite query must return two tsquery columns");
    }
    std::vector<std::pair<Value, Value>> pairs;
    for (size_t i = 0; i < r.rows.size(); i++) {
        Value t = r.rows.cell(i, 0), s = r.rows.cell(i, 1);
        if (!t.null) t.s = ctx.pool.keep(std::string(t.s));
        if (!s.null) s.s = ctx.pool.keep(std::string(s.s));
        pairs.emplace_back(t, s);
    }
    return rewrite_pairs(query, pairs, ctx);
}

}

Expected<Value> call(int sig, std::span<const Value> args, Ctx& ctx)
{
    if (sig < 0 || size_t(sig) >= std::size(Entries)) return sql_error("XX000", "not a text search function");
    const Entry& e = Entries[sig];
    for (const Value& a: args) {
        if (a.null) return Value::null_of(kind_type(e.sig.result).id);
    }
    if (!e.fn) return rewrite_by_query(args[0], args[1].s, ctx);
    if (args.size() != e.sig.args.size()) return sql_error("XX000", "a text search function's arguments");
    std::vector<pp::Report> notices;
    Value out;
    LOGOS_TRY_VOID(run_port(
        &notices,
        [&](bool& isnull) {
            FunctionCallInfoBaseData fc{};
            fc.fncollation = DEFAULT_COLLATION_OID;
            fc.nargs = short(args.size());
            for (size_t i = 0; i < args.size(); i++) fc.args[i].value = datum_of(e.sig.args[i], args[i]);
            const Datum r = e.fn(&fc);
            isnull = fc.isnull;
            return r;
        },
        [&](Datum r, bool isnull) {
            out = isnull ? Value::null_of(kind_type(e.sig.result).id) : value_of(e.sig.result, r, ctx.pool);
        },
        &ctx));
    put_notices(notices, ctx);
    return out;
}

std::vector<RecordField> unnest_columns()
{
    return {{"lexeme", SqlType{TypeId::text}},
            {"positions", SqlType::array_of(SqlType{TypeId::int2})},
            {"weights", SqlType::array_of(SqlType{TypeId::text})}};
}

Expected<std::vector<std::vector<Value>>> unnest_rows(const Value& v, Ctx& ctx)
{
    // tsvector_unnest's: a row a lexeme, its positions and their weights (none:
    // NULLs).
    std::vector<std::vector<Value>> rows;
    if (v.null) return rows;
    Aligned a(v.s);
    const TSVectorData* t = a.as<TSVectorData>();
    const WordEntry* e = ARRPTR(t);
    for (int i = 0; i < t->size; i++, e++) {
        std::vector<Value> row;
        row.push_back(Value::of_text(TypeId::text, ctx.pool.keep(std::string(STRPTR(t) + e->pos, e->len))));
        if (e->haspos) {
            const int n = POSDATALEN(t, e);
            const WordEntryPos* p = POSDATAPTR(t, e);
            ArrayBuilder pos(TypeId::int2), w(TypeId::text);
            for (int j = 0; j < n; j++) {
                pos.push(Value::of_int(TypeId::int2, WEP_GETPOS(p[j])));
                const char weight = char('D' - WEP_GETWEIGHT(p[j]));
                w.push(Value::of_text(TypeId::text, ctx.pool.keep(std::string(1, weight))));
            }
            row.push_back(std::move(pos).value(ctx.pool));
            row.push_back(std::move(w).value(ctx.pool));
        }
        else {
            row.push_back(Value::null_of(TypeId::array));
            row.push_back(Value::null_of(TypeId::array));
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

Expected<Value> rewrite_pairs(const Value& query, std::span<const std::pair<Value, Value>> pairs, Ctx& ctx)
{
    Value out;
    LOGOS_TRY_VOID(run_port(
        nullptr,
        [&](bool&) -> Datum {
            // tsquery_rewrite_query's loop over its rows.
            TSQuery q = reinterpret_cast<TSQuery>(varlena_of(query.s));
            TSQuery rewritten = q;
            QTNode* tree = QT2QTN(GETQUERY(q), GETOPERAND(q));
            QTNTernary(tree);
            QTNSort(tree);
            for (const auto& [t, s]: pairs) {
                if (!tree) break;
                if (t.null || s.null) continue;
                TSQuery qtex = reinterpret_cast<TSQuery>(varlena_of(t.s));
                TSQuery qtsubs = reinterpret_cast<TSQuery>(varlena_of(s.s));
                if (qtex->size == 0) continue;
                QTNode* qex = QT2QTN(GETQUERY(qtex), GETOPERAND(qtex));
                QTNode* qsubs = nullptr;
                QTNTernary(qex);
                QTNSort(qex);
                if (qtsubs->size) qsubs = QT2QTN(GETQUERY(qtsubs), GETOPERAND(qtsubs));
                tree = findsubquery(tree, qex, qsubs, nullptr);
                QTNFree(qex);
                QTNFree(qsubs);
                if (tree) {
                    QTNClearFlags(tree, QTN_NOCHANGE);
                    QTNTernary(tree);
                    QTNSort(tree);
                }
            }
            if (tree) {
                QTNBinary(tree);
                rewritten = QTN2QT(tree);
                QTNFree(tree);
            }
            else {
                SET_VARSIZE(rewritten, HDRSIZETQ);
                rewritten->size = 0;
            }
            return PointerGetDatum(rewritten);
        },
        [&](Datum r, bool) { out = Value::of_text(TypeId::tsquery, ctx.pool.keep(image_of(DatumGetPointer(r)))); }));
    return out;
}

// ---- FTS2: ts_parse, ts_token_type, ts_debug, ts_stat

namespace {

struct Token {
    int type;
    std::string text;
};

// A text search object's name (textToQualifiedNameList's: identifiers, a
// schema's maybe) to its OID by `find` (schema, name); 42704 if none.
template <typename Find>
Expected<uint32_t> object_named(std::string_view text, std::string_view what, Find&& find)
{
    const auto parts = name_parts(text);
    std::optional<uint32_t> oid;
    if (parts.size() == 1) oid = find(std::string_view(), std::string_view(parts[0]));
    else if (parts.size() == 2) oid = find(std::string_view(parts[0]), std::string_view(parts[1]));
    if (!oid) return sql_error("42704", std::format("text search {} \"{}\" does not exist", what, text));
    return *oid;
}

const Objects* objects_of(Ctx& ctx) { return ctx.st ? &ctx.st->ts() : nullptr; }

Expected<uint32_t> parser_arg(const Value& v, Ctx& ctx)
{
    const Objects* objs = objects_of(ctx);
    if (v.type == TypeId::text || v.type == TypeId::varchar || v.type == TypeId::bpchar || v.type == TypeId::unknown) {
        return object_named(v.s, "parser", [&](std::string_view s, std::string_view n) { return oid_of(objs, 'p', s, n); });
    }
    const uint32_t oid = is_reg(v.type) ? reg_oid(v.s) : uint32_t(v.i);
    if (!parser_of(objs, oid)) return sql_error("XX000", std::format("cache lookup failed for text search parser {}", oid));
    return oid;
}

// The parser's tokens of `text` (prsstart, prstoken, prsend).
Expected<std::vector<Token>> tokens_of(uint32_t prs, std::string_view text, Ctx& ctx)
{
    std::vector<Token> out;
    LOGOS_TRY_VOID(run_port(
        nullptr,
        [&](bool&) -> Datum {
            TSParserCacheEntry* p = lookup_ts_parser_cache(prs);
            char* buf = pnstrdup(text.data(), text.size());
            void* data = DatumGetPointer(FunctionCall2(&p->prsstart, PointerGetDatum(buf), Int32GetDatum(int32(text.size()))));
            char* lex = nullptr;
            int len = 0, type = 0;
            while ((type = DatumGetInt32(FunctionCall3(&p->prstoken, PointerGetDatum(data), PointerGetDatum(&lex), PointerGetDatum(&len)))) != 0) {
                out.push_back(Token{type, std::string(lex, size_t(len))});
            }
            FunctionCall1(&p->prsend, PointerGetDatum(data));
            return 0;
        },
        [](Datum, bool) {}, &ctx));
    return out;
}

const TokenType* token_type(int id)
{
    for (const auto& t: default_token_types()) {
        if (t.id == id) return &t;
    }
    return nullptr;
}

Value text_value(std::string_view s, Ctx& ctx) { return Value::of_text(TypeId::text, ctx.pool.keep(std::string(s))); }

Value dict_value(uint32_t oid, Ctx& ctx)
{
    const Objects* objs = objects_of(ctx);
    std::string name;
    if (objs) name = objs->shown('d', oid);
    else if (const auto* d = dict(oid)) name = sql_ident(d->name);
    else name = std::to_string(oid);
    return Value::of_text(TypeId::regdictionary, ctx.pool.keep(make_reg(oid, name)));
}

Expected<std::vector<std::vector<Value>>> debug_rows(uint32_t cfg, std::string_view text, Ctx& ctx)
{
    // system_functions.sql's ts_debug: a token's type, its dictionaries in
    // the configuration's map, the first of them that knows it (ts_lexize
    // not NULL; none: the first one, no lexemes).
    auto c = config_of(objects_of(ctx), cfg);
    if (!c) return sql_error("XX000", std::format("cache lookup failed for text search configuration {}", cfg));
    LOGOS_TRY(auto toks, tokens_of(c->parser, text, ctx));
    struct Lexized {
        std::optional<std::vector<std::string>> lexemes;
    };
    std::vector<std::vector<std::pair<uint32_t, Lexized>>> per(toks.size());
    LOGOS_TRY_VOID(run_port(
        nullptr,
        [&](bool&) -> Datum {
            for (size_t i = 0; i < toks.size(); i++) {
                const MapEntry* m = nullptr;
                for (const auto& e: c->map) {
                    if (e.token == toks[i].type) m = &e;
                }
                if (!m) continue;
                for (uint32_t d: m->dicts) {
                    // dict.c's ts_lexize
                    TSDictionaryCacheEntry* de = lookup_ts_dictionary_cache(d);
                    DictSubState st = {false, false, NULL};
                    char* w = pnstrdup(toks[i].text.data(), toks[i].text.size());
                    auto* res = (TSLexeme*) DatumGetPointer(FunctionCall4(&de->lexize, PointerGetDatum(de->dictData), PointerGetDatum(w),
                                                                         Int32GetDatum(int32(toks[i].text.size())), PointerGetDatum(&st)));
                    if (st.getnext) {
                        st.isend = true;
                        auto* p = (TSLexeme*) DatumGetPointer(FunctionCall4(&de->lexize, PointerGetDatum(de->dictData), PointerGetDatum(w),
                                                                           Int32GetDatum(int32(toks[i].text.size())), PointerGetDatum(&st)));
                        if (p) res = p;
                    }
                    Lexized l;
                    if (res) {
                        l.lexemes.emplace();
                        for (TSLexeme* p = res; p->lexeme; p++) l.lexemes->emplace_back(p->lexeme);
                    }
                    per[i].emplace_back(d, std::move(l));
                }
            }
            return 0;
        },
        [](Datum, bool) {}, &ctx));
    std::vector<std::vector<Value>> rows;
    for (size_t i = 0; i < toks.size(); i++) {
        const TokenType* tt = token_type(toks[i].type);
        if (!tt) continue;
        ArrayBuilder dicts(TypeId::regdictionary);
        const std::pair<uint32_t, Lexized>* chosen = nullptr;
        for (const auto& p: per[i]) {
            dicts.push(dict_value(p.first, ctx));
            if (!chosen && p.second.lexemes) chosen = &p;
        }
        if (!chosen && !per[i].empty()) chosen = &per[i][0];
        std::vector<Value> row{text_value(tt->alias, ctx), text_value(tt->description, ctx), text_value(toks[i].text, ctx),
                               std::move(dicts).value(ctx.pool)};
        row.push_back(chosen ? dict_value(chosen->first, ctx) : Value::null_of(TypeId::regdictionary));
        if (chosen && chosen->second.lexemes) {
            ArrayBuilder lx(TypeId::text);
            for (const auto& l: *chosen->second.lexemes) lx.push(text_value(l, ctx));
            row.push_back(std::move(lx).value(ctx.pool));
        }
        else {
            row.push_back(Value::null_of(TypeId::array));
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

Expected<std::vector<std::vector<Value>>> stat_rows(std::string_view sql, const Value* weights, Ctx& ctx)
{
    // tsvector_op.c's ts_stat_sql and ts_accum: a lexeme's documents and
    // entries (its positions, of the weights asked), in lexeme order.
    if (!ctx.session) return sql_error("0A000", "ts_stat needs a session");
    // SPI's: an error's position in the query (QUERY:).
    auto ns = ctx.session->nested_prepare(sql);
    if (!ns) return Unexpected(with_query(std::move(ns.error()), sql));
    auto rr = ctx.session->nested_run(**ns, nullptr, {}, {}, ctx, 0);
    if (!rr) return Unexpected(with_query(std::move(rr.error()), sql));
    auto& r = *rr;
    if (!r.query || r.types.size() != 1 || r.types[0].id != TypeId::tsvector) {
        return sql_error("22023", "ts_stat query must return one tsvector column");
    }
    int weight = 0;
    if (weights) {
        for (unsigned char ch: weights->s) {
            if (ch >= 0x80) continue;
            switch (ch) {
                case 'A': case 'a': weight |= 1 << 3; break;
                case 'B': case 'b': weight |= 1 << 2; break;
                case 'C': case 'c': weight |= 1 << 1; break;
                case 'D': case 'd': weight |= 1; break;
                default: break;
            }
        }
    }
    std::map<std::string, std::pair<int32_t, int32_t>> stat;
    for (size_t i = 0; i < r.rows.size(); i++) {
        const Value v = r.rows.cell(i, 0);
        if (v.null) continue;
        Aligned a(v.s);
        const TSVectorData* t = a.as<TSVectorData>();
        const WordEntry* e = ARRPTR(t);
        for (int k = 0; k < t->size; k++, e++) {
            int n = 0;
            if (weight == 0) n = e->haspos ? POSDATALEN(t, e) : 1;
            else if (e->haspos) {
                const WordEntryPos* p = POSDATAPTR(t, e);
                for (int j = 0; j < POSDATALEN(t, e); j++) n += (weight & (1 << WEP_GETWEIGHT(p[j]))) ? 1 : 0;
            }
            if (n == 0) continue;
            auto& s = stat[std::string(STRPTR(t) + e->pos, e->len)];
            s.first++;
            s.second += n;
        }
    }
    std::vector<std::vector<Value>> rows;
    for (const auto& [w, s]: stat) {
        rows.push_back({text_value(w, ctx), Value::of_int(TypeId::int4, s.first), Value::of_int(TypeId::int4, s.second)});
    }
    return rows;
}

bool oid_like(TypeId t) noexcept
{
    return t == TypeId::oid || t == TypeId::int2 || t == TypeId::int4 || t == TypeId::int8 || is_reg(t);
}

bool text_like(TypeId t) noexcept
{
    return t == TypeId::text || t == TypeId::varchar || t == TypeId::bpchar || t == TypeId::name || t == TypeId::unknown;
}

}

std::optional<Srf> srf_of(std::string_view name) noexcept
{
    if (name == "ts_parse") return Srf::parse;
    if (name == "ts_token_type") return Srf::token_type;
    if (name == "ts_debug") return Srf::debug;
    if (name == "ts_stat") return Srf::stat;
    return std::nullopt;
}

std::optional<std::vector<SqlType>> srf_args(Srf f, std::span<const SqlType> given)
{
    const SqlType text{TypeId::text}, oid{TypeId::oid};
    auto parser_type = [&](const SqlType& t) -> std::optional<SqlType> {
        if (oid_like(t.id)) return oid;
        if (text_like(t.id)) return text;
        return std::nullopt;
    };
    switch (f) {
        case Srf::token_type:
            if (given.size() != 1) return std::nullopt;
            if (auto p = parser_type(given[0])) return std::vector<SqlType>{*p};
            return std::nullopt;
        case Srf::parse:
            if (given.size() != 2 || !text_like(given[1].id)) return std::nullopt;
            if (auto p = parser_type(given[0])) return std::vector<SqlType>{*p, text};
            return std::nullopt;
        case Srf::debug:
            if (given.size() == 1 && text_like(given[0].id)) return std::vector<SqlType>{text};
            if (given.size() == 2 && (given[0].id == TypeId::regconfig || oid_like(given[0].id) || given[0].id == TypeId::unknown)
                && text_like(given[1].id)) {
                return std::vector<SqlType>{SqlType{TypeId::regconfig}, text};
            }
            return std::nullopt;
        case Srf::stat:
            if (given.empty() || given.size() > 2) return std::nullopt;
            for (const auto& t: given) {
                if (!text_like(t.id)) return std::nullopt;
            }
            return std::vector<SqlType>(given.size(), text);
        case Srf::unnest:
            if (given.size() == 1 && given[0].id == TypeId::tsvector) return std::vector<SqlType>{given[0]};
            return std::nullopt;
    }
    return std::nullopt;
}

std::vector<RecordField> srf_columns(Srf f)
{
    const SqlType text{TypeId::text}, int4{TypeId::int4};
    switch (f) {
        case Srf::unnest: return unnest_columns();
        case Srf::parse: return {{"tokid", int4}, {"token", text}};
        case Srf::token_type: return {{"tokid", int4}, {"alias", text}, {"description", text}};
        case Srf::debug:
            return {{"alias", text}, {"description", text}, {"token", text},
                    {"dictionaries", SqlType::array_of(SqlType{TypeId::regdictionary})}, {"dictionary", SqlType{TypeId::regdictionary}},
                    {"lexemes", SqlType::array_of(text)}};
        case Srf::stat: return {{"word", text}, {"ndoc", int4}, {"nentry", int4}};
    }
    return {};
}

Expected<std::vector<std::vector<Value>>> srf_rows(Srf f, std::span<const Value> args, Ctx& ctx)
{
    for (const auto& a: args) {
        if (a.null) return std::vector<std::vector<Value>>{};
    }
    switch (f) {
        case Srf::unnest: return unnest_rows(args[0], ctx);
        case Srf::token_type: {
            LOGOS_TRY(auto prs, parser_arg(args[0], ctx));
            (void)prs;   // the default parser's lextype (the one there is)
            std::vector<std::vector<Value>> rows;
            for (const auto& t: default_token_types()) {
                rows.push_back({Value::of_int(TypeId::int4, t.id), text_value(t.alias, ctx), text_value(t.description, ctx)});
            }
            return rows;
        }
        case Srf::parse: {
            LOGOS_TRY(auto prs, parser_arg(args[0], ctx));
            LOGOS_TRY(auto toks, tokens_of(prs, args[1].s, ctx));
            std::vector<std::vector<Value>> rows;
            for (const auto& t: toks) rows.push_back({Value::of_int(TypeId::int4, t.type), text_value(t.text, ctx)});
            return rows;
        }
        case Srf::debug: {
            if (args.size() == 2) return debug_rows(reg_oid(args[0].s), args[1].s, ctx);
            // ts_debug(text): the current configuration's.
            uint32_t cfg = 0;
            std::vector<pp::Report> notices;
            LOGOS_TRY_VOID(run_port(
                &notices, [&](bool&) -> Datum { cfg = getTSCurrentConfig(true); return 0; }, [](Datum, bool) {}, &ctx));
            return debug_rows(cfg, args[0].s, ctx);
        }
        case Srf::stat: return stat_rows(args[0].s, args.size() > 1 ? &args[1] : nullptr, ctx);
    }
    return std::vector<std::vector<Value>>{};
}

Expected<uint32_t> trigger_config(std::string_view name, const Objects* objs)
{
    const auto parts = name_parts(name);
    if (parts.size() < 2) {
        return sql_error("22023", std::format("text search configuration name \"{}\" must be schema-qualified", name));
    }
    std::optional<uint32_t> oid;
    if (parts.size() == 2) oid = oid_of(objs, 'c', parts[0], parts[1]);
    if (!oid) return sql_error("42704", std::format("text search configuration \"{}\" does not exist", name));
    return *oid;
}

DictOption dict_option(const DefOption& o)
{
    char kind = o.kind == 'i' || o.kind == 'f' ? o.kind : 's';
    if (kind == 'i') {
        errno = 0;
        char* end = nullptr;
        const long long v = std::strtoll(o.value.c_str(), &end, 10);
        if (errno != 0 || *end != '\0' || v < INT32_MIN || v > INT32_MAX) kind = 'f';
    }
    return DictOption{o.name, o.value, kind};
}

Expected<void> verify_dict_options(uint32_t tmpl, std::span<const DefOption> opts, Ctx& ctx)
{
    auto t = template_of(objects_of(ctx), tmpl);
    if (!t) return sql_error("XX000", std::format("cache lookup failed for text search template {}", tmpl));
    if (t->init.empty()) {
        if (!opts.empty()) return sql_error("42601", std::format("text search template \"{}\" does not accept options", t->name));
        return {};
    }
    PGFunction init = ts_function_named(t->init);
    if (!init) return sql_error("0A000", std::format("text search function {} is not supported", t->init));
    std::vector<pp::Report> notices;
    LOGOS_TRY_VOID(run_port(
        &notices,
        [&](bool&) -> Datum {
            List* options = NIL;
            for (const auto& o: opts) {
                Node* arg = nullptr;
                const char kind = dict_option(o).kind;
                if (kind == 'i') arg = (Node*) makeInteger(int(std::strtol(o.value.c_str(), nullptr, 10)));
                else if (kind == 'f') arg = (Node*) makeFloat(pstrdup(o.value.c_str()));
                else arg = (Node*) makeString(pstrdup(o.value.c_str()));
                options = lappend(options, makeDefElem(pstrdup(o.name.c_str()), arg, -1));
            }
            return DirectFunctionCall1(init, PointerGetDatum(options));
        },
        [](Datum, bool) {}, &ctx));
    put_notices(notices, ctx);
    return {};
}

Expected<Value> tsvector_of_texts(uint32_t cfg, std::span<const std::string_view> texts, Ctx& ctx)
{
    if (!config_of(objects_of(ctx), cfg)) return sql_error("XX000", std::format("cache lookup failed for text search configuration {}", cfg));
    Value out;
    LOGOS_TRY_VOID(run_port(
        nullptr,
        [&](bool&) -> Datum {
            ParsedText prs;
            prs.lenwords = 32;
            prs.curwords = 0;
            prs.pos = 0;
            prs.words = (ParsedWord*) palloc(sizeof(ParsedWord) * prs.lenwords);
            for (auto t: texts) parsetext(cfg, &prs, pnstrdup(t.data(), t.size()), int32(t.size()));
            return PointerGetDatum(make_tsvector(&prs));
        },
        [&](Datum d, bool) { out = value_of('v', d, ctx.pool); }, &ctx));
    return out;
}

// ---- FTS4: GIN's entries and queries

std::vector<std::string> gin_vector_entries(std::string_view image)
{
    std::vector<std::string> out;
    if (image.size() < 4) return out;
    Aligned a(image, tl_key_image);
    const TSVectorData* t = a.as<TSVectorData>();
    const WordEntry* e = ARRPTR(t);
    out.reserve(size_t(t->size));
    for (int k = 0; k < t->size; k++, e++) {
        out.emplace_back(STRPTR(t) + e->pos, std::min<size_t>(e->len, MaxLexemeEntry));
    }
    // Sorted already (tsvector's order is its lexemes' bytes), distinct but where
    // two long ones share their first bytes.
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::string> gin_query_lexemes(std::string_view image)
{
    std::vector<std::string> out;
    if (image.size() < 8) return out;
    Aligned a(image, tl_key_image);
    const TSQueryData* q = a.as<TSQueryData>();
    const QueryItem* items = GETQUERY(q);
    const char* operand = GETOPERAND(q);
    for (int i = 0; i < q->size; i++) {
        if (items[i].type != QI_VAL) continue;
        const QueryOperand& o = items[i].qoperand;
        out.emplace_back(operand + o.distance, std::min<size_t>(o.length, MaxLexemeEntry));
    }
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

GinQuery gin_match_query(std::string_view image)
{
    GinQuery r;
    r.mode = GinQuery::Mode::tree;
    Aligned a(image, tl_key_image);
    const TSQueryData* q = a.as<TSQueryData>();
    if (image.size() < 8 || q->size == 0) {
        r.mode = GinQuery::Mode::none;   // an empty query matches no row
        return r;
    }
    const QueryItem* items = GETQUERY(q);
    const char* operand = GETOPERAND(q);
    // Each item's node (-1: it requires no lexeme), its children first: an
    // explicit stack (a query's depth is its items').
    constexpr int32_t True = -1;
    std::vector<int32_t> node(size_t(q->size), True);
    std::vector<std::pair<uint32_t, bool>> stack{{0u, false}};   // item, its children done
    auto add = [&](GinQuery::Node n) {
        r.nodes.push_back(std::move(n));
        return int32_t(r.nodes.size() - 1);
    };
    while (!stack.empty()) {
        auto [i, done] = stack.back();
        stack.pop_back();
        const QueryItem& it = items[i];
        if (it.type == QI_VAL) {
            const QueryOperand& o = it.qoperand;
            r.entries.emplace_back(operand + o.distance, std::min<size_t>(o.length, MaxLexemeEntry));
            r.prefix.push_back(o.prefix);
            GinQuery::Node n;
            n.entry = uint32_t(r.entries.size() - 1);
            node[i] = add(std::move(n));
            continue;
        }
        const QueryOperator& op = it.qoperator;
        if (op.oper == OP_NOT) continue;   // requires nothing: True
        const uint32_t l = i + 1, rr = i + op.left;
        if (!done) {
            stack.push_back({i, true});
            stack.push_back({l, false});
            stack.push_back({rr, false});
            continue;
        }
        const int32_t x = node[l], y = node[rr];
        if (op.oper == OP_OR) {
            if (x == True || y == True) continue;   // a side that requires nothing
            GinQuery::Node n;
            n.kind = GinQuery::Node::Kind::or_;
            n.args = {uint32_t(x), uint32_t(y)};
            node[i] = add(std::move(n));
        }
        else {   // OP_AND, OP_PHRASE: either side's
            if (x == True || y == True) {
                node[i] = x == True ? y : x;
                continue;
            }
            GinQuery::Node n;
            n.kind = GinQuery::Node::Kind::and_;
            n.args = {uint32_t(x), uint32_t(y)};
            node[i] = add(std::move(n));
        }
    }
    if (node[0] == True) {
        r = GinQuery{};
        r.mode = GinQuery::Mode::scan;
        return r;
    }
    // The root last (gin_lookup's): a node's arguments come before it already;
    // the root is the last made unless it is an entry made earlier (a & !b).
    if (uint32_t(node[0]) != r.nodes.size() - 1) {
        GinQuery::Node n;
        n.kind = GinQuery::Node::Kind::and_;
        n.args = {uint32_t(node[0])};
        r.nodes.push_back(std::move(n));
    }
    return r;
}

}
