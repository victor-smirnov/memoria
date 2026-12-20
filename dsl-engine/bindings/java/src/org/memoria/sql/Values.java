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

import java.math.BigDecimal;
import java.nio.charset.StandardCharsets;
import java.sql.Array;
import java.sql.Date;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Time;
import java.sql.Timestamp;
import java.sql.Types;
import java.time.LocalDate;
import java.time.LocalDateTime;
import java.time.LocalTime;
import java.time.OffsetDateTime;
import java.util.ArrayList;
import java.util.Calendar;
import java.util.GregorianCalendar;
import java.util.TimeZone;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.HexFormat;
import java.util.List;
import java.util.Map;

/** PostgreSQL's values in JDBC's classes, as pgjdbc's (docs/sql-capi-design.md, F4). */
final class Values {
    private Values() {}

    /** OID -> {java.sql.Types, pgjdbc's type name, getObject's class}. */
    record TypeInfo(int sqlType, String name, String className) {}

    private static final Map<Integer, TypeInfo> TYPES = Map.ofEntries(
            Map.entry(16, new TypeInfo(Types.BIT, "bool", "java.lang.Boolean")),
            Map.entry(17, new TypeInfo(Types.BINARY, "bytea", "[B")),
            Map.entry(19, new TypeInfo(Types.VARCHAR, "name", "java.lang.String")),
            Map.entry(20, new TypeInfo(Types.BIGINT, "int8", "java.lang.Long")),
            Map.entry(21, new TypeInfo(Types.SMALLINT, "int2", "java.lang.Integer")),
            Map.entry(23, new TypeInfo(Types.INTEGER, "int4", "java.lang.Integer")),
            Map.entry(25, new TypeInfo(Types.VARCHAR, "text", "java.lang.String")),
            Map.entry(26, new TypeInfo(Types.BIGINT, "oid", "java.lang.Long")),
            Map.entry(114, new TypeInfo(Types.OTHER, "json", "org.postgresql.util.PGobject")),
            Map.entry(700, new TypeInfo(Types.REAL, "float4", "java.lang.Float")),
            Map.entry(701, new TypeInfo(Types.DOUBLE, "float8", "java.lang.Double")),
            Map.entry(1042, new TypeInfo(Types.CHAR, "bpchar", "java.lang.String")),
            Map.entry(1043, new TypeInfo(Types.VARCHAR, "varchar", "java.lang.String")),
            Map.entry(1082, new TypeInfo(Types.DATE, "date", "java.sql.Date")),
            Map.entry(1083, new TypeInfo(Types.TIME, "time", "java.sql.Time")),
            Map.entry(1114, new TypeInfo(Types.TIMESTAMP, "timestamp", "java.sql.Timestamp")),
            Map.entry(1184, new TypeInfo(Types.TIMESTAMP, "timestamptz", "java.sql.Timestamp")),
            Map.entry(1186, new TypeInfo(Types.OTHER, "interval", "org.postgresql.util.PGInterval")),
            Map.entry(1700, new TypeInfo(Types.NUMERIC, "numeric", "java.math.BigDecimal")),
            Map.entry(2950, new TypeInfo(Types.OTHER, "uuid", "java.util.UUID")),
            Map.entry(3614, new TypeInfo(Types.OTHER, "tsvector", "java.lang.String")),
            Map.entry(3615, new TypeInfo(Types.OTHER, "tsquery", "java.lang.String")),
            Map.entry(1560, new TypeInfo(Types.BIT, "bit", "java.lang.Boolean")),       // PB3: pgjdbc's (getObject: the digits)
            Map.entry(1562, new TypeInfo(Types.OTHER, "varbit", "java.lang.String")));

    /** An array's OID -> its element's. */
    static final Map<Integer, Integer> ARRAYS = Map.ofEntries(
            Map.entry(1000, 16), Map.entry(1001, 17), Map.entry(1005, 21), Map.entry(1007, 23), Map.entry(1016, 20),
            Map.entry(1021, 700), Map.entry(1022, 701), Map.entry(1231, 1700), Map.entry(1009, 25), Map.entry(1015, 1043),
            Map.entry(1014, 1042), Map.entry(1003, 19), Map.entry(1028, 26), Map.entry(1182, 1082), Map.entry(1183, 1083),
            Map.entry(1115, 1114), Map.entry(1185, 1184), Map.entry(1187, 1186), Map.entry(2951, 2950),
            Map.entry(3643, 3614), Map.entry(3645, 3615), Map.entry(1561, 1560), Map.entry(1563, 1562));

