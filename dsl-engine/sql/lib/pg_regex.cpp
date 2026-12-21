// PostgreSQL's regular expressions, ported (docs/sql-regex-design.md): the
// engine's side, regexp.c's cache and calls, the interrupt's hooks.

#include "pg_regex.hpp"

#include <memoria/sql/regex.hpp>

#include <memoria/sql/collation.hpp>

#include <memoria/sql/array.hpp>

#include <algorithm>
#include <memory>
#include <optional>
#include <vector>

namespace memoria::sql::pgre_raw {

namespace {
// The running regex operation's statement and its interrupt, once seen.
thread_local Ctx* tl_ctx = nullptr;
thread_local std::optional<Error> tl_interrupt;
thread_local uint32_t tl_ticks = 0;
}

void check_interrupts() noexcept
{
    if (!tl_ctx || tl_interrupt || (++tl_ticks & 255) != 0) return;
    if (auto r = tl_ctx->poll_interrupt(); !r) tl_interrupt = std::move(r.error());
}

bool interrupted() noexcept { return tl_interrupt.has_value(); }

// A statement suspended (StackSuspend, P6's yields): the regex operation's
// statement and interrupt are its own, kept aside while another statement of
// the thread runs (P-R1: the other's match overwrote them; the first polled
// the other's statement, and one's end left a dangling statement behind).
RegexThreadState suspend_regex_state() noexcept
{
    RegexThreadState s{tl_ctx, std::move(tl_interrupt), tl_ticks};
    tl_ctx = nullptr;
    tl_interrupt.reset();
    tl_ticks = 0;
    return s;
}

void resume_regex_state(RegexThreadState&& s) noexcept
{
    tl_ctx = s.ctx;
    tl_interrupt = std::move(s.interrupt);
    tl_ticks = s.ticks;
}

bool stack_too_deep() noexcept { return memoria::sql::stack_too_deep(); }

}

namespace memoria::sql::pgre {

thread_local uint16_t tl_collation = 0;

struct Compiled {
    pgre_raw::Regex* re{};
    std::string pattern;
    int cflags{};
    int ctype{};   // pgre_raw::Ctype
    ~Compiled() { pgre_raw::release(re); }
};

namespace {

// regexp.c's MAX_CACHED_RES, most recently used first.
constexpr size_t MaxCached = 32;
thread_local std::vector<std::shared_ptr<Compiled>> tl_cache;

// The statement for the operation's interrupt; its error, if one came.
class Watch {
public:
    explicit Watch(Ctx* ctx) noexcept: saved_(pgre_raw::tl_ctx) { pgre_raw::tl_ctx = ctx; }
    ~Watch() { pgre_raw::tl_ctx = saved_; pgre_raw::tl_interrupt.reset(); }
    std::optional<Error> take() { return std::exchange(pgre_raw::tl_interrupt, std::nullopt); }

private:
    Ctx* saved_;
};

}

void decode(std::string_view s, std::u32string& out)
{
    out.reserve(out.size() + s.size());
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        char32_t cp;
        size_t n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
        else { cp = c & 0x07; n = 4; }
        if (i + n > s.size()) n = s.size() - i;
        for (size_t k = 1; k < n; k++) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        out.push_back(cp);
        i += n;
    }
}

