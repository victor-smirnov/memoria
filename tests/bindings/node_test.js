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

// memoria-sql's test (docs/sql-capi-design.md, F3): one program through
// connect(), embedded or node-postgres by its target; tests/bindings/run.py
// compares the outputs. In the embedded modes the synchronous API is checked
// too ('#' lines).
//
//   node node_test.js PACKAGE NODE_MODULES MODE     MODE: memory, file:PATH, remote

'use strict'

const assert = require('assert')
const path = require('path')
const [pkg, mods, mode] = process.argv.slice(2)
const msql = require(path.join(pkg, 'index.js'))
const pg = require(path.join(mods, 'pg'))

function show (v) {
  return JSON.stringify(v, (k, x) => {
    if (x && x.type === 'Buffer' && Array.isArray(x.data)) return 'hex:' + Buffer.from(x.data).toString('hex')
    if (typeof x === 'bigint') return 'bigint:' + x
    return x
  })
}

function log (...xs) {
  console.log(xs.map((x) => (typeof x === 'string' ? x : show(x))).join(' | '))
}

// Dates as ISO texts before JSON (Date's toJSON is that already).
function rowsOf (r) {
  return r.rows
}

async function main () {
  let target
  if (mode === 'memory') target = ':memory:'
  else if (mode.startsWith('file:')) target = mode.slice(5)
  else target = `postgresql://${process.env.PGUSER}@${process.env.PGHOST}:${process.env.PGPORT}/${process.env.PGDATABASE}`

  const c = await msql.connect(target, { pg })
  c.on('notice', (n) => log('notice', n.severity, n.code, n.message))
  await c.query('DROP TABLE IF EXISTS t')
  let r = await c.query('CREATE TABLE t(id int PRIMARY KEY, name text, price numeric(10,2), ok boolean, born date, at timestamp, ' +
    'f float8, big bigint, data bytea)')
  log('create', r.command, r.rowCount, r.fields)
  const rows = [
    [1, 'one', '1.50', true, new Date(2026, 0, 2), new Date(2026, 0, 2, 3, 4, 5, 250), 0.5, '1099511627776', Buffer.from([0, 1, 255])],
    [2, "two's", null, false, null, null, -1.25, -7, null],
    [3, 'три', -0.01, null, new Date(1999, 11, 31), new Date(1999, 11, 31, 23, 59, 59), 1e300, 0n, Buffer.alloc(0)]
  ]
  for (const row of rows) {
    r = await c.query('INSERT INTO t VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9)', row)
    log('insert', r.command, r.rowCount, r.oid)
  }
  r = await c.query('SELECT * FROM t ORDER BY id')
  log('fields', r.fields.map((f) => [f.name, f.dataTypeID]), r.command, r.rowCount)
  for (const row of rowsOf(r)) log('row', row)
  r = await c.query({ text: 'SELECT id, name FROM t WHERE id > $1 ORDER BY id', values: [1], rowMode: 'array' })
  log('rowMode array', r.rows)
  // Memoria SQL's arrays have one dimension and are not a table's columns yet
  // (docs/sql-pg-compat-design.md, P-a).
  r = await c.query("SELECT ARRAY[1, 2, NULL] AS a, ARRAY['x y', 'z\"', NULL] AS b, $1::int[] AS c, $2::text[] AS d, " +
    'ARRAY[1.5, 2]::numeric[] AS e, ARRAY[10, 20]::int8[] AS f', [[3, 4], ['p', null, 'q r']])
  log('arrays', r.rows)
  r = await c.query("SELECT interval '1 day 02:00:00' AS i, interval '1 year 2 mons 00:00:01.5' AS j, timestamptz '2026-12-05 10:00:00+00' AS tz, " +
    "time '10:11:12.5' AS t, 1::int2 AS s, 2::int4 AS n, 3.5::float4 AS r, 10::numeric / 4 AS q, 'x'::varchar(3) AS v, 2::oid AS o")
  log('types', r.fields.map((f) => f.dataTypeID), r.rows)
  r = await c.query('SELECT $1::date + 1 AS d, $2::timestamp AS ts, $3::numeric * 2 AS n, $4::bytea AS b, $5 AS u, $6::text AS j',
    [new Date(2026, 1, 28), new Date(2026, 2, 1, 12), '2.25', Buffer.from([16]), 'free', { a: [1, 'x'] }])
  log('parameters', r.rows)
  r = await c.query('SELECT $1 = ANY($2::int[]) AS any, $3::text IS NULL AS n, $4::int8 + 1 AS big', [2, [1, 2], undefined, 9007199254740993n])
  log('any', r.rows)

  for (const q of ["INSERT INTO t(id, name) VALUES (1, 'dup')", 'SELECT nope FROM t', 'SELECT 1 / 0', 'SELECT * FROM missing']) {
    try {
      await c.query(q)
      log('no error', q)
    } catch (e) {
      log('error', q, e.code, e.severity, e.position === undefined ? null : e.position, e.detail === undefined ? null : e.detail)
    }
  }
  try {
    await c.query('SELECT $1, $2', [1])
  } catch (e) {
    log('parameters miscounted', e.code || 'client')
  }
  // Review Q-R10: a script with parameters is refused before it runs.
  try {
    await c.query("INSERT INTO t(id, name) VALUES ($1, 'm'); SELECT 1", [13])
  } catch (e) {
    log('a script with parameters', e.code || 'client')
  }
  r = await c.query('SELECT count(*)::int AS n FROM t WHERE id = 13')
  log('nothing of it ran', r.rows)

  await c.query('BEGIN')
  await c.query("INSERT INTO t(id, name) VALUES (10, 'ten')")
  await c.query('SAVEPOINT s')
  await c.query("INSERT INTO t(id, name) VALUES (11, 'eleven')")
  await c.query('ROLLBACK TO SAVEPOINT s')
  try {
    await c.query("INSERT INTO t(id, name) VALUES (10, 'again')")
  } catch (e) {
    log('in a transaction', e.code)
  }
  try {
    await c.query('SELECT 1')
  } catch (e) {
    log('failed transaction', e.code)
  }
  await c.query('ROLLBACK')
  r = await c.query('SELECT count(*) AS n FROM t WHERE id >= 10')
  log('rolled back', r.rows)
  r = await c.query('SELECT 1 AS a; SELECT 2 AS b, 3 AS c')
  log('two results', r.map((x) => [x.command, x.rows]))
  r = await c.query("SELECT i, 'v' || i AS v FROM generate_series(1, 1000) i")
  log('a thousand rows', r.rowCount, r.rows.reduce((s, x) => s + x.i, 0))
  r = await c.query('UPDATE t SET name = upper(name) WHERE id < 3')
  log('update', r.command, r.rowCount)
  r = await c.query('DELETE FROM t WHERE id = 3 RETURNING id, name')
  log('returning', r.command, r.rowCount, r.rows)
  await c.query('DROP TABLE IF EXISTS nope')
  await new Promise((resolve) => setImmediate(resolve)) // node-postgres's notices are events
  await new Promise((resolve) => c.query('SELECT 42 AS x', (e, res) => { log('callback', e, res.rows); resolve() }))
  await c.end()
  log('ended')

  if (mode === 'remote') return
  // The synchronous API.
  // Its own database in memory, the same file's again.
  const db = new msql.Database(target)
  if (mode.startsWith('file:')) assert.strictEqual(db.prepare('SELECT count(*) AS n FROM t').get().n, '2')
  db.exec('DROP TABLE IF EXISTS s; CREATE TABLE s(id int PRIMARY KEY, name text)')
  const ins = db.prepare('INSERT INTO s(id, name) VALUES ($1, $2)')
  assert.deepStrictEqual(ins.run(20, 'twenty'), { changes: 1, command: 'INSERT 0 1' })
  assert.deepStrictEqual(ins.run([21, 'twenty-one']), { changes: 1, command: 'INSERT 0 1' })
  const sel = db.prepare('SELECT id, name FROM s WHERE id >= $1 ORDER BY id')
  assert.deepStrictEqual(sel.all(20), [{ id: 20, name: 'twenty' }, { id: 21, name: 'twenty-one' }])
  assert.deepStrictEqual(sel.get(21), { id: 21, name: 'twenty-one' })
  assert.strictEqual(sel.get(99), undefined)
  assert.deepStrictEqual([...sel.iterate(21)], [{ id: 21, name: 'twenty-one' }])
  assert.deepStrictEqual(sel.raw().all(21), [[21, 'twenty-one']])
  assert.deepStrictEqual(db.prepare("SELECT 1 AS one, 'x'::text AS two").columns(), [{ name: 'one', type: 23 }, { name: 'two', type: 25 }])
  assert.throws(() => db.prepare('SELECT 1; SELECT 2'), /more than one statement/)
  assert.throws(() => db.prepare('SELEC 1'), (e) => e.code === '42601' && e.position === '1')
  assert.throws(() => ins.run(20, 'dup'), (e) => e.code === '23505')
  db.exec('BEGIN; DELETE FROM s WHERE id = 21')
  assert.strictEqual(db.inTransaction, true)
  db.exec('ROLLBACK')
  assert.strictEqual(db.transactionStatus, 'I')
  const notices = []
  db.on('notice', (n) => notices.push(n.message))
  db.prepare('DROP TABLE IF EXISTS nope2').run()
  assert.deepStrictEqual(notices, ['table "nope2" does not exist, skipping'])
  // F58 C4: COPY through copyFrom and copyTo.
  db.exec('CREATE TABLE cp(a int, b text)')
  assert.deepStrictEqual(db.copyFrom('COPY cp FROM STDIN', '1\tone\n2\t\\N\n'), { changes: 2, command: 'COPY 2' })
  function * gen () {
    yield Buffer.from('3\tth')
    yield ''
    yield 'ree\n4\tfour\n'
  }
  assert.deepStrictEqual(db.copyFrom('COPY cp FROM STDIN', gen()), { changes: 2, command: 'COPY 2' })
  assert.deepStrictEqual(db.copyFrom('COPY cp FROM STDIN (FORMAT csv)', ['5,"a, b"\n', '6,\n']).changes, 2)
  const all = db.copyTo('COPY (SELECT * FROM cp ORDER BY a) TO STDOUT')
  assert.strictEqual(all.data.toString(), '1\tone\n2\t\\N\n3\tthree\n4\tfour\n5\ta, b\n6\t\\N\n')
  assert.strictEqual(all.command, 'COPY 6')
  const parts = []
  assert.deepStrictEqual(db.copyTo('COPY (SELECT a FROM cp WHERE a < 3 ORDER BY a) TO STDOUT (FORMAT csv, HEADER)', (b) => parts.push(b.toString())),
    { changes: 2, command: 'COPY 2' })
  assert.deepStrictEqual(parts, ['a\n', '1\n', '2\n'])
  const bin = db.copyTo('COPY cp TO STDOUT (FORMAT binary)').data
  db.exec('CREATE TABLE cp2 (LIKE cp)')
  db.copyFrom('COPY cp2 FROM STDIN (FORMAT binary)', bin)
  assert.deepStrictEqual(db.prepare('SELECT count(*)::int AS n FROM (SELECT * FROM cp EXCEPT SELECT * FROM cp2) x').get(), { n: 0 })
  assert.throws(() => db.copyFrom('COPY cp FROM STDIN', (function * () { yield '7\tx\n'; throw new RangeError('source broke') })()),
    (e) => e.code === '57014' && e.message === 'COPY from stdin failed: source broke' && e.cause instanceof RangeError)
  assert.throws(() => db.copyTo('COPY cp TO STDOUT', () => { throw new Error('sink broke') }),
    (e) => e.code === '57014' && e.message === 'COPY to stdout failed: sink broke' && e.cause.message === 'sink broke')
  assert.throws(() => db.copyFrom('COPY cp FROM STDIN', 'x\ty\n'),
    (e) => e.code === '22P02' && e.message === 'invalid input syntax for type integer: "x"')
  assert.throws(() => db.copyFrom('COPY cp TO STDOUT', ''), /copyFrom needs a COPY ... FROM STDIN/)
  assert.throws(() => db.copyTo('SELECT 1'), /copyTo needs a COPY ... TO STDOUT/)
  assert.strictEqual(db.prepare('SELECT count(*)::int AS n FROM cp').get().n, 6)
  // Review Q-R29: empty chunks in a row (a recursion per chunk, a stack overflow).
  function * empties () { for (let i = 0; i < 200000; i++) yield ''; yield '8\te\n' }
  assert.deepStrictEqual(db.copyFrom('COPY cp FROM STDIN', empties()), { changes: 1, command: 'COPY 1' })
  // close() and the running statement's close() inside the source: 55000, both
  // kept open (the handle was dropped, never closed or finalized; 58030).
  let closeErr
  const st9 = db.prepare('COPY cp FROM STDIN')
  let stErr, n9 = 0
  st9._st.copyRun(() => {
    if (n9++) return null
    try { db.close() } catch (e) { closeErr = [e.code, db.open] }
    try { st9._st.close() } catch (e) { stErr = e.code }
    try { st9._st.copyRun(() => null, null) } catch (e) { stErr += ' ' + e.code }
    return '9\tc\n'
  }, null)
  st9.close()
  assert.deepStrictEqual([closeErr, stErr], [['55000', true], '55000 55000'])
  assert.strictEqual(db.prepare("SELECT count(*)::int AS n FROM cp WHERE b IN ('e', 'c')").get().n, 2)
  ins.close()
  db.close()
  assert.throws(() => db.prepare('SELECT 1'), /not open/)
  console.log('# synchronous API ok')
  if (mode.startsWith('file:')) {
    const again = new msql.Database(target)
    console.log('# reopened', show(again.prepare('SELECT (SELECT count(*) FROM t) AS t, (SELECT count(*) FROM s) AS s').get()))
    again.close()
  }
}

main().catch((e) => {
  console.error('FAILED', e)
  process.exit(1)
})