    /** pgjdbc's names for createArrayOf. */
    static final Map<String, Integer> ELEMENT_NAMES = Map.ofEntries(
            Map.entry("bool", 16), Map.entry("boolean", 16), Map.entry("int2", 21), Map.entry("smallint", 21), Map.entry("int4", 23),
            Map.entry("int", 23), Map.entry("integer", 23), Map.entry("int8", 20), Map.entry("bigint", 20), Map.entry("float4", 700),
            Map.entry("real", 700), Map.entry("float8", 701), Map.entry("double precision", 701), Map.entry("numeric", 1700),
            Map.entry("decimal", 1700), Map.entry("text", 25), Map.entry("varchar", 1043), Map.entry("bpchar", 1042), Map.entry("date", 1082),
            Map.entry("time", 1083), Map.entry("timestamp", 1114), Map.entry("timestamptz", 1184), Map.entry("bytea", 17));

    static TypeInfo info(int oid) {
        TypeInfo t = TYPES.get(oid);
        if (t != null) return t;
        Integer elem = ARRAYS.get(oid);
        if (elem != null) return new TypeInfo(Types.ARRAY, "_" + info(elem).name(), "java.sql.Array");
        return new TypeInfo(Types.OTHER, "unknown", "java.lang.String");
    }

    static String text(Object cell) {
        if (cell == null) return null;
        if (cell instanceof byte[] b) return "\\x" + HexFormat.of().formatHex(b);
        return (String) cell;
    }

    static boolean bool(String t) {
        return t.equals("t") || t.equalsIgnoreCase("true") || t.equals("1") || t.equalsIgnoreCase("yes") || t.equalsIgnoreCase("on");
    }

    static long integer(String t, int oid) throws SQLException {
        if (oid == 16) return bool(t) ? 1 : 0;
        try {
            return Long.parseLong(t);
        } catch (NumberFormatException e) {
            try {
                return new BigDecimal(t).longValue();
            } catch (NumberFormatException e2) {
                throw new SQLException("Bad value for type long : " + t, "22003");
            }
        }
    }

    static double real(String t) throws SQLException {
        try {
            return Double.parseDouble(t);
        } catch (NumberFormatException e) {
            throw new SQLException("Bad value for type double : " + t, "22003");
        }
    }

    // pgjdbc's PGStatement.DATE_POSITIVE_INFINITY and DATE_NEGATIVE_INFINITY: the
    // milliseconds of infinity and -infinity of a date or a timestamp.
    static final long POSITIVE_INFINITY = 9223372036825200000L;
    static final long NEGATIVE_INFINITY = -9223372036832400000L;

    private static final Pattern DATETIME = Pattern.compile(
            "(\\d{4,})-(\\d\\d)-(\\d\\d)(?: (\\d\\d):(\\d\\d):(\\d\\d)(?:\\.(\\d{1,9}))?)?"
            + "(?:([+-])(\\d\\d)(?::?(\\d\\d))?(?::(\\d\\d))?)?( BC)?");

    /**
     * A date's or a timestamp's text as pgjdbc reads it: {milliseconds, nanoseconds of the
     * second}. The fields are a GregorianCalendar's of the JVM's zone (an offset given: UTC's,
     * the offset applied), so BC and the dates before 1582 are the Julian calendar's, as
     * pgjdbc's.
     */
    static long[] instant(String t) {
        if (t.equals("infinity")) return new long[] {POSITIVE_INFINITY, 0};
        if (t.equals("-infinity")) return new long[] {NEGATIVE_INFINITY, 0};
        Matcher m = DATETIME.matcher(t);
        if (!m.matches()) throw new IllegalArgumentException(t);
        boolean zoned = m.group(8) != null;
        GregorianCalendar cal = new GregorianCalendar(zoned ? TimeZone.getTimeZone("UTC") : TimeZone.getDefault());
        cal.clear();
        cal.set(Calendar.ERA, m.group(12) != null ? GregorianCalendar.BC : GregorianCalendar.AD);
        cal.set(Calendar.YEAR, Integer.parseInt(m.group(1)));
        cal.set(Calendar.MONTH, Integer.parseInt(m.group(2)) - 1);
        cal.set(Calendar.DAY_OF_MONTH, Integer.parseInt(m.group(3)));
        long nanos = 0;
        if (m.group(4) != null) {
            cal.set(Calendar.HOUR_OF_DAY, Integer.parseInt(m.group(4)));
            cal.set(Calendar.MINUTE, Integer.parseInt(m.group(5)));
            cal.set(Calendar.SECOND, Integer.parseInt(m.group(6)));
            if (m.group(7) != null) nanos = Long.parseLong((m.group(7) + "00000000").substring(0, 9));
        }
        long ms = cal.getTimeInMillis() + nanos / 1_000_000;
        if (zoned) {
            long off = Integer.parseInt(m.group(9)) * 3600L + (m.group(10) != null ? Integer.parseInt(m.group(10)) * 60L : 0)
                    + (m.group(11) != null ? Integer.parseInt(m.group(11)) : 0);
            ms -= (m.group(8).equals("-") ? -off : off) * 1000;
        }
        return new long[] {ms, nanos};
    }

