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

// memoria_sql._native: the C API for Python (docs/sql-capi-design.md, F2).
// The DB-API module (memoria_sql/__init__.py) is Python over it; this part
// binds parameters and makes rows' values, the per-value work.

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <memoria/sql/capi.h>

#include <cstdlib>
#include <string>
#include <vector>

namespace {

// Set by the Python module: an error's exception (message, sqlstate,
// position) -> instance; a value of a type converted in Python (oid, text) ->
// object; a parameter of a type bound in Python (object) -> str or bytes.
PyObject* error_factory = nullptr;
PyObject* converter = nullptr;
PyObject* adapter = nullptr;
PyObject* decimal_type = nullptr;

PyObject* raise(const char* message, const char* sqlstate, int position, const char* detail = "")
{
    if (!error_factory) {
        PyErr_SetString(PyExc_RuntimeError, message);
        return nullptr;
    }
    PyObject* e = PyObject_CallFunction(error_factory, "ssis", message, sqlstate, position, detail);
    if (!e) return nullptr;
    PyErr_SetObject(reinterpret_cast<PyObject*>(Py_TYPE(e)), e);
    Py_DECREF(e);
    return nullptr;
}

struct Db {
    PyObject_HEAD
    msql_db* db;
};

// A COPY's source and sink (msql_copy_streams): Python callables, called
// with the GIL; the chunk read is kept until the next read; an exception they
// raise is kept and becomes the 57014 error's __cause__.
struct CopyState {
    PyObject* reader{};
    PyObject* writer{};
    PyObject* chunk{};
    PyObject* raised{};
    std::string message;
    ~CopyState()
    {
        Py_XDECREF(reader);
        Py_XDECREF(writer);
        Py_XDECREF(chunk);
        Py_XDECREF(raised);
    }
    // The exception set now kept; its text for the error.
    const char* keep_raised()
    {
        Py_XDECREF(raised);
        raised = PyErr_GetRaisedException();
        PyObject* t = raised ? PyObject_Str(raised) : nullptr;
        const char* u = t ? PyUnicode_AsUTF8(t) : nullptr;
        message = u ? u : "an exception";
        Py_XDECREF(t);
        PyErr_Clear();
        return message.c_str();
    }
};

struct Stmt {
    PyObject_HEAD
    msql_stmt* st;
    CopyState* copy;
};

// Their fields are set by PyInit__native.
PyTypeObject DbType{PyVarObject_HEAD_INIT(nullptr, 0)};
PyTypeObject StmtType{PyVarObject_HEAD_INIT(nullptr, 0)};

msql_db* db_of(Db* self)
{
    if (!self->db) {
        raise("the connection is closed", "08003", 0);
        return nullptr;
    }
    return self->db;
}

msql_stmt* stmt_of(Stmt* self)
{
    if (!self->st) {
        raise("the statement is closed", "55000", 0);
        return nullptr;
    }
    return self->st;
}

PyObject* db_error(msql_db* db)
{
    return raise(msql_errmsg(db), msql_sqlstate(db), msql_error_position(db), msql_errdetail(db));
}

PyObject* stmt_error(msql_stmt* st)
{
    return raise(msql_stmt_errmsg(st), msql_stmt_sqlstate(st), msql_stmt_error_position(st), msql_stmt_errdetail(st));
}

// The statement's error, caused by its COPY stream's exception (if one).
PyObject* stmt_error_of(Stmt* self)
{
    stmt_error(self->st);
    if (self->copy && self->copy->raised) {
        PyObject* e = PyErr_GetRaisedException();
        if (e) {
            PyException_SetCause(e, self->copy->raised);   // steals it
            self->copy->raised = nullptr;
            PyErr_SetRaisedException(e);
        }
    }
    return nullptr;
}

// ---- Db

void db_dealloc(Db* self)
{
    if (self->db) msql_close(self->db);
    Py_TYPE(self)->tp_free(reinterpret_cast<PyObject*>(self));
}

// prepare(sql: bytes, offset: int, types: sequence of OIDs = ()) -> (Stmt | None, next offset)
PyObject* db_prepare(Db* self, PyObject* args)
{
    Py_buffer buf;
    Py_ssize_t offset;
    PyObject* type_seq = nullptr;
    if (!PyArg_ParseTuple(args, "y*n|O", &buf, &offset, &type_seq)) return nullptr;
    std::vector<uint32_t> types;
    if (type_seq) {
        PyObject* seq = PySequence_Fast(type_seq, "types must be a sequence");
        if (!seq) {
            PyBuffer_Release(&buf);
            return nullptr;
        }
        for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(seq); i++) {
            types.push_back(uint32_t(PyLong_AsUnsignedLong(PySequence_Fast_GET_ITEM(seq, i))));
        }
        Py_DECREF(seq);
        if (PyErr_Occurred()) {
            PyBuffer_Release(&buf);
            return nullptr;
        }
    }
    msql_db* db = db_of(self);
    if (!db || offset < 0 || offset > buf.len) {
        PyBuffer_Release(&buf);
        if (db) PyErr_SetString(PyExc_ValueError, "offset out of range");
        return nullptr;
    }
    const char* text = static_cast<const char*>(buf.buf) + offset;
    msql_stmt* st = nullptr;
    const char* tail = nullptr;
    int rc;
    Py_BEGIN_ALLOW_THREADS
    rc = msql_prepare_typed(db, text, size_t(buf.len - offset), int(types.size()), types.data(), &st, &tail);
    Py_END_ALLOW_THREADS
    const Py_ssize_t next = offset + Py_ssize_t(tail - text);
    PyBuffer_Release(&buf);
    if (rc != MSQL_OK) return db_error(db);
    if (!st) return Py_BuildValue("(On)", Py_None, next);
    auto* s = PyObject_New(Stmt, &StmtType);
    if (!s) {
        msql_finalize(st);
        return nullptr;
    }
    s->st = st;
    s->copy = nullptr;
    PyObject* r = Py_BuildValue("(Nn)", reinterpret_cast<PyObject*>(s), next);
    return r;
}

