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

// The C API over sql::Database (docs/sql-capi-design.md, F1).

#include <memoria/sql/capi.h>

#include <memoria/sql/database.hpp>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/types.hpp>

#include <cctype>
#include <cstdlib>
#include <format>
#include <optional>
#include <string>
#include <vector>

using namespace memoria;

namespace {

struct ErrorState {
    std::string message;
    std::string sqlstate;
    std::string detail;
    int position{};

    void clear() noexcept
    {
        message.clear();
        sqlstate.clear();
        detail.clear();
        position = 0;
    }

    int set(const Error& e, std::string_view text, size_t offset = 0)
    {
        message = sql::sql_message(e);
        sqlstate = sql::sqlstate(e);
        detail = sql::sql_detail(e);
        position = sql::pg_error_position(e, text, offset);
        return MSQL_ERROR;
    }

    int misuse(std::string m)
    {
        message = std::move(m);
        sqlstate.clear();
        detail.clear();
        position = 0;
        return MSQL_MISUSE;
    }
};

}

// A connection in a call of a COPY's stream (the application's callback): its
// statements are refused there, as libpq's "another command is already in
// progress" (Q-R21: a DROP TABLE from the callback, then a crash).
struct Busy {
    bool in_copy_stream{};
};

struct msql_db {
    std::optional<sql::Database> db;
    std::string path;
    ErrorState err;
    std::shared_ptr<Busy> busy = std::make_shared<Busy>();
};

struct msql_stmt {
    sql::Statement st;
    ErrorState err;
    std::shared_ptr<Busy> busy;
    bool done{};
    bool row{};
    // The current row's texts, made on demand (a value's text is not NUL-terminated).
    std::vector<std::optional<std::string>> texts;
};

namespace {

bool busy(const std::shared_ptr<Busy>& b) noexcept
{
    return b && b->in_copy_stream;
}

int refuse_busy(ErrorState& err)
{
    return err.set(sql::sql_error_detail("55000", "another command is already in progress",
                                         "The connection is in a call of a COPY's stream.").error(), {});
}

// msql_close's and msql_finalize's refusal: the handle stays, so MSQL_MISUSE,
// not the MSQL_ERROR of a close whose write failed and released it (Q-R29).
int refuse_busy_release(ErrorState& err)
{
    refuse_busy(err);
    return MSQL_MISUSE;
}

const sql::Value* value_at(const msql_stmt* s, int i) noexcept
{
    if (!s || !s->row || i < 0 || size_t(i) >= s->st.column_count()) return nullptr;
    const auto& v = s->st.column(size_t(i));
    return v.null ? nullptr : &v;
}

bool is_int(sql::TypeId t) noexcept
{
    using sql::TypeId;
    return t == TypeId::int2 || t == TypeId::int4 || t == TypeId::int8 || t == TypeId::oid;
}

// The end of the text's first statement: past its ';' outside quotes, dollar
// quotes and comments (psql's split), or the text's end.
size_t statement_end(std::string_view t) noexcept
{
    size_t i = 0;
    const size_t n = t.size();
    auto ident = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || static_cast<unsigned char>(c) >= 0x80; };
    while (i < n) {
        const char c = t[i];
        if (c == ';') return i + 1;
        if (c == '\'' || c == '"') {
            // E'...' has backslash escapes.
            const bool backslash = c == '\'' && i > 0 && (t[i - 1] == 'e' || t[i - 1] == 'E') && (i < 2 || !ident(t[i - 2]));
            size_t j = i + 1;
            while (j < n) {
                if (backslash && t[j] == '\\') {
                    j += 2;
                    continue;
                }
                if (t[j] == c) {
                    if (j + 1 < n && t[j + 1] == c) {
                        j += 2;
                        continue;
                    }
                    break;
                }
                j++;
            }
            i = j + 1;
            continue;
        }
        if (c == '-' && i + 1 < n && t[i + 1] == '-') {
            const size_t e = t.find('\n', i);
            i = e == std::string_view::npos ? n : e + 1;
            continue;
        }
        if (c == '/' && i + 1 < n && t[i + 1] == '*') {
            int depth = 1;
            size_t j = i + 2;
            while (j < n && depth > 0) {
                if (t[j] == '/' && j + 1 < n && t[j + 1] == '*') {
                    depth++;
                    j += 2;
                }
                else if (t[j] == '*' && j + 1 < n && t[j + 1] == '/') {
                    depth--;
                    j += 2;
                }
                else j++;
            }
            i = j;
            continue;
        }
        if (c == '$' && (i == 0 || !ident(t[i - 1]))) {
            size_t j = i + 1;
            while (j < n && ident(t[j]) && !(j == i + 1 && std::isdigit(static_cast<unsigned char>(t[j])))) j++;
            if (j < n && t[j] == '$') {
                const std::string_view tag = t.substr(i, j - i + 1);
                const size_t e = t.find(tag, j + 1);
                i = e == std::string_view::npos ? n : e + tag.size();
                continue;
            }
        }
        i++;
    }
    return n;
}

