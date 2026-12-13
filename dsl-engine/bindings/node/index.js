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

// Memoria's SQL engine for Node (docs/sql-capi-design.md, F3).
//
//   const { Database, connect } = require('memoria-sql')
//   const db = new Database('app.mdb')          // synchronous, in this process
//   db.prepare('SELECT * FROM t WHERE id = $1').all(1)
//   const c = await connect('app.mdb')          // node-postgres's query()
//   const c = await connect('postgresql://...') // node-postgres itself
//
// Values are node-postgres's (pg-types' defaults), parameters are prepared as
// node-postgres prepares them: a program's queries give the same results
// embedded and against a server.

'use strict'

const EventEmitter = require('events')
const path = require('path')
const native = require(path.join(__dirname, 'memoria_sql.node'))

// ---- values: pg-types' defaults

function parseDate (text) {
  // date: local midnight; timestamp: local time; timestamptz: its offset.
  const m = /^(\d{1,})-(\d{2})-(\d{2})(?:[ T](\d{2}):(\d{2}):(\d{2})(\.\d+)?)?(?:([+-])(\d{2})(?::?(\d{2}))?(?::(\d{2}))?|(Z))?( BC)?$/.exec(text)
  if (!m) return text === 'infinity' ? Infinity : text === '-infinity' ? -Infinity : null
  let year = parseInt(m[1], 10)
  if (m[13]) year = -year + 1
  const month = parseInt(m[2], 10) - 1
  const day = parseInt(m[3], 10)
  const h = m[4] ? parseInt(m[4], 10) : 0
  const mi = m[5] ? parseInt(m[5], 10) : 0
  const s = m[6] ? parseInt(m[6], 10) : 0
  const ms = m[7] ? Math.round(parseFloat(m[7]) * 1000) : 0
  if (m[8] || m[12]) {
    let offset = 0
    if (m[8]) offset = (parseInt(m[9], 10) * 3600 + parseInt(m[10] || '0', 10) * 60 + parseInt(m[11] || '0', 10)) * (m[8] === '-' ? -1 : 1)
    const d = new Date(Date.UTC(year, month, day, h, mi, s, ms) - offset * 1000)
    if (year < 100) d.setUTCFullYear(year)
    return d
  }
  const d = new Date(year, month, day, h, mi, s, ms)
  if (year < 100) d.setFullYear(year)
  return d
}

// postgres-interval 1.2.0's object (pg-types' interval): the fields that are
// not zero, toPostgres() (a parameter's text) and toISO().
class PostgresInterval {
  constructor (text) {
    const units = { year: 'years', years: 'years', mon: 'months', mons: 'months', day: 'days', days: 'days' }
    for (const m of (text || '').matchAll(/([+-]?\d+)\s+(years?|mons?|days?)/g)) {
      const v = parseInt(m[1], 10)
      if (v) this[units[m[2]]] = v
    }
    const t = /([+-])?(\d*):(\d\d):(\d\d)\.?(\d{1,6})?/.exec(text || '')
    if (t) {
      const sign = t[1] === '-' ? -1 : 1
      const set = (k, v) => { if (v) this[k] = sign * v }
      set('hours', parseInt(t[2], 10))
      set('minutes', parseInt(t[3], 10))
      set('seconds', parseInt(t[4], 10))
      if (t[5]) set('milliseconds', parseInt(t[5] + '000000'.slice(t[5].length), 10) / 1000)
    }
  }

  toPostgres () {
    const props = ['seconds', 'minutes', 'hours', 'days', 'months', 'years'].filter((p) => Object.hasOwn(this, p))
    if (this.milliseconds && !props.includes('seconds')) props.push('seconds')
    if (props.length === 0) return '0'
    return props.map((p) => {
      let v = this[p] || 0
      if (p === 'seconds' && this.milliseconds) v = (v + this.milliseconds / 1000).toFixed(6).replace(/\.?0+$/, '')
      return v + ' ' + p
    }).join(' ')
  }

  toISO () {
    const iso = { years: 'Y', months: 'M', days: 'D', hours: 'H', minutes: 'M', seconds: 'S' }
    const part = (p) => {
      let v = this[p] || 0
      if (p === 'seconds' && this.milliseconds) v = (v + this.milliseconds / 1000).toFixed(6).replace(/0+$/, '')
      return v + iso[p]
    }
    return 'P' + ['years', 'months', 'days'].map(part).join('') + 'T' + ['hours', 'minutes', 'seconds'].map(part).join('')
  }