PyObject* db_exec(Db* self, PyObject* args)
{
    const char* sql;
    if (!PyArg_ParseTuple(args, "s", &sql)) return nullptr;
    msql_db* db = db_of(self);
    if (!db) return nullptr;
    int rc;
    Py_BEGIN_ALLOW_THREADS
    rc = msql_exec(db, sql);
    Py_END_ALLOW_THREADS
    if (rc != MSQL_OK) return db_error(db);
    Py_RETURN_NONE;
}

PyObject* db_status(Db* self, PyObject*)
{
    if (!self->db) return PyUnicode_FromString("I");
    const char c = msql_transaction_status(self->db);
    return PyUnicode_FromStringAndSize(&c, 1);
}

PyObject* db_checkpoint(Db* self, PyObject*)
{
    msql_db* db = db_of(self);
    if (!db) return nullptr;
    if (msql_checkpoint(db) != MSQL_OK) return db_error(db);
    Py_RETURN_NONE;
}

PyObject* db_close(Db* self, PyObject*)
{
    if (self->db) {
        msql_db* db = self->db;
        const int rc = msql_close(db);
        // Refused inside a COPY stream's call: the handle stays (review Q-R29:
        // it was dropped, never closed, and the error said 58030).
        if (rc == MSQL_MISUSE) return db_error(db);
        self->db = nullptr;
        if (rc != MSQL_OK) return raise("the database could not be written to its file", "58030", 0);
    }
    Py_RETURN_NONE;
}

PyMethodDef db_methods[] = {
    {"prepare", reinterpret_cast<PyCFunction>(db_prepare), METH_VARARGS, "the first statement from an offset of the text"},
    {"exec", reinterpret_cast<PyCFunction>(db_exec), METH_VARARGS, "every statement of a script"},
    {"status", reinterpret_cast<PyCFunction>(db_status), METH_NOARGS, "'I', 'T' or 'E'"},
    {"checkpoint", reinterpret_cast<PyCFunction>(db_checkpoint), METH_NOARGS, "the database to its file"},
    {"close", reinterpret_cast<PyCFunction>(db_close), METH_NOARGS, "close the database"},
    {nullptr, nullptr, 0, nullptr},
};

// ---- Stmt

void stmt_dealloc(Stmt* self)
{
    if (self->st) msql_finalize(self->st);
    delete self->copy;
    Py_TYPE(self)->tp_free(reinterpret_cast<PyObject*>(self));
}

