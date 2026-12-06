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

/** An error of the engine: its message, SQLSTATE and position (1-based, in characters of the statement; 0: none). */
public class MemoriaSqlException extends SQLException {
    private static final long serialVersionUID = 1L;
    private final int position;
    private final String detail;

    public MemoriaSqlException(String message, String sqlState, int position) {
        this(message, sqlState, position, "");
    }

    /** The detail ("" or null: none) follows the message as pgjdbc's: "\n  Detail: ...". */
    public MemoriaSqlException(String message, String sqlState, int position, String detail) {
        super(detail == null || detail.isEmpty() ? message : message + "\n  Detail: " + detail, sqlState);
        this.position = position;
        this.detail = detail == null || detail.isEmpty() ? null : detail;
    }

    /** PostgreSQL's DETAIL field (pgjdbc's ServerErrorMessage.getDetail()), or null. */
    public String getDetail() {
        return detail;
    }

    public int getPosition() {
        return position;
    }
}
