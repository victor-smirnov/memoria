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

// pgjdbc (Java's driver: the extended protocol, server-prepared statements
// after prepareThreshold uses, binary formats for them) against a server:
// msqld or PostgreSQL, the same expectations (tests/drivers/run.py).
// Connection from the PG* variables.
//
//   java -cp postgresql.jar PgjdbcTest.java

import java.math.BigDecimal;
import java.sql.*;
import java.time.*;
import java.util.*;

public class PgjdbcTest {
    static final String SERVER = System.getenv("SERVER");
    static final List<String> failures = new ArrayList<>();

    static void check(String what, Object got, Object expected) {
        if (!Objects.deepEquals(got, expected)) {
            failures.add(what);
            System.out.println("FAILED " + what + ": got " + str(got) + ", expected " + str(expected));
        }
    }

    static String str(Object o) {
        return o instanceof Object[] a ? Arrays.deepToString(a) : o instanceof byte[] b ? Arrays.toString(b) : String.valueOf(o);
    }

    static String sqlstateOf(Connection c, String sql) {
        try (Statement s = c.createStatement()) {
            s.execute(sql);
        } catch (SQLException e) {
            return e.getSQLState();
        }
        return null;
    }

    static final String COLUMNS = "id int PRIMARY KEY, b boolean, i2 smallint, i4 integer, i8 bigint, f4 real, f8 double precision, "
        + "n numeric(10,2), t text, v varchar(20), c char(3), y bytea, d date, tm time, ts timestamp, tz timestamptz";