int bind_one(msql_stmt* st, int i, PyObject* v)
{
    if (v == Py_None) return msql_bind_null(st, i);
    if (PyBool_Check(v)) return msql_bind_bool(st, i, v == Py_True);
    if (PyLong_Check(v)) {
        int overflow = 0;
        const long long x = PyLong_AsLongLongAndOverflow(v, &overflow);
        if (!overflow) {
            if (x == -1 && PyErr_Occurred()) return -1;
            return msql_bind_int64(st, i, x);
        }
        // Beyond int8: its digits, for numeric.
        PyObject* s = PyObject_Str(v);
        if (!s) return -1;
        Py_ssize_t n;
        const char* p = PyUnicode_AsUTF8AndSize(s, &n);
        const int rc = msql_bind_text(st, i, p, size_t(n));
        Py_DECREF(s);
        return rc;
    }
    if (PyFloat_Check(v)) return msql_bind_double(st, i, PyFloat_AS_DOUBLE(v));
    if (PyUnicode_Check(v)) {
        Py_ssize_t n;
        const char* p = PyUnicode_AsUTF8AndSize(v, &n);
        if (!p) return -1;
        return msql_bind_text(st, i, p, size_t(n));
    }
    if (PyBytes_Check(v)) return msql_bind_blob(st, i, PyBytes_AS_STRING(v), size_t(PyBytes_GET_SIZE(v)));
    if (PyByteArray_Check(v)) return msql_bind_blob(st, i, PyByteArray_AS_STRING(v), size_t(PyByteArray_GET_SIZE(v)));
    if (!adapter) {
        PyErr_Format(PyExc_TypeError, "cannot bind a value of type %s", Py_TYPE(v)->tp_name);
        return -1;
    }
    PyObject* a = PyObject_CallOneArg(adapter, v);
    if (!a) return -1;
    int rc;
    if (a == Py_None) rc = msql_bind_null(st, i);
    else if (PyUnicode_Check(a)) {
        Py_ssize_t n;
        const char* p = PyUnicode_AsUTF8AndSize(a, &n);
        rc = p ? msql_bind_text(st, i, p, size_t(n)) : -1;
    }
    else if (PyBytes_Check(a)) rc = msql_bind_blob(st, i, PyBytes_AS_STRING(a), size_t(PyBytes_GET_SIZE(a)));
    else {
        PyErr_Format(PyExc_TypeError, "the adapter of %s gave %s, not str or bytes", Py_TYPE(v)->tp_name, Py_TYPE(a)->tp_name);
        rc = -1;
    }
    Py_DECREF(a);
    return rc;
}

// bind(params: sequence)
PyObject* stmt_bind(Stmt* self, PyObject* params)
{
    msql_stmt* st = stmt_of(self);
    if (!st) return nullptr;
    PyObject* seq = PySequence_Fast(params, "parameters must be a sequence");
    if (!seq) return nullptr;
    const Py_ssize_t n = PySequence_Fast_GET_SIZE(seq);
    if (msql_reset(st) != MSQL_OK) return stmt_error(st);   // inside its COPY's stream: 55000
    msql_clear_bindings(st);
    if (n != msql_param_count(st)) {
        Py_DECREF(seq);
        return raise("the query has a different number of placeholders than parameters given", "08P01", 0);
    }
    for (Py_ssize_t i = 0; i < n; i++) {
        const int rc = bind_one(st, int(i + 1), PySequence_Fast_GET_ITEM(seq, i));
        if (rc != MSQL_OK) {
            Py_DECREF(seq);
            if (rc == -1) return nullptr;
            return stmt_error(st);
        }
    }
    Py_DECREF(seq);
    Py_RETURN_NONE;
}

