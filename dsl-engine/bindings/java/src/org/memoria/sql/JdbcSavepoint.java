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

import java.sql.SQLException;

/** java.sql.Savepoint's implementation (behind Proxies). */
public final class JdbcSavepoint {
    private final int id;
    private final String name;

    JdbcSavepoint(int id, String name) {
        this.id = id;
        this.name = name;
    }

    String sqlName() {
        return name == null ? "jdbc_savepoint_" + id : "\"" + name.replace("\"", "\"\"") + "\"";
    }

    public int getSavepointId() throws SQLException {
        if (name != null) throw new SQLException("Cannot retrieve the id of a named savepoint.", "3B000");
        return id;
    }

    public String getSavepointName() throws SQLException {
        if (name == null) throw new SQLException("Cannot retrieve the name of an unnamed savepoint.", "3B000");
        return name;
    }
}
