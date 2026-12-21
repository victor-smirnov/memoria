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
import java.util.List;

/** java.sql.Array's implementation (behind Proxies): PostgreSQL's array text, its elements as pgjdbc gives them. */
public final class JdbcArray {
    private final int elem;
    private final String text;

    JdbcArray(int elem, String text, Object unused) {
        this.elem = elem;
        this.text = text;
    }

    public Object getArray() throws SQLException {
        return toJava(Values.parseArray(text));
    }

    private Object toJava(List<Object> xs) throws SQLException {
        boolean nested = !xs.isEmpty() && xs.get(0) instanceof List;
        Class<?> c = nested ? java.lang.reflect.Array.newInstance(Values.elementClass(elem), 0).getClass() : Values.elementClass(elem);
        Object out = java.lang.reflect.Array.newInstance(c, xs.size());
        for (int i = 0; i < xs.size(); i++) {
            Object x = xs.get(i);
            @SuppressWarnings("unchecked")
            Object v = x instanceof List<?> l ? toJava((List<Object>) l) : Values.element((String) x, elem);
            java.lang.reflect.Array.set(out, i, v);
        }
        return out;
    }

    public int getBaseType() {
        return Values.info(elem).sqlType();
    }

    public String getBaseTypeName() {
        return Values.info(elem).name();
    }

    public void free() {}

    @Override
    public String toString() {
        return text;
    }
}