PyObject* value_of(msql_stmt* st, int c, uint32_t oid)
{
    if (msql_column_null(st, c)) Py_RETURN_NONE;
    switch (oid) {
        case 16: return PyBool_FromLong(msql_column_bool(st, c));
        case 20: case 21: case 23: case 26: return PyLong_FromLongLong(msql_column_int64(st, c));
        case 700: {
            // real through its text, as psycopg's (0.1, not 0.10000000149011612).
            const char* t = msql_column_text(st, c, nullptr);
            return PyFloat_FromDouble(std::strtod(t, nullptr));
        }
        case 701: return PyFloat_FromDouble(msql_column_double(st, c));
        case 17: {
            size_t n;
            const void* p = msql_column_blob(st, c, &n);
            return PyBytes_FromStringAndSize(static_cast<const char*>(p), Py_ssize_t(n));
        }
        default: break;
    }
    size_t n;
    const char* p = msql_column_text(st, c, &n);
    PyObject* s = PyUnicode_DecodeUTF8(p, Py_ssize_t(n), "replace");
    if (!s) return nullptr;
    switch (oid) {
        case 25: case 1043: case 1042: case 19: case 705: return s;
        case 1700:
            if (decimal_type) {
                PyObject* d = PyObject_CallOneArg(decimal_type, s);
                Py_DECREF(s);
                return d;
            }
            return s;
        default: break;
    }
    if (!converter) return s;
    PyObject* r = PyObject_CallFunction(converter, "IO", oid, s);
    Py_DECREF(s);
    return r;
}

// run() -> list of row tuples: the statement run to its end.
PyObject* stmt_run(Stmt* self, PyObject*)
{
    msql_stmt* st = stmt_of(self);
    if (!st) return nullptr;
    PyObject* rows = PyList_New(0);
    if (!rows) return nullptr;
    std::vector<uint32_t> oids;
    while (true) {
        int rc;
        Py_BEGIN_ALLOW_THREADS
        rc = msql_step(st);
        Py_END_ALLOW_THREADS
        if (rc == MSQL_DONE) break;
        if (rc != MSQL_ROW) {
            Py_DECREF(rows);
            return stmt_error_of(self);
        }
        const int n = msql_column_count(st);
        if (oids.empty()) {
            for (int c = 0; c < n; c++) oids.push_back(msql_column_type(st, c));
        }
        PyObject* row = PyTuple_New(n);
        if (!row) {
            Py_DECREF(rows);
            return nullptr;
        }
        for (int c = 0; c < n; c++) {
            PyObject* v = value_of(st, c, oids[size_t(c)]);
            if (!v) {
                Py_DECREF(row);
                Py_DECREF(rows);
                return nullptr;
            }
            PyTuple_SET_ITEM(row, c, v);
        }
        const int added = PyList_Append(rows, row);
        Py_DECREF(row);
        if (added < 0) {
            Py_DECREF(rows);
            return nullptr;
        }
    }
    return rows;
}

// columns() -> [(name, oid)]
PyObject* stmt_columns(Stmt* self, PyObject*)
{
    msql_stmt* st = stmt_of(self);
    if (!st) return nullptr;
    const int n = msql_column_count(st);
    PyObject* r = PyList_New(n);
    if (!r) return nullptr;
    for (int c = 0; c < n; c++) {
        PyObject* t = Py_BuildValue("(sI)", msql_column_name(st, c), msql_column_type(st, c));
        if (!t) {
            Py_DECREF(r);
            return nullptr;
        }
        PyList_SET_ITEM(r, c, t);
    }
    return r;
}

PyObject* stmt_param_count(Stmt* self, PyObject*)
{
    msql_stmt* st = stmt_of(self);
    if (!st) return nullptr;
    return PyLong_FromLong(msql_param_count(st));
}

PyObject* stmt_changes(Stmt* self, PyObject*)
{
    msql_stmt* st = stmt_of(self);
    if (!st) return nullptr;
    return PyLong_FromLongLong(msql_changes(st));
}

PyObject* stmt_tag(Stmt* self, PyObject*)
{
    msql_stmt* st = stmt_of(self);
    if (!st) return nullptr;
    return PyUnicode_FromString(msql_tag(st));
}

// notices() -> [(severity, sqlstate, message, detail)]
PyObject* stmt_notices(Stmt* self, PyObject*)
{
    msql_stmt* st = stmt_of(self);
    if (!st) return nullptr;
    const int n = msql_notice_count(st);
    PyObject* r = PyList_New(n);
    if (!r) return nullptr;
    for (int i = 0; i < n; i++) {
        PyObject* t = Py_BuildValue("(ssss)", msql_notice(st, i, 'S'), msql_notice(st, i, 'C'), msql_notice(st, i, 'M'),
                                    msql_notice(st, i, 'D'));
        if (!t) {
            Py_DECREF(r);
            return nullptr;
        }
        PyList_SET_ITEM(r, i, t);
    }
    return r;
}

