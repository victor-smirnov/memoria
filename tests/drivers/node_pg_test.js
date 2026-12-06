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

// node-postgres (pg, JavaScript's protocol implementation; text formats)
// against a server: msqld or PostgreSQL, the same expectations
// (tests/drivers/run.py). Connection from the PG* variables.
//
//   node node_pg_test.js NODE_MODULES

'use strict';
const path = require('path');
const { Client, Pool } = require(path.join(process.argv[2], 'pg'));
const assert = require('assert');

const SERVER = process.env.SERVER;
const failures = [];

function check(what, got, expected) {
  try {
    assert.deepStrictEqual(got, expected);
  } catch (e) {
    failures.push(what);
    console.log(`FAILED ${what}: got ${JSON.stringify(got)}, expected ${JSON.stringify(expected)}`);
  }
}

async function sqlstateOf(c, text, values) {
  try {
    await c.query(text, values);
  } catch (e) {
    return e.code;
  }
  return null;
}

const COLUMNS = 'id int PRIMARY KEY, b boolean, i2 smallint, i4 integer, i8 bigint, f4 real, f8 double precision, ' +
  'n numeric(10,2), t text, v varchar(20), c char(3), y bytea, d date, tm time, ts timestamp, tz timestamptz, iv interval';

async function main() {
  const c = new Client();
  await c.connect();

  await c.query('DROP TABLE IF EXISTS all_types');
  await c.query(`CREATE TABLE all_types(${COLUMNS})`);
  const tz = new Date(Date.UTC(2026, 11, 5, 10, 11, 12, 250));
  const values = [1, true, 7, 70000, '7000000000', 1.5, 2.25, '12345.67', 'text ünïcödé 日本', 'varchar', 'ab',
    Buffer.from([0, 1, 255]), '2026-12-05', '10:11:12.345678', '2026-12-05 10:11:12.5', tz, '3 days 04:05:00'];
  const ins = await c.query(`INSERT INTO all_types VALUES (${values.map((_, i) => '$' + (i + 1)).join(', ')})`, values);
  check('insert command and count', [ins.command, ins.rowCount], ['INSERT', 1]);

  const r = await c.query({ text: 'SELECT * FROM all_types WHERE id = $1', values: [1], rowMode: 'array' });
  const row = r.rows[0];
  check('columns', r.fields.map(f => f.name), ['id', 'b', 'i2', 'i4', 'i8', 'f4', 'f8', 'n', 't', 'v', 'c', 'y', 'd', 'tm', 'ts', 'tz', 'iv']);
  check('type oids', r.fields.map(f => f.dataTypeID), [23, 16, 21, 23, 20, 700, 701, 1700, 25, 1043, 1042, 17, 1082, 1083, 1114, 1184, 1186]);
  check('scalars', row.slice(0, 11), [1, true, 7, 70000, '7000000000', 1.5, 2.25, '12345.67', 'text ünïcödé 日本', 'varchar', 'ab ']);
  check('bytea', [...row[11]], [0, 1, 255]);
  check('date and time', [row[12].getFullYear(), row[12].getMonth(), row[12].getDate(), row[13]], [2026, 11, 5, '10:11:12.345678']);
  check('timestamptz', row[15].getTime(), tz.getTime());
  check('interval', [row[16].days, row[16].hours, row[16].minutes], [3, 4, 5]);

  await c.query('INSERT INTO all_types(id) VALUES (3)');
  const nulls = await c.query({ text: 'SELECT * FROM all_types WHERE id = 3', rowMode: 'array' });
  check('nulls', nulls.rows[0], [3].concat(Array(16).fill(null)));

  check('parameter arithmetic', (await c.query({ text: "SELECT $1::int + 1, $2 || 'b', $3::numeric * 2", values: [41, 'a', '1.25'], rowMode: 'array' })).rows,
    [[42, 'ab', '2.50']]);
  check('update count', (await c.query("UPDATE all_types SET t = 'x' WHERE id >= 1")).rowCount, 2);
  check('returning', (await c.query('DELETE FROM all_types WHERE id = 3 RETURNING id, t')).rows, [{ id: 3, t: 'x' }]);
  check('empty result', (await c.query('SELECT id FROM all_types WHERE id < 0')).rows, []);

  // Named prepared statements, reused.
  for (let i = 10; i < 15; i++) {
    await c.query({ name: 'ins', text: 'INSERT INTO all_types(id, t) VALUES ($1, $2)', values: [i, 'p' + i] });
  }
  check('named statements', (await c.query('SELECT count(*)::int AS n FROM all_types WHERE id BETWEEN 10 AND 14')).rows, [{ n: 5 }]);
  const big = await c.query('SELECT g FROM generate_series(1, 20000) g');
  check('a 20000-row result', big.rows.reduce((s, x) => s + x.g, 0), 20000 * 20001 / 2);

  // Several statements in one Query: a result each.
  const multi = await c.query('SELECT 1 AS a; SELECT 2 AS b');
  check('several statements', multi.map(m => m.rows), [[{ a: 1 }], [{ b: 2 }]]);

  // Transactions.
  await c.query('BEGIN');
  await c.query('INSERT INTO all_types(id) VALUES (20)');
  await c.query('ROLLBACK');
  check('rollback', (await c.query('SELECT count(*)::int AS n FROM all_types WHERE id = 20')).rows, [{ n: 0 }]);
  await c.query('BEGIN');
  await c.query('INSERT INTO all_types(id) VALUES (21)');
  await c.query('SAVEPOINT s');
  await c.query('INSERT INTO all_types(id) VALUES (22)');
  await c.query('ROLLBACK TO SAVEPOINT s');
  await c.query('COMMIT');
  check('savepoint', (await c.query('SELECT id FROM all_types WHERE id IN (21, 22)')).rows, [{ id: 21 }]);

  // Errors.
  check('undefined table', await sqlstateOf(c, 'SELECT * FROM nope'), '42P01');
  check('undefined column', await sqlstateOf(c, 'SELECT nope FROM all_types'), '42703');
  check('unique violation', await sqlstateOf(c, 'INSERT INTO all_types(id) VALUES ($1)', [1]), '23505');
  check('not null violation', await sqlstateOf(c, 'INSERT INTO all_types(id) VALUES (NULL)'), '23502');
  check('invalid text representation', await sqlstateOf(c, 'SELECT $1::int', ['x']), '22P02');
  check('division by zero', await sqlstateOf(c, 'SELECT 1 / 0'), '22012');
  try {
    await c.query('SELECT * FROM nope');
  } catch (e) {
    check('error fields', [e.severity, e.message], ['ERROR', 'relation "nope" does not exist']);
  }
  await c.query('BEGIN');
  check('error in a transaction', await sqlstateOf(c, 'SELECT 1 / 0'), '22012');
  check('aborted transaction', await sqlstateOf(c, 'SELECT 1'), '25P02');
  await c.query('ROLLBACK');
  check('usable after errors', (await c.query('SELECT 1 AS one')).rows, [{ one: 1 }]);

  // Arrays: JavaScript's arrays bound as PostgreSQL's array literals.
  check('= ANY(array)', (await c.query('SELECT id FROM all_types WHERE id = ANY($1) ORDER BY id', [[1, 21, 99]])).rows, [{ id: 1 }, { id: 21 }]);
  check('arrays read', (await c.query({ text: "SELECT ARRAY[1, NULL, 3], ARRAY['a b', 'c'], $1::text[]", values: [['x', null, 'y']], rowMode: 'array' })).rows,
    [[[1, null, 3], ['a b', 'c'], ['x', null, 'y']]]);
  check('array_agg and unnest', (await c.query('SELECT array_agg(x ORDER BY x) AS a FROM unnest($1::int[]) x', [[3, 1, 2]])).rows, [{ a: [1, 2, 3] }]);

  await c.query("SET application_name = 'node test'");
  check('SHOW', (await c.query('SHOW application_name')).rows, [{ application_name: 'node test' }]);
  await c.end();

  // A pool: connections side by side, each a session of its own.
  const pool = new Pool({ max: 4 });
  const counts = await Promise.all([1, 2, 3, 4, 5, 6, 7, 8].map(i =>
    pool.query('SELECT $1::int * 2 AS x', [i]).then(q => q.rows[0].x)));
  check('pool', counts, [2, 4, 6, 8, 10, 12, 14, 16]);
  await pool.end();

  if (failures.length) {
    console.log(`${failures.length} failed (${SERVER})`);
    process.exit(1);
  }
  console.log(`ok (${SERVER})`);
}

main().catch(e => {
  console.log('FAILED', e);
  process.exit(1);
});
