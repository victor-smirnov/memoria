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

// pg-boss (a job queue over PostgreSQL) against a server: msqld or PostgreSQL,
// the same expectations (tests/drivers/run.py; docs/sql-pgboss-design.md, PB6).
// Its schema installed by start(), queues of several policies, jobs sent,
// inserted, fetched, completed, failed into retry and a dead letter queue,
// cancelled, resumed, deleted, worked by a worker; its maintenance (supervise,
// the REINDEX it runs) and stop. Connection from the PG* variables.
//
//   node pg_boss_test.mjs NODE_MODULES

import assert from 'node:assert/strict';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const mods = process.argv[2];
const { PgBoss } = await import(pathToFileURL(path.join(mods, 'pg-boss', 'dist', 'index.js')).href);

const env = process.env;
const boss = new PgBoss({
    host: env.PGHOST, port: Number(env.PGPORT), user: env.PGUSER, database: env.PGDATABASE,
    supervise: false, schedule: false,
});
const errors = [];
boss.on('error', e => errors.push(e));

function log(step, what) {
    console.log(`${step}: ${typeof what === 'string' ? what : JSON.stringify(what)}`);
}

// The states of a queue's jobs, by count: { created: 2, completed: 3 }.
async function states(name) {
    const jobs = await boss.findJobs(name);
    const s = {};
    for (const j of jobs) s[j.state] = (s[j.state] ?? 0) + 1;
    return Object.fromEntries(Object.entries(s).sort());
}

async function until(what, fn, seconds = 30) {
    const end = Date.now() + seconds * 1000;
    for (;;) {
        if (await fn()) return;
        if (Date.now() > end) throw new Error(`timed out waiting for ${what}`);
        await new Promise(r => setTimeout(r, 200));
    }
}

try {
    await boss.start();
    log('start', 'schema installed');

    await boss.createQueue('std');
    await boss.createQueue('short', { policy: 'short' });
    await boss.createQueue('part', { partition: true });
    await boss.createQueue('dlq');
    await boss.createQueue('retrying', { retryLimit: 1, retryDelay: 0, deadLetter: 'dlq' });
    await boss.createQueue('worked');
    const queues = (await boss.getQueues()).map(q => q.name).sort();
    assert.deepEqual(queues, ['dlq', 'part', 'retrying', 'short', 'std', 'worked']);
    log('queues', queues);

    // Send, fetch in a batch, complete.
    for (let i = 0; i < 10; i++) assert.ok(await boss.send('std', { i }));
    const batch = await boss.fetch('std', { batchSize: 4 });
    assert.equal(batch.length, 4);
    await boss.complete('std', batch.map(j => j.id));
    assert.deepEqual(await states('std'), { completed: 4, created: 6 });
    log('std', await states('std'));

    // A partitioned queue: a batch inserted, some failed (no retries left), the rest completed.
    const ids = await boss.insert('part', [0, 1, 2, 3, 4].map(i => ({ data: { i }, retryLimit: 0 })), { returnId: true });
    assert.equal(ids?.length ?? 5, 5);
    const parts = await boss.fetch('part', { batchSize: 10 });
    assert.equal(parts.length, 5);
    const byI = parts.sort((a, b) => a.data.i - b.data.i);
    await boss.fail('part', byI.slice(0, 2).map(j => j.id), { why: 'test' });
    await boss.complete('part', byI.slice(2).map(j => j.id), { ok: true });
    assert.deepEqual(await states('part'), { completed: 3, failed: 2 });
    log('part', await states('part'));

    // A short queue holds one queued job.
    assert.ok(await boss.send('short', { n: 1 }));
    assert.equal(await boss.send('short', { n: 2 }), null);
    log('short', await states('short'));

    // A failure retried once, then dead-lettered.
    await boss.send('retrying', { r: 1 });
    let [r] = await boss.fetch('retrying');
    await boss.fail('retrying', r.id);
    assert.deepEqual(await states('retrying'), { retry: 1 });
    [r] = await boss.fetch('retrying');
    assert.ok(r, 'the retry fetched');
    await boss.fail('retrying', r.id);
    assert.deepEqual(await states('retrying'), { failed: 1 });
    assert.deepEqual(await states('dlq'), { created: 1 });
    log('retrying', { retrying: await states('retrying'), dlq: await states('dlq') });

    // Cancel, resume, delete.
    const c = await boss.send('std', { cancel: true });
    await boss.cancel('std', c);
    assert.equal((await boss.findJobs('std', { id: c }))[0].state, 'cancelled');
    await boss.resume('std', c);
    assert.equal((await boss.findJobs('std', { id: c }))[0].state, 'created');
    await boss.deleteJob('std', c);
    assert.equal((await boss.findJobs('std', { id: c })).length, 0);
    log('cancel', 'cancelled, resumed, deleted');

    // A worker.
    for (let i = 0; i < 5; i++) await boss.send('worked', { i });
    const seen = [];
    await boss.work('worked', { pollingIntervalSeconds: 0.5, batchSize: 2 }, async jobs => {
        for (const j of jobs) seen.push(j.data.i);
    });
    await until('the worker', async () => (await states('worked')).completed === 5);
    await boss.offWork('worked');
    assert.deepEqual(seen.sort(), [0, 1, 2, 3, 4]);
    log('worked', await states('worked'));

    // Maintenance: the queues' statistics, the bloat and garbage queries, REINDEX.
    const cmds = await boss.getReindexCommands({ force: true });
    assert.ok(cmds.length > 0);
    assert.ok(cmds.every(s => s.startsWith('REINDEX INDEX CONCURRENTLY ') || s.startsWith('DROP INDEX CONCURRENTLY ')));
    await boss.supervise(undefined, { reindex: { force: true } });
    await boss.supervise();
    const std = await boss.getQueue('std');
    assert.equal(std.queuedCount, 6);
    log('supervise', `${cmds.length} REINDEX statements, std queued ${std.queuedCount}`);

    await boss.deleteQueue('short');
    assert.equal(await boss.getQueue('short'), null);
    log('deleteQueue', 'short gone');

    await boss.stop({ graceful: false, wait: true });
    assert.deepEqual(errors.map(e => e.message), []);
    log('stop', 'ok');
} catch (e) {
    console.log(`FAILED: ${e.stack ?? e}`);
    for (const x of errors) console.log(`error event: ${x.message}`);
    try { await boss.stop({ graceful: false }); } catch {}
    process.exit(1);
}
