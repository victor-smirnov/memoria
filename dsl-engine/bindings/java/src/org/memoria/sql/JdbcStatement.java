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
import java.sql.BatchUpdateException;
import java.sql.Connection;
import java.sql.Date;
import java.sql.ResultSet;
import java.sql.ResultSetMetaData;
import java.sql.SQLException;
import java.sql.SQLWarning;
import java.sql.Time;
import java.sql.Timestamp;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/**
 * java.sql.Statement's and PreparedStatement's implementation (behind
 * Proxies). A prepared statement of one statement is prepared once and bound
 * at each run; a text of several statements runs as a script.
 */
public final class JdbcStatement {
    private static final Object UNSET = new Object();

    private final JdbcConnection conn;
    private final String sql;
    private Object self;
    private Native.Stmt prepared;
    private boolean script;
    private Object[] params = new Object[0];
    private final List<Object[]> batch = new ArrayList<>();
    private final List<String> sqlBatch = new ArrayList<>();
    private List<Native.Result> results = List.of();
    private int at;
    private ResultSet current;
    private boolean closed;
    private SQLWarning warnings;
    private int fetchSize;
    private int maxRows;
    private int queryTimeout;
    private boolean closeOnCompletion;
    private boolean poolable;

    JdbcStatement(JdbcConnection conn, String sql) throws SQLException {
        this.conn = conn;
        this.sql = sql;
        if (sql != null) {
            boolean[] more = {false};
            prepared = conn.db.prepareFirst(sql, more);
            if (prepared == null || more[0]) {
                if (prepared != null) prepared.close();
                prepared = null;
                script = true;
            } else {
                params = new Object[prepared.paramCount()];
                Arrays.fill(params, UNSET);
            }
        }
        conn.statements.add(this);
    }

    <T> T proxy(Class<T> iface) {
        T p = Proxies.make(iface, this);
        self = p;
        return p;
    }

    private void check() throws SQLException {
        if (closed) throw new SQLException("This statement has been closed.", "55000");
        conn.check();
    }

    private void warn(List<Native.Result> rs) {
        for (Native.Result r : rs) {
            for (String[] n : r.notices) {
                SQLWarning w = new SQLWarning(n[2], n[1]);
                if (warnings == null) warnings = w;
                else warnings.setNextWarning(w);
            }
        }
    }

    private boolean show(List<Native.Result> rs) throws SQLException {
        if (current != null) current.close();
        results = rs;
        at = 0;
        warn(rs);
        return position();
    }

    private boolean position() {
        current = null;
        if (at < results.size() && results.get(at).rows != null) {
            current = Proxies.make(ResultSet.class, new JdbcResultSet(results.get(at), self, maxRows));
        }
        return current != null;
    }

    // ---- Statement

    public boolean execute(String text) throws SQLException {
        check();
        if (sql != null) throw new SQLException("Can't use query methods that take a query string on a PreparedStatement.", "42809");
        conn.beginIfNeeded();
        return show(conn.db.runScript(text));
    }

    public ResultSet executeQuery(String text) throws SQLException {
        if (!execute(text)) throw new SQLException("No results were returned by the query.", "02000");
        return current;
    }

    public int executeUpdate(String text) throws SQLException {
        return (int) executeLargeUpdate(text);
    }

    public long executeLargeUpdate(String text) throws SQLException {
        if (execute(text)) throw new SQLException("A result was returned when none was expected.", "0100E");
        return getLargeUpdateCount();
    }

    public ResultSet getResultSet() throws SQLException {
        check();
        return current;
    }

    public int getUpdateCount() throws SQLException {
        return (int) getLargeUpdateCount();
    }

    public long getLargeUpdateCount() throws SQLException {
        check();
        if (current != null || at >= results.size()) return -1;
        return results.get(at).changes;
    }

    public boolean getMoreResults() throws SQLException {
        check();
        if (current != null) current.close();
        if (at < results.size()) at++;
        return position();
    }