  toISOString () {
    return this.toISO()
  }
}

function parseInterval (text) {
  return new PostgresInterval(text)
}

// A bytea column comes from the engine as its bytes; an element of a bytea[]
// as its text.
function parseByteA (text) {
  if (Buffer.isBuffer(text)) return text
  return text.startsWith('\\x') ? Buffer.from(text.slice(2), 'hex') : Buffer.from(text, 'binary')
}

const bool = (t) => t === 't' || t === 'true'
const SCALARS = {
  20: null, 1700: null, // int8, numeric: strings
  1082: parseDate, 1114: parseDate, 1184: parseDate,
  1186: parseInterval,
  114: JSON.parse, 3802: JSON.parse,
  17: parseByteA
}
const ARRAYS = {
  1000: bool, 1001: parseByteA, 1005: (t) => parseInt(t, 10), 1007: (t) => parseInt(t, 10), 1028: (t) => parseInt(t, 10),
  1016: (t) => t, 1021: parseFloat, 1022: parseFloat, 1231: parseFloat,
  1009: (t) => t, 1015: (t) => t, 1014: (t) => t, 1008: (t) => t, 2951: (t) => t, 1183: (t) => t,
  1115: parseDate, 1182: parseDate, 1185: parseDate, 1187: parseInterval,
  199: JSON.parse, 3807: JSON.parse
}

function parseArray (text, conv) {
  if (text.startsWith('[')) text = text.slice(text.indexOf('=') + 1)
  let pos = 0
  function parse () {
    pos++ // {
    const out = []
    if (text[pos] === '}') { pos++; return out }
    for (;;) {
      if (text[pos] === '{') out.push(parse())
      else if (text[pos] === '"') {
        pos++
        let s = ''
        while (text[pos] !== '"') {
          if (text[pos] === '\\') pos++
          s += text[pos++]
        }
        pos++
        out.push(conv(s))
      } else {
        let end = pos
        while (text[end] !== ',' && text[end] !== '}') end++
        const w = text.slice(pos, end)
        pos = end
        out.push(w === 'NULL' ? null : conv(w))
      }
      if (text[pos++] === ',') continue
      return out
    }
  }
  return parse()
}

function converterOf (oid) {
  if (oid in SCALARS) return SCALARS[oid]
  if (oid in ARRAYS) {
    const elem = ARRAYS[oid]
    return (t) => parseArray(t, elem)
  }
  return null
}

// ---- parameters: node-postgres's prepareValue

function pad (n, digits) {
  return String(n).padStart(digits, '0')
}

function dateToString (d) {
  let offset = -d.getTimezoneOffset()
  let year = d.getFullYear()
  const bc = year < 1
  if (bc) year = Math.abs(year) + 1
  let r = pad(year, 4) + '-' + pad(d.getMonth() + 1, 2) + '-' + pad(d.getDate(), 2) + 'T' + pad(d.getHours(), 2) + ':' +
    pad(d.getMinutes(), 2) + ':' + pad(d.getSeconds(), 2) + '.' + pad(d.getMilliseconds(), 3)
  if (offset < 0) { r += '-'; offset *= -1 } else r += '+'
  r += pad(Math.floor(offset / 60), 2) + ':' + pad(offset % 60, 2)
  return bc ? r + ' BC' : r
}

