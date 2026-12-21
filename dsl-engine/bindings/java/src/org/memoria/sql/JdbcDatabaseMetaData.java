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

import java.sql.Connection;
import java.sql.ResultSet;

/**
 * java.sql.DatabaseMetaData's implementation (behind Proxies): the driver's
 * and the engine's names and the properties programs ask first. The catalog's
 * queries (getTables, getColumns, ...) are later (docs/sql-capi-design.md, F4).
 */
public final class JdbcDatabaseMetaData {
    private final JdbcConnection conn;

    JdbcDatabaseMetaData(JdbcConnection conn) {
        this.conn = conn;
    }

    public Connection getConnection() {
        return conn.self;
    }

    public String getURL() {
        return conn.url;
    }

    public String getUserName() {
        return "";
    }

    public String getDatabaseProductName() {
        return "Memoria";
    }

    public String getDatabaseProductVersion() {
        return Native.version();
    }

    public int getDatabaseMajorVersion() {
        return Integer.parseInt(Native.version().split("\\.")[0]);
    }

    public int getDatabaseMinorVersion() {
        return Integer.parseInt(Native.version().split("\\.")[1]);
    }

    public String getDriverName() {
        return "Memoria SQL embedded JDBC driver";
    }

    public String getDriverVersion() {
        return Native.version();
    }

    public int getDriverMajorVersion() {
        return MemoriaDriver.MAJOR;
    }

    public int getDriverMinorVersion() {
        return MemoriaDriver.MINOR;
    }

    public int getJDBCMajorVersion() {
        return 4;
    }

    public int getJDBCMinorVersion() {
        return 3;
    }

    public String getIdentifierQuoteString() {
        return "\"";
    }

    public String getSearchStringEscape() {
        return "\\";
    }

    public String getCatalogSeparator() {
        return ".";
    }

    public String getSchemaTerm() {
        return "schema";
    }

    public String getCatalogTerm() {
        return "database";
    }

    public boolean isReadOnly() {
        return false;
    }

    public boolean supportsTransactions() {
        return true;
    }

    public boolean supportsSavepoints() {
        return true;
    }

    public boolean supportsBatchUpdates() {
        return true;
    }

    public boolean supportsMultipleResultSets() {
        return true;
    }

    public boolean supportsGetGeneratedKeys() {
        return false;
    }

    public boolean supportsTransactionIsolationLevel(int level) {
        return level != Connection.TRANSACTION_NONE;
    }

    public int getDefaultTransactionIsolation() {
        return Connection.TRANSACTION_SERIALIZABLE;
    }

    public boolean supportsResultSetType(int type) {
        return type == ResultSet.TYPE_FORWARD_ONLY;
    }

    public boolean supportsResultSetConcurrency(int type, int concurrency) {
        return type == ResultSet.TYPE_FORWARD_ONLY && concurrency == ResultSet.CONCUR_READ_ONLY;
    }

    public boolean storesLowerCaseIdentifiers() {
        return true;
    }

    public boolean storesUpperCaseIdentifiers() {
        return false;
    }

    public boolean storesMixedCaseIdentifiers() {
        return false;
    }

    public boolean supportsMixedCaseQuotedIdentifiers() {
        return true;
    }
}
