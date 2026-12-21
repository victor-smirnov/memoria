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

// pgjdbc's DatabaseMetaData on one schema, dumped as text (docs/sql-pg-compat-design.md,
// P-e): run.py runs it against PostgreSQL and against msqld and compares the dumps.
// What is the server's own and not the schema's is left out or made the same: the
// user's name (USER), the types PostgreSQL has and the engine has not, the
// default isolation level (at least read committed).
//
//   java -cp postgresql.jar MetadataDump.java   (PGHOST, PGPORT, PGUSER, PGDATABASE)

import java.sql.*;
import java.util.*;

public class MetadataDump {
    static final Set<String> TYPES = Set.of("bool", "bytea", "int2", "int4", "int8", "float4", "float8", "numeric", "text",
            "varchar", "bpchar", "date", "time", "timestamp", "timestamptz", "interval", "oid", "name", "_int4", "_text");

    static String user;
    static StringBuilder out = new StringBuilder();

    static String norm(String s) {
        if (s == null) return "NULL";
        if (!user.isEmpty()) s = s.replace(user, "USER");
        return s;
    }

    // A result set: its labels, then its rows.
    static void dump(String title, ResultSet r) throws SQLException {
        ResultSetMetaData md = r.getMetaData();
        out.append("== ").append(title).append('\n');
        StringBuilder h = new StringBuilder();
        for (int i = 1; i <= md.getColumnCount(); i++) h.append(i > 1 ? "|" : "").append(md.getColumnLabel(i));
        out.append(h).append('\n');
        while (r.next()) {
            StringBuilder row = new StringBuilder();
            for (int i = 1; i <= md.getColumnCount(); i++) {
                row.append(i > 1 ? "|" : "").append(norm(r.getString(i)));
            }
            out.append(row).append('\n');
        }
        r.close();
    }

    static void value(String title, Object v) {
        out.append("== ").append(title).append(": ").append(v == null ? "NULL" : norm(v.toString())).append('\n');
    }

    interface Call {
        Object run() throws SQLException;
    }

    static void call(String title, Call c) {
        try {
            Object v = c.run();
            if (v instanceof ResultSet) dump(title, (ResultSet) v);
            else value(title, v);
        }
        catch (SQLException e) {
            out.append("== ").append(title).append(": error ").append(e.getSQLState()).append(" ").append(e.getMessage().split("\n")[0]).append('\n');
        }
    }