int copy_read(void* ctx, const char** data, size_t* len, const char** error)
{
    auto& c = *static_cast<CopyState*>(ctx);
    PyGILState_STATE g = PyGILState_Ensure();
    Py_CLEAR(c.chunk);
    int rc = MSQL_DONE;
    PyObject* r = PyObject_CallNoArgs(c.reader);
    if (!r) {
        *error = c.keep_raised();
        rc = MSQL_ERROR;
    }
    else if (r == Py_None || (PyBytes_Check(r) && PyBytes_GET_SIZE(r) == 0)) {
        Py_DECREF(r);
    }
    else if (!PyBytes_Check(r)) {
        PyErr_Format(PyExc_TypeError, "a COPY source gives bytes, not %.200s", Py_TYPE(r)->tp_name);
        Py_DECREF(r);
        *error = c.keep_raised();
        rc = MSQL_ERROR;
    }
    else {
        c.chunk = r;
        *data = PyBytes_AS_STRING(r);
        *len = size_t(PyBytes_GET_SIZE(r));
        rc = MSQL_ROW;
    }
    PyGILState_Release(g);
    return rc;
}

int copy_write(void* ctx, const char* data, size_t len, const char** error)
{
    auto& c = *static_cast<CopyState*>(ctx);
    PyGILState_STATE g = PyGILState_Ensure();
    int rc = MSQL_OK;
    PyObject* b = PyBytes_FromStringAndSize(data, Py_ssize_t(len));
    PyObject* r = b ? PyObject_CallOneArg(c.writer, b) : nullptr;
    Py_XDECREF(b);
    if (!r) {
        *error = c.keep_raised();
        rc = MSQL_ERROR;
    }
    Py_XDECREF(r);
    PyGILState_Release(g);
    return rc;
}

// copy_streams(reader, writer): a COPY's source (a callable giving bytes, b''
// or None at the end) and sink (a callable taking bytes); either may be None.
PyObject* stmt_copy_streams(Stmt* self, PyObject* args)
{
    msql_stmt* st = stmt_of(self);
    if (!st) return nullptr;
    PyObject* reader = nullptr;
    PyObject* writer = nullptr;
    if (!PyArg_ParseTuple(args, "OO", &reader, &writer)) return nullptr;
    auto* c = new CopyState;
    if (reader != Py_None) c->reader = Py_NewRef(reader);
    if (writer != Py_None) c->writer = Py_NewRef(writer);
    // Refused inside the statement's own stream (55000): the state in use stays
    // (review Q-R29: it was freed under the running callback).
    if (msql_copy_streams(st, c->reader ? &copy_read : nullptr, c->writer ? &copy_write : nullptr, c) != MSQL_OK) {
        delete c;
        return stmt_error(st);
    }
    delete self->copy;
    self->copy = c;
    Py_RETURN_NONE;
}

// copy_direction() -> 0 none, 1 FROM STDIN, 2 TO STDOUT; copy_binary() -> bool
PyObject* stmt_copy_direction(Stmt* self, PyObject*)
{
    msql_stmt* st = stmt_of(self);
    if (!st) return nullptr;
    return PyLong_FromLong(msql_copy_direction(st));
}

PyObject* stmt_copy_binary(Stmt* self, PyObject*)
{
    msql_stmt* st = stmt_of(self);
    if (!st) return nullptr;
    return PyBool_FromLong(msql_copy_binary(st));
}

PyObject* stmt_close(Stmt* self, PyObject*)
{
    if (self->st) {
        // Refused inside its COPY's stream (55000): the statement and its
        // streams' state stay (review Q-R29: the state was freed under the
        // running callback, a crash).
        if (msql_finalize(self->st) != MSQL_OK) return stmt_error(self->st);
        self->st = nullptr;
    }
    delete self->copy;
    self->copy = nullptr;
    Py_RETURN_NONE;
}