Expected<std::shared_ptr<const Compiled>> compile(std::string_view pattern, int cflags, Ctx* ctx)
{
    // regc_pg_locale.c's pg_set_regex_collation: the collation's kind of classes.
    const uint16_t coll = tl_collation;
    if (coll == CollIndeterminate) [[unlikely]] {
        return sql_error_detail_hint("42P22", "could not determine which collation to use for regular expression", "",
                                     "Use the COLLATE clause to set the collation explicitly.");
    }
    const auto& cd = collation_desc(ctype_collation(coll));   // L1: the default's in the database's ctype
    if (!cd.deterministic) [[unlikely]] {
        return sql_error("0A000", "nondeterministic collations are not supported for regular expressions");
    }
    const int ctype = cd.provider == 'i' ? pgre_raw::CtypeIcu
                    : cd.casing == 's' ? pgre_raw::CtypePosix
                    : cd.casing == 'f' ? pgre_raw::CtypeUnicode
                    : pgre_raw::CtypeC;
    auto& cache = tl_cache;
    for (size_t i = 0; i < cache.size(); i++) {
        if (cache[i]->cflags == cflags && cache[i]->ctype == ctype && cache[i]->pattern == pattern) {
            if (i > 0) std::rotate(cache.begin(), cache.begin() + ptrdiff_t(i), cache.begin() + ptrdiff_t(i) + 1);
            return std::shared_ptr<const Compiled>(cache.front());
        }
    }
    std::u32string wide;
    decode(pattern, wide);
    Watch watch(ctx);
    pgre_raw::Regex* re = nullptr;
    const int rc = pgre_raw::compile(wide.data(), wide.size(), cflags, ctype, re);
    if (auto e = watch.take()) {
        pgre_raw::release(re);
        return Unexpected(std::move(*e));
    }
    if (rc != pgre_raw::OKAY) {
        return sql_error("2201B", std::format("invalid regular expression: {}", pgre_raw::error_text(rc, nullptr)));
    }
    auto c = std::make_shared<Compiled>();
    c->re = re;
    c->pattern = std::string(pattern);
    c->cflags = cflags;
    c->ctype = ctype;
    if (cache.size() >= MaxCached) cache.pop_back();
    cache.insert(cache.begin(), std::move(c));
    return std::shared_ptr<const Compiled>(cache.front());
}

Expected<bool> execute(const Compiled& re, std::u32string_view text, size_t start, std::span<Span> spans, Ctx* ctx)
{
    Watch watch(ctx);
    const int rc = pgre_raw::exec(*re.re, text.data(), text.size(), start, spans.size(), spans.data());
    if (auto e = watch.take()) return Unexpected(std::move(*e));
    if (rc != pgre_raw::OKAY && rc != pgre_raw::NOMATCH) {
        return sql_error("2201B", std::format("regular expression failed: {}", pgre_raw::error_text(rc, re.re)));
    }
    return rc == pgre_raw::OKAY;
}

size_t groups(const Compiled& re) noexcept { return pgre_raw::groups(*re.re); }

Expected<bool> matches(std::string_view text, std::string_view pattern, int cflags, Ctx* ctx)
{
    LOGOS_TRY(auto re, compile(pattern, cflags | flag::NOSUB, ctx));
    // The thread's buffer, unless a match of another statement of the thread
    // is using it (suspended in its yield, P6; P-R1: it was overwritten).
    thread_local std::u32string wide;
    thread_local bool wide_in_use = false;
    std::u32string own;
    std::u32string& buffer = wide_in_use ? own : wide;
    const bool took = !wide_in_use;
    buffer.clear();
    decode(text, buffer);
    wide_in_use = true;
    auto r = execute(*re, buffer, 0, {}, ctx);
    if (took) wide_in_use = false;
    return r;
}

}

// ---- regexp.c's functions (docs/sql-regex-design.md, R2)

