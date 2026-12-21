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
import java.sql.Array;
import java.sql.Date;
import java.sql.ResultSet;
import java.sql.ResultSetMetaData;
import java.sql.SQLException;
import java.sql.SQLWarning;
import java.sql.Statement;
import java.sql.Time;
import java.sql.Timestamp;
import java.time.LocalDate;
import java.time.LocalDateTime;
import java.time.LocalTime;
import java.time.OffsetDateTime;
import java.time.ZoneOffset;
import java.util.UUID;

/**
 * java.sql.ResultSet's implementation (behind Proxies): a statement's rows,
 * forward only. A getter by label goes to the one by index (Proxies).
 */
public final class JdbcResultSet {
    private final Native.Result r;
    private final Object statement;
    private final int size;
    private int row = -1;
    private boolean closed;
    private boolean wasNull;
    private int fetchSize;

    JdbcResultSet(Native.Result r, Object statement, int maxRows) {
        this.r = r;
        this.statement = statement;
        this.size = maxRows > 0 ? Math.min(maxRows, r.rows.size()) : r.rows.size();
    }

    private void check() throws SQLException {
        if (closed) throw new SQLException("This ResultSet is closed.", "55000");
    }

    private Object cell(int i) throws SQLException {
        check();
        if (row < 0 || row >= size) throw new SQLException("ResultSet not positioned properly, perhaps you need to call next.", "24000");
        if (i < 1 || i > r.names.length) {
            throw new SQLException("The column index is out of range: " + i + ", number of columns: " + r.names.length + ".", "22023");
        }
        Object c = r.rows.get(row)[i - 1];
        wasNull = c == null;
        return c;
    }

    private int oid(int i) {
        return r.oids[i - 1];
    }

    public boolean next() throws SQLException {
        check();
        if (row < size) row++;
        return row < size;
    }

    public void close() {
        closed = true;
    }

    public boolean isClosed() {
        return closed;
    }

    public boolean wasNull() throws SQLException {
        check();
        return wasNull;
    }

    public int findColumn(String label) throws SQLException {
        check();
        for (int i = 0; i < r.names.length; i++) {
            if (r.names[i].equalsIgnoreCase(label)) return i + 1;
        }
        throw new SQLException("The column name " + label + " was not found in this ResultSet.", "42703");
    }

    public ResultSetMetaData getMetaData() throws SQLException {
        check();
        return Proxies.make(ResultSetMetaData.class, new JdbcResultSetMetaData(r.names, r.oids));
    }

    public String getString(int i) throws SQLException {
        return Values.text(cell(i));
    }

    public String getNString(int i) throws SQLException {
        return getString(i);
    }

    public boolean getBoolean(int i) throws SQLException {
        Object c = cell(i);
        if (c == null) return false;
        String t = Values.text(c).trim();
        if (oid(i) == 16) return Values.bool(t);
        if (t.equalsIgnoreCase("t") || t.equalsIgnoreCase("true") || t.equals("1") || t.equalsIgnoreCase("yes") || t.equalsIgnoreCase("on")) {
            return true;
        }
        if (t.equalsIgnoreCase("f") || t.equalsIgnoreCase("false") || t.equals("0") || t.equalsIgnoreCase("no") || t.equalsIgnoreCase("off")) {
            return false;
        }
        throw new SQLException("Cannot cast to boolean: \"" + t + "\"", "22018");
    }

    public long getLong(int i) throws SQLException {
        Object c = cell(i);
        return c == null ? 0 : Values.integer(Values.text(c), oid(i));
    }

    public int getInt(int i) throws SQLException {
        long v = getLong(i);
        if (v < Integer.MIN_VALUE || v > Integer.MAX_VALUE) throw new SQLException("Bad value for type int : " + v, "22003");
        return (int) v;
    }

    public short getShort(int i) throws SQLException {
        long v = getLong(i);
        if (v < Short.MIN_VALUE || v > Short.MAX_VALUE) throw new SQLException("Bad value for type short : " + v, "22003");
        return (short) v;
    }

    public byte getByte(int i) throws SQLException {
        long v = getLong(i);
        if (v < Byte.MIN_VALUE || v > Byte.MAX_VALUE) throw new SQLException("Bad value for type byte : " + v, "22003");
        return (byte) v;
    }

    public double getDouble(int i) throws SQLException {
        Object c = cell(i);
        return c == null ? 0 : Values.real(Values.text(c));
    }