PyMethodDef stmt_methods[] = {
    {"bind", reinterpret_cast<PyCFunction>(stmt_bind), METH_O, "bind the parameters (a sequence)"},
    {"run", reinterpret_cast<PyCFunction>(stmt_run), METH_NOARGS, "run to the end: the rows"},
    {"columns", reinterpret_cast<PyCFunction>(stmt_columns), METH_NOARGS, "[(name, type oid)]"},
    {"param_count", reinterpret_cast<PyCFunction>(stmt_param_count), METH_NOARGS, "the parameters"},
    {"changes", reinterpret_cast<PyCFunction>(stmt_changes), METH_NOARGS, "the rows a DML statement changed"},
    {"tag", reinterpret_cast<PyCFunction>(stmt_tag), METH_NOARGS, "the command tag"},
    {"notices", reinterpret_cast<PyCFunction>(stmt_notices), METH_NOARGS, "[(severity, sqlstate, message, detail)]"},
    {"copy_streams", reinterpret_cast<PyCFunction>(stmt_copy_streams), METH_VARARGS, "a COPY's source and sink"},
    {"copy_direction", reinterpret_cast<PyCFunction>(stmt_copy_direction), METH_NOARGS, "0, 1 FROM STDIN, 2 TO STDOUT"},
    {"copy_binary", reinterpret_cast<PyCFunction>(stmt_copy_binary), METH_NOARGS, "FORMAT binary"},
    {"close", reinterpret_cast<PyCFunction>(stmt_close), METH_NOARGS, "finalize"},
    {nullptr, nullptr, 0, nullptr},
};

// ---- the module

PyObject* open_db(PyObject*, PyObject* args)
{
    const char* path = nullptr;
    if (!PyArg_ParseTuple(args, "z", &path)) return nullptr;
    msql_db* db = nullptr;
    int rc;
    Py_BEGIN_ALLOW_THREADS
    rc = msql_open(path, &db);
    Py_END_ALLOW_THREADS
    if (rc != MSQL_OK) {
        PyObject* r = db_error(db);
        msql_close(db);
        return r;
    }
    auto* d = PyObject_New(Db, &DbType);
    if (!d) {
        msql_close(db);
        return nullptr;
    }
    d->db = db;
    return reinterpret_cast<PyObject*>(d);
}

PyObject* set_hooks(PyObject*, PyObject* args)
{
    PyObject *e, *c, *a, *d;
    if (!PyArg_ParseTuple(args, "OOOO", &e, &c, &a, &d)) return nullptr;
    for (PyObject** slot: {&error_factory, &converter, &adapter, &decimal_type}) Py_XDECREF(*slot);
    Py_INCREF(e);
    Py_INCREF(c);
    Py_INCREF(a);
    Py_INCREF(d);
    error_factory = e;
    converter = c;
    adapter = a;
    decimal_type = d;
    Py_RETURN_NONE;
}

PyObject* version(PyObject*, PyObject*)
{
    return PyUnicode_FromString(msql_version());
}

PyMethodDef module_methods[] = {
    {"open", open_db, METH_VARARGS, "open(path or None) -> Db"},
    {"set_hooks", set_hooks, METH_VARARGS, "set_hooks(error_factory, converter, adapter, Decimal)"},
    {"version", version, METH_NOARGS, "the library's version"},
    {nullptr, nullptr, 0, nullptr},
};

PyModuleDef module_def = {
    PyModuleDef_HEAD_INIT, "memoria_sql._native", "The Memoria SQL engine's C API (libmsql).", -1, module_methods,
    nullptr, nullptr, nullptr, nullptr,
};

}

PyMODINIT_FUNC PyInit__native(void)
{
    DbType.tp_name = "memoria_sql._native.Db";
    DbType.tp_basicsize = sizeof(Db);
    DbType.tp_dealloc = reinterpret_cast<destructor>(db_dealloc);
    DbType.tp_flags = Py_TPFLAGS_DEFAULT;
    DbType.tp_doc = "an embedded database";
    DbType.tp_methods = db_methods;
    StmtType.tp_name = "memoria_sql._native.Stmt";
    StmtType.tp_basicsize = sizeof(Stmt);
    StmtType.tp_dealloc = reinterpret_cast<destructor>(stmt_dealloc);
    StmtType.tp_flags = Py_TPFLAGS_DEFAULT;
    StmtType.tp_doc = "a prepared statement";
    StmtType.tp_methods = stmt_methods;
    if (PyType_Ready(&DbType) < 0 || PyType_Ready(&StmtType) < 0) return nullptr;
    return PyModule_Create(&module_def);
}
