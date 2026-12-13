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

package org.memoria.sql;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_DOUBLE;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;

import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemoryLayout;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.sql.SQLException;
import java.util.ArrayList;
import java.util.List;

/**
 * libmsql's C API (include/memoria/sql/capi.h) through the Foreign Function and
 * Memory API (docs/sql-capi-design.md, F4). The library: the system property
 * {@code memoria.sql.lib}, the environment's {@code MEMORIA_SQL_LIB}, the
 * jar's directory, or {@code java.library.path}.
 */
final class Native {
    static final int OK = 0;
    static final int ROW = 100;
    static final int DONE = 101;

    private static final Linker LINKER = Linker.nativeLinker();
    private static final SymbolLookup LIB = lookup();

    private Native() {}

    private static SymbolLookup lookup() {
        String p = System.getProperty("memoria.sql.lib");
        if (p == null) p = System.getenv("MEMORIA_SQL_LIB");
        if (p == null) {
            try {
                Path at = Path.of(Native.class.getProtectionDomain().getCodeSource().getLocation().toURI());
                Path lib = (Files.isDirectory(at) ? at : at.getParent()).resolve(System.mapLibraryName("msql"));
                if (Files.exists(lib)) p = lib.toString();
            } catch (Exception e) {
                // no code source: java.library.path
            }
        }
        if (p != null) return SymbolLookup.libraryLookup(Path.of(p), Arena.global());
        System.loadLibrary("msql");
        return SymbolLookup.loaderLookup();
    }

    private static MethodHandle fn(String name, MemoryLayout ret, MemoryLayout... args) {
        FunctionDescriptor d = ret == null ? FunctionDescriptor.ofVoid(args) : FunctionDescriptor.of(ret, args);
        return LINKER.downcallHandle(LIB.find(name).orElseThrow(() -> new UnsatisfiedLinkError(name + " is not in libmsql")), d);
    }

