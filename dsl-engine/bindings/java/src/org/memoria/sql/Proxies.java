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

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.sql.SQLException;
import java.sql.SQLFeatureNotSupportedException;
import java.util.Arrays;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;

/**
 * A JDBC interface over an implementation that has only the methods it
 * supports (docs/sql-capi-design.md, F4): a call goes to the implementation's
 * public method of the same name and parameters; a ResultSet's getter by label
 * to the one by index (findColumn); a default method runs as defined; the rest
 * throws SQLFeatureNotSupportedException.
 */
final class Proxies {
    private Proxies() {}

    private static final Object NONE = new Object();
    private record Key(Class<?> impl, Method m) {}

    private static final Map<Key, Object> TARGETS = new ConcurrentHashMap<>();

    static <T> T make(Class<T> iface, Object impl) {
        return iface.cast(Proxy.newProxyInstance(Proxies.class.getClassLoader(), new Class<?>[] {iface}, new Handler(iface, impl)));
    }

    /** The implementation behind a proxy made here (or the object itself). */
    static Object implOf(Object o) {
        if (o != null && Proxy.isProxyClass(o.getClass()) && Proxy.getInvocationHandler(o) instanceof Handler h) return h.impl;
        return o;
    }

    private static Object target(Class<?> implClass, Method m) {
        return TARGETS.computeIfAbsent(new Key(implClass, m), key -> {
            Method k = key.m();
            try {
                Method t = implClass.getMethod(k.getName(), k.getParameterTypes());
                t.setAccessible(true);
                return t;
            } catch (NoSuchMethodException e) {
                Class<?>[] p = k.getParameterTypes();
                if (p.length > 0 && p[0] == String.class) {
                    Class<?>[] q = p.clone();
                    q[0] = int.class;
                    try {
                        Method t = implClass.getMethod(k.getName(), q);
                        Method find = implClass.getMethod("findColumn", String.class);
                        t.setAccessible(true);
                        find.setAccessible(true);
                        return new Method[] {t, find};
                    } catch (NoSuchMethodException ignored) {
                        // not by label either
                    }
                }
                return NONE;
            }
        });
    }

    private static final class Handler implements InvocationHandler {
        final Class<?> iface;
        final Object impl;

        Handler(Class<?> iface, Object impl) {
            this.iface = iface;
            this.impl = impl;
        }

        @Override
        public Object invoke(Object proxy, Method m, Object[] args) throws Throwable {
            switch (m.getName()) {
                case "equals":
                    if (args != null && args.length == 1 && m.getParameterTypes()[0] == Object.class) return proxy == args[0];
                    break;
                case "hashCode":
                    if (args == null) return System.identityHashCode(proxy);
                    break;
                case "toString":
                    if (args == null) return impl.toString();
                    break;
                case "unwrap":
                    if (args != null && args.length == 1) {
                        Class<?> c = (Class<?>) args[0];
                        if (c.isInstance(proxy)) return proxy;
                        if (c.isInstance(impl)) return impl;
                        throw new SQLException("Cannot unwrap to " + c.getName());
                    }
                    break;
                case "isWrapperFor":
                    if (args != null && args.length == 1) {
                        Class<?> c = (Class<?>) args[0];
                        return c.isInstance(proxy) || c.isInstance(impl);
                    }
                    break;
                default:
                    break;
            }
            Object t = target(impl.getClass(), m);
            try {
                if (t instanceof Method direct) return direct.invoke(impl, args);
                if (t instanceof Method[] byLabel) {
                    Object[] a = Arrays.copyOf(args, args.length);
                    a[0] = byLabel[1].invoke(impl, args[0]);
                    return byLabel[0].invoke(impl, a);
                }
            } catch (InvocationTargetException e) {
                throw e.getCause();
            }
            if (m.isDefault()) return InvocationHandler.invokeDefault(proxy, m, args);
            throw new SQLFeatureNotSupportedException(
                    iface.getSimpleName() + "." + m.getName() + " is not supported by Memoria's embedded driver", "0A000");
        }
    }
}
