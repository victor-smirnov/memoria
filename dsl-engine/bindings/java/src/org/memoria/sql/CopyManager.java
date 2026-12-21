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

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.Reader;
import java.io.Writer;
import java.nio.ByteBuffer;
import java.nio.CharBuffer;
import java.nio.charset.CharsetEncoder;
import java.nio.charset.CoderResult;
import java.nio.charset.StandardCharsets;
import java.sql.Connection;
import java.sql.SQLException;

/**
 * pgjdbc's CopyManager over the embedded engine (docs/sql-copy-design.md):
 * COPY ... FROM STDIN with a stream as its data, COPY ... TO STDOUT into one;
 * each returns the rows copied. A Reader's and a Writer's text is UTF-8.
 * The stream's IOException is thrown as it is; the COPY failed (57014).
 */
public final class CopyManager {
    private final JdbcConnection conn;

    public CopyManager(Connection c) throws SQLException {
        this(c.unwrap(JdbcConnection.class));
    }

    CopyManager(JdbcConnection conn) {
        this.conn = conn;
    }

    public long copyIn(String sql, InputStream from) throws SQLException, IOException {
        return run(sql, 1, from, null);
    }

    public long copyIn(String sql, InputStream from, int bufferSize) throws SQLException, IOException {
        return run(sql, 1, from, null);
    }

    public long copyIn(String sql, Reader from) throws SQLException, IOException {
        return run(sql, 1, new Utf8Input(from), null);
    }

    public long copyOut(String sql, OutputStream to) throws SQLException, IOException {
        return run(sql, 2, null, to);
    }

    public long copyOut(String sql, Writer to) throws SQLException, IOException {
        // A chunk is a row: whole characters.
        return run(sql, 2, null, new OutputStream() {
            @Override
            public void write(int b) throws IOException {
                write(new byte[] {(byte) b}, 0, 1);
            }

            @Override
            public void write(byte[] b, int off, int len) throws IOException {
                to.write(new String(b, off, len, StandardCharsets.UTF_8));
            }
        });
    }

    private long run(String sql, int direction, InputStream in, OutputStream out) throws SQLException, IOException {
        conn.check();
        boolean[] more = {false};
        Native.Stmt st = conn.db.prepareFirst(sql, more);
        if (st == null || more[0]) {
            if (st != null) st.close();
            throw new SQLException("COPY takes one statement", "42601");
        }
        try {
            if (st.copyDirection() != direction) {
                throw new SQLException(direction == 1 ? "copyIn needs a COPY ... FROM STDIN" : "copyOut needs a COPY ... TO STDOUT", "42601");
            }
            conn.beginIfNeeded();
            return st.copy(in, out).changes;
        } finally {
            st.close();
        }
    }

    /** A Reader's text as UTF-8 bytes. */
    private static final class Utf8Input extends InputStream {
        private final Reader r;
        private final CharsetEncoder enc = StandardCharsets.UTF_8.newEncoder();
        private final CharBuffer chars = CharBuffer.allocate(8192);
        private final ByteBuffer bytes = ByteBuffer.allocate(32768);
        private boolean eof;
        private boolean flushed;

        Utf8Input(Reader r) {
            this.r = r;
            chars.flip();
            bytes.flip();
        }

        @Override
        public int read() throws IOException {
            byte[] one = new byte[1];
            return read(one, 0, 1) < 0 ? -1 : one[0] & 0xff;
        }

        @Override
        public int read(byte[] b, int off, int len) throws IOException {
            while (!bytes.hasRemaining()) {
                if (eof && !chars.hasRemaining()) return -1;
                if (!eof) {
                    chars.compact();
                    int n = r.read(chars);
                    chars.flip();
                    if (n < 0) eof = true;
                }
                if (flushed) return -1;
                bytes.clear();
                CoderResult cr = enc.encode(chars, bytes, eof);
                if (cr.isError()) cr.throwException();
                if (eof && !chars.hasRemaining()) {
                    enc.flush(bytes);
                    flushed = true;
                }
                bytes.flip();
            }
            int n = Math.min(len, bytes.remaining());
            bytes.get(b, off, n);
            return n;
        }
    }
}