    private static final MethodHandle VERSION = fn("msql_version", ADDRESS);
    private static final MethodHandle OPEN = fn("msql_open", JAVA_INT, ADDRESS, ADDRESS);
    private static final MethodHandle CLOSE = fn("msql_close", JAVA_INT, ADDRESS);
    private static final int MISUSE = 21;
    private static final MethodHandle EXEC = fn("msql_exec", JAVA_INT, ADDRESS, ADDRESS);
    private static final MethodHandle PREPARE = fn("msql_prepare", JAVA_INT, ADDRESS, ADDRESS, JAVA_LONG, ADDRESS, ADDRESS);
    private static final MethodHandle CHECKPOINT = fn("msql_checkpoint", JAVA_INT, ADDRESS);
    private static final MethodHandle STATUS = fn("msql_transaction_status", JAVA_BYTE, ADDRESS);
    private static final MethodHandle ERRMSG = fn("msql_errmsg", ADDRESS, ADDRESS);
    private static final MethodHandle SQLSTATE = fn("msql_sqlstate", ADDRESS, ADDRESS);
    private static final MethodHandle ERRPOS = fn("msql_error_position", JAVA_INT, ADDRESS);
    private static final MethodHandle ERRDETAIL = fn("msql_errdetail", ADDRESS, ADDRESS);
    private static final MethodHandle S_ERRMSG = fn("msql_stmt_errmsg", ADDRESS, ADDRESS);
    private static final MethodHandle S_SQLSTATE = fn("msql_stmt_sqlstate", ADDRESS, ADDRESS);
    private static final MethodHandle S_ERRPOS = fn("msql_stmt_error_position", JAVA_INT, ADDRESS);
    private static final MethodHandle S_ERRDETAIL = fn("msql_stmt_errdetail", ADDRESS, ADDRESS);
    private static final MethodHandle PARAM_COUNT = fn("msql_param_count", JAVA_INT, ADDRESS);
    private static final MethodHandle BIND_NULL = fn("msql_bind_null", JAVA_INT, ADDRESS, JAVA_INT);
    private static final MethodHandle BIND_INT64 = fn("msql_bind_int64", JAVA_INT, ADDRESS, JAVA_INT, JAVA_LONG);
    private static final MethodHandle BIND_DOUBLE = fn("msql_bind_double", JAVA_INT, ADDRESS, JAVA_INT, JAVA_DOUBLE);
    private static final MethodHandle BIND_BOOL = fn("msql_bind_bool", JAVA_INT, ADDRESS, JAVA_INT, JAVA_INT);
    private static final MethodHandle BIND_TEXT = fn("msql_bind_text", JAVA_INT, ADDRESS, JAVA_INT, ADDRESS, JAVA_LONG);
    private static final MethodHandle BIND_BLOB = fn("msql_bind_blob", JAVA_INT, ADDRESS, JAVA_INT, ADDRESS, JAVA_LONG);
    private static final MethodHandle CLEAR = fn("msql_clear_bindings", JAVA_INT, ADDRESS);
    private static final MethodHandle STEP = fn("msql_step", JAVA_INT, ADDRESS);
    private static final MethodHandle RESET = fn("msql_reset", JAVA_INT, ADDRESS);
    private static final MethodHandle FINALIZE = fn("msql_finalize", JAVA_INT, ADDRESS);
    private static final MethodHandle COLUMN_COUNT = fn("msql_column_count", JAVA_INT, ADDRESS);
    private static final MethodHandle COLUMN_NAME = fn("msql_column_name", ADDRESS, ADDRESS, JAVA_INT);
    private static final MethodHandle COLUMN_TYPE = fn("msql_column_type", JAVA_INT, ADDRESS, JAVA_INT);
    private static final MethodHandle COLUMN_NULL = fn("msql_column_null", JAVA_INT, ADDRESS, JAVA_INT);
    private static final MethodHandle COLUMN_TEXT = fn("msql_column_text", ADDRESS, ADDRESS, JAVA_INT, ADDRESS);
    private static final MethodHandle COLUMN_BLOB = fn("msql_column_blob", ADDRESS, ADDRESS, JAVA_INT, ADDRESS);
    private static final MethodHandle CHANGES = fn("msql_changes", JAVA_LONG, ADDRESS);
    private static final MethodHandle TAG = fn("msql_tag", ADDRESS, ADDRESS);
    private static final MethodHandle NOTICE_COUNT = fn("msql_notice_count", JAVA_INT, ADDRESS);
    private static final MethodHandle NOTICE = fn("msql_notice", ADDRESS, ADDRESS, JAVA_INT, JAVA_BYTE);
    private static final MethodHandle COPY_DIRECTION = fn("msql_copy_direction", JAVA_INT, ADDRESS);
    private static final MethodHandle COPY_STREAMS = fn("msql_copy_streams", JAVA_INT, ADDRESS, ADDRESS, ADDRESS, ADDRESS);

    // ---- COPY's streams (msql_copy_streams): upcalls into the thread's Copy;
    // the run is on that thread, so the context pointer is not used.

    private static final ThreadLocal<Copy> COPY = new ThreadLocal<>();
    private static final MemorySegment COPY_IN = upcall("copyIn", FunctionDescriptor.of(JAVA_INT, ADDRESS, ADDRESS, ADDRESS, ADDRESS),
            MethodType.methodType(int.class, MemorySegment.class, MemorySegment.class, MemorySegment.class, MemorySegment.class));
    private static final MemorySegment COPY_OUT = upcall("copyOut", FunctionDescriptor.of(JAVA_INT, ADDRESS, ADDRESS, JAVA_LONG, ADDRESS),
            MethodType.methodType(int.class, MemorySegment.class, MemorySegment.class, long.class, MemorySegment.class));

