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

// memoria_sql.node: the C API for Node through N-API (docs/sql-capi-design.md,
// F3). index.js is the package; this part runs statements and makes rows.
//
//   open(path | null) -> db
//   db.prepare(buffer, offset) -> [stmt | null, next offset]   (offsets in bytes)
//   db.exec(sql), db.status() -> 'I' | 'T' | 'E', db.checkpoint(), db.close()
//   stmt.bind([null | string | Buffer, ...])   (text parameters: node-postgres's)
//   stmt.run() -> {columns: [[name, oid]], rows: [[value]], tag, changes, notices}
//   stmt.close()
//
// A value: null, boolean (bool), number (int2, int4, oid, float4, float8),
// Buffer (bytea), else its PostgreSQL text (index.js converts by type).
// Errors: Error with .code (SQLSTATE) and .position.

#include <node_api.h>

#include <memoria/sql/capi.h>

#include <cstdlib>
#include <string>
#include <vector>

namespace {

#define CHECK(call)                                                   \
    do {                                                              \
        if ((call) != napi_ok) {                                      \
            napi_throw_error(env, nullptr, "N-API call failed: " #call); \
            return nullptr;                                           \
        }                                                             \
    } while (0)

napi_value throw_sql(napi_env env, const char* message, const char* sqlstate, int position, const char* detail = "")
{
    napi_value msg, err, code, pos;
    napi_create_string_utf8(env, message, NAPI_AUTO_LENGTH, &msg);
    napi_create_error(env, nullptr, msg, &err);
    napi_create_string_utf8(env, sqlstate, NAPI_AUTO_LENGTH, &code);
    napi_set_named_property(env, err, "code", code);
    napi_create_int32(env, position, &pos);
    napi_set_named_property(env, err, "position", pos);
    if (detail && *detail) {
        // node-postgres's DatabaseError.detail.
        napi_value d;
        napi_create_string_utf8(env, detail, NAPI_AUTO_LENGTH, &d);
        napi_set_named_property(env, err, "detail", d);
    }
    napi_throw(env, err);
    return nullptr;
}

struct Db {
    msql_db* db{};
};

struct Stmt {
    msql_stmt* st{};
};

void db_finalize(napi_env, void* data, void*)
{
    auto* d = static_cast<Db*>(data);
    if (d->db) msql_close(d->db);
    delete d;
}

void stmt_finalize(napi_env, void* data, void*)
{
    auto* s = static_cast<Stmt*>(data);
    if (s->st) msql_finalize(s->st);
    delete s;
}

template <typename T>
T* self_of(napi_env env, napi_callback_info info, size_t* argc, napi_value* argv)
{
    napi_value self;
    if (napi_get_cb_info(env, info, argc, argv, &self, nullptr) != napi_ok) return nullptr;
    void* p = nullptr;
    if (napi_unwrap(env, self, &p) != napi_ok) {
        napi_throw_type_error(env, nullptr, "not a memoria_sql handle");
        return nullptr;
    }
    return static_cast<T*>(p);
}

msql_db* open_db_of(napi_env env, Db* d)
{
    if (!d) return nullptr;
    if (!d->db) {
        throw_sql(env, "the database is closed", "08003", 0);
        return nullptr;
    }
    return d->db;
}

msql_stmt* open_stmt_of(napi_env env, Stmt* s)
{
    if (!s) return nullptr;
    if (!s->st) {
        throw_sql(env, "the statement is closed", "55000", 0);
        return nullptr;
    }
    return s->st;
}

std::string utf8_of(napi_env env, napi_value v, bool& ok)
{
    size_t n = 0;
    ok = napi_get_value_string_utf8(env, v, nullptr, 0, &n) == napi_ok;
    std::string s(n, '\0');
    if (ok) ok = napi_get_value_string_utf8(env, v, s.data(), n + 1, &n) == napi_ok;
    return s;
}

napi_value make_method_object(napi_env env, void* data, napi_finalize fin, std::initializer_list<napi_property_descriptor> methods)
{
    napi_value obj;
    CHECK(napi_create_object(env, &obj));
    CHECK(napi_define_properties(env, obj, methods.size(), methods.begin()));
    CHECK(napi_wrap(env, obj, data, fin, nullptr, nullptr));
    return obj;
}

// ---- stmt

napi_value stmt_bind(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1];
    msql_stmt* st = open_stmt_of(env, self_of<Stmt>(env, info, &argc, argv));
    if (!st) return nullptr;
    uint32_t n = 0;
    bool is_array = false;
    if (argc < 1 || napi_is_array(env, argv[0], &is_array) != napi_ok || !is_array) {
        napi_throw_type_error(env, nullptr, "bind() takes an array");
        return nullptr;
    }
    CHECK(napi_get_array_length(env, argv[0], &n));
    // Inside its COPY's stream: 55000 (review Q-R29: ignored, the run went on).
    if (msql_reset(st) != MSQL_OK) return throw_sql(env, msql_stmt_errmsg(st), msql_stmt_sqlstate(st), 0, msql_stmt_errdetail(st));
    msql_clear_bindings(st);
    if (int(n) != msql_param_count(st)) {
        const std::string m = "bind message supplies " + std::to_string(n) + " parameters, but prepared statement requires " +
                              std::to_string(msql_param_count(st));
        return throw_sql(env, m.c_str(), "08P01", 0);
    }
    for (uint32_t i = 0; i < n; i++) {
        napi_value v;
        CHECK(napi_get_element(env, argv[0], i, &v));
        napi_valuetype t;
        CHECK(napi_typeof(env, v, &t));
        int rc;
        bool is_buffer = false;
        if (t == napi_null || t == napi_undefined) rc = msql_bind_null(st, int(i + 1));
        else if (t == napi_string) {
            bool ok;
            const std::string s = utf8_of(env, v, ok);
            if (!ok) return nullptr;
            rc = msql_bind_text(st, int(i + 1), s.data(), s.size());
        }
        else if (napi_is_buffer(env, v, &is_buffer) == napi_ok && is_buffer) {
            void* p;
            size_t len;
            CHECK(napi_get_buffer_info(env, v, &p, &len));
            rc = msql_bind_blob(st, int(i + 1), p, len);
        }
        else {
            napi_throw_type_error(env, nullptr, "a parameter is null, a string or a Buffer here (index.js prepares them)");
            return nullptr;
        }
        if (rc != MSQL_OK) return throw_sql(env, msql_stmt_errmsg(st), msql_stmt_sqlstate(st), msql_stmt_error_position(st), msql_stmt_errdetail(st));
    }
    return nullptr;
}

napi_value value_of(napi_env env, msql_stmt* st, int c, uint32_t oid)
{
    napi_value v;
    if (msql_column_null(st, c)) {
        napi_get_null(env, &v);
        return v;
    }
    switch (oid) {
        case 16: napi_get_boolean(env, msql_column_bool(st, c) != 0, &v); return v;
        case 21: case 23: case 26: napi_create_int64(env, msql_column_int64(st, c), &v); return v;
        case 700:
            // real through its text, as pg-types' parseFloat (0.1, not 0.10000000149011612).
            napi_create_double(env, std::strtod(msql_column_text(st, c, nullptr), nullptr), &v);
            return v;
        case 701: napi_create_double(env, msql_column_double(st, c), &v); return v;
        case 17: {
            size_t n;
            const void* p = msql_column_blob(st, c, &n);
            napi_create_buffer_copy(env, n, p, nullptr, &v);
            return v;
        }
        default: break;
    }
    size_t n;
    const char* p = msql_column_text(st, c, &n);
    napi_create_string_utf8(env, p, n, &v);
    return v;
}

napi_value stmt_run(napi_env env, napi_callback_info info)
{
    size_t argc = 0;
    msql_stmt* st = open_stmt_of(env, self_of<Stmt>(env, info, &argc, nullptr));
    if (!st) return nullptr;
    napi_value rows;
    CHECK(napi_create_array(env, &rows));
    std::vector<uint32_t> oids;
    uint32_t r = 0;
    while (true) {
        const int rc = msql_step(st);
        if (rc == MSQL_DONE) break;
        if (rc != MSQL_ROW) return throw_sql(env, msql_stmt_errmsg(st), msql_stmt_sqlstate(st), msql_stmt_error_position(st), msql_stmt_errdetail(st));
        const int n = msql_column_count(st);
        if (oids.empty()) {
            for (int c = 0; c < n; c++) oids.push_back(msql_column_type(st, c));
        }
        napi_value row;
        CHECK(napi_create_array_with_length(env, size_t(n), &row));
        for (int c = 0; c < n; c++) CHECK(napi_set_element(env, row, uint32_t(c), value_of(env, st, c, oids[size_t(c)])));
        CHECK(napi_set_element(env, rows, r++, row));
    }
    napi_value out, columns, tag, changes, notices;
    CHECK(napi_create_object(env, &out));
    const int n = msql_column_count(st);
    CHECK(napi_create_array_with_length(env, size_t(n), &columns));
    for (int c = 0; c < n; c++) {
        napi_value col, name, oid;
        CHECK(napi_create_array_with_length(env, 2, &col));
        CHECK(napi_create_string_utf8(env, msql_column_name(st, c), NAPI_AUTO_LENGTH, &name));
        CHECK(napi_create_uint32(env, msql_column_type(st, c), &oid));
        CHECK(napi_set_element(env, col, 0, name));
        CHECK(napi_set_element(env, col, 1, oid));
        CHECK(napi_set_element(env, columns, uint32_t(c), col));
    }
    CHECK(napi_create_string_utf8(env, msql_tag(st), NAPI_AUTO_LENGTH, &tag));
    CHECK(napi_create_int64(env, msql_changes(st), &changes));
    const int nn = msql_notice_count(st);
    CHECK(napi_create_array_with_length(env, size_t(nn), &notices));
    for (int i = 0; i < nn; i++) {
        napi_value notice;
        CHECK(napi_create_object(env, &notice));
        for (auto [field, key]: {std::pair{'S', "severity"}, std::pair{'C', "code"}, std::pair{'M', "message"}, std::pair{'D', "detail"}}) {
            napi_value s;
            CHECK(napi_create_string_utf8(env, msql_notice(st, i, field), NAPI_AUTO_LENGTH, &s));
            CHECK(napi_set_named_property(env, notice, key, s));
        }
        CHECK(napi_set_element(env, notices, uint32_t(i), notice));
    }
    CHECK(napi_set_named_property(env, out, "columns", columns));
    CHECK(napi_set_named_property(env, out, "rows", rows));
    CHECK(napi_set_named_property(env, out, "tag", tag));
    CHECK(napi_set_named_property(env, out, "changes", changes));
    CHECK(napi_set_named_property(env, out, "notices", notices));
    return out;
}

// ---- COPY (msql_copy_streams): the JavaScript source and sink, called
// within copyRun's step; what they throw is kept, the cause of the 57014 error.

struct CopyCtx {
    napi_env env{};
    napi_value reader{};
    napi_value writer{};
    napi_value raised{};
    std::string chunk;
    std::string message;