    static Timestamp timestamp(String t, int oid) throws SQLException {
        try {
            if (oid == 1083) return new Timestamp(time(t).getTime());
            long[] i = instant(t);
            Timestamp r = new Timestamp(i[0]);
            if (i[0] != POSITIVE_INFINITY && i[0] != NEGATIVE_INFINITY) r.setNanos((int) i[1]);
            return r;
        } catch (RuntimeException e) {
            throw new SQLException("Bad value for type timestamp/date/time: " + t, "22007");
        }
    }

    static Date date(String t, int oid) throws SQLException {
        try {
            return new Date(instant(t)[0]);
        } catch (RuntimeException e) {
            throw new SQLException("Bad value for type date : " + t, "22007");
        }
    }

    static Time time(String t) throws SQLException {
        try {
            // 24:00:00 is the next midnight, as pgjdbc's.
            boolean end = t.startsWith("24:00:00");
            LocalTime lt = end ? LocalTime.MIDNIGHT : LocalTime.parse(t);
            Time r = Time.valueOf(lt);
            r.setTime(r.getTime() + lt.getNano() / 1_000_000 + (end ? 86_400_000L : 0));
            return r;
        } catch (RuntimeException e) {
            throw new SQLException("Bad value for type time : " + t, "22007");
        }
    }

    /** A Date's, Timestamp's or Time's text as pgjdbc sends it: its calendar fields, BC, infinity. */
    static String dateTimeText(java.util.Date d, boolean date, boolean time, int nanos) {
        if (date && d.getTime() == POSITIVE_INFINITY) return "infinity";
        if (date && d.getTime() == NEGATIVE_INFINITY) return "-infinity";
        GregorianCalendar cal = new GregorianCalendar();
        cal.setTime(d);
        StringBuilder b = new StringBuilder();
        if (date) {
            b.append(String.format("%04d-%02d-%02d", cal.get(Calendar.YEAR), cal.get(Calendar.MONTH) + 1, cal.get(Calendar.DAY_OF_MONTH)));
        }
        if (time) {
            if (date) b.append(' ');
            b.append(String.format("%02d:%02d:%02d", cal.get(Calendar.HOUR_OF_DAY), cal.get(Calendar.MINUTE), cal.get(Calendar.SECOND)));
            if (nanos > 0) b.append(String.format(".%06d", nanos / 1000));
        }
        if (date && cal.get(Calendar.ERA) == GregorianCalendar.BC) b.append(" BC");
        return b.toString();
    }

    /** getObject: pgjdbc's class for the type. */
    static Object object(Object cell, int oid) throws SQLException {
        if (cell == null) return null;
        if (cell instanceof byte[] b) return b;
        String t = (String) cell;
        switch (oid) {
            case 16: return bool(t);
            case 21: case 23: return (int) integer(t, oid);
            case 20: case 26: return integer(t, oid);
            case 700: return (float) real(t);
            case 701: return real(t);
            case 1700:
                // NaN and the infinities as a Double, as pgjdbc's getObject.
                if (t.equals("NaN")) return Double.NaN;
                if (t.equals("Infinity")) return Double.POSITIVE_INFINITY;
                if (t.equals("-Infinity")) return Double.NEGATIVE_INFINITY;
                return new BigDecimal(t);
            case 1082: return date(t, oid);
            case 1083: return time(t);
            case 1114: case 1184: return timestamp(t, oid);
            default: break;
        }
        Integer elem = ARRAYS.get(oid);
        if (elem != null) return Proxies.make(Array.class, new JdbcArray(elem, t, null));
        return t;
    }

    /** An element of an array from its text. */
    static Object element(String t, int oid) throws SQLException {
        if (t == null) return null;
        if (oid == 17) return HexFormat.of().parseHex(t.startsWith("\\x") ? t.substring(2) : t);
        if (oid == 21) return (short) integer(t, oid);   // pgjdbc's Short[] of an int2[]
        if (oid == 1700 && (t.equals("NaN") || t.equals("Infinity") || t.equals("-Infinity"))) {
            // pgjdbc's BigDecimal[] holds no NaN or infinity.
            throw new SQLException("Bad value for type BigDecimal : " + t, "22003");
        }
        return object(t, oid);
    }

