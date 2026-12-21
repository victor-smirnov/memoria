/* Copyright 2026 Ralph Montague
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* The SQL engine's C API (docs/sql-capi-design.md, F1): libmsql.so. SQLite's
 * shape, PostgreSQL's values: a column's type is its PostgreSQL type OID, its
 * text the type's output function's.
 *
 * Errors belong to the handle the call was on (a prepare's to the database, a
 * bind's or a step's to the statement). A database and its statements are used
 * by one thread at a time. A statement keeps its database's engine alive: it
 * may outlive msql_close. A column's text and blob live until the statement's
 * next step, reset or finalize. Out of memory terminates the process, as
 * everywhere in Memoria (docs/error-model.md, rule 2): no call returns it. */

// kb-anchor-file: sql.capi.header

#ifndef MEMORIA_SQL_CAPI_H
#define MEMORIA_SQL_CAPI_H

#include <stddef.h>
#include <stdint.h>

#if defined(MSQL_BUILDING)
#define MSQL_API __attribute__((visibility("default")))
#else
#define MSQL_API
#endif

#ifdef __cplusplus
#define MSQL_NOEXCEPT noexcept
extern "C" {
#else
#define MSQL_NOEXCEPT
#endif

typedef struct msql_db msql_db;
typedef struct msql_stmt msql_stmt;

enum {
    MSQL_OK = 0,
    MSQL_ERROR = 1,    /* an SQL error: msql_errmsg, msql_sqlstate */
    MSQL_MISUSE = 21,  /* a NULL handle, a call out of order */
    MSQL_RANGE = 25,   /* a parameter's index out of range */
    MSQL_ROW = 100,    /* msql_step: a row is there */
    MSQL_DONE = 101    /* msql_step: no more rows (again until msql_reset) */
};

/* The library's version ("0.1.0"). */
MSQL_API const char* msql_version(void) MSQL_NOEXCEPT;

/* A database: in memory (path NULL or ""), or in a file, read when it is there
 * and made when it is not. *db is set even on an error (its message is there):
 * close it. */
MSQL_API int msql_open(const char* path, msql_db** db) MSQL_NOEXCEPT;

/* A file database is written (a transaction open is rolled back first), then
 * the handle released; the engine lives on while its statements do. An error
 * of the write is returned (MSQL_ERROR), the handle released all the same.
 * MSQL_MISUSE inside a COPY stream's call: refused, the handle kept (below). */
MSQL_API int msql_close(msql_db* db) MSQL_NOEXCEPT;

/* Every statement of the script, in order, their results dropped; stops at
 * the first error. */
MSQL_API int msql_exec(msql_db* db, const char* sql) MSQL_NOEXCEPT;

/* The first statement of sql[0, len): *st, and *tail past it (NULL allowed).
 * Nothing but blanks and comments: *st NULL, MSQL_OK. An error's position is in
 * sql. len (size_t)-1: up to the terminating NUL. */
MSQL_API int msql_prepare(msql_db* db, const char* sql, size_t len, msql_stmt** st, const char** tail) MSQL_NOEXCEPT;

/* msql_prepare with its parameters' types: PostgreSQL type OIDs, $1 first
 * (a protocol's Parse). 0, or a type the engine does not have: inferred from
 * the statement. A value bound is cast to its parameter's type. */
MSQL_API int msql_prepare_typed(msql_db* db, const char* sql, size_t len, int ntypes, const uint32_t* types, msql_stmt** st,
                                const char** tail) MSQL_NOEXCEPT;

/* The database to its file (outside a transaction). */
MSQL_API int msql_checkpoint(msql_db* db) MSQL_NOEXCEPT;

/* PostgreSQL's: 'I' idle, 'T' in a transaction, 'E' in a failed one. */
MSQL_API char msql_transaction_status(const msql_db* db) MSQL_NOEXCEPT;

/* The last error of the handle: message, SQLSTATE ("" when none), position
 * (1-based, in characters of the prepared text; 0: none), detail (PostgreSQL's
 * DETAIL field, "" when none). */
MSQL_API const char* msql_errmsg(const msql_db* db) MSQL_NOEXCEPT;
MSQL_API const char* msql_sqlstate(const msql_db* db) MSQL_NOEXCEPT;
MSQL_API int msql_error_position(const msql_db* db) MSQL_NOEXCEPT;
MSQL_API const char* msql_stmt_errmsg(const msql_stmt* st) MSQL_NOEXCEPT;
MSQL_API const char* msql_stmt_sqlstate(const msql_stmt* st) MSQL_NOEXCEPT;
MSQL_API int msql_stmt_error_position(const msql_stmt* st) MSQL_NOEXCEPT;
MSQL_API const char* msql_errdetail(const msql_db* db) MSQL_NOEXCEPT;
MSQL_API const char* msql_stmt_errdetail(const msql_stmt* st) MSQL_NOEXCEPT;
/* A field of the last error, by PostgreSQL's ErrorResponse letter (libpq's
 * PQresultErrorField): 'C' SQLSTATE, 'M' message, 'D' detail, 'H' hint,
 * 'W' context, 's' schema, 't' table, 'c' column, 'd' data type, 'n'
 * constraint name (F14); "" when none. */
MSQL_API const char* msql_errfield(const msql_db* db, char field) MSQL_NOEXCEPT;
MSQL_API const char* msql_stmt_errfield(const msql_stmt* st, char field) MSQL_NOEXCEPT;

/* Parameters, 1-based ($1.. or ?). A value is cast to the type the statement
 * infers for the parameter; text goes through that type's input function.
 * Strings and blobs are copied. A parameter not bound is NULL, and so is a
 * text whose s is NULL (SQLite's); a blob's p may be NULL only with len 0
 * (MSQL_MISUSE otherwise). Text of invalid UTF-8: MSQL_ERROR, 22021. */
MSQL_API int msql_param_count(const msql_stmt* st) MSQL_NOEXCEPT;
MSQL_API uint32_t msql_param_type(const msql_stmt* st, int i) MSQL_NOEXCEPT;
MSQL_API int msql_bind_null(msql_stmt* st, int i) MSQL_NOEXCEPT;
MSQL_API int msql_bind_int64(msql_stmt* st, int i, int64_t v) MSQL_NOEXCEPT;
MSQL_API int msql_bind_double(msql_stmt* st, int i, double v) MSQL_NOEXCEPT;
MSQL_API int msql_bind_bool(msql_stmt* st, int i, int v) MSQL_NOEXCEPT;
MSQL_API int msql_bind_text(msql_stmt* st, int i, const char* s, size_t len) MSQL_NOEXCEPT;
MSQL_API int msql_bind_blob(msql_stmt* st, int i, const void* p, size_t len) MSQL_NOEXCEPT;
MSQL_API int msql_clear_bindings(msql_stmt* st) MSQL_NOEXCEPT;

/* MSQL_ROW, MSQL_DONE or MSQL_ERROR. A statement that returns no rows runs at
 * its first step. */
MSQL_API int msql_step(msql_stmt* st) MSQL_NOEXCEPT;
/* Back to before the first step; the bindings stay. */
MSQL_API int msql_reset(msql_stmt* st) MSQL_NOEXCEPT;
MSQL_API int msql_finalize(msql_stmt* st) MSQL_NOEXCEPT;

/* Columns, 0-based: known after prepare for a query, after the first step for
 * a DML statement's RETURNING. An index out of range: NULL, 0. */
MSQL_API int msql_column_count(const msql_stmt* st) MSQL_NOEXCEPT;
MSQL_API const char* msql_column_name(const msql_stmt* st, int i) MSQL_NOEXCEPT;
MSQL_API uint32_t msql_column_type(const msql_stmt* st, int i) MSQL_NOEXCEPT;

/* The current row's values. */
MSQL_API int msql_column_null(const msql_stmt* st, int i) MSQL_NOEXCEPT;
/* PostgreSQL's text of the value, NUL-terminated (NULL for NULL); *len its
 * bytes (len may be NULL). */
MSQL_API const char* msql_column_text(msql_stmt* st, int i, size_t* len) MSQL_NOEXCEPT;
/* bytea's bytes; another type's text. */
MSQL_API const void* msql_column_blob(msql_stmt* st, int i, size_t* len) MSQL_NOEXCEPT;
/* Integers, oid, bool (0, 1); others 0. */
MSQL_API int64_t msql_column_int64(const msql_stmt* st, int i) MSQL_NOEXCEPT;
/* Floats, integers, numeric; others 0. */
MSQL_API double msql_column_double(const msql_stmt* st, int i) MSQL_NOEXCEPT;
/* bool; integers: not 0. */
MSQL_API int msql_column_bool(const msql_stmt* st, int i) MSQL_NOEXCEPT;

/* The last run's rows changed (DML), PostgreSQL's command tag ("SELECT 3",
 * "INSERT 0 1", "CREATE TABLE"), and notices: field 'S' severity, 'C'
 * SQLSTATE, 'M' message, 'D' detail, 'W' context (empty: none). */
MSQL_API int64_t msql_changes(const msql_stmt* st) MSQL_NOEXCEPT;
MSQL_API const char* msql_tag(const msql_stmt* st) MSQL_NOEXCEPT;
MSQL_API int msql_notice_count(const msql_stmt* st) MSQL_NOEXCEPT;
MSQL_API const char* msql_notice(const msql_stmt* st, int i, char field) MSQL_NOEXCEPT;

/* COPY ... FROM STDIN | TO STDOUT (docs/sql-copy-design.md).
 *
 * msql_copy_direction: 0 another statement (a COPY of a server file too), 1
 * FROM STDIN, 2 TO STDOUT; msql_copy_binary: 1 for FORMAT binary. Known after
 * msql_prepare.
 *
 * msql_copy_streams, before the statement's first msql_step: its data's
 * source and sink, called during msql_step with `ctx`.
 * - `in` gives the next chunk in *data and *len (valid until its next call; a
 *   chunk need not end at a line's end) and returns MSQL_ROW, or returns
 *   MSQL_DONE at the end.
 * - `out` takes a chunk and returns MSQL_OK.
 * - Either returns MSQL_ERROR to end the statement, with *error a message
 *   (NULL: none; copied): 57014 "COPY from stdin failed: <message>" (a
 *   client's CopyFail), "COPY to stdout failed: <message>".
 * Without them such a COPY fails with 0A000. They stay for msql_reset's runs.
 *
 * Inside a stream's call the connection is busy: msql_exec, msql_prepare,
 * msql_step, msql_reset, msql_checkpoint and msql_copy_streams are
 * MSQL_ERROR with 55000 "another command is already in progress";
 * msql_finalize and msql_close are MSQL_MISUSE with that error on the handle,
 * which is not released (call them again after the step). */
typedef int (*msql_copy_in_fn)(void* ctx, const char** data, size_t* len, const char** error);
typedef int (*msql_copy_out_fn)(void* ctx, const char* data, size_t len, const char** error);
MSQL_API int msql_copy_direction(const msql_stmt* st) MSQL_NOEXCEPT;
MSQL_API int msql_copy_binary(const msql_stmt* st) MSQL_NOEXCEPT;
MSQL_API int msql_copy_streams(msql_stmt* st, msql_copy_in_fn in, msql_copy_out_fn out, void* ctx) MSQL_NOEXCEPT;

#ifdef __cplusplus
}
#endif

#endif