    public static void main(String[] args) throws Exception {
        String url = String.format("jdbc:postgresql://%s:%s/%s", System.getenv("PGHOST"), System.getenv("PGPORT"),
                System.getenv("PGDATABASE"));
        user = System.getenv("PGUSER");
        Properties p = new Properties();
        p.setProperty("user", user);
        try (Connection c = DriverManager.getConnection(url, p)) {
            try (Statement s = c.createStatement()) {
                for (String q: new String[] {
                        "CREATE TABLE md(id int PRIMARY KEY, name varchar(20) NOT NULL DEFAULT 'x', n numeric(10,2), t timestamp, "
                            + "b boolean, f float8, bt bytea, d date, tx text, ch char(3), sm smallint, bi bigint)",
                        "CREATE TABLE md2(a int, b int, c text, PRIMARY KEY (a, b), UNIQUE (c))",
                        "CREATE TABLE chk(x int CHECK (x > 0), y text)",
                        // FK4: foreign keys of both kinds of key, actions and deferrability.
                        "CREATE TABLE md3(id int PRIMARY KEY, mid int REFERENCES md ON DELETE CASCADE ON UPDATE SET NULL, a int, b int, "
                            + "CONSTRAINT md3_ab FOREIGN KEY (b, a) REFERENCES md2 (b, a) DEFERRABLE INITIALLY DEFERRED, "
                            + "c text REFERENCES md2 (c) ON DELETE RESTRICT)",
                        "CREATE INDEX md_name ON md(name)",
                        "CREATE UNIQUE INDEX md_n ON md(n, t)",
                        "CREATE VIEW md_v AS SELECT id, name FROM md"}) {
                    s.execute(q);
                }
            }
            DatabaseMetaData m = c.getMetaData();
            call("getTables", () -> m.getTables(null, "public", "%", null));
            call("getTables TABLE", () -> m.getTables(null, "public", "md%", new String[] {"TABLE"}));
            call("getTables VIEW", () -> m.getTables(null, "public", "%", new String[] {"VIEW"}));
            call("getColumns", () -> m.getColumns(null, "public", "%", "%"));
            call("getColumns md n", () -> m.getColumns(null, "public", "md", "n"));
            call("getPrimaryKeys md", () -> m.getPrimaryKeys(null, "public", "md"));
            call("getPrimaryKeys md2", () -> m.getPrimaryKeys(null, "public", "md2"));
            call("getPrimaryKeys chk", () -> m.getPrimaryKeys(null, "public", "chk"));
            call("getIndexInfo md", () -> m.getIndexInfo(null, "public", "md", false, false));
            call("getIndexInfo md unique", () -> m.getIndexInfo(null, "public", "md", true, false));
            call("getIndexInfo md2", () -> m.getIndexInfo(null, "public", "md2", false, false));
            call("getBestRowIdentifier md", () -> m.getBestRowIdentifier(null, "public", "md", DatabaseMetaData.bestRowSession, true));
            call("getBestRowIdentifier md2", () -> m.getBestRowIdentifier(null, "public", "md2", DatabaseMetaData.bestRowSession, true));
            call("getVersionColumns", () -> m.getVersionColumns(null, "public", "md"));
            call("getImportedKeys", () -> m.getImportedKeys(null, "public", "md"));
            call("getExportedKeys", () -> m.getExportedKeys(null, "public", "md"));
            call("getCrossReference", () -> m.getCrossReference(null, "public", "md", null, "public", "md2"));
            call("getImportedKeys md3", () -> m.getImportedKeys(null, "public", "md3"));
            call("getExportedKeys md2", () -> m.getExportedKeys(null, "public", "md2"));
            call("getCrossReference md2 md3", () -> m.getCrossReference(null, "public", "md2", null, "public", "md3"));
            call("getTablePrivileges", () -> m.getTablePrivileges(null, "public", "md"));
            call("getColumnPrivileges", () -> m.getColumnPrivileges(null, "public", "md", "id"));
            call("getSchemas", () -> m.getSchemas());
            call("getSchemas public", () -> m.getSchemas(null, "pub%"));
            call("getTableTypes", () -> m.getTableTypes());
            call("getProcedures", () -> m.getProcedures(null, "public", "%"));
            call("getFunctions", () -> m.getFunctions(null, "public", "%"));
            call("getProcedureColumns", () -> m.getProcedureColumns(null, "public", "%", "%"));
            call("getFunctionColumns", () -> m.getFunctionColumns(null, "public", "%", "%"));
            call("getUDTs", () -> m.getUDTs(null, "public", "%", null));
            call("getSuperTables", () -> m.getSuperTables(null, "public", "%"));
            call("getSuperTypes", () -> m.getSuperTypes(null, "public", "%"));
            call("getAttributes", () -> m.getAttributes(null, "public", "%", "%"));
            call("getPseudoColumns", () -> m.getPseudoColumns(null, "public", "%", "%"));
            call("getClientInfoProperties", () -> m.getClientInfoProperties());

            // getTypeInfo: the types both servers have.
            try (ResultSet r = m.getTypeInfo()) {
                ResultSetMetaData md = r.getMetaData();
                List<String> rows = new ArrayList<>();
                while (r.next()) {
                    if (!TYPES.contains(r.getString("TYPE_NAME"))) continue;
                    StringBuilder row = new StringBuilder();
                    for (int i = 1; i <= md.getColumnCount(); i++) row.append(i > 1 ? "|" : "").append(norm(r.getString(i)));
                    rows.add(row.toString());
                }
                Collections.sort(rows);
                out.append("== getTypeInfo\n");
                for (String row: rows) out.append(row).append('\n');
            }

            // The catalog: the connection's database among the server's.
            try (ResultSet r = m.getCatalogs()) {
                boolean found = false;
                while (r.next()) found |= r.getString(1).equals(c.getCatalog());
                value("getCatalogs has the connection's", found);
            }

            call("getUserName", () -> m.getUserName());
            call("getSQLKeywords", () -> m.getSQLKeywords().isEmpty() ? "none" : "some");
            call("getMaxColumnsInIndex", () -> m.getMaxColumnsInIndex());
            call("getMaxColumnNameLength", () -> m.getMaxColumnNameLength());
            call("getMaxTableNameLength", () -> m.getMaxTableNameLength());
            // The servers' own: PostgreSQL's read committed, Memoria's serializable (one
            // transaction at a time).
            call("getDefaultTransactionIsolation at least read committed",
                 () -> m.getDefaultTransactionIsolation() >= Connection.TRANSACTION_READ_COMMITTED);
            call("getIdentifierQuoteString", () -> m.getIdentifierQuoteString());
            call("supportsTransactions", () -> m.supportsTransactions());
            call("getNumericFunctions", () -> m.getNumericFunctions());
            call("getStringFunctions", () -> m.getStringFunctions());
            call("getCatalog", () -> c.getCatalog());
            call("getSchema", () -> c.getSchema());

            // ResultSetMetaData of a query over the tables: the columns' tables and types.
            try (Statement s = c.createStatement(); ResultSet r = s.executeQuery("SELECT md.*, md2.c FROM md, md2")) {
                ResultSetMetaData md = r.getMetaData();
                out.append("== ResultSetMetaData\n");
                for (int i = 1; i <= md.getColumnCount(); i++) {
                    out.append(String.join("|", md.getColumnLabel(i), md.getColumnTypeName(i), String.valueOf(md.getColumnType(i)),
                            md.getTableName(i), md.getSchemaName(i), String.valueOf(md.getPrecision(i)), String.valueOf(md.getScale(i)),
                            String.valueOf(md.isNullable(i)), String.valueOf(md.isAutoIncrement(i)), md.getColumnClassName(i)))
                       .append('\n');
                }
            }
        }
        System.out.print(out);
    }
}