namespace memoria::sql::pgre {

namespace {

struct ReFlags {
    int cflags = flag::ADVANCED;
    bool glob = false;
};

// parse_re_flags
Expected<ReFlags> parse_flags(std::string_view opts)
{
    ReFlags f;
    for (size_t i = 0; i < opts.size(); i++) {
        switch (opts[i]) {
            case 'g': f.glob = true; break;
            case 'b': f.cflags &= ~(flag::ADVANCED | flag::EXTENDED | flag::QUOTE); break;
            case 'c': f.cflags &= ~flag::ICASE; break;
            case 'e': f.cflags |= flag::EXTENDED; f.cflags &= ~(flag::ADVANCED | flag::QUOTE); break;
            case 'i': f.cflags |= flag::ICASE; break;
            case 'm':
            case 'n': f.cflags |= flag::NEWLINE; break;
            case 'p': f.cflags |= flag::NLSTOP; f.cflags &= ~flag::NLANCH; break;
            case 'q': f.cflags |= flag::QUOTE; f.cflags &= ~(flag::ADVANCED | flag::EXTENDED); break;
            case 's': f.cflags &= ~flag::NEWLINE; break;
            case 't': f.cflags &= ~flag::EXPANDED; break;
            case 'w': f.cflags &= ~flag::NLSTOP; f.cflags |= flag::NLANCH; break;
            case 'x': f.cflags |= flag::EXPANDED; break;
            default: {
                size_t n = 1;
                while (i + n < opts.size() && (static_cast<unsigned char>(opts[i + n]) & 0xC0) == 0x80) n++;
                return sql_error("22023", std::format("invalid regular expression option: \"{}\"", opts.substr(i, n)));
            }
        }
    }
    return f;
}

Unexpected bad_parameter(const char* name, int64_t v)
{
    return sql_error("22023", std::format("invalid value for parameter \"{}\": {}", name, v));
}

Unexpected no_global(const char* fn, bool hint = false)
{
    auto m = std::format("{} does not support the \"global\" option", fn);
    if (!hint) return sql_error("22023", std::move(m));
    return sql_error_detail_hint("22023", std::move(m), "", "Use the regexp_matches function instead.");
}

// regexp_matches_ctx: the string's characters, its matches' [so, eo) (a
// pattern's or each subpattern's), the end after the last.
struct MatchSet {
    std::string_view str;
    std::u32string wide;
    std::vector<uint32_t> bytes;   // a character's byte offset; made on the first need
    std::vector<int> locs;
    int nmatches = 0;
    int npatterns = 1;