    public static void main(String[] args) throws Exception {
        String url = "jdbc:postgresql://" + System.getenv("PGHOST") + ":" + System.getenv("PGPORT") + "/" + System.getenv("PGDATABASE");
        Properties props = new Properties();
        props.setProperty("user", System.getenv("PGUSER"));
        props.setProperty("prepareThreshold", "2");
        try (Connection c = DriverManager.getConnection(url, props)) {
            try (Statement s = c.createStatement()) {
                s.execute("DROP TABLE IF EXISTS all_types");
                s.execute("CREATE TABLE all_types(" + COLUMNS + ")");
            }

            // Every type, five times: the later runs server-prepared (binary).
            OffsetDateTime tz = OffsetDateTime.of(2026, 12, 5, 10, 11, 12, 0, ZoneOffset.UTC);
            try (PreparedStatement p = c.prepareStatement("INSERT INTO all_types VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)")) {
                for (int i = 1; i <= 5; i++) {
                    p.setInt(1, i);
                    p.setBoolean(2, i % 2 == 0);
                    p.setShort(3, (short) -i);
                    p.setInt(4, 70000 + i);
                    p.setLong(5, 7000000000L + i);
                    p.setFloat(6, i / 2.0f);
                    p.setDouble(7, i / 4.0);
                    p.setBigDecimal(8, new BigDecimal("12345.6" + i));
                    p.setString(9, "text ünïcödé 日本 " + i);
                    p.setString(10, "v" + i);
                    p.setString(11, "ab");
                    p.setBytes(12, new byte[] {0, (byte) i, (byte) 255});
                    p.setObject(13, LocalDate.of(2026, 12, i));
                    p.setObject(14, LocalTime.of(10, 11, 12, 345678000));
                    p.setObject(15, LocalDateTime.of(2026, 12, 5, 10, 11, 12, 500000000));
                    p.setObject(16, tz);
                    p.addBatch();
                }
                check("batch", p.executeBatch(), new int[] {1, 1, 1, 1, 1});
            }
            try (PreparedStatement p = c.prepareStatement("SELECT * FROM all_types WHERE id = ?")) {
                for (int run = 0; run < 4; run++) {
                    p.setInt(1, 3);
                    try (ResultSet r = p.executeQuery()) {
                        check("row (run " + run + ")", r.next(), true);
                        Object[] got = {r.getInt(1), r.getBoolean(2), r.getShort(3), r.getInt(4), r.getLong(5), r.getFloat(6), r.getDouble(7),
                            r.getBigDecimal(8), r.getString(9), r.getString(10), r.getString(11), r.getBytes(12), r.getObject(13, LocalDate.class),
                            r.getObject(14, LocalTime.class), r.getObject(15, LocalDateTime.class), r.getObject(16, OffsetDateTime.class)};
                        Object[] expected = {3, false, (short) -3, 70003, 7000000003L, 1.5f, 0.75, new BigDecimal("12345.63"), "text ünïcödé 日本 3",
                            "v3", "ab ", new byte[] {0, 3, (byte) 255}, LocalDate.of(2026, 12, 3), LocalTime.of(10, 11, 12, 345678000),
                            LocalDateTime.of(2026, 12, 5, 10, 11, 12, 500000000), tz};
                        check("row of every type (run " + run + ")", got, expected);
                        ResultSetMetaData md = r.getMetaData();
                        check("column names (run " + run + ")", new Object[] {md.getColumnName(1), md.getColumnName(9), md.getColumnName(16)},
                            new Object[] {"id", "t", "tz"});
                        check("column types (run " + run + ")", new Object[] {md.getColumnTypeName(1), md.getColumnTypeName(8), md.getColumnTypeName(12)},
                            new Object[] {"int4", "numeric", "bytea"});
                        check("one row (run " + run + ")", r.next(), false);
                    }
                }
            }

            // NULLs, parameters, update counts, generated keys.
            try (Statement s = c.createStatement()) {
                s.execute("INSERT INTO all_types(id) VALUES (10)");
                try (ResultSet r = s.executeQuery("SELECT t, i4, b FROM all_types WHERE id = 10")) {
                    r.next();
                    check("nulls", new Object[] {r.getString(1), r.getInt(2), r.wasNull(), r.getObject(3)}, new Object[] {null, 0, true, null});
                }
                check("update count", s.executeUpdate("UPDATE all_types SET t = 'x' WHERE id > 3"), 3);
            }
            try (PreparedStatement p = c.prepareStatement("INSERT INTO all_types(id, t) VALUES (?, ?)", Statement.RETURN_GENERATED_KEYS)) {
                p.setInt(1, 11);
                p.setString(2, "eleven");
                p.executeUpdate();
                try (ResultSet k = p.getGeneratedKeys()) {
                    k.next();
                    check("generated keys", new Object[] {k.getInt("id"), k.getString("t")}, new Object[] {11, "eleven"});
                }
            }
            try (PreparedStatement p = c.prepareStatement("SELECT ?::int + 1, ? || 'b', ?::numeric * 2")) {
                p.setInt(1, 41);
                p.setString(2, "a");
                p.setBigDecimal(3, new BigDecimal("1.25"));
                try (ResultSet r = p.executeQuery()) {
                    r.next();
                    check("parameter arithmetic", new Object[] {r.getInt(1), r.getString(2), r.getBigDecimal(3)}, new Object[] {42, "ab", new BigDecimal("2.50")});
                }
            }

            // A large result read with a fetch size (a portal in parts).
            c.setAutoCommit(false);
            try (Statement s = c.createStatement()) {
                s.setFetchSize(100);
                long sum = 0, n = 0;
                try (ResultSet r = s.executeQuery("SELECT g FROM generate_series(1, 20000) g")) {
                    while (r.next()) {
                        sum += r.getLong(1);
                        n++;
                    }
                }
                check("fetch size", new long[] {n, sum}, new long[] {20000, 20000L * 20001 / 2});
            }
            c.commit();

            // Transactions, savepoints.
            try (Statement s = c.createStatement()) {
                s.execute("INSERT INTO all_types(id) VALUES (20)");
                c.rollback();
                s.execute("INSERT INTO all_types(id) VALUES (21)");
                Savepoint sp = c.setSavepoint();
                s.execute("INSERT INTO all_types(id) VALUES (22)");
                c.rollback(sp);
                c.commit();
                try (ResultSet r = s.executeQuery("SELECT string_agg(id::text, ',') FROM all_types WHERE id BETWEEN 20 AND 22")) {
                    r.next();
                    check("rollback and savepoint", r.getString(1), "21");
                }
                c.commit();
            }
            c.setAutoCommit(true);

            // Errors.
            check("undefined table", sqlstateOf(c, "SELECT * FROM nope"), "42P01");
            check("undefined column", sqlstateOf(c, "SELECT nope FROM all_types"), "42703");
            check("unique violation", sqlstateOf(c, "INSERT INTO all_types(id) VALUES (1)"), "23505");
            check("not null violation", sqlstateOf(c, "INSERT INTO all_types(id) VALUES (NULL)"), "23502");
            check("invalid text representation", sqlstateOf(c, "SELECT 'x'::int"), "22P02");
            check("division by zero", sqlstateOf(c, "SELECT 1 / 0"), "22012");
            check("syntax error", sqlstateOf(c, "SELEC 1"), "42601");
            c.setAutoCommit(false);
            check("error in a transaction", sqlstateOf(c, "SELECT 1 / 0"), "22012");
            check("aborted transaction", sqlstateOf(c, "SELECT 1"), "25P02");
            c.rollback();
            c.setAutoCommit(true);
            try (Statement s = c.createStatement(); ResultSet r = s.executeQuery("SELECT 1")) {
                r.next();
                check("usable after errors", r.getInt(1), 1);
            }

            // Several statements in one execute.
            try (Statement s = c.createStatement()) {
                check("first result", s.execute("SELECT 1; SELECT 2"), true);
                s.getMoreResults();
                try (ResultSet r = s.getResultSet()) {
                    r.next();
                    check("second result", r.getInt(1), 2);
                }
            }
            check("server version", c.getMetaData().getDatabaseMajorVersion() >= 17, true);

            // Arrays: createArrayOf, getArray, = ANY(?).
            try (PreparedStatement p = c.prepareStatement("SELECT id FROM all_types WHERE id = ANY(?) ORDER BY id")) {
                for (int run = 0; run < 3; run++) {
                    p.setArray(1, c.createArrayOf("int4", new Integer[] {1, 21, 99}));
                    List<Integer> ids = new ArrayList<>();
                    try (ResultSet r = p.executeQuery()) {
                        while (r.next()) ids.add(r.getInt(1));
                    }
                    check("= ANY(?) (run " + run + ")", ids, List.of(1, 21));
                }
            }
            try (PreparedStatement p = c.prepareStatement("SELECT ARRAY[1, NULL, 3], ?::text[], ARRAY[1.5, 2.25]::numeric[]")) {
                for (int run = 0; run < 3; run++) {
                    p.setArray(1, c.createArrayOf("text", new String[] {"x", null, "y z"}));
                    try (ResultSet r = p.executeQuery()) {
                        r.next();
                        check("int array (run " + run + ")", r.getArray(1).getArray(), new Integer[] {1, null, 3});
                        check("text array (run " + run + ")", r.getArray(2).getArray(), new String[] {"x", null, "y z"});
                        check("numeric array (run " + run + ")", r.getArray(3).getArray(), new BigDecimal[] {new BigDecimal("1.5"), new BigDecimal("2.25")});
                        // In binary (run 2) pgjdbc quotes the elements itself: {"1",NULL,"3"}.
                        if (run < 2) check("array as text (run " + run + ")", r.getString(1), "{1,NULL,3}");
                    }
                }
            }
        }
        if (!failures.isEmpty()) {
            System.out.println(failures.size() + " failed (" + SERVER + ")");
            System.exit(1);
        }
        System.out.println("ok (" + SERVER + ")");
    }
}