    public boolean getMoreResults(int current) throws SQLException {
        return getMoreResults();
    }

    public void addBatch(String text) throws SQLException {
        check();
        sqlBatch.add(text);
    }

    public void clearBatch() throws SQLException {
        check();
        sqlBatch.clear();
        batch.clear();
    }

    public int[] executeBatch() throws SQLException {
        check();
        conn.beginIfNeeded();
        List<Integer> counts = new ArrayList<>();
        try {
            if (sql == null) {
                for (String s : sqlBatch) {
                    List<Native.Result> rs = conn.db.runScript(s);
                    warn(rs);
                    counts.add(rs.isEmpty() ? 0 : (int) rs.get(rs.size() - 1).changes);
                }
            } else {
                for (Object[] p : batch) {
                    Native.Result r = runPrepared(p);
                    warn(List.of(r));
                    counts.add((int) r.changes);
                }
            }
        } catch (SQLException e) {
            int[] done = counts.stream().mapToInt(Integer::intValue).toArray();
            throw new BatchUpdateException(e.getMessage(), e.getSQLState(), done, e);
        } finally {
            sqlBatch.clear();
            batch.clear();
        }
        return counts.stream().mapToInt(Integer::intValue).toArray();
    }

    public long[] executeLargeBatch() throws SQLException {
        return Arrays.stream(executeBatch()).asLongStream().toArray();
    }

    public void close() throws SQLException {
        if (closed) return;
        if (current != null) current.close();
        // Refused inside a COPY stream's call (55000): still open (review Q-R29).
        if (prepared != null) prepared.close();
        prepared = null;
        closed = true;
        conn.statements.remove(this);
    }

    public boolean isClosed() {
        return closed;
    }

    public Connection getConnection() throws SQLException {
        check();
        return conn.self;
    }

    public SQLWarning getWarnings() throws SQLException {
        check();
        return warnings;
    }

    public void clearWarnings() throws SQLException {
        check();
        warnings = null;
    }

    public void setFetchSize(int rows) throws SQLException {
        check();
        if (rows < 0) throw new SQLException("Fetch size must be a value greater to or equal to 0.", "22023");
        fetchSize = rows;
    }

    public int getFetchSize() {
        return fetchSize;
    }

    public void setFetchDirection(int direction) throws SQLException {
        if (direction != ResultSet.FETCH_FORWARD) throw new SQLException("Invalid fetch direction constant: " + direction + ".", "22023");
    }

    public int getFetchDirection() {
        return ResultSet.FETCH_FORWARD;
    }

    public void setMaxRows(int rows) throws SQLException {
        check();
        if (rows < 0) throw new SQLException("Maximum number of rows must be a value grater than or equal to 0.", "22023");
        maxRows = rows;
    }

    public int getMaxRows() {
        return maxRows;
    }

    public void setLargeMaxRows(long rows) throws SQLException {
        setMaxRows((int) Math.min(rows, Integer.MAX_VALUE));
    }

    public long getLargeMaxRows() {
        return maxRows;
    }

    public void setQueryTimeout(int seconds) throws SQLException {
        if (seconds < 0) throw new SQLException("Query timeout must be a value greater than or equals to 0.", "22023");
        queryTimeout = seconds;
    }

    public int getQueryTimeout() {
        return queryTimeout;
    }

    public void setEscapeProcessing(boolean on) {}

    public void setCursorName(String name) {}

    public int getResultSetType() {
        return ResultSet.TYPE_FORWARD_ONLY;
    }

    public int getResultSetConcurrency() {
        return ResultSet.CONCUR_READ_ONLY;
    }

    public int getResultSetHoldability() {
        return ResultSet.HOLD_CURSORS_OVER_COMMIT;
    }

    public void setPoolable(boolean on) {
        poolable = on;
    }

    public boolean isPoolable() {
        return poolable;
    }

    public void closeOnCompletion() {
        closeOnCompletion = true;
    }