    private static MemorySegment upcall(String name, FunctionDescriptor d, MethodType t) {
        try {
            return LINKER.upcallStub(MethodHandles.lookup().findStatic(Native.class, name, t), d, Arena.global());
        } catch (ReflectiveOperationException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    /** A COPY's source or sink while it runs; what it threw, the cause. */
    static final class Copy {
        final InputStream in;
        final OutputStream out;
        final Arena arena = Arena.ofConfined();
        final byte[] chunk = new byte[65536];
        MemorySegment buf;
        Throwable raised;

        Copy(InputStream in, OutputStream out) {
            this.in = in;
            this.out = out;
        }

        int fail(Throwable t, MemorySegment error) {
            raised = t;
            String m = t.getMessage() != null ? t.getMessage() : t.toString();
            error.reinterpret(ADDRESS.byteSize()).set(ADDRESS, 0, arena.allocateFrom(m));
            return 1;   // MSQL_ERROR
        }
    }

    private static int copyIn(MemorySegment ctx, MemorySegment data, MemorySegment len, MemorySegment error) {
        Copy c = COPY.get();
        try {
            int n;
            do {
                n = c.in.read(c.chunk);
            } while (n == 0);
            if (n < 0) return DONE;
            if (c.buf == null) c.buf = c.arena.allocate(c.chunk.length);
            MemorySegment.copy(c.chunk, 0, c.buf, JAVA_BYTE, 0, n);
            data.reinterpret(ADDRESS.byteSize()).set(ADDRESS, 0, c.buf);
            len.reinterpret(JAVA_LONG.byteSize()).set(JAVA_LONG, 0, (long) n);
            return ROW;
        } catch (Throwable t) {
            return c.fail(t, error);
        }
    }

    private static int copyOut(MemorySegment ctx, MemorySegment data, long len, MemorySegment error) {
        Copy c = COPY.get();
        try {
            c.out.write(data.reinterpret(len).toArray(JAVA_BYTE));
            return OK;
        } catch (Throwable t) {
            return c.fail(t, error);
        }
    }

    private static RuntimeException rethrow(Throwable t) {
        if (t instanceof RuntimeException r) return r;
        if (t instanceof Error e) throw e;
        return new IllegalStateException(t);
    }

    static String str(MemorySegment p) {
        return p.equals(MemorySegment.NULL) ? null : p.reinterpret(Long.MAX_VALUE).getString(0);
    }

    static String version() {
        try {
            return str((MemorySegment) VERSION.invokeExact());
        } catch (Throwable t) {
            throw rethrow(t);
        }
    }

    /** A statement's run: its columns, rows (null: a statement without columns), tag, changes, notices. */
    static final class Result {
        String[] names = new String[0];
        int[] oids = new int[0];
        List<Object[]> rows;
        String tag = "";
        long changes;
        List<String[]> notices = List.of();
    }

    /** An embedded database. Its calls and its statements' hold its lock: the
     *  engine's session is one thread's at a time (review Q-R29: a connection
     *  shared by threads, as JDBC's may be, ran the engine at once and the JVM
     *  died). Reentrant: a COPY stream's call on the thread gets 55000. */
    static final class Db {
        private MemorySegment h;
        final Object lock = new Object();

        Db(String path) throws SQLException {
            try (Arena a = Arena.ofConfined()) {
                MemorySegment out = a.allocate(ADDRESS);
                MemorySegment p = path == null ? MemorySegment.NULL : a.allocateFrom(path);
                int rc = (int) OPEN.invokeExact(p, out);
                h = out.get(ADDRESS, 0);
                if (rc != OK) {
                    SQLException e = error();
                    int ignored = (int) CLOSE.invokeExact(h);
                    h = null;
                    throw e;
                }
            } catch (SQLException e) {
                throw e;
            } catch (Throwable t) {
                throw rethrow(t);
            }
        }

        boolean closed() {
            return h == null;
        }

        private MemorySegment handle() throws SQLException {
            if (h == null) throw new SQLException("This connection has been closed.", "08003");
            return h;
        }

        SQLException error() {
            synchronized (lock) {
                try {
                    String m = str((MemorySegment) ERRMSG.invokeExact(h));
                    String s = str((MemorySegment) SQLSTATE.invokeExact(h));
                    int pos = (int) ERRPOS.invokeExact(h);
                    String d = str((MemorySegment) ERRDETAIL.invokeExact(h));
                    return new MemoriaSqlException(m, s.isEmpty() ? null : s, pos, d);
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        void exec(String sql) throws SQLException {
            synchronized (lock) {
                MemorySegment db = handle();
                try (Arena a = Arena.ofConfined()) {
                    int rc = (int) EXEC.invokeExact(db, a.allocateFrom(sql));
                    if (rc != OK) throw error();
                } catch (SQLException e) {
                    throw e;
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        char status() {
            synchronized (lock) {
                if (h == null) return 'I';
                try {
                    return (char) (byte) STATUS.invokeExact(h);
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        void checkpoint() throws SQLException {
            synchronized (lock) {
                MemorySegment db = handle();
                try {
                    if ((int) CHECKPOINT.invokeExact(db) != OK) throw error();
                } catch (SQLException e) {
                    throw e;
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        void close() throws SQLException {
            synchronized (lock) {
                if (h == null) return;
                MemorySegment db = h;
                try {
                    int rc = (int) CLOSE.invokeExact(db);
                    // Refused inside a COPY stream's call: the handle stays (review
                    // Q-R29: it was dropped, never closed, the error 58030).
                    if (rc == MISUSE) throw error();
                    h = null;
                    if (rc != OK) throw new SQLException("the database could not be written to its file", "58030");
                } catch (SQLException e) {
                    throw e;
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        /** A text in native memory, NUL-terminated. */
        private static MemorySegment text(Arena a, byte[] bytes) {
            MemorySegment t = a.allocate(bytes.length + 1L);
            MemorySegment.copy(bytes, 0, t, JAVA_BYTE, 0, bytes.length);
            return t;
        }

        /** The statement at a byte offset of the text, and the offset past it; null: no more. */
        private Stmt prepareAt(Arena a, MemorySegment text, long len, long offset, long[] next) throws SQLException {
            synchronized (lock) {
                MemorySegment db = handle();
                try {
                    MemorySegment st = a.allocate(ADDRESS);
                    MemorySegment tail = a.allocate(ADDRESS);
                    int rc = (int) PREPARE.invokeExact(db, text.asSlice(offset), len - offset, st, tail);
                    if (rc != OK) throw error();
                    next[0] = tail.get(ADDRESS, 0).address() - text.address();
                    MemorySegment s = st.get(ADDRESS, 0);
                    return s.equals(MemorySegment.NULL) ? null : new Stmt(s, lock);
                } catch (SQLException e) {
                    throw e;
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        /** The text's first statement; more[0]: statements follow it. */
        Stmt prepareFirst(String sql, boolean[] more) throws SQLException {
            byte[] bytes = sql.getBytes(StandardCharsets.UTF_8);
            try (Arena a = Arena.ofConfined()) {
                long[] next = {0};
                Stmt s = prepareAt(a, text(a, bytes), bytes.length, 0, next);
                more[0] = s != null && !blank(new String(bytes, (int) next[0], bytes.length - (int) next[0], StandardCharsets.UTF_8));
                return s;
            }
        }

        /** Blanks, comments and semicolons only. */
        static boolean blank(String s) {
            int i = 0;
            while (i < s.length()) {
                char c = s.charAt(i);
                if (Character.isWhitespace(c) || c == ';') i++;
                else if (s.startsWith("--", i)) {
                    int e = s.indexOf('\n', i);
                    i = e < 0 ? s.length() : e + 1;
                } else if (s.startsWith("/*", i)) {
                    int e = s.indexOf("*/", i + 2);
                    i = e < 0 ? s.length() : e + 2;
                } else return false;
            }
            return true;
        }

        /** Every statement of a script, each prepared when the one before has run. */
        List<Result> runScript(String sql) throws SQLException {
            synchronized (lock) {
                byte[] bytes = sql.getBytes(StandardCharsets.UTF_8);
                List<Result> out = new ArrayList<>();
                try (Arena a = Arena.ofConfined()) {
                    MemorySegment t = text(a, bytes);
                    long[] next = {0};
                    long offset = 0;
                    while (true) {
                        Stmt s = prepareAt(a, t, bytes.length, offset, next);
                        if (s == null) break;
                        try {
                            if (s.paramCount() > 0) {
                                throw new SQLException("No value specified for parameter 1.", "22023");
                            }
                            out.add(s.run());
                        } finally {
                            s.close();
                        }
                        offset = next[0];
                    }
                }
                return out;
            }
        }
    }

    /** A prepared statement. */
    static final class Stmt {
        private MemorySegment h;
        private final Object lock;   // its database's

        Stmt(MemorySegment h, Object lock) {
            this.h = h;
            this.lock = lock;
        }

        SQLException error() {
            synchronized (lock) {
                try {
                    String m = str((MemorySegment) S_ERRMSG.invokeExact(h));
                    String s = str((MemorySegment) S_SQLSTATE.invokeExact(h));
                    int pos = (int) S_ERRPOS.invokeExact(h);
                    String d = str((MemorySegment) S_ERRDETAIL.invokeExact(h));
                    return new MemoriaSqlException(m, s.isEmpty() ? null : s, pos, d);
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        int paramCount() {
            synchronized (lock) {
                try {
                    return (int) PARAM_COUNT.invokeExact(h);
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        int columnCount() {
            synchronized (lock) {
                try {
                    return (int) COLUMN_COUNT.invokeExact(h);
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        String columnName(int i) {
            synchronized (lock) {
                try {
                    return str((MemorySegment) COLUMN_NAME.invokeExact(h, i));
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        int columnType(int i) {
            synchronized (lock) {
                try {
                    return (int) COLUMN_TYPE.invokeExact(h, i);
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        /** Binds the parameters (Values.Param's kinds), after a reset. */
        void bind(List<Object> params) throws SQLException {
            synchronized (lock) {
                try (Arena a = Arena.ofConfined()) {
                    // Refused inside its COPY's stream: 55000 (review Q-R29).
                    if ((int) RESET.invokeExact(h) != OK) throw error();
                    int ignored = (int) CLEAR.invokeExact(h);
                    int n = paramCount();
                    if (params.size() != n) {
                        throw new SQLException("The column index is out of range: " + (params.size() > n ? n + 1 : params.size() + 1)
                                + ", number of columns: " + n + ".", "22023");
                    }
                    for (int i = 0; i < n; i++) {
                        Object v = params.get(i);
                        int rc;
                        if (v == null) rc = (int) BIND_NULL.invokeExact(h, i + 1);
                        else if (v instanceof Long l) rc = (int) BIND_INT64.invokeExact(h, i + 1, (long) l);
                        else if (v instanceof Double d) rc = (int) BIND_DOUBLE.invokeExact(h, i + 1, (double) d);
                        else if (v instanceof Boolean b) rc = (int) BIND_BOOL.invokeExact(h, i + 1, b ? 1 : 0);
                        else if (v instanceof byte[] bytes) {
                            MemorySegment seg = a.allocate(Math.max(1, bytes.length));
                            MemorySegment.copy(bytes, 0, seg, JAVA_BYTE, 0, bytes.length);
                            rc = (int) BIND_BLOB.invokeExact(h, i + 1, seg, (long) bytes.length);
                        } else {
                            byte[] bytes = v.toString().getBytes(StandardCharsets.UTF_8);
                            MemorySegment seg = a.allocate(Math.max(1, bytes.length));
                            MemorySegment.copy(bytes, 0, seg, JAVA_BYTE, 0, bytes.length);
                            rc = (int) BIND_TEXT.invokeExact(h, i + 1, seg, (long) bytes.length);
                        }
                        if (rc != OK) throw error();
                    }
                } catch (SQLException e) {
                    throw e;
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        /** Run to the end: a value is null, its text, or bytea's bytes. */
        Result run() throws SQLException {
            synchronized (lock) {
                Result r = new Result();
                try (Arena a = Arena.ofConfined()) {
                    MemorySegment len = a.allocate(JAVA_LONG);
                    int n = -1;
                    List<Object[]> rows = new ArrayList<>();
                    while (true) {
                        int rc = (int) STEP.invokeExact(h);
                        if (rc == DONE) break;
                        if (rc != ROW) throw error();
                        if (n < 0) {
                            n = columnCount();
                            r.oids = new int[n];
                            for (int c = 0; c < n; c++) r.oids[c] = columnType(c);
                        }
                        Object[] row = new Object[n];
                        for (int c = 0; c < n; c++) {
                            if ((int) COLUMN_NULL.invokeExact(h, c) != 0) continue;
                            if (r.oids[c] == 17) {
                                MemorySegment p = (MemorySegment) COLUMN_BLOB.invokeExact(h, c, len);
                                row[c] = p.reinterpret(len.get(JAVA_LONG, 0)).toArray(JAVA_BYTE);
                            } else {
                                MemorySegment p = (MemorySegment) COLUMN_TEXT.invokeExact(h, c, len);
                                row[c] = new String(p.reinterpret(len.get(JAVA_LONG, 0)).toArray(JAVA_BYTE), StandardCharsets.UTF_8);
                            }
                        }
                        rows.add(row);
                    }
                    n = columnCount();
                    r.names = new String[n];
                    r.oids = new int[n];
                    for (int c = 0; c < n; c++) {
                        r.names[c] = columnName(c);
                        r.oids[c] = columnType(c);
                    }
                    r.rows = n > 0 ? rows : null;
                    r.tag = str((MemorySegment) TAG.invokeExact(h));
                    r.changes = (long) CHANGES.invokeExact(h);
                    int nn = (int) NOTICE_COUNT.invokeExact(h);
                    if (nn > 0) {
                        r.notices = new ArrayList<>();
                        for (int i = 0; i < nn; i++) {
                            r.notices.add(new String[] {
                                str((MemorySegment) NOTICE.invokeExact(h, i, (byte) 'S')), str((MemorySegment) NOTICE.invokeExact(h, i, (byte) 'C')),
                                str((MemorySegment) NOTICE.invokeExact(h, i, (byte) 'M')), str((MemorySegment) NOTICE.invokeExact(h, i, (byte) 'D'))});
                        }
                    }
                } catch (SQLException e) {
                    throw e;
                } catch (Throwable t) {
                    throw rethrow(t);
                }
                return r;
            }
        }

        /** 0 another statement, 1 COPY ... FROM STDIN, 2 COPY ... TO STDOUT. */
        int copyDirection() {
            synchronized (lock) {
                try {
                    return (int) COPY_DIRECTION.invokeExact(h);
                } catch (Throwable t) {
                    throw rethrow(t);
                }
            }
        }

        /** Runs a COPY with its source (FROM STDIN) or sink (TO STDOUT). An
         *  IOException of the stream is thrown as it is (pgjdbc's), another
         *  is the cause of the statement's error (57014). */
        Result copy(InputStream in, OutputStream out) throws SQLException, IOException {
            synchronized (lock) {
                Copy c = new Copy(in, out);
                // A COPY run from another's stream on this thread (another
                // connection's) puts the outer one back when it ends (review Q-R29:
                // removed, the outer stream's next call a NullPointerException and
                // the JVM's exit).
                Copy outer = COPY.get();
                COPY.set(c);
                try {
                    MemorySegment reader = in != null ? COPY_IN : MemorySegment.NULL;
                    MemorySegment writer = out != null ? COPY_OUT : MemorySegment.NULL;
                    if ((int) COPY_STREAMS.invokeExact(h, reader, writer, MemorySegment.NULL) != OK) throw error();
                    try {
                        return run();
                    } catch (SQLException e) {
                        if (c.raised instanceof IOException io) throw io;
                        if (c.raised != null && e.getCause() == null) e.initCause(c.raised);
                        throw e;
                    }
                } catch (SQLException | IOException e) {
                    throw e;
                } catch (Throwable t) {
                    throw rethrow(t);
                } finally {
                    if (outer != null) COPY.set(outer); else COPY.remove();
                    try {
                        int ignored = (int) COPY_STREAMS.invokeExact(h, MemorySegment.NULL, MemorySegment.NULL, MemorySegment.NULL);
                    } catch (Throwable t) {
                        throw rethrow(t);
                    }
                    c.arena.close();
                }
            }
        }

        /** Refused inside a COPY stream's call of its connection (55000): the
         *  statement stays (review Q-R29: it was dropped, never finalized). */
        void close() throws SQLException {
            synchronized (lock) {
                if (h == null) return;
                try {
                    if ((int) FINALIZE.invokeExact(h) != OK) throw error();
                } catch (SQLException e) {
                    throw e;
                } catch (Throwable t) {
                    throw rethrow(t);
                }
                h = null;
            }
        }
    }
}
