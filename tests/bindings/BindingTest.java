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

// memoria-sql's test (docs/sql-capi-design.md, F4): one JDBC program through
// jdbc:memoria: or jdbc:postgresql: (pgjdbc); tests/bindings/run.py compares
// the outputs.
//
//   java -cp memoria-sql.jar:postgresql.jar BindingTest.java MODE     MODE: memory, file:PATH, remote

import java.math.BigDecimal;
import java.sql.Array;
import java.sql.BatchUpdateException;
import java.sql.Connection;
import java.sql.Date;
import java.sql.DriverManager;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.ResultSetMetaData;
import java.sql.SQLException;
import java.sql.SQLWarning;
import java.sql.Savepoint;
import java.sql.Statement;
import java.sql.Timestamp;
import java.sql.Types;
import java.time.LocalDate;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HexFormat;
import java.util.List;

import org.memoria.sql.MemoriaSql;

public class BindingTest {
    static void log(Object... xs) {
        List<String> parts = new ArrayList<>();
        for (Object x : xs) parts.add(show(x));
        System.out.println(String.join(" | ", parts));
    }

    static String show(Object x) {
        if (x == null) return "null";
        if (x instanceof byte[] b) return "bytes:" + HexFormat.of().formatHex(b);
        if (x instanceof Object[] a) {
            List<String> p = new ArrayList<>();
            for (Object o : a) p.add(show(o));
            return a.getClass().getComponentType().getSimpleName() + "[" + String.join(", ", p) + "]";
        }
        if (x instanceof int[] a) return Arrays.toString(a);
        if (x instanceof Array a) {
            try {
                return "Array(" + a.getBaseTypeName() + ")" + show(a.getArray());
            } catch (SQLException e) {
                return "Array?" + e.getMessage();
            }
        }
        if (x instanceof String s) return "\"" + s + "\"";
        return x.getClass().getSimpleName() + ":" + x;
    }

    static void warnings(String what, Statement s) throws SQLException {
        for (SQLWarning w = s.getWarnings(); w != null; w = w.getNextWarning()) log(what, "warning", w.getSQLState(), w.getMessage());
        s.clearWarnings();
    }

    static void rows(ResultSet rs) throws SQLException {
        ResultSetMetaData md = rs.getMetaData();
        while (rs.next()) {
            List<Object> row = new ArrayList<>();
            for (int i = 1; i <= md.getColumnCount(); i++) row.add(rs.getObject(i));
            log("row", row.toArray());
        }
    }