    public boolean isCloseOnCompletion() {
        return closeOnCompletion;
    }

    // ---- PreparedStatement

    private Native.Result runPrepared(Object[] p) throws SQLException {
        for (int i = 0; i < p.length; i++) {
            if (p[i] == UNSET) throw new SQLException("No value specified for parameter " + (i + 1) + ".", "22023");
        }
        prepared.bind(Arrays.asList(p));
        return prepared.run();
    }

    public boolean execute() throws SQLException {
        check();
        conn.beginIfNeeded();
        if (script) return show(conn.db.runScript(sql));
        return show(List.of(runPrepared(params)));
    }

    public ResultSet executeQuery() throws SQLException {
        if (!execute()) throw new SQLException("No results were returned by the query.", "02000");
        return current;
    }

    public int executeUpdate() throws SQLException {
        return (int) executeLargeUpdate();
    }

    public long executeLargeUpdate() throws SQLException {
        if (execute()) throw new SQLException("A result was returned when none was expected.", "0100E");
        return getLargeUpdateCount();
    }

    public void addBatch() throws SQLException {
        check();
        batch.add(params.clone());
    }

    public void clearParameters() throws SQLException {
        check();
        Arrays.fill(params, UNSET);
    }

    public ResultSetMetaData getMetaData() throws SQLException {
        check();
        if (prepared == null || prepared.columnCount() == 0) return null;
        int n = prepared.columnCount();
        String[] names = new String[n];
        int[] oids = new int[n];
        for (int c = 0; c < n; c++) {
            names[c] = prepared.columnName(c);
            oids[c] = prepared.columnType(c);
        }
        return Proxies.make(ResultSetMetaData.class, new JdbcResultSetMetaData(names, oids));
    }

    private void set(int i, Object value) throws SQLException {
        check();
        if (i < 1 || i > params.length) {
            throw new SQLException("The column index is out of range: " + i + ", number of columns: " + params.length + ".", "22023");
        }
        params[i - 1] = value;
    }

    public void setNull(int i, int sqlType) throws SQLException {
        set(i, null);
    }

    public void setNull(int i, int sqlType, String typeName) throws SQLException {
        set(i, null);
    }

    public void setBoolean(int i, boolean x) throws SQLException {
        set(i, x);
    }

    public void setByte(int i, byte x) throws SQLException {
        set(i, (long) x);
    }

    public void setShort(int i, short x) throws SQLException {
        set(i, (long) x);
    }

    public void setInt(int i, int x) throws SQLException {
        set(i, (long) x);
    }

    public void setLong(int i, long x) throws SQLException {
        set(i, x);
    }

    public void setFloat(int i, float x) throws SQLException {
        set(i, (double) x);
    }

    public void setDouble(int i, double x) throws SQLException {
        set(i, x);
    }

    public void setBigDecimal(int i, BigDecimal x) throws SQLException {
        set(i, Values.param(x));
    }

    public void setString(int i, String x) throws SQLException {
        set(i, x);
    }

    public void setBytes(int i, byte[] x) throws SQLException {
        set(i, x);
    }

    public void setDate(int i, Date x) throws SQLException {
        set(i, Values.param(x));
    }

    public void setTime(int i, Time x) throws SQLException {
        set(i, Values.param(x));
    }

    public void setTimestamp(int i, Timestamp x) throws SQLException {
        set(i, Values.param(x));
    }

    public void setArray(int i, Array x) throws SQLException {
        set(i, x == null ? null : x.toString());
    }

    public void setObject(int i, Object x) throws SQLException {
        set(i, Values.param(x));
    }

    public void setObject(int i, Object x, int sqlType) throws SQLException {
        set(i, Values.param(x));
    }

    public void setObject(int i, Object x, int sqlType, int scale) throws SQLException {
        set(i, Values.param(x));
    }

    @Override
    public String toString() {
        return sql == null ? "Statement" : sql;
    }
}
