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

// V4's Java clients (docs/sql-testing-plan.md): values.py's program through
// pgjdbc (BACKEND pgjdbc, the PG* variables) or memoria-sql's JDBC in memory
// (BACKEND package); getObject's value and getString's text.
//
//   java -cp memoria-sql.jar:postgresql.jar Values.java BACKEND MATRIX

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.sql.Array;
import java.sql.Connection;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.HexFormat;
import java.util.List;

import org.memoria.sql.MemoriaSql;

public class Values {
    static String digest(byte[] b) throws Exception {
        return HexFormat.of().formatHex(MessageDigest.getInstance("SHA-1").digest(b)).substring(0, 16);
    }

    static String show(Object x) throws Exception {
        if (x == null) return "null";
        if (x instanceof byte[] b) return b.length > 200 ? "bytes len=" + b.length + " sha1=" + digest(b) : "bytes:" + HexFormat.of().formatHex(b);
        if (x instanceof String s) {
            return s.length() > 200 ? "String len=" + s.length() + " sha1=" + digest(s.getBytes(StandardCharsets.UTF_8)) : "\"" + s + "\"";
        }
        if (x instanceof Object[] a) {
            List<String> p = new ArrayList<>();
            for (Object o : a) p.add(show(o));
            return a.getClass().getComponentType().getSimpleName() + "[" + String.join(", ", p) + "]";
        }
        if (x instanceof Array a) return "Array(" + a.getBaseTypeName() + ")" + show(a.getArray());
        return x.getClass().getSimpleName() + ":" + x;
    }

    static String failure(Exception e) {
        if (e instanceof SQLException s && s.getSQLState() != null) return "ERROR " + s.getSQLState();
        String m = String.valueOf(e.getMessage());
        return "CLIENT " + e.getClass().getSimpleName() + ": " + m.split("\n")[0];
    }

    public static void main(String[] args) throws Exception {
        String url = args[0].equals("package") ? "jdbc:memoria:"
                : "jdbc:postgresql://" + System.getenv("PGHOST") + ":" + System.getenv("PGPORT") + "/" + System.getenv("PGDATABASE")
                        + "?user=" + System.getenv("PGUSER");
        Connection c = MemoriaSql.connect(url);
        Statement s = c.createStatement();
        // The matrix's tables: a run of one type each.
        List<String> types = new ArrayList<>();
        List<List<String[]>> values = new ArrayList<>();
        int number = 0;
        for (String ln : Files.readAllLines(Path.of(args[1]), StandardCharsets.UTF_8)) {
            if (ln.isEmpty() || ln.startsWith("#")) continue;
            int tab = ln.indexOf('\t');
            String type = ln.substring(0, tab);
            if (types.isEmpty() || !types.get(types.size() - 1).equals(type)) {
                types.add(type);
                values.add(new ArrayList<>());
            }
            values.get(values.size() - 1).add(new String[] {String.valueOf(++number), ln.substring(tab + 1)});
        }
        for (int k = 0; k < types.size(); k++) {
            String type = types.get(k);
            try {
                s.execute("CREATE TABLE v" + k + "(id int, x " + type + ")");
                s.execute("CREATE TABLE w" + k + "(id int, x " + type + ")");
            } catch (Exception e) {
                System.out.println(type + " create: " + failure(e));
                continue;
            }
            Integer oid = null;
            for (String[] v : values.get(k)) {
                String i = v[0], key = "#" + i + " " + type;
                try {
                    s.execute("INSERT INTO v" + k + " VALUES (" + i + ", " + v[1] + ")");
                    System.out.println(key + " in: ok");
                } catch (Exception e) {
                    System.out.println(key + " in: " + failure(e));
                    continue;
                }
                Object value;
                try (ResultSet rs = s.executeQuery("SELECT x FROM v" + k + " WHERE id = " + i)) {
                    rs.next();
                    value = rs.getObject(1);
                    System.out.println(key + " out: " + show(value));
                    System.out.println(key + " str: " + show(rs.getString(1)));
                    System.out.println(type + " jdbc: " + rs.getMetaData().getColumnType(1) + " " + rs.getMetaData().getColumnTypeName(1)
                            + " " + rs.getMetaData().getColumnClassName(1));
                } catch (Exception e) {
                    System.out.println(key + " out: " + failure(e));
                    continue;
                }
                String back;
                try (PreparedStatement p = c.prepareStatement("INSERT INTO w" + k + " VALUES (" + i + ", ?)")) {
                    p.setObject(1, value);
                    p.executeUpdate();
                    try (ResultSet rs = s.executeQuery("SELECT CASE WHEN v.x::text IS NOT DISTINCT FROM w.x::text THEN 'same' ELSE w.x::text END "
                            + "FROM v" + k + " v JOIN w" + k + " w ON v.id = w.id WHERE v.id = " + i)) {
                        rs.next();
                        String t = rs.getString(1);
                        back = "same".equals(t) ? "same" : show(t);
                    }
                } catch (Exception e) {
                    back = failure(e);
                }
                System.out.println(key + " back: " + back);
            }
        }
        c.close();
    }
}