function escapeElement (s) {
  return '"' + s.replace(/\\/g, '\\\\').replace(/"/g, '\\"') + '"'
}

function arrayString (xs) {
  let r = '{'
  for (let i = 0; i < xs.length; i++) {
    if (i > 0) r += ','
    const v = xs[i]
    if (v === null || v === undefined) r += 'NULL'
    else if (Array.isArray(v)) r += arrayString(v)
    else if (Buffer.isBuffer(v)) r += '"\\\\x' + v.toString('hex') + '"'
    else r += escapeElement(String(prepareValue(v)))
  }
  return r + '}'
}

function prepareValue (v) {
  if (v === null || v === undefined) return null
  if (Buffer.isBuffer(v)) return v
  if (ArrayBuffer.isView(v)) return Buffer.from(v.buffer, v.byteOffset, v.byteLength)
  if (v instanceof Date) return dateToString(v)
  if (Array.isArray(v)) return arrayString(v)
  if (typeof v === 'object') return typeof v.toPostgres === 'function' ? prepareValue(v.toPostgres(prepareValue)) : JSON.stringify(v)
  return v.toString()
}

// ---- results

function sqlError (e) {
  // node-postgres's DatabaseError's fields.
  if (e && typeof e.code === 'string') {
    e.severity = 'ERROR'
    if (e.position) e.position = String(e.position)
    else delete e.position
  }
  return e
}

function rowsOf (raw, mode) {
  const convs = raw.columns.map(([, oid]) => converterOf(oid))
  for (const row of raw.rows) {
    for (let i = 0; i < row.length; i++) {
      const f = convs[i]
      if (f && row[i] !== null) row[i] = f(row[i])
    }
  }
  if (mode === 'array') return raw.rows
  const names = raw.columns.map(([n]) => n)
  return raw.rows.map((row) => {
    const o = {}
    for (let i = 0; i < names.length; i++) o[names[i]] = row[i]
    return o
  })
}

// node-postgres's Result from a statement's run: command and rowCount from the tag.
function resultOf (raw, mode) {
  const m = /^([A-Za-z]+)(?: (\d+))?(?: (\d+))?/.exec(raw.tag)
  let rowCount = null
  let oid = null
  if (m) {
    if (m[3]) { oid = parseInt(m[2], 10); rowCount = parseInt(m[3], 10) } else if (m[2]) rowCount = parseInt(m[2], 10)
  }
  return {
    command: m ? m[1] : null,
    rowCount,
    oid,
    rows: rowsOf(raw, mode),
    fields: raw.columns.map(([name, oid]) => ({ name, dataTypeID: oid })),
    rowAsArray: mode === 'array'
  }
}

// ---- the synchronous API

class Statement {
  constructor (db, sql) {
    this.database = db
    this.source = sql
    const buf = Buffer.from(sql)
    const [st, next] = db._handle().prepare(buf, 0)
    if (!st) throw new TypeError('the text has no statement')
    if (db._handle().prepare(buf, next)[0]) {
      st.close()
      throw new RangeError('the text has more than one statement (Database.exec runs scripts)')
    }
    this._st = st
  }

  _run (params) {
    if (params.length === 1 && Array.isArray(params[0]) && this._st.paramCount() !== 1) params = params[0]
    try {
      this._st.bind(params.map(prepareValue))
      const raw = this._st.run()
      this.database._notices(raw.notices)
      return raw
    } catch (e) { throw sqlError(e) }
  }

  // {changes, command}: the rows a DML statement changed, its tag.
  run (...params) {
    const raw = this._run(params)
    return { changes: raw.changes, command: raw.tag }
  }

  all (...params) {
    return rowsOf(this._run(params), this._raw ? 'array' : 'object')
  }

  get (...params) {
    return this.all(...params)[0]
  }

  * iterate (...params) {
    yield * this.all(...params)
  }

  // Rows as arrays.
  raw (on = true) {
    this._raw = on
    return this
  }

  columns () {
    const raw = this._run([]) // the columns are known after a run; a statement without parameters only
    return raw.columns.map(([name, type]) => ({ name, type }))
  }

  close () {
    this._st.close()
  }
}

class Database extends EventEmitter {
  // A path, ':memory:' or nothing (in memory).
  constructor (file) {
    super()
    this.name = file === undefined || file === null || file === '' || file === ':memory:' ? ':memory:' : file
    try { this._db = native.open(this.name === ':memory:' ? null : this.name) } catch (e) { throw sqlError(e) }
    this.open = true
  }

  _handle () {
    if (!this.open) throw new TypeError('The database connection is not open')
    return this._db
  }

  _notices (notices) {
    for (const n of notices) this.emit('notice', Object.assign(new Error(n.message), n, { name: 'notice', detail: n.detail || undefined }))
  }

  get inTransaction () {
    return this.open && this._db.status() !== 'I'
  }

  // 'I', 'T' or 'E' (PostgreSQL's transaction status).
  get transactionStatus () {
    return this.open ? this._db.status() : 'I'
  }

  prepare (sql) {
    try { return new Statement(this, sql) } catch (e) { throw sqlError(e) }
  }

  exec (sql) {
    try { this._handle().exec(sql) } catch (e) { throw sqlError(e) }
    return this
  }

  // node-postgres's query, synchronous: a Result, or one per statement of a
  // script without parameters.
  query (text, values, mode) {
    const buf = Buffer.from(text)
    const results = []
    let offset = 0
    for (;;) {
      let st, next
      try { [st, next] = this._handle().prepare(buf, offset) } catch (e) { throw sqlError(e) }
      if (!st) break
      try {
        if (values && results.length === 0) {
          // node-postgres's: refused before anything runs (review Q-R10: the
          // first statement had run).
          let more
          try { [more] = this._handle().prepare(buf, next) } catch (e) { more = true }
          if (more) {
            if (more !== true) more.close()
            const e = new Error('cannot insert multiple commands into a prepared statement')
            e.code = '42601'
            throw e
          }
        }
        st.bind((values || []).map(prepareValue))
        const raw = st.run()
        this._notices(raw.notices)
        results.push(resultOf(raw, mode))
      } catch (e) {
        throw sqlError(e)
      } finally {
        st.close()
      }
      offset = next
    }
    if (results.length === 0) return { command: null, rowCount: null, oid: null, rows: [], fields: [] }
    return results.length === 1 ? results[0] : results
  }

  // COPY ... FROM STDIN (docs/sql-copy-design.md) with `source` its data: a
  // string, a Buffer, or an iterable of them (an array, a generator).
  // {changes, command}. What the source throws ends the COPY (57014), the
  // error's cause.
  copyFrom (sql, source) {
    const one = typeof source === 'string' || source instanceof Uint8Array
    const it = (one ? [source] : source)[Symbol.iterator]()
    return this._copy(sql, 1, () => {
      const r = it.next()
      return r.done ? null : r.value
    }, null)
  }

  // COPY ... TO STDOUT: its data to `sink`, a Buffer a row; without one,
  // all of it as `data` (a Buffer). {changes, command[, data]}.
  copyTo (sql, sink) {
    const chunks = []
    const r = this._copy(sql, 2, null, sink || ((b) => chunks.push(b)))
    if (!sink) r.data = Buffer.concat(chunks)
    return r
  }

  _copy (sql, direction, reader, writer) {
    const st = this.prepare(sql)
    try {
      if (st._st.copyDirection() !== direction) {
        throw new TypeError(direction === 1 ? 'copyFrom needs a COPY ... FROM STDIN' : 'copyTo needs a COPY ... TO STDOUT')
      }
      let raw
      try { raw = st._st.copyRun(reader, writer) } catch (e) { throw sqlError(e) }
      this._notices(raw.notices)
      return { changes: raw.changes, command: raw.tag }
    } finally {
      st.close()
    }
  }

  checkpoint () {
    try { this._handle().checkpoint() } catch (e) { throw sqlError(e) }
  }

  close () {
    if (!this.open) return this
    try {
      this._db.close()
    } catch (e) {
      // Refused inside a COPY stream's call (55000): still open (review Q-R29).
      if (e.code !== '55000') this.open = false
      throw sqlError(e)
    }
    this.open = false
    return this
  }
}

// ---- node-postgres's client over the embedded engine

class Client extends EventEmitter {
  constructor (file) {
    super()
    this.db = new Database(file)
    this.db.on('notice', (n) => this.emit('notice', n))
  }

  connect () {
    return Promise.resolve()
  }

  // query(text, values) or query({text, values, rowMode}); a promise, or the callback.
  query (config, values, callback) {
    if (typeof values === 'function') { callback = values; values = undefined }
    const text = typeof config === 'string' ? config : config.text
    if (typeof config === 'object' && config.values) values = config.values
    const mode = typeof config === 'object' ? config.rowMode : undefined
    let p
    try {
      p = Promise.resolve(this.db.query(text, values, mode))
    } catch (e) {
      p = Promise.reject(e)
    }
    if (callback) {
      p.then((r) => callback(null, r), (e) => callback(e))
      return undefined
    }
    return p
  }

  end () {
    this.db.close()
    return Promise.resolve()
  }
}

const REMOTE = /^(postgres(ql)?:\/\/)/

// A connected client: the embedded engine for a path, ':memory:' or nothing;
// node-postgres's Client for a postgresql:// URL (options.pg: the pg module,
// else require('pg')).
async function connect (target, options = {}) {
  if (typeof target === 'string' && REMOTE.test(target)) {
    const pg = options.pg || require('pg')
    const c = new pg.Client({ connectionString: target })
    await c.connect()
    return c
  }
  if (target && typeof target === 'object') {
    const pg = options.pg || require('pg')
    const c = new pg.Client(target)
    await c.connect()
    return c
  }
  const c = new Client(target)
  await c.connect()
  return c
}

module.exports = { Database, Statement, Client, connect, version: native.version, prepareValue }
