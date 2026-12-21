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

// The Drools side of the CEP benchmark (docs/sql-engine-design.md, 8.2, I6): the
// events of benchmarks/cep_bench.cpp (the same generator), stepped through
// alerts.drl in batches, the window's expiry as retractions.
//
//   java -cp target/classes:target/lib/* CepBench EVENTS BATCH [alerts-out]

import java.io.PrintWriter;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

import org.kie.api.KieBase;
import org.kie.api.definition.type.FactType;
import org.kie.api.io.ResourceType;
import org.kie.api.runtime.KieSession;
import org.kie.api.runtime.rule.FactHandle;
import org.kie.internal.utils.KieHelper;

public class CepBench {
    static final int ACCOUNTS = 100;
    static final long WINDOW = 60;
    static final int PER_SECOND = 20;

    record Event(long id, long acct, long amount, long ts) {}

    static List<Event> events(int n) {
        List<Event> r = new ArrayList<>(n);
        long x = 12345;
        for (int i = 0; i < n; i++) {
            x = x * 6364136223846793005L + 1442695040888963407L;
            long acct = Long.remainderUnsigned(x >>> 33, ACCOUNTS);
            long amount = Long.remainderUnsigned(x >>> 13, 1000);
            r.add(new Event(i, acct, amount, i / PER_SECOND));
        }
        return r;
    }

    static long[] run(KieBase kb, List<Event> evs, int batch, String out) throws Exception {
        FactType txT = kb.getFactType("memoria.cep", "Tx");
        FactType trT = kb.getFactType("memoria.cep", "Trusted");
        FactType alT = kb.getFactType("memoria.cep", "Alert");
        KieSession s = kb.newKieSession();
        for (int a = 0; a < ACCOUNTS; a += 10) {
            Object t = trT.newInstance();
            trT.set(t, "acct", (long) a);
            s.insert(t);
        }
        s.fireAllRules();
        ArrayDeque<Object[]> window = new ArrayDeque<>();   // {ts, handle}
        final long t0 = System.nanoTime();
        for (int i = 0; i < evs.size(); i += batch) {
            final int end = Math.min(evs.size(), i + batch);
            for (int j = i; j < end; j++) {
                Event e = evs.get(j);
                Object t = txT.newInstance();
                txT.set(t, "id", e.id());
                txT.set(t, "acct", e.acct());
                txT.set(t, "amount", e.amount());
                txT.set(t, "ts", e.ts());
                window.add(new Object[]{e.ts(), s.insert(t)});
            }
            final long now = evs.get(end - 1).ts();
            while (!window.isEmpty() && (long) window.peekFirst()[0] < now - WINDOW) {
                s.delete((FactHandle) window.pollFirst()[1]);
            }
            s.fireAllRules();
        }
        final long ns = System.nanoTime() - t0;
        List<String> alerts = new ArrayList<>();
        for (Object o: s.getObjects(o -> o.getClass().getName().equals("memoria.cep.Alert"))) {
            alerts.add(alT.get(o, "acct") + "\t" + alT.get(o, "id"));
        }
        s.dispose();
        if (out != null) {
            Collections.sort(alerts);
            try (PrintWriter w = new PrintWriter(out)) {
                for (String l: alerts) w.println(l);
            }
        }
        return new long[]{ns, alerts.size()};
    }

    public static void main(String[] args) throws Exception {
        final int n = Integer.parseInt(args[0]);
        final int batch = Integer.parseInt(args[1]);
        final String out = args.length > 2 ? args[2] : null;
        String drl = new String(CepBench.class.getResourceAsStream("/alerts.drl").readAllBytes());
        KieBase kb = new KieHelper().addContent(drl, ResourceType.DRL).build();
        List<Event> evs = events(n);
        run(kb, evs, batch, null);   // the JVM's warm-up
        long[] r = run(kb, evs, batch, out);
        System.out.printf("drools events %d batch %d: %.1f ms, %.2f us/event, %.0f events/s, alerts %d%n", n, batch,
                          r[0] / 1e6, r[0] / 1e3 / n, n / (r[0] / 1e9), r[1]);
    }
}