// PostgreSQL's text: valid UTF-8 without NUL (its 22021).
bool valid_text(std::string_view s, unsigned char& bad) noexcept
{
    size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (c == 0 || len == 0 || i + len > s.size() || (len == 2 && c < 0xc2) || (len == 4 && c > 0xf4)) {
            bad = c;
            return false;
        }
        for (size_t k = 1; k < len; k++) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xc0) != 0x80) {
                bad = c;
                return false;
            }
        }
        i += len;
    }
    return true;
}

int bind(msql_stmt* s, int i, const sql::Value& v)
{
    if (!s) return MSQL_MISUSE;
    if (i < 1 || size_t(i) > s->st.param_count()) {
        s->err.misuse("parameter index out of range");
        return MSQL_RANGE;
    }
    s->err.clear();
    if (auto r = s->st.bind(i, v); !r) return s->err.set(r.error(), s->st.text());
    return MSQL_OK;
}

}

extern "C" {

const char* msql_version(void) noexcept
{
    return MSQL_VERSION_TEXT;
}

int msql_open(const char* path, msql_db** out) noexcept
{
    if (!out) return MSQL_MISUSE;
    auto* h = new msql_db();
    *out = h;
    h->path = path ? path : "";
    auto db = h->path.empty() ? sql::Database::open() : sql::Database::open(h->path);
    if (!db) return h->err.set(db.error(), {});
    h->db.emplace(std::move(*db));
    return MSQL_OK;
}

int msql_close(msql_db* h) noexcept
{
    if (!h) return MSQL_OK;
    if (busy(h->busy)) return refuse_busy_release(h->err);
    int rc = MSQL_OK;
    if (h->db && !h->path.empty()) {
        if (h->db->in_transaction()) (void)h->db->exec("ROLLBACK");
        if (auto r = h->db->checkpoint(); !r) rc = MSQL_ERROR;
    }
    delete h;
    return rc;
}

int msql_exec(msql_db* h, const char* sql) noexcept
{
    if (!h) return MSQL_MISUSE;
    // A misuse sets the handle's error too: an earlier call's stayed (Q-R10).
    if (!sql) return h->err.misuse("no SQL text");
    if (!h->db) return h->err.misuse("the database did not open");
    if (busy(h->busy)) return refuse_busy(h->err);
    h->err.clear();
    if (auto r = h->db->exec(sql); !r) return h->err.set(r.error(), sql);
    return MSQL_OK;
}

int msql_prepare(msql_db* h, const char* sql, size_t len, msql_stmt** out, const char** tail) noexcept
{
    return msql_prepare_typed(h, sql, len, 0, nullptr, out, tail);
}

int msql_prepare_typed(msql_db* h, const char* sql, size_t len, int ntypes, const uint32_t* types, msql_stmt** out,
                       const char** tail) noexcept
{
    if (out) *out = nullptr;
    if (tail) *tail = sql;
    if (!h) return MSQL_MISUSE;
    if (!sql || !out || ntypes < 0 || (ntypes > 0 && !types)) {
        return h->err.misuse(!sql ? "no SQL text" : !out ? "no statement out-parameter" : "parameter types without their array");
    }
    if (!h->db) return h->err.misuse("the database did not open");
    if (busy(h->busy)) return refuse_busy(h->err);
    h->err.clear();
    const std::string_view text(sql, len == size_t(-1) ? std::char_traits<char>::length(sql) : len);
    // The first statement only: the rest is the next call's (a later
    // statement's syntax error is its own).
    size_t at = 0;
    while (at < text.size()) {
        const size_t end = at + statement_end(text.substr(at));
        const std::string_view piece = text.substr(at, end - at);
        auto stmts = sql::parse_sql(piece);
        if (!stmts) {
            // An error in a transaction aborts it, a parse's too (Q-R10).
            h->db->fail_transaction();
            return h->err.set(stmts.error(), text, at);
        }
        if (!stmts->empty()) {
            const auto& first = *(*stmts)[0];
            std::vector<sql::SqlType> declared;
            for (int k = 0; k < ntypes; k++) {
                declared.push_back(types[k] ? sql::type_of_oid(types[k]).value_or(sql::SqlType{sql::TypeId::unknown})
                                            : sql::SqlType{sql::TypeId::unknown});
            }
            auto st = h->db->prepare(first.text, declared);
            if (!st) return h->err.set(st.error(), text, at + first.pos);
            *out = new msql_stmt{std::move(*st), {}, h->busy, false, false, {}};
            if (tail) *tail = sql + end;
            return MSQL_OK;
        }
        at = end;
    }
    if (tail) *tail = sql + text.size();
    return MSQL_OK;
}

int msql_checkpoint(msql_db* h) noexcept
{
    if (!h) return MSQL_MISUSE;
    if (!h->db) return h->err.misuse("the database did not open");
    if (busy(h->busy)) return refuse_busy(h->err);
    h->err.clear();
    if (auto r = h->db->checkpoint(); !r) return h->err.set(r.error(), {});
    return MSQL_OK;
}

char msql_transaction_status(const msql_db* h) noexcept
{
    if (!h || !h->db) return 'I';
    return h->db->transaction_status();
}

const char* msql_errmsg(const msql_db* h) noexcept
{
    return h ? h->err.message.c_str() : "no database (NULL handle)";
}

const char* msql_sqlstate(const msql_db* h) noexcept
{
    return h ? h->err.sqlstate.c_str() : "";
}

int msql_error_position(const msql_db* h) noexcept
{
    return h ? h->err.position : 0;
}

const char* msql_errdetail(const msql_db* h) noexcept
{
    return h ? h->err.detail.c_str() : "";
}

const char* msql_stmt_errmsg(const msql_stmt* s) noexcept
{
    return s ? s->err.message.c_str() : "no statement (NULL handle)";
}

const char* msql_stmt_sqlstate(const msql_stmt* s) noexcept
{
    return s ? s->err.sqlstate.c_str() : "";
}

int msql_stmt_error_position(const msql_stmt* s) noexcept
{
    return s ? s->err.position : 0;
}

const char* msql_stmt_errdetail(const msql_stmt* s) noexcept
{
    return s ? s->err.detail.c_str() : "";
}

int msql_param_count(const msql_stmt* s) noexcept
{
    return s ? int(s->st.param_count()) : 0;
}

uint32_t msql_param_type(const msql_stmt* s, int i) noexcept
{
    if (!s || i < 1 || size_t(i) > s->st.param_count()) return 0;
    return sql::pg_type_oid(s->st.param_type(size_t(i - 1)));
}

int msql_bind_null(msql_stmt* s, int i) noexcept
{
    return bind(s, i, sql::Value::null_of(sql::TypeId::unknown));
}

int msql_bind_int64(msql_stmt* s, int i, int64_t v) noexcept
{
    return bind(s, i, sql::Value::of_int(sql::TypeId::int8, v));
}

int msql_bind_double(msql_stmt* s, int i, double v) noexcept
{
    return bind(s, i, sql::Value::of_float(sql::TypeId::float8, v));
}

int msql_bind_bool(msql_stmt* s, int i, int v) noexcept
{
    return bind(s, i, sql::Value::of_bool(v != 0));
}

int msql_bind_text(msql_stmt* s, int i, const char* p, size_t len) noexcept
{
    if (!p) return msql_bind_null(s, i);
    const std::string_view t(p, len == size_t(-1) ? std::char_traits<char>::length(p) : len);
    if (unsigned char bad; s && !valid_text(t, bad)) {
        if (i < 1 || size_t(i) > s->st.param_count()) return bind(s, i, {});
        s->err.clear();
        s->err.message = std::format("invalid byte sequence for encoding \"UTF8\": 0x{:02x}", bad);
        s->err.sqlstate = "22021";
        return MSQL_ERROR;
    }
    return bind(s, i, sql::Value::of_text(sql::TypeId::unknown, t));
}

int msql_bind_blob(msql_stmt* s, int i, const void* p, size_t len) noexcept
{
    if (!p && len) {
        if (s) s->err.misuse("a blob of no bytes' address");
        return MSQL_MISUSE;
    }
    return bind(s, i, sql::Value::of_text(sql::TypeId::bytea, std::string_view(static_cast<const char*>(p), len)));
}

int msql_clear_bindings(msql_stmt* s) noexcept
{
    if (!s) return MSQL_MISUSE;
    s->st.clear_bindings();
    return MSQL_OK;
}

int msql_step(msql_stmt* s) noexcept
{
    if (!s) return MSQL_MISUSE;
    if (busy(s->busy)) return refuse_busy(s->err);
    if (s->done) return MSQL_DONE;
    s->err.clear();
    s->texts.clear();
    auto r = s->st.step();
    if (!r) {
        s->row = false;
        s->done = true;
        return s->err.set(r.error(), s->st.text());
    }
    // A call refused from the step's own COPY stream set its error (55000); the
    // step's success is the statement's last word (review Q-R29).
    s->err.clear();
    s->row = *r;
    if (!*r) {
        s->done = true;
        return MSQL_DONE;
    }
    s->texts.resize(s->st.column_count());
    return MSQL_ROW;
}

int msql_reset(msql_stmt* s) noexcept
{
    if (!s) return MSQL_MISUSE;
    if (busy(s->busy)) return refuse_busy(s->err);
    s->st.reset();
    s->done = false;
    s->row = false;
    s->texts.clear();
    return MSQL_OK;
}

int msql_finalize(msql_stmt* s) noexcept
{
    if (s && busy(s->busy)) return refuse_busy_release(s->err);   // it may be the running one
    delete s;
    return MSQL_OK;
}

int msql_column_count(const msql_stmt* s) noexcept
{
    return s ? int(s->st.column_count()) : 0;
}

const char* msql_column_name(const msql_stmt* s, int i) noexcept
{
    if (!s || i < 0 || size_t(i) >= s->st.column_count()) return nullptr;
    return s->st.column_name(size_t(i)).c_str();
}

uint32_t msql_column_type(const msql_stmt* s, int i) noexcept
{
    if (!s || i < 0 || size_t(i) >= s->st.column_count()) return 0;
    return sql::pg_type_oid(s->st.column_type(size_t(i)));
}

int msql_column_null(const msql_stmt* s, int i) noexcept
{
    return value_at(s, i) ? 0 : 1;
}

const char* msql_column_text(msql_stmt* s, int i, size_t* len) noexcept
{
    if (len) *len = 0;
    const auto* v = value_at(s, i);
    if (!v) return nullptr;
    auto& t = s->texts[size_t(i)];
    if (!t) t = sql::format(*v).value_or(std::string());
    if (len) *len = t->size();
    return t->c_str();
}

const void* msql_column_blob(msql_stmt* s, int i, size_t* len) noexcept
{
    const auto* v = value_at(s, i);
    if (v && v->type == sql::TypeId::bytea) {
        if (len) *len = v->s.size();
        return v->s.data() ? v->s.data() : "";
    }
    return msql_column_text(s, i, len);
}

int64_t msql_column_int64(const msql_stmt* s, int i) noexcept
{
    const auto* v = value_at(s, i);
    if (!v) return 0;
    if (is_int(v->type)) return v->i;
    if (v->type == sql::TypeId::boolean) return v->b ? 1 : 0;
    return 0;
}

double msql_column_double(const msql_stmt* s, int i) noexcept
{
    const auto* v = value_at(s, i);
    if (!v) return 0;
    if (v->type == sql::TypeId::float4 || v->type == sql::TypeId::float8) return v->f;
    if (is_int(v->type)) return double(v->i);
    if (v->type == sql::TypeId::numeric) {
        const auto t = sql::format(*v);
        return t ? std::strtod(t->c_str(), nullptr) : 0;
    }
    return 0;
}

int msql_column_bool(const msql_stmt* s, int i) noexcept
{
    const auto* v = value_at(s, i);
    if (!v) return 0;
    if (v->type == sql::TypeId::boolean) return v->b ? 1 : 0;
    if (is_int(v->type)) return v->i != 0;
    return 0;
}

int64_t msql_changes(const msql_stmt* s) noexcept
{
    return s ? s->st.changes() : 0;
}

const char* msql_tag(const msql_stmt* s) noexcept
{
    return s ? s->st.tag().c_str() : "";
}

int msql_notice_count(const msql_stmt* s) noexcept
{
    return s ? int(s->st.notices().size()) : 0;
}

const char* msql_notice(const msql_stmt* s, int i, char field) noexcept
{
    if (!s || i < 0 || size_t(i) >= s->st.notices().size()) return nullptr;
    const auto& n = s->st.notices()[size_t(i)];
    switch (field) {
        case 'S': return n.severity.c_str();
        case 'C': return n.sqlstate.c_str();
        case 'M': return n.message.c_str();
        case 'D': return n.detail.c_str();
        case 'W': return n.context.c_str();
        default: return nullptr;
    }
}

int msql_copy_direction(const msql_stmt* s) noexcept
{
    if (!s) return 0;
    switch (s->st.copy_direction()) {
        case sql::CopyDir::in: return 1;
        case sql::CopyDir::out: return 2;
        default: return 0;
    }
}

int msql_copy_binary(const msql_stmt* s) noexcept
{
    return s && s->st.copy_binary() ? 1 : 0;
}

int msql_copy_streams(msql_stmt* s, msql_copy_in_fn in, msql_copy_out_fn out, void* ctx) noexcept
{
    if (!s) return MSQL_MISUSE;
    // The running statement's streams are the callback being called (Q-R29:
    // replaced from it, std::bad_function_call or a freed closure).
    if (busy(s->busy)) return refuse_busy(s->err);
    sql::CopyStreams cs;
    auto failed = [](const char* what, const char* error) {
        return sql::sql_error_detail("57014", std::format("{} failed: {}", what, error ? error : "the application's stream failed"), "");
    };
    if (in) {
        cs.in = [in, ctx, failed, b = s->busy]() -> Expected<std::optional<std::string_view>> {
            const char* data = nullptr;
            size_t len = 0;
            const char* error = nullptr;
            b->in_copy_stream = true;
            const int rc = in(ctx, &data, &len, &error);
            b->in_copy_stream = false;
            if (rc == MSQL_DONE) return std::optional<std::string_view>();
            if (rc != MSQL_ROW) return failed("COPY from stdin", error);
            return std::optional<std::string_view>(std::string_view(data ? data : "", data ? len : 0));
        };
    }
    if (out) {
        cs.out = [out, ctx, failed, busy = s->busy](std::string_view b) -> Expected<void> {
            const char* error = nullptr;
            busy->in_copy_stream = true;
            const int rc = out(ctx, b.data(), b.size(), &error);
            busy->in_copy_stream = false;
            if (rc != MSQL_OK) return failed("COPY to stdout", error);
            return {};
        };
    }
    s->st.copy_streams(std::move(cs));
    return MSQL_OK;
}

}