    static Class<?> elementClass(int oid) {
        switch (oid) {
            case 16: return Boolean.class;
            case 21: return Short.class;
            case 23: return Integer.class;
            case 20: case 26: return Long.class;
            case 700: return Float.class;
            case 701: return Double.class;
            case 1700: return BigDecimal.class;
            case 1082: return Date.class;
            case 1083: return Time.class;
            case 1114: case 1184: return Timestamp.class;
            case 17: return byte[].class;
            default: return String.class;
        }
    }

    /** PostgreSQL's array text: {a,"b c",NULL,{nested}}; elements as their text (null for NULL). */
    static List<Object> parseArray(String text) {
        int[] pos = {text.startsWith("[") ? text.indexOf('=') + 1 : 0};
        return parseLevel(text, pos);
    }

    private static List<Object> parseLevel(String text, int[] pos) {
        List<Object> out = new ArrayList<>();
        pos[0]++; // {
        if (text.charAt(pos[0]) == '}') {
            pos[0]++;
            return out;
        }
        while (true) {
            char c = text.charAt(pos[0]);
            if (c == '{') {
                out.add(parseLevel(text, pos));
            } else if (c == '"') {
                StringBuilder b = new StringBuilder();
                pos[0]++;
                while (text.charAt(pos[0]) != '"') {
                    if (text.charAt(pos[0]) == '\\') pos[0]++;
                    b.append(text.charAt(pos[0]++));
                }
                pos[0]++;
                out.add(b.toString());
            } else {
                int end = pos[0];
                while (text.charAt(end) != ',' && text.charAt(end) != '}') end++;
                String w = text.substring(pos[0], end);
                pos[0] = end;
                out.add(w.equals("NULL") ? null : w);
            }
            if (text.charAt(pos[0]++) == ',') continue;
            return out;
        }
    }

    /** A parameter's value for Native.Stmt.bind: null, Long, Double, Boolean, byte[] or its text. */
    static Object param(Object x) throws SQLException {
        if (x == null) return null;
        if (x instanceof Integer || x instanceof Short || x instanceof Byte || x instanceof Long) return ((Number) x).longValue();
        if (x instanceof Double || x instanceof Float) return ((Number) x).doubleValue();
        if (x instanceof Boolean || x instanceof byte[]) return x;
        if (x instanceof BigDecimal d) return d.toPlainString();
        if (x instanceof Timestamp t) return dateTimeText(t, true, true, t.getNanos());
        if (x instanceof Date d) return dateTimeText(d, true, false, 0);
        if (x instanceof Time t) return dateTimeText(t, false, true, (int) Math.floorMod(t.getTime(), 1000L) * 1_000_000);
        if (x instanceof LocalDateTime t) return t.toString().replace('T', ' ');
        if (x instanceof OffsetDateTime t) return t.toString();
        if (x instanceof Array a) return a.toString();
        if (x instanceof Character c) return c.toString();
        if (x instanceof String || x instanceof Number || x instanceof LocalDate || x instanceof LocalTime || x instanceof java.util.UUID) {
            return x.toString();
        }
        throw new SQLException("Can't infer the SQL type to use for an instance of " + x.getClass().getName()
                + ". Use setObject() with an explicit Types value to specify the type to use.", "07006");
    }

    /** An array's text from Java's elements (createArrayOf). */
    static String arrayText(Object[] xs) throws SQLException {
        StringBuilder b = new StringBuilder("{");
        for (int i = 0; i < xs.length; i++) {
            if (i > 0) b.append(',');
            Object x = xs[i];
            if (x == null) b.append("NULL");
            else if (x instanceof Object[] nested) b.append(arrayText(nested));
            else {
                Object p = param(x);
                String s = p instanceof byte[] bytes ? "\\x" + HexFormat.of().formatHex(bytes)
                        : p instanceof Boolean bo ? (bo ? "t" : "f") : p.toString();
                b.append('"').append(s.replace("\\", "\\\\").replace("\"", "\\\"")).append('"');
            }
        }
        return b.append('}').toString();
    }

    static byte[] bytes(Object cell) {
        if (cell == null) return null;
        if (cell instanceof byte[] b) return b;
        return ((String) cell).getBytes(StandardCharsets.UTF_8);
    }

    static ResultSet unsupported() throws SQLException {
        throw new java.sql.SQLFeatureNotSupportedException("not supported by Memoria's embedded driver", "0A000");
    }
}