    std::string_view chars(int so, int eo)
    {
        if (bytes.empty()) {
            bytes.reserve(wide.size() + 1);
            for (size_t i = 0; i < str.size(); i++) {
                if ((static_cast<unsigned char>(str[i]) & 0xC0) != 0x80) bytes.push_back(uint32_t(i));
            }
            bytes.push_back(uint32_t(str.size()));
        }
        return str.substr(bytes[size_t(so)], bytes[size_t(eo)] - bytes[size_t(so)]);
    }
};

// setup_regexp_matches
Expected<MatchSet> setup(std::string_view str, std::string_view pattern, const ReFlags& f, int start, bool use_sub,
                         bool ignore_degenerate, Ctx& ctx)
{
    MatchSet m;
    m.str = str;
    decode(str, m.wide);
    const int len = int(m.wide.size());
    LOGOS_TRY(auto re, compile(pattern, use_sub ? f.cflags : f.cflags | flag::NOSUB, &ctx));
    size_t pmatch_len = 1;
    if (use_sub && groups(*re) > 0) {
        m.npatterns = int(groups(*re));
        pmatch_len = groups(*re) + 1;
    }
    else {
        use_sub = false;
    }
    std::vector<Span> pmatch(pmatch_len);
    int prev_end = 0;
    while (true) {
        LOGOS_TRY(bool hit, execute(*re, m.wide, size_t(start), pmatch, &ctx));
        if (!hit) break;
        if (!ignore_degenerate || (pmatch[0].so < len && pmatch[0].eo > prev_end)) {
            if (use_sub) {
                for (int i = 1; i <= m.npatterns; i++) {
                    m.locs.push_back(int(pmatch[size_t(i)].so));
                    m.locs.push_back(int(pmatch[size_t(i)].eo));
                }
            }
            else {
                m.locs.push_back(int(pmatch[0].so));
                m.locs.push_back(int(pmatch[0].eo));
            }
            m.nmatches++;
        }
        prev_end = int(pmatch[0].eo);
        if (!f.glob) break;
        start = prev_end;
        if (pmatch[0].so == pmatch[0].eo) start++;
        if (start > len) break;
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
    }
    m.locs.push_back(len);   // the split's last piece's end
    return m;
}

// build_regexp_match_result
Value match_array(MatchSet& m, int k, TextPool& pool)
{
    ArrayBuilder b(TypeId::text);
    size_t loc = size_t(k) * size_t(m.npatterns) * 2;
    for (int i = 0; i < m.npatterns; i++) {
        const int so = m.locs[loc++], eo = m.locs[loc++];
        if (so < 0 || eo < 0) b.push(Value::null_of(TypeId::text));
        else b.push(Value::of_text(TypeId::text, m.chars(so, eo)));
    }
    return std::move(b).value(pool);
}

// replace_text_regexp (varlena.c)
Expected<Value> replace(std::string_view src, std::string_view pattern, std::string_view rep, int cflags, int search_start,
                        int n, Ctx& ctx)
{
    // check_replace_text_has_escape: 2 a \1..\9, 1 another escape, 0 none.
    int escapes = 0;
    for (size_t i = 0; i + 1 < rep.size() && escapes < 2; i++) {
        if (rep[i] != '\\') continue;
        escapes = rep[i + 1] >= '1' && rep[i + 1] <= '9' ? 2 : 1;
        i++;
    }
    size_t nmatch = 10;
    if (escapes < 2) {
        cflags |= flag::NOSUB;
        nmatch = 1;
    }
    LOGOS_TRY(auto re, compile(pattern, cflags, &ctx));
    MatchSet m;
    m.str = src;
    decode(src, m.wide);
    const int len = int(m.wide.size());
    std::vector<Span> pmatch(nmatch);
    std::string out;
    int data_pos = 0, nmatches = 0;
    while (search_start <= len) {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        LOGOS_TRY(bool hit, execute(*re, m.wide, size_t(search_start), pmatch, &ctx));
        if (!hit) break;
        nmatches++;
        if (n > 0 && nmatches != n) {
            search_start = int(pmatch[0].eo);
            if (pmatch[0].so == pmatch[0].eo) search_start++;
            continue;
        }
        if (pmatch[0].so > data_pos) {
            out += m.chars(data_pos, int(pmatch[0].so));
            data_pos = int(pmatch[0].so);
        }
        if (escapes > 0) {
            // appendStringInfoRegexpSubstr
            for (size_t i = 0; i < rep.size();) {
                const size_t bs = rep.find('\\', i);
                out += rep.substr(i, bs == std::string_view::npos ? std::string_view::npos : bs - i);
                if (bs == std::string_view::npos) break;
                i = bs + 1;
                if (i >= rep.size()) {
                    out += '\\';
                    break;
                }
                long so, eo;
                if (rep[i] >= '1' && rep[i] <= '9') {
                    const size_t idx = size_t(rep[i] - '0');
                    so = idx < nmatch ? pmatch[idx].so : -1;
                    eo = idx < nmatch ? pmatch[idx].eo : -1;
                    i++;
                }
                else if (rep[i] == '&') {
                    so = pmatch[0].so;
                    eo = pmatch[0].eo;
                    i++;
                }
                else if (rep[i] == '\\') {
                    out += '\\';
                    i++;
                    continue;
                }
                else {
                    out += '\\';
                    continue;
                }
                if (so >= 0 && eo >= 0) out += m.chars(int(so), int(eo));
            }
        }
        else {
            out += rep;
        }
        data_pos = int(pmatch[0].eo);
        if (n > 0) break;
        search_start = data_pos;
        if (pmatch[0].so == pmatch[0].eo) search_start++;
    }
    if (data_pos < len) out += m.chars(data_pos, len);
    return Value::of_text(TypeId::text, ctx.pool.keep(std::move(out)));
}

int32_t int_of(const Value& v) { return int32_t(v.i); }

// pg_mblen_range: a UTF-8 character's bytes, the string's end the bound.
size_t char_len(std::string_view s, size_t at)
{
    const auto c = static_cast<unsigned char>(s[at]);
    const size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    return std::min(n, s.size() - at);
}

size_t char_count(std::string_view s)
{
    size_t n = 0;
    for (size_t i = 0; i < s.size(); i += char_len(s, i)) n++;
    return n;
}

// similar_escape_internal: a SIMILAR TO pattern as an ARE, anchored; `esc` null
// the default `\`, empty none.
Expected<std::string> similar_to_are(std::string_view pat, const std::string_view* esc)
{
    std::string_view e = esc ? *esc : std::string_view("\\");
    const bool has_e = !e.empty();
    if (e.size() > 1 && char_count(e) > 1) {
        return sql_error_detail_hint("22025", "invalid escape string", "", "Escape string must be empty or one character.");
    }
    std::string r = "^(?:";
    bool afterescape = false;
    int nquotes = 0, bracket_depth = 0, charclass_pos = 0;
    for (size_t i = 0; i < pat.size();) {
        const char pchar = pat[i];
        if (e.size() > 1) {
            const size_t mblen = char_len(pat, i);
            if (mblen > 1) {
                if (afterescape) {
                    r += '\\';
                    r += pat.substr(i, mblen);
                    afterescape = false;
                }
                else if (has_e && e.size() == mblen && pat.substr(i, mblen) == e) {
                    afterescape = true;
                }
                else {
                    r += pat.substr(i, mblen);
                }
                i += mblen;
                continue;
            }
        }
        if (afterescape) {
            if (pchar == '"' && bracket_depth < 1) {
                if (nquotes == 0) r += "){1,1}?(";
                else if (nquotes == 1) r += "){1,1}(?:";
                else {
                    return sql_error("2200C", "SQL regular expression may not contain more than two escape-double-quote separators");
                }
                nquotes++;
            }
            else {
                r += '\\';
                r += pchar;
                charclass_pos = 3;
            }
            afterescape = false;
        }
        else if (has_e && pchar == e[0]) {
            afterescape = true;
        }
        else if (bracket_depth > 0) {
            if (pchar == '\\') r += '\\';
            r += pchar;
            if (pchar == ']' && charclass_pos > 2) bracket_depth--;
            else if (pchar == '[') {
                bracket_depth++;
                charclass_pos = 3;
            }
            else if (pchar == '^') charclass_pos++;
            else charclass_pos = 3;
        }
        else if (pchar == '[') {
            r += pchar;
            bracket_depth = 1;
            charclass_pos = 1;
        }
        else if (pchar == '%') r += ".*";
        else if (pchar == '_') r += '.';
        else if (pchar == '(') r += "(?:";
        else if (pchar == '\\' || pchar == '.' || pchar == '^' || pchar == '$') {
            r += '\\';
            r += pchar;
        }
        else r += pchar;
        i++;
    }
    r += ")$";
    return r;
}

}

Expected<Value> call(Fn fn, std::span<const Value> av, Ctx& ctx)
{
    const auto str = av[0].s, pattern = av[1].s;
    switch (fn) {
        case Fn::regexp_like: {
            LOGOS_TRY(auto f, parse_flags(av.size() > 2 ? av[2].s : std::string_view{}));
            if (f.glob) return no_global("regexp_like()");
            LOGOS_TRY(bool m, matches(str, pattern, f.cflags, &ctx));
            return Value::of_bool(m);
        }
        case Fn::regexp_match: {
            LOGOS_TRY(auto f, parse_flags(av.size() > 2 ? av[2].s : std::string_view{}));
            if (f.glob) return no_global("regexp_match()", true);
            LOGOS_TRY(auto m, setup(str, pattern, f, 0, true, false, ctx));
            if (m.nmatches == 0) return Value::null_of(TypeId::array);
            return match_array(m, 0, ctx.pool);
        }
        case Fn::regexp_split: case Fn::regexp_split_table: {
            // regexp_split_to_table's: the array's, unnested; its own name in
            // the error (Q-R22).
            LOGOS_TRY(auto f, parse_flags(av.size() > 2 ? av[2].s : std::string_view{}));
            if (f.glob) return no_global(fn == Fn::regexp_split ? "regexp_split_to_array()" : "regexp_split_to_table()");
            f.glob = true;
            LOGOS_TRY(auto m, setup(str, pattern, f, 0, false, true, ctx));
            // build_regexp_split_result: the pieces between the matches.
            ArrayBuilder b(TypeId::text);
            for (int k = 0; k <= m.nmatches; k++) {
                const int from = k > 0 ? m.locs[size_t(k) * 2 - 1] : 0;
                const int to = m.locs[size_t(k) * 2];
                b.push(Value::of_text(TypeId::text, m.chars(from, to)));
            }
            return std::move(b).value(ctx.pool);
        }
        case Fn::regexp_replace: {
            const auto rep = av[2].s;
            if (av.size() == 3) return replace(str, pattern, rep, flag::ADVANCED, 0, 1, ctx);
            if (av.size() == 4 && av[3].type == TypeId::text) {
                // textregexreplace: flags; a digit first is a start meant (PostgreSQL's hint).
                const auto opt = av[3].s;
                if (!opt.empty() && opt[0] >= '0' && opt[0] <= '9') {
                    return sql_error_detail_hint("22023", std::format("invalid regular expression option: \"{}\"", opt.substr(0, 1)), "",
                                                 "If you meant to use regexp_replace() with a start parameter, cast the "
                                                 "fourth argument to integer explicitly.");
                }
                LOGOS_TRY(auto f, parse_flags(opt));
                return replace(str, pattern, rep, f.cflags, 0, f.glob ? 0 : 1, ctx);
            }
            // textregexreplace_extended: start[, n[, flags]].
            const int start = int_of(av[3]);
            if (start <= 0) return bad_parameter("start", start);
            int n = 1;
            if (av.size() > 4) {
                n = int_of(av[4]);
                if (n < 0) return bad_parameter("n", n);
            }
            LOGOS_TRY(auto f, parse_flags(av.size() > 5 ? av[5].s : std::string_view{}));
            if (av.size() <= 4) n = f.glob ? 0 : 1;
            return replace(str, pattern, rep, f.cflags, start - 1, n, ctx);
        }
        case Fn::regexp_count: {
            int start = 1;
            if (av.size() > 2) {
                start = int_of(av[2]);
                if (start <= 0) return bad_parameter("start", start);
            }
            LOGOS_TRY(auto f, parse_flags(av.size() > 3 ? av[3].s : std::string_view{}));
            if (f.glob) return no_global("regexp_count()");
            f.glob = true;
            LOGOS_TRY(auto m, setup(str, pattern, f, start - 1, false, false, ctx));
            return Value::of_int(TypeId::int4, m.nmatches);
        }
        case Fn::regexp_instr:
        case Fn::regexp_substr: {
            const bool instr = fn == Fn::regexp_instr;
            int start = 1, n = 1, endoption = 0, subexpr = 0;
            if (av.size() > 2) {
                start = int_of(av[2]);
                if (start <= 0) return bad_parameter("start", start);
            }
            if (av.size() > 3) {
                n = int_of(av[3]);
                if (n <= 0) return bad_parameter("n", n);
            }
            const size_t flags_at = instr ? 5 : 4, subexpr_at = instr ? 6 : 5;
            if (instr && av.size() > 4) {
                endoption = int_of(av[4]);
                if (endoption != 0 && endoption != 1) return bad_parameter("endoption", endoption);
            }
            if (av.size() > subexpr_at) {
                subexpr = int_of(av[subexpr_at]);
                if (subexpr < 0) return bad_parameter("subexpr", subexpr);
            }
            LOGOS_TRY(auto f, parse_flags(av.size() > flags_at ? av[flags_at].s : std::string_view{}));
            if (f.glob) return no_global(instr ? "regexp_instr()" : "regexp_substr()");
            f.glob = true;
            LOGOS_TRY(auto m, setup(str, pattern, f, start - 1, subexpr > 0, false, ctx));
            const Value none = instr ? Value::of_int(TypeId::int4, 0) : Value::null_of(TypeId::text);
            if (n > m.nmatches || subexpr > m.npatterns) return none;
            size_t pos = size_t(n - 1) * size_t(m.npatterns);
            if (subexpr > 0) pos += size_t(subexpr - 1);
            pos *= 2;
            if (instr) {
                if (endoption == 1) pos += 1;
                return m.locs[pos] >= 0 ? Value::of_int(TypeId::int4, m.locs[pos] + 1) : none;
            }
            const int so = m.locs[pos], eo = m.locs[pos + 1];
            if (so < 0 || eo < 0) return none;
            return Value::of_text(TypeId::text, m.chars(so, eo));
        }
        case Fn::similar_to_escape:
        case Fn::similar_escape: {
            LOGOS_TRY(auto r, similar_to_are(str, av.size() > 1 ? &av[1].s : nullptr));
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::regex_substring: {
            // textregexsubstr: the first parenthesized subexpression's match, or the whole's.
            LOGOS_TRY(auto re, compile(pattern, flag::ADVANCED, &ctx));
            MatchSet m;
            m.str = str;
            decode(str, m.wide);
            Span pm[2];
            LOGOS_TRY(bool hit, execute(*re, m.wide, 0, pm, &ctx));
            if (!hit) return Value::null_of(TypeId::text);
            const Span s = groups(*re) > 0 ? pm[1] : pm[0];
            if (s.so < 0 || s.eo < 0) return Value::null_of(TypeId::text);
            return Value::of_text(TypeId::text, m.chars(int(s.so), int(s.eo)));
        }
        default: break;
    }
    return sql_error("XX000", "not a regexp function");
}

Expected<std::vector<std::vector<Value>>> matches_rows(std::span<const Value> av, Ctx& ctx)
{
    LOGOS_TRY(auto f, parse_flags(av.size() > 2 ? av[2].s : std::string_view{}));
    LOGOS_TRY(auto m, setup(av[0].s, av[1].s, f, 0, true, false, ctx));
    std::vector<std::vector<Value>> rows;
    for (int k = 0; k < m.nmatches; k++) rows.push_back({match_array(m, k, ctx.pool)});
    return rows;
}

}

// ---- pg_hba.conf's /regex tokens (H-R14)

namespace memoria::sql {

namespace {

struct RawRegex {
    pgre_raw::Regex* re{};
    int rc{};
    explicit RawRegex(std::string_view pattern)
    {
        std::u32string wide;
        pgre::decode(pattern, wide);
        rc = pgre_raw::compile(wide.data(), wide.size(), pgre_raw::ADVANCED, pgre_raw::CtypeC, re);
    }
    ~RawRegex() { pgre_raw::release(re); }
    RawRegex(const RawRegex&) = delete;
    RawRegex& operator=(const RawRegex&) = delete;
};

}  // namespace

std::optional<std::string> auth_regex_error(std::string_view pattern)
{
    RawRegex r(pattern);
    if (r.rc == pgre_raw::OKAY) return std::nullopt;
    return pgre_raw::error_text(r.rc, nullptr);
}

bool auth_regex_search(std::string_view pattern, std::string_view text)
{
    RawRegex r(pattern);
    if (r.rc != pgre_raw::OKAY) return false;
    std::u32string wide;
    pgre::decode(text, wide);
    return pgre_raw::exec(*r.re, wide.data(), wide.size(), 0, 0, nullptr) == pgre_raw::OKAY;
}

}  // namespace memoria::sql