    public static void main(String[] args) throws Exception {
        String mode = args[0];
        String url;
        if (mode.equals("memory")) url = "jdbc:memoria:";
        else if (mode.startsWith("file:")) url = "jdbc:memoria:" + mode.substring(5);
        else url = "jdbc:postgresql://" + System.getenv("PGHOST") + ":" + System.getenv("PGPORT") + "/" + System.getenv("PGDATABASE")
                + "?user=" + System.getenv("PGUSER");

        Connection c = MemoriaSql.connect(url);
        log("connected", c.getAutoCommit(), c.isValid(1));
        Statement s = c.createStatement();
        log("drop", s.execute("DROP TABLE IF EXISTS t"), s.getUpdateCount());
        warnings("drop", s);
        log("create", s.executeUpdate("CREATE TABLE t(id int PRIMARY KEY, name text, price numeric(10,2), ok boolean, born date, "
                + "at timestamp, f float8, big bigint, data bytea)"));

        PreparedStatement ins = c.prepareStatement("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)");
        ins.setInt(1, 1);
        ins.setString(2, "one");
        ins.setBigDecimal(3, new BigDecimal("1.50"));
        ins.setBoolean(4, true);
        ins.setDate(5, Date.valueOf("2026-01-02"));
        ins.setTimestamp(6, Timestamp.valueOf("2026-01-02 03:04:05.25"));
        ins.setDouble(7, 0.5);
        ins.setLong(8, 1L << 40);
        ins.setBytes(9, new byte[] {0, 1, -1});
        log("insert", ins.executeUpdate());
        ins.setInt(1, 2);
        ins.setString(2, "two's");
        ins.setNull(3, Types.NUMERIC);
        ins.setBoolean(4, false);
        ins.setNull(5, Types.DATE);
        ins.setNull(6, Types.TIMESTAMP);
        ins.setDouble(7, -1.25);
        ins.setLong(8, -7);
        ins.setNull(9, Types.BINARY);
        log("insert", ins.executeUpdate(), ins.getUpdateCount());
        ins.setObject(1, 3);
        ins.setObject(2, "три");
        ins.setObject(3, new BigDecimal("-0.01"));
        ins.setObject(4, null);
        ins.setObject(5, Date.valueOf("1999-12-31"));
        ins.setObject(6, Timestamp.valueOf("1999-12-31 23:59:59"));
        ins.setObject(7, 1e300);
        ins.setObject(8, 0L);
        ins.setObject(9, new byte[0]);
        ins.addBatch();
        ins.setInt(1, 4);
        ins.setString(2, "four");
        ins.addBatch();
        log("batch", ins.executeBatch());

        ResultSet rs = s.executeQuery("SELECT * FROM t ORDER BY id");
        ResultSetMetaData md = rs.getMetaData();
        for (int i = 1; i <= md.getColumnCount(); i++) {
            log("column", md.getColumnName(i), md.getColumnLabel(i), md.getColumnType(i), md.getColumnTypeName(i), md.getColumnClassName(i));
        }
        rows(rs);
        rs.close();

        rs = s.executeQuery("SELECT id, name, price, big, f, ok, born, at FROM t WHERE id <= 2 ORDER BY id");
        while (rs.next()) {
            log("getters", rs.getInt("id"), rs.getString("NAME"), rs.getBigDecimal(3), rs.wasNull(), rs.getLong("big"), rs.getDouble(5),
                    rs.getBoolean(6), rs.getDate(7), rs.getTimestamp(8), rs.getString(6), rs.getString(5), rs.getObject(7, LocalDate.class));
        }
        log("after the end", rs.next(), rs.isAfterLast());
        try {
            rs.getString(1);
        } catch (SQLException e) {
            log("not positioned", e.getSQLState());
        }
        try {
            s.executeQuery("SELECT * FROM t").findColumn("nope");
        } catch (SQLException e) {
            log("no column", e.getSQLState());
        }

        // Memoria SQL's arrays have one dimension and are not a table's
        // columns yet (docs/sql-pg-compat-design.md, P-a).
        PreparedStatement q = c.prepareStatement("SELECT ARRAY[1, 2, NULL], ARRAY['x y', 'z\"', NULL], ?::int[], ARRAY[1.5, 2]::numeric[], "
                + "interval '1 day 02:00:00'::text, timestamptz '2026-12-05 10:00:00+00', time '10:11:12', 1::int2, 3.5::float4, "
                + "10::numeric / 4, 'x'::varchar(3), 2::oid, ? = ANY(?::int[]), ?::text IS NULL, ?::text[], ?::text[]");
        q.setArray(1, c.createArrayOf("int4", new Integer[] {3, 4}));
        q.setInt(2, 2);
        q.setObject(3, c.createArrayOf("int4", new Integer[] {1, 2}));
        q.setNull(4, Types.VARCHAR);
        q.setArray(5, c.createArrayOf("text", new String[] {"a", "b c", null}));
        q.setObject(6, c.createArrayOf("text", new String[0]));
        rs = q.executeQuery();
        md = rs.getMetaData();
        List<Object> types = new ArrayList<>();
        for (int i = 1; i <= md.getColumnCount(); i++) types.add(md.getColumnTypeName(i));
        log("types", types.toArray());
        rows(rs);
        q.close();

        // Errors.
        for (String sql : new String[] {"INSERT INTO t(id, name) VALUES (1, 'dup')", "SELECT nope FROM t", "SELECT 1 / 0", "SELECT * FROM missing"}) {
            try {
                s.execute(sql);
                log("no error", sql);
            } catch (SQLException e) {
                // The DETAIL as pgjdbc's message carries it.
                String m = e.getMessage();
                int d = m.indexOf("\n  Detail: ");
                log("error", sql, e.getSQLState(), d < 0 ? null : m.substring(d + 11).split("\n")[0], detailField(e));
            }
        }
        try {
            s.executeQuery("INSERT INTO t(id) VALUES (100)");
        } catch (SQLException e) {
            log("executeQuery of an INSERT", e.getSQLState());
        }
        try {
            s.executeUpdate("SELECT 1");
        } catch (SQLException e) {
            log("executeUpdate of a SELECT", e.getSQLState());
        }
        PreparedStatement p2 = c.prepareStatement("SELECT ?, ?");
        p2.setInt(1, 1);
        try {
            p2.executeQuery();
        } catch (SQLException e) {
            log("a parameter unset", e.getSQLState());
        }
        p2.close();

        // Transactions.
        c.setAutoCommit(false);
        s.executeUpdate("INSERT INTO t(id, name) VALUES (10, 'ten')");
        Savepoint sp = c.setSavepoint();
        s.executeUpdate("INSERT INTO t(id, name) VALUES (11, 'eleven')");
        c.rollback(sp);
        try {
            s.executeUpdate("INSERT INTO t(id, name) VALUES (10, 'again')");
        } catch (SQLException e) {
            log("in a transaction", e.getSQLState());
        }
        try {
            s.executeQuery("SELECT 1");
        } catch (SQLException e) {
            log("failed transaction", e.getSQLState());
        }
        c.rollback();
        s.executeUpdate("INSERT INTO t(id, name) VALUES (12, 'twelve')");
        Savepoint named = c.setSavepoint("named");
        s.executeUpdate("INSERT INTO t(id, name) VALUES (13, 'thirteen')");
        c.releaseSavepoint(named);
        c.commit();
        c.setAutoCommit(true);
        rs = s.executeQuery("SELECT id FROM t WHERE id >= 10 ORDER BY id");
        rows(rs);
        try {
            c.commit();
        } catch (SQLException e) {
            log("commit in auto-commit", e.getSQLState() != null);
        }

        // Several results; a batch of statements; many rows.
        log("two results", s.execute("SELECT 1 AS a; SELECT 2 AS b, 3 AS c"));
        rows(s.getResultSet());
        log("more", s.getMoreResults());
        rows(s.getResultSet());
        log("no more", s.getMoreResults(), s.getUpdateCount());
        s.addBatch("UPDATE t SET name = upper(name) WHERE id < 3");
        s.addBatch("DELETE FROM t WHERE id = 13");
        log("statement batch", s.executeBatch());
        PreparedStatement dup = c.prepareStatement("INSERT INTO t(id, name) VALUES (?, ?)");
        dup.setInt(1, 20);
        dup.setString(2, "twenty");
        dup.addBatch();
        dup.setInt(1, 20);
        dup.addBatch();
        try {
            dup.executeBatch();
        } catch (BatchUpdateException e) {
            log("batch failed", e.getSQLState());
        }
        rs = s.executeQuery("SELECT i, 'v' || i FROM generate_series(1, 1000) i");
        long sum = 0;
        int n = 0;
        while (rs.next()) {
            sum += rs.getLong(1);
            n++;
        }
        log("a thousand rows", n, sum);
        s.setMaxRows(3);
        rs = s.executeQuery("SELECT i FROM generate_series(1, 10) i");
        rows(rs);
        s.setMaxRows(0);
        PreparedStatement ret = c.prepareStatement("DELETE FROM t WHERE id = ? RETURNING id, name");
        ret.setInt(1, 12);
        log("returning", ret.execute());
        rows(ret.getResultSet());
        s.execute("DROP TABLE IF EXISTS nope");
        warnings("drop again", s);
        log("count", s.executeQuery("SELECT count(*) FROM t").next());
        copies(c, s);
        s.close();
        log("statement closed", s.isClosed());
        c.close();
        log("closed", c.isClosed());

        if (mode.startsWith("file:")) {
            try (Connection again = MemoriaSql.connect(url); Statement st = again.createStatement();
                 ResultSet r = st.executeQuery("SELECT count(*), max(name) FROM t")) {
                r.next();
                System.out.println("# reopened " + r.getLong(1) + " " + r.getString(2));
                System.out.println("# product " + again.getMetaData().getDatabaseProductName() + " " + again.getCatalog());
            }
        }
    }

