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

import java.sql.ResultSetMetaData;
import java.sql.SQLException;
import java.sql.Types;

/** java.sql.ResultSetMetaData's implementation (behind Proxies): names and pgjdbc's types per OID. */
public final class JdbcResultSetMetaData {
    private final String[] names;
    private final int[] oids;

    JdbcResultSetMetaData(String[] names, int[] oids) {
        this.names = names;
        this.oids = oids;
    }

    private int at(int i) throws SQLException {
        if (i < 1 || i > names.length) {
            throw new SQLException("The column index is out of range: " + i + ", number of columns: " + names.length + ".", "22023");
        }
        return i - 1;
    }

    public int getColumnCount() {
        return names.length;
    }

    public String getColumnName(int i) throws SQLException {
        return names[at(i)];
    }

    public String getColumnLabel(int i) throws SQLException {
        return names[at(i)];
    }

    public int getColumnType(int i) throws SQLException {
        return Values.info(oids[at(i)]).sqlType();
    }

    public String getColumnTypeName(int i) throws SQLException {
        return Values.info(oids[at(i)]).name();
    }

    public String getColumnClassName(int i) throws SQLException {
        return Values.info(oids[at(i)]).className();
    }

    /** The type's OID (pgjdbc's PGResultSetMetaData has it as getColumnType's source). */
    public int getColumnOid(int i) throws SQLException {
        return oids[at(i)];
    }

    public int isNullable(int i) throws SQLException {
        at(i);
        return ResultSetMetaData.columnNullableUnknown;
    }

    public boolean isAutoIncrement(int i) throws SQLException {
        at(i);
        return false;
    }

    public boolean isCaseSensitive(int i) throws SQLException {
        int t = getColumnType(i);
        return t == Types.VARCHAR || t == Types.CHAR || t == Types.OTHER;
    }

    public boolean isSearchable(int i) throws SQLException {
        at(i);
        return true;
    }

    public boolean isCurrency(int i) throws SQLException {
        at(i);
        return false;
    }

    public boolean isSigned(int i) throws SQLException {
        int t = getColumnType(i);
        return t == Types.SMALLINT || t == Types.INTEGER || t == Types.BIGINT || t == Types.REAL || t == Types.DOUBLE || t == Types.NUMERIC;
    }

    public int getColumnDisplaySize(int i) throws SQLException {
        at(i);
        return Integer.MAX_VALUE;
    }

    public int getPrecision(int i) throws SQLException {
        at(i);
        return 0;
    }

    public int getScale(int i) throws SQLException {
        at(i);
        return 0;
    }

    public String getSchemaName(int i) throws SQLException {
        at(i);
        return "";
    }

    public String getTableName(int i) throws SQLException {
        at(i);
        return "";
    }

    public String getCatalogName(int i) throws SQLException {
        at(i);
        return "";
    }

    public boolean isReadOnly(int i) throws SQLException {
        at(i);
        return false;
    }

    public boolean isWritable(int i) throws SQLException {
        at(i);
        return true;
    }

    public boolean isDefinitelyWritable(int i) throws SQLException {
        at(i);
        return false;
    }
}
