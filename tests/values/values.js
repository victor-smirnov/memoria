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

// V4's Node clients (docs/sql-testing-plan.md): values.py's program through
// node-postgres (BACKEND pg, the PG* variables) or memoria-sql in memory
// (BACKEND package).
//
//   node values.js BACKEND MATRIX NODE_MODULES PACKAGE

'use strict'

const crypto = require('crypto')
const fs = require('fs')
const path = require('path')
const [backend, matrix, mods, pkg] = process.argv.slice(2)
const pg = require(path.join(mods, 'pg'))

function tables () {
  const out = []
  let i = 0
  for (const ln of fs.readFileSync(matrix, 'utf8').split('\n')) {
    if (!ln || ln.startsWith('#')) continue
    const tab = ln.indexOf('\t')
    const type = ln.slice(0, tab)
    i++
    if (!out.length || out[out.length - 1][0] !== type) out.push([type, []])
    out[out.length - 1][1].push([i, ln.slice(tab + 1)])
  }
  return out
}

function long (kind, s, n) {
  return `${kind} len=${n} sha1=${crypto.createHash('sha1').update(s).digest('hex').slice(0, 16)}`
}

function show (v) {
  if (v === null) return 'null'
  if (v === undefined) return 'undefined'
  if (Buffer.isBuffer(v)) return v.length > 200 ? long('Buffer', v, v.length) : 'Buffer ' + v.toString('hex')
  if (typeof v === 'string') return v.length > 200 ? long('string', v, v.length) : JSON.stringify(v)
  if (typeof v === 'number') return 'number ' + (Object.is(v, -0) ? '-0' : String(v))
  if (typeof v === 'bigint') return 'bigint ' + v
  if (v instanceof Date) return 'Date ' + (isNaN(v.getTime()) ? 'Invalid' : v.toISOString())
  if (Array.isArray(v)) return '[' + v.map(show).join(', ') + ']'
  if (typeof v === 'object') {
    return (v.constructor ? v.constructor.name : 'Object') + ' {' + Object.keys(v).map((k) => k + ': ' + show(v[k])).join(', ') + '}'
  }
  return typeof v + ' ' + String(v)
}

function failure (e) {
  if (e.code && /^[0-9A-Z]{5}$/.test(e.code)) return 'ERROR ' + e.code
  return `CLIENT ${e.constructor.name}: ${String(e.message).split('\n')[0]}`
}

async function main () {
  let c
  if (backend === 'pg') {
    c = new pg.Client()
    await c.connect()
  } else {
    c = await require(path.join(pkg, 'index.js')).connect(':memory:', { pg })
  }
  const attempt = async (text, values) => {
    try {
      const r = await c.query({ text, values, rowMode: 'array' })
      return [r, null]
    } catch (e) {
      return [null, failure(e)]
    }
  }
  let k = 0
  for (const [type, values] of tables()) {
    const n = k++
    let [r, err] = await attempt(`CREATE TABLE v${n}(id int, x ${type})`)
    if (err) {
      console.log(`${type} create: ${err}`)
      continue
    }
    await attempt(`CREATE TABLE w${n}(id int, x ${type})`)
    let oid = null
    for (const [i, lit] of values) {
      const key = `#${i} ${type}`;
      [r, err] = await attempt(`INSERT INTO v${n} VALUES (${i}, ${lit})`)
      console.log(`${key} in: ${err || 'ok'}`)
      if (err) continue;
      [r, err] = await attempt(`SELECT x FROM v${n} WHERE id = ${i}`)
      if (err) {
        console.log(`${key} out: ${err}`)
        continue
      }
      const value = r.rows[0][0]
      oid = r.fields[0].dataTypeID
      console.log(`${key} out: ${show(value)}`);
      [r, err] = await attempt(`INSERT INTO w${n} VALUES (${i}, $1)`, [value])
      if (!err) {
        [r, err] = await attempt(`SELECT CASE WHEN v.x::text IS NOT DISTINCT FROM w.x::text THEN 'same' ELSE w.x::text END
                                  FROM v${n} v JOIN w${n} w ON v.id = w.id WHERE v.id = ${i}`)
        if (!err) err = r.rows[0][0] === 'same' ? 'same' : show(r.rows[0][0])
      }
      console.log(`${key} back: ${err}`)
    }
    console.log(`${type} oid: ${oid}`)
  }
  await c.end()
}

main().catch((e) => {
  console.error(e)
  process.exit(1)
})