    public float getFloat(int i) throws SQLException {
        return (float) getDouble(i);
    }

    public BigDecimal getBigDecimal(int i) throws SQLException {
        Object c = cell(i);
        if (c == null) return null;
        try {
            return new BigDecimal(Values.text(c));
        } catch (NumberFormatException e) {
            throw new SQLException("Bad value for type BigDecimal : " + c, "22003");
        }
    }

    public byte[] getBytes(int i) throws SQLException {
        return Values.bytes(cell(i));
    }

    public Date getDate(int i) throws SQLException {
        Object c = cell(i);
        return c == null ? null : Values.date(Values.text(c), oid(i));
    }

    public Time getTime(int i) throws SQLException {
        Object c = cell(i);
        return c == null ? null : Values.time(Values.text(c));
    }

    public Timestamp getTimestamp(int i) throws SQLException {
        Object c = cell(i);
        return c == null ? null : Values.timestamp(Values.text(c), oid(i));
    }

    public Array getArray(int i) throws SQLException {
        Object c = cell(i);
        if (c == null) return null;
        Integer elem = Values.ARRAYS.get(oid(i));
        if (elem == null) throw new SQLException("Cannot convert the column of type " + Values.info(oid(i)).name() + " to Array.", "22023");
        return Proxies.make(Array.class, new JdbcArray(elem, (String) c, null));
    }

    public Object getObject(int i) throws SQLException {
        return Values.object(cell(i), oid(i));
    }

    public <T> T getObject(int i, Class<T> type) throws SQLException {
        Object c = cell(i);
        if (c == null) return null;
        String t = Values.text(c);
        Object v;
        if (type == String.class) v = t;
        else if (type == Integer.class) v = getInt(i);
        else if (type == Long.class) v = getLong(i);
        else if (type == Short.class) v = getShort(i);
        else if (type == Double.class) v = getDouble(i);
        else if (type == Float.class) v = getFloat(i);
        else if (type == BigDecimal.class) v = getBigDecimal(i);
        else if (type == Boolean.class) v = getBoolean(i);
        else if (type == byte[].class) v = getBytes(i);
        else if (type == Date.class) v = getDate(i);
        else if (type == Time.class) v = getTime(i);
        else if (type == Timestamp.class) v = getTimestamp(i);
        else if (type == Array.class) v = getArray(i);
        else if (type == LocalDate.class) v = LocalDate.parse(t);
        else if (type == LocalTime.class) v = LocalTime.parse(t);
        else if (type == LocalDateTime.class) v = getTimestamp(i).toLocalDateTime();
        else if (type == OffsetDateTime.class) v = getTimestamp(i).toInstant().atOffset(ZoneOffset.UTC);
        else if (type == UUID.class) v = UUID.fromString(t);
        else throw new SQLException("conversion to " + type + " from " + Values.info(oid(i)).name() + " not supported", "22023");
        return type.cast(v);
    }

    public int getRow() throws SQLException {
        check();
        return row >= 0 && row < size ? row + 1 : 0;
    }

    public boolean isBeforeFirst() throws SQLException {
        check();
        return row < 0 && size > 0;
    }

    public boolean isAfterLast() throws SQLException {
        check();
        return row >= size && size > 0;
    }

    public boolean isFirst() throws SQLException {
        check();
        return row == 0 && size > 0;
    }

    public boolean isLast() throws SQLException {
        check();
        return row == size - 1 && size > 0;
    }

    public int getType() {
        return ResultSet.TYPE_FORWARD_ONLY;
    }

    public int getConcurrency() {
        return ResultSet.CONCUR_READ_ONLY;
    }

    public int getHoldability() {
        return ResultSet.HOLD_CURSORS_OVER_COMMIT;
    }

    public int getFetchDirection() {
        return ResultSet.FETCH_FORWARD;
    }

    public void setFetchDirection(int direction) throws SQLException {
        if (direction != ResultSet.FETCH_FORWARD) throw new SQLException("Operation requires a scrollable ResultSet, but this ResultSet is FORWARD_ONLY.", "24000");
    }

    public void setFetchSize(int rows) {
        fetchSize = rows;
    }

    public int getFetchSize() {
        return fetchSize;
    }

    public Statement getStatement() {
        return statement instanceof Statement s ? s : null;
    }

    public SQLWarning getWarnings() {
        return null;
    }

    public void clearWarnings() {}

    public String getCursorName() {
        return null;
    }
}
