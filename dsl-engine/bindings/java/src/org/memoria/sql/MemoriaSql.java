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
import java.sql.DriverManager;
import java.sql.SQLException;
import java.util.Properties;

/**
 * Memoria's SQL engine for Java (docs/sql-capi-design.md, F4): a connection
 * by its URL, the engine in this process for {@code jdbc:memoria:...}, pgjdbc
 * for {@code jdbc:postgresql://...} (msqld or PostgreSQL), so a program moves
 * between the two by its URL.
 */
public final class MemoriaSql {
    private MemoriaSql() {}

    public static Connection connect(String url) throws SQLException {
        return connect(url, new Properties());
    }

    public static Connection connect(String url, Properties info) throws SQLException {
        if (url.startsWith(MemoriaDriver.PREFIX)) return new MemoriaDriver().connect(url, info);
        return DriverManager.getConnection(url, info);
    }

    /** libmsql's version. */
    public static String version() {
        return Native.version();
    }
}