    // F58 C4: COPY through pgjdbc's CopyManager and the package's (the same
    // methods; by reflection, as the test compiles against java.sql only).
    static void copies(Connection c, Statement s) throws Exception {
        Object api;
        Class<?> pg = null;
        try {
            pg = Class.forName("org.postgresql.PGConnection");
        } catch (ClassNotFoundException none) {
            // the package alone
        }
        if (pg != null && c.isWrapperFor(pg)) {
            api = pg.getMethod("getCopyAPI").invoke(c.unwrap(pg));
        } else {
            Class<?> m = Class.forName("org.memoria.sql.JdbcConnection");
            api = m.getMethod("getCopyAPI").invoke(c.unwrap(m));
        }
        s.execute("CREATE TABLE cp(a int, b text, c date)");
        log("copy in", copy(api, "copyIn", "COPY cp FROM STDIN",
                new java.io.ByteArrayInputStream("1\tone\t2026-01-02\n2\t\\N\t\\N\n".getBytes(java.nio.charset.StandardCharsets.UTF_8))));
        log("copy in reader", copy(api, "copyIn", "COPY cp (a, b) FROM STDIN (FORMAT csv)", new java.io.StringReader("3,три\n4,\"a, b\"\n")));
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
        log("copy out", copy(api, "copyOut", "COPY (SELECT * FROM cp ORDER BY a) TO STDOUT", out),
                out.toString(java.nio.charset.StandardCharsets.UTF_8));
        java.io.StringWriter w = new java.io.StringWriter();
        log("copy out writer", copy(api, "copyOut", "COPY (SELECT a, b FROM cp ORDER BY a) TO STDOUT (FORMAT csv, HEADER)", w), w.toString());
        java.io.ByteArrayOutputStream bin = new java.io.ByteArrayOutputStream();
        copy(api, "copyOut", "COPY cp TO STDOUT (FORMAT binary)", bin);
        s.execute("CREATE TABLE cp2 (LIKE cp)");
        log("copy binary", bin.size(), copy(api, "copyIn", "COPY cp2 FROM STDIN (FORMAT binary)", new java.io.ByteArrayInputStream(bin.toByteArray())));
        ResultSet rs = s.executeQuery("SELECT count(*) FROM (SELECT * FROM cp EXCEPT SELECT * FROM cp2) x");
        rs.next();
        log("copy binary back", rs.getLong(1));
        try {
            copy(api, "copyIn", "COPY cp FROM STDIN", new java.io.InputStream() {
                @Override
                public int read() throws java.io.IOException {
                    throw new java.io.IOException("source broke");
                }

                @Override
                public int read(byte[] b, int off, int len) throws java.io.IOException {
                    throw new java.io.IOException("source broke");
                }
            });
        } catch (java.io.IOException e) {
            log("copy source failed", e.getMessage());
        }
        try {
            copy(api, "copyIn", "COPY cp FROM STDIN", new java.io.StringReader("x\ty\t\\N\n"));
        } catch (SQLException e) {
            log("copy error", e.getSQLState());
        }
        rs = s.executeQuery("SELECT count(*) FROM cp");
        rs.next();
        log("copy rows", rs.getLong(1));
        if (c.isWrapperFor(Class.forName("org.memoria.sql.JdbcConnection"))) embeddedCopies(c, api);
        s.execute("DROP TABLE cp, cp2");
    }