    const char* keep_raised()
    {
        napi_value e;
        napi_get_and_clear_last_exception(env, &e);
        raised = e;
        message = "an exception";
        napi_value m;
        bool has = false;
        napi_valuetype t;
        if (napi_typeof(env, e, &t) == napi_ok && t == napi_object && napi_has_named_property(env, e, "message", &has) == napi_ok && has
            && napi_get_named_property(env, e, "message", &m) == napi_ok) {
            bool ok = false;
            std::string text = utf8_of(env, m, ok);
            if (ok) message = text;
        }
        return message.c_str();
    }
};

int copy_read(void* ctx, const char** data, size_t* len, const char** error)
{
    auto& c = *static_cast<CopyCtx*>(ctx);
    // Empty chunks are skipped in a loop (review Q-R29: a recursion, a stack
    // overflow after some ten thousand of them).
    for (;;) {
        napi_value undefined, r;
        napi_get_undefined(c.env, &undefined);
        if (napi_call_function(c.env, undefined, c.reader, 0, nullptr, &r) != napi_ok) {
            *error = c.keep_raised();
            return MSQL_ERROR;
        }
        napi_valuetype t;
        napi_typeof(c.env, r, &t);
        if (t == napi_null || t == napi_undefined) return MSQL_DONE;
        bool is_buffer = false;
        napi_is_buffer(c.env, r, &is_buffer);
        if (is_buffer) {
            void* p;
            size_t n;
            napi_get_buffer_info(c.env, r, &p, &n);
            c.chunk.assign(static_cast<const char*>(p), n);
        }
        else if (t == napi_string) {
            bool ok = false;
            c.chunk = utf8_of(c.env, r, ok);
        }
        else {
            napi_throw_type_error(c.env, nullptr, "a COPY source gives strings or Buffers");
            *error = c.keep_raised();
            return MSQL_ERROR;
        }
        if (c.chunk.empty()) continue;
        *data = c.chunk.data();
        *len = c.chunk.size();
        return MSQL_ROW;
    }
}

int copy_write(void* ctx, const char* data, size_t len, const char** error)
{
    auto& c = *static_cast<CopyCtx*>(ctx);
    napi_value undefined, buf, r;
    napi_get_undefined(c.env, &undefined);
    void* p = nullptr;
    if (napi_create_buffer_copy(c.env, len, data, &p, &buf) != napi_ok
        || napi_call_function(c.env, undefined, c.writer, 1, &buf, &r) != napi_ok) {
        *error = c.keep_raised();
        return MSQL_ERROR;
    }
    return MSQL_OK;
}

napi_value stmt_copy_direction(napi_env env, napi_callback_info info)
{
    size_t argc = 0;
    msql_stmt* st = open_stmt_of(env, self_of<Stmt>(env, info, &argc, nullptr));
    if (!st) return nullptr;
    napi_value v;
    CHECK(napi_create_int32(env, msql_copy_direction(st), &v));
    return v;
}

// copyRun(reader, writer): run's result, the COPY's data from reader() (a
// string, a Buffer; null at the end) or to writer(buffer).
napi_value stmt_copy_run(napi_env env, napi_callback_info info)
{
    size_t argc = 2;
    napi_value argv[2];
    msql_stmt* st = open_stmt_of(env, self_of<Stmt>(env, info, &argc, argv));
    if (!st) return nullptr;
    CopyCtx c;
    c.env = env;
    auto fn = [&](napi_value v) {
        napi_valuetype t;
        return napi_typeof(env, v, &t) == napi_ok && t == napi_function ? v : nullptr;
    };
    c.reader = argc > 0 ? fn(argv[0]) : nullptr;
    c.writer = argc > 1 ? fn(argv[1]) : nullptr;
    // Refused inside the statement's own stream (review Q-R29: it replaced the
    // callback running).
    if (msql_copy_streams(st, c.reader ? &copy_read : nullptr, c.writer ? &copy_write : nullptr, &c) != MSQL_OK)
        return throw_sql(env, msql_stmt_errmsg(st), msql_stmt_sqlstate(st), 0, msql_stmt_errdetail(st));
    napi_value r = stmt_run(env, info);
    msql_copy_streams(st, nullptr, nullptr, nullptr);
    if (!r && c.raised) {
        bool pending = false;
        napi_is_exception_pending(env, &pending);
        if (pending) {
            napi_value e;
            napi_get_and_clear_last_exception(env, &e);
            napi_set_named_property(env, e, "cause", c.raised);
            napi_throw(env, e);
        }
    }
    return r;
}

napi_value stmt_param_count(napi_env env, napi_callback_info info)
{
    size_t argc = 0;
    msql_stmt* st = open_stmt_of(env, self_of<Stmt>(env, info, &argc, nullptr));
    if (!st) return nullptr;
    napi_value v;
    CHECK(napi_create_int32(env, msql_param_count(st), &v));
    return v;
}

napi_value stmt_close(napi_env env, napi_callback_info info)
{
    size_t argc = 0;
    Stmt* s = self_of<Stmt>(env, info, &argc, nullptr);
    if (s && s->st) {
        // Refused inside its COPY's stream: the statement stays (review Q-R29:
        // it was dropped, never finalized).
        if (msql_finalize(s->st) != MSQL_OK)
            return throw_sql(env, msql_stmt_errmsg(s->st), msql_stmt_sqlstate(s->st), 0, msql_stmt_errdetail(s->st));
        s->st = nullptr;
    }
    return nullptr;
}

// ---- db

napi_value db_prepare(napi_env env, napi_callback_info info)
{
    size_t argc = 2;
    napi_value argv[2];
    msql_db* db = open_db_of(env, self_of<Db>(env, info, &argc, argv));
    if (!db) return nullptr;
    void* data;
    size_t len;
    int64_t offset;
    if (argc < 2 || napi_get_buffer_info(env, argv[0], &data, &len) != napi_ok ||
        napi_get_value_int64(env, argv[1], &offset) != napi_ok || offset < 0 || size_t(offset) > len) {
        napi_throw_type_error(env, nullptr, "prepare(buffer, offset)");
        return nullptr;
    }
    const char* text = static_cast<const char*>(data) + offset;
    msql_stmt* st = nullptr;
    const char* tail = nullptr;
    if (msql_prepare(db, text, len - size_t(offset), &st, &tail) != MSQL_OK) {
        return throw_sql(env, msql_errmsg(db), msql_sqlstate(db), msql_error_position(db), msql_errdetail(db));
    }
    napi_value out, handle, next;
    CHECK(napi_create_array_with_length(env, 2, &out));
    if (st) {
        auto* s = new Stmt{st};
        handle = make_method_object(env, s, stmt_finalize,
                                    {{"bind", nullptr, stmt_bind, nullptr, nullptr, nullptr, napi_default, nullptr},
                                     {"run", nullptr, stmt_run, nullptr, nullptr, nullptr, napi_default, nullptr},
                                     {"paramCount", nullptr, stmt_param_count, nullptr, nullptr, nullptr, napi_default, nullptr},
                                     {"copyDirection", nullptr, stmt_copy_direction, nullptr, nullptr, nullptr, napi_default, nullptr},
                                     {"copyRun", nullptr, stmt_copy_run, nullptr, nullptr, nullptr, napi_default, nullptr},
                                     {"close", nullptr, stmt_close, nullptr, nullptr, nullptr, napi_default, nullptr}});
        if (!handle) return nullptr;
    }
    else {
        CHECK(napi_get_null(env, &handle));
    }
    CHECK(napi_create_int64(env, offset + int64_t(tail - text), &next));
    CHECK(napi_set_element(env, out, 0, handle));
    CHECK(napi_set_element(env, out, 1, next));
    return out;
}

napi_value db_exec(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1];
    msql_db* db = open_db_of(env, self_of<Db>(env, info, &argc, argv));
    if (!db) return nullptr;
    bool ok = argc == 1;
    const std::string sql = ok ? utf8_of(env, argv[0], ok) : std::string();
    if (!ok) {
        napi_throw_type_error(env, nullptr, "exec(sql)");
        return nullptr;
    }
    if (msql_exec(db, sql.c_str()) != MSQL_OK) return throw_sql(env, msql_errmsg(db), msql_sqlstate(db), msql_error_position(db), msql_errdetail(db));
    return nullptr;
}

napi_value db_status(napi_env env, napi_callback_info info)
{
    size_t argc = 0;
    Db* d = self_of<Db>(env, info, &argc, nullptr);
    if (!d) return nullptr;
    const char c = d->db ? msql_transaction_status(d->db) : 'I';
    napi_value v;
    CHECK(napi_create_string_utf8(env, &c, 1, &v));
    return v;
}

napi_value db_checkpoint(napi_env env, napi_callback_info info)
{
    size_t argc = 0;
    msql_db* db = open_db_of(env, self_of<Db>(env, info, &argc, nullptr));
    if (!db) return nullptr;
    if (msql_checkpoint(db) != MSQL_OK) return throw_sql(env, msql_errmsg(db), msql_sqlstate(db), msql_error_position(db), msql_errdetail(db));
    return nullptr;
}

napi_value db_close(napi_env env, napi_callback_info info)
{
    size_t argc = 0;
    Db* d = self_of<Db>(env, info, &argc, nullptr);
    if (d && d->db) {
        msql_db* db = d->db;
        const int rc = msql_close(db);
        // Refused inside a COPY stream's call: the handle stays (review Q-R29:
        // it was dropped, never closed, the error 58030).
        if (rc == MSQL_MISUSE) return throw_sql(env, msql_errmsg(db), msql_sqlstate(db), 0, msql_errdetail(db));
        d->db = nullptr;
        if (rc != MSQL_OK) return throw_sql(env, "the database could not be written to its file", "58030", 0);
    }
    return nullptr;
}