    // Review Q-R29, the package's own: a COPY inside another connection's COPY
    // stream on the thread (the outer stream's state was dropped, the JVM
    // exited); close() inside a stream (55000, the connection stays; it was
    // closed with 58030); one connection's threads (the engine ran at once, a
    // crash).
    static void embeddedCopies(Connection c, Object api) throws Exception {
        try (Connection c2 = DriverManager.getConnection("jdbc:memoria:")) {
            Statement s2 = c2.createStatement();
            s2.execute("CREATE TABLE u(a int, b text)");
            s2.execute("INSERT INTO u VALUES (31, 'n'), (32, 'n')");
            Object api2 = c2.unwrap(Class.forName("org.memoria.sql.JdbcConnection")).getClass().getMethod("getCopyAPI").invoke(c2.unwrap(Class.forName("org.memoria.sql.JdbcConnection")));
            java.io.OutputStream sink = new java.io.OutputStream() {
                @Override
                public void write(int b) {
                }

                @Override
                public void write(byte[] b, int off, int len) throws java.io.IOException {
                    try {
                        copy(api, "copyIn", "COPY cp (a, b) FROM STDIN", new java.io.ByteArrayInputStream(b, off, len));
                    } catch (Exception e) {
                        throw new java.io.IOException(e);
                    }
                }
            };
            System.out.println("# nested copy " + copy(api2, "copyOut", "COPY u TO STDOUT", sink));
        }
        String[] closeErr = {null};
        copy(api, "copyIn", "COPY cp (a) FROM STDIN", new java.io.InputStream() {
            int n;

            @Override
            public int read() {
                return -1;
            }

            @Override
            public int read(byte[] b, int off, int len) {
                if (n++ > 0) return -1;
                try {
                    c.close();
                } catch (SQLException e) {
                    closeErr[0] = e.getSQLState();
                }
                b[off] = '3';
                b[off + 1] = '3';
                b[off + 2] = '\n';
                return 3;
            }
        });
        if (!"55000".equals(closeErr[0]) || c.isClosed()) throw new AssertionError("close in a stream: " + closeErr[0] + " " + c.isClosed());
        ResultSet rs = c.createStatement().executeQuery("SELECT count(*) FROM cp WHERE a IN (31, 32, 33)");
        rs.next();
        System.out.println("# copies in streams " + rs.getLong(1) + " close " + closeErr[0]);
        try (Connection tc = DriverManager.getConnection("jdbc:memoria:")) {
            tc.createStatement().execute("CREATE TABLE th(a int)");
            Thread[] ts = new Thread[4];
            java.util.List<Throwable> errs = java.util.Collections.synchronizedList(new java.util.ArrayList<>());
            for (int k = 0; k < ts.length; k++) {
                ts[k] = new Thread(() -> {
                    try {
                        for (int i = 0; i < 100; i++) {
                            try (PreparedStatement p = tc.prepareStatement("INSERT INTO th VALUES (?)")) {
                                p.setInt(1, i);
                                p.executeUpdate();
                            }
                        }
                    } catch (Throwable e) {
                        errs.add(e);
                    }
                });
                ts[k].start();
            }
            for (Thread t : ts) t.join();
            rs = tc.createStatement().executeQuery("SELECT count(*) FROM th");
            rs.next();
            System.out.println("# threads " + rs.getLong(1) + " " + errs);
        }
    }

    static Object copy(Object api, String name, String sql, Object stream) throws Exception {
        for (java.lang.reflect.Method m : api.getClass().getMethods()) {
            if (!m.getName().equals(name) || m.getParameterCount() != 2 || !m.getParameterTypes()[1].isInstance(stream)) continue;
            try {
                return m.invoke(api, sql, stream);
            } catch (java.lang.reflect.InvocationTargetException e) {
                if (e.getCause() instanceof Exception x) throw x;
                throw e;
            }
        }
        throw new NoSuchMethodException(name + " for " + stream.getClass());
    }

    // The DETAIL field: MemoriaSqlException.getDetail(), pgjdbc's
    // getServerErrorMessage().getDetail() (by reflection: the test compiles
    // against java.sql only).
    static String detailField(SQLException e) {
        try {
            try {
                return (String) e.getClass().getMethod("getDetail").invoke(e);
            } catch (NoSuchMethodException none) {
                Object sem = e.getClass().getMethod("getServerErrorMessage").invoke(e);
                return sem == null ? null : (String) sem.getClass().getMethod("getDetail").invoke(sem);
            }
        } catch (ReflectiveOperationException x) {
            return "no detail accessor: " + x;
        }
    }
}