napi_value open_db(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1];
    CHECK(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
    std::string path;
    bool has_path = false;
    if (argc >= 1) {
        napi_valuetype t;
        CHECK(napi_typeof(env, argv[0], &t));
        if (t == napi_string) {
            bool ok;
            path = utf8_of(env, argv[0], ok);
            if (!ok) return nullptr;
            has_path = true;
        }
    }
    msql_db* db = nullptr;
    if (msql_open(has_path ? path.c_str() : nullptr, &db) != MSQL_OK) {
        const std::string m = msql_errmsg(db), s = msql_sqlstate(db);
        msql_close(db);
        return throw_sql(env, m.c_str(), s.c_str(), 0);
    }
    auto* d = new Db{db};
    return make_method_object(env, d, db_finalize,
                              {{"prepare", nullptr, db_prepare, nullptr, nullptr, nullptr, napi_default, nullptr},
                               {"exec", nullptr, db_exec, nullptr, nullptr, nullptr, napi_default, nullptr},
                               {"status", nullptr, db_status, nullptr, nullptr, nullptr, napi_default, nullptr},
                               {"checkpoint", nullptr, db_checkpoint, nullptr, nullptr, nullptr, napi_default, nullptr},
                               {"close", nullptr, db_close, nullptr, nullptr, nullptr, napi_default, nullptr}});
}

napi_value version(napi_env env, napi_callback_info)
{
    napi_value v;
    CHECK(napi_create_string_utf8(env, msql_version(), NAPI_AUTO_LENGTH, &v));
    return v;
}

napi_value init(napi_env env, napi_value exports)
{
    napi_property_descriptor props[] = {
        {"open", nullptr, open_db, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"version", nullptr, version, nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    CHECK(napi_define_properties(env, exports, 2, props));
    return exports;
}

}

NAPI_MODULE(memoria_sql, init)
