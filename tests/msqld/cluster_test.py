#!/usr/bin/env python3
# Copyright 2026 Ralph Montague
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# CL4 (docs/msqld-cluster-design.md): msqld --data DIR's cluster. Its system
# database (DIR/global/catalog.mdb) holds the roles of every database; a user
# that is no role logs in only as the bootstrap superuser (--superuser) or
# with --superuser-for-unknown; CONNECT is checked at a login; DROP ROLE
# counts the other databases' references; roles and a two-phase commit
# survive a restart, on four threads (the databases' homes apart). CL5: the
# databases' attributes are the cluster's (owner, ACL, CONNECTION LIMIT,
# ALLOW_CONNECTIONS, IS_TEMPLATE, ALTER DATABASE / ROLE ... SET applied at a
# login), written from any database. CL6: DIR/pg_hba.conf's rules (trust,
# reject, scram-sha-256, password; +role, samerole), pg_reload_conf() and
# SIGHUP (a file with an error not taken), pg_hba_file_rules. CL7: the
# predefined roles across sessions: pg_signal_backend, pg_read_all_stats.
# CL8: a directory whose databases have roles of their own (made by --db
# FILE, or before CL4) gets its cluster with their roles at its first start.
#
#   cluster_test.py MSQLD WORKDIR

import os
import shutil
import signal
import subprocess
import sys
import time

MSQLD, WORK = sys.argv[1], sys.argv[2]

_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_cluster_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, PgError, rows_of, check, failures = _ns["Client"], _ns["PgError"], _ns["rows_of"], _ns["check"], _ns["failures"]


class Server:
    def __init__(self, *args):
        self.p = subprocess.Popen([MSQLD, "--listen", "127.0.0.1:0", "--threads", "4", *args],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        line = self.p.stdout.readline()
        if "listening on" not in line:
            sys.stderr.write("msqld did not start: %r %s\n" % (line, self.p.stderr.read()))
            sys.exit(1)
        self.port = int(line.split("127.0.0.1:")[1].split(",")[0])

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        code = self.p.wait(timeout=60)
        self.err = self.p.stderr.read()
        check(code == 0, "msqld exits 0 at SIGTERM (was %s): %s" % (code, self.err))


def q(c, sql):
    res, err = c.query(sql)
    check(err is None, "%s: %s" % (sql, err and err.fields))
    return rows_of(res) if err is None else []


def error_of(c, sql):
    res, err = c.query(sql)
    return err.fields if err else {}


def connect(port, db, user="postgres"):
    return Client(port, user=user, params={"database": db})


def login_error(port, db, user):
    try:
        c = connect(port, db, user)
    except PgError as e:
        return e.fields
    except Exception as e:
        return {"M": str(e)}
    c.terminate()
    return {}


def logs_in_soon(port, db, user):
    # A session ended by its client leaves the server a moment later.
    for _ in range(50):
        e = login_error(port, db, user)
        if e.get("C") != "53300":
            return e
        time.sleep(0.05)
    return e


def login_pw(port, db, user, password):
    try:
        c = Client(port, user=user, password=password, params={"database": db})
    except PgError as e:
        return e.fields
    except Exception as e:
        return {"M": str(e)}
    c.terminate()
    return {}


def hba_section():
    data = os.path.join(WORK, "data_hba")
    shutil.rmtree(data, ignore_errors=True)
    s = Server("--data", data)
    pg = connect(s.port, "postgres")
    q(pg, "CREATE DATABASE app")
    q(pg, "CREATE ROLE staff")
    q(pg, "CREATE ROLE ann LOGIN PASSWORD 'pw' IN ROLE staff")
    q(pg, "CREATE ROLE bob LOGIN PASSWORD 'pw2'")
    q(pg, "CREATE ROLE carl LOGIN")
    q(pg, "CREATE ROLE app LOGIN PASSWORD 'apw'")
    # No file: the implicit rules (a role's password, else trust).
    check(login_pw(s.port, "postgres", "carl", None) == {}, "no pg_hba.conf: a role with no password trusted")
    check(q(pg, "SELECT count(*) FROM pg_hba_file_rules") == [["0"]], "no pg_hba.conf: no rules shown")

    hba = os.path.join(data, "pg_hba.conf")
    good = ("# CL6\n"
            "host all postgres 127.0.0.1/32 trust\n"
            "host all bob      127.0.0.1/32 reject\n"
            "host app +staff   127.0.0.1/32 password\n"
            "host samerole all 127.0.0.1/32 scram-sha-256\n"
            "host all ann      127.0.0.1    255.255.255.255   scram-sha-256\n")
    open(hba, "w").write(good)
    check(q(pg, "SELECT pg_reload_conf()") == [["t"]], "pg_reload_conf() is true")
    e = login_pw(s.port, "postgres", "bob", "pw2")
    check(e.get("C") == "28000" and e.get("M") ==
          'pg_hba.conf rejects connection for host "127.0.0.1", user "bob", database "postgres", no encryption',
          "reject: %s" % e)
    e = login_pw(s.port, "postgres", "carl", None)
    check(e.get("C") == "28000" and e.get("M") ==
          'no pg_hba.conf entry for host "127.0.0.1", user "carl", database "postgres", no encryption',
          "no rule: %s" % e)
    check(login_pw(s.port, "app", "ann", "pw") == {}, "+staff password: the cleartext password checked")
    e = login_pw(s.port, "app", "ann", "nope")
    check(e.get("C") == "28P01", "password: a wrong one refused: %s" % e)
    check(login_pw(s.port, "postgres", "ann", "pw") == {}, "scram-sha-256 by the address and mask")
    e = login_pw(s.port, "postgres", "ann", "nope")
    check(e.get("C") == "28P01", "scram-sha-256: a wrong password refused: %s" % e)
    check(login_pw(s.port, "app", "app", "apw") == {}, "samerole: the role named as the database (itself)")
    e = login_pw(s.port, "nodb", "postgres", None)
    check(e.get("C") == "3D000", "a database that does not exist after the rule's trust: %s" % e)
    e = login_pw(s.port, "nodb", "carl", None)
    check(e.get("C") == "28000" and "no pg_hba.conf entry" in e.get("M", ""), "and before it: no rule: %s" % e)

    rows = q(pg, "SELECT rule_number, line_number, type, database, user_name, address, netmask, auth_method, error "
                 "FROM pg_hba_file_rules ORDER BY line_number")
    check(rows == [["1", "2", "host", "{all}", "{postgres}", "127.0.0.1", "255.255.255.255", "trust", None],
                   ["2", "3", "host", "{all}", "{bob}", "127.0.0.1", "255.255.255.255", "reject", None],
                   ["3", "4", "host", "{app}", "{+staff}", "127.0.0.1", "255.255.255.255", "password", None],
                   ["4", "5", "host", "{samerole}", "{all}", "127.0.0.1", "255.255.255.255", "scram-sha-256", None],
                   ["5", "6", "host", "{all}", "{ann}", "127.0.0.1", "255.255.255.255", "scram-sha-256", None]],
          "pg_hba_file_rules: %s" % rows)
    an = Client(s.port, user="ann", password="pw", params={"database": "postgres"})
    e = error_of(an, "SELECT * FROM pg_hba_file_rules")
    check(e.get("C") == "42501" and e.get("M") == "permission denied for view pg_hba_file_rules", "a non-superuser's view: %s" % e)
    e = error_of(an, "SELECT pg_reload_conf()")
    check(e.get("C") == "42501", "pg_reload_conf() is a superuser's: %s" % e)
    an.terminate()

    # A file with an error is not taken: the rules before stay; the view shows the error.
    open(hba, "w").write("host all all 127.0.0.1/32 trust\nhost all all 10.0.0.0/99 trust\n")
    check(q(pg, "SELECT pg_reload_conf()") == [["t"]], "pg_reload_conf() of a bad file")
    e = login_pw(s.port, "postgres", "bob", "pw2")
    check(e.get("C") == "28000" and "rejects" in e.get("M", ""), "a bad file not taken: the old rules: %s" % e)
    rows = q(pg, "SELECT rule_number, line_number, error FROM pg_hba_file_rules ORDER BY line_number")
    check(rows == [["1", "1", None], [None, "2", 'invalid CIDR mask in address "10.0.0.0/99"']], "the error's row: %s" % rows)

    # SIGHUP reads it again.
    open(hba, "w").write("host all postgres 127.0.0.1/32 trust\nhost all bob 127.0.0.1/32 trust\n")
    s.p.send_signal(signal.SIGHUP)
    e = {}
    for _ in range(100):
        e = login_pw(s.port, "postgres", "bob", None)
        if e == {}:
            break
        time.sleep(0.05)
    check(e == {}, "SIGHUP: the file read again: %s" % e)
    pg.terminate()
    s.stop()
    check("was not reloaded" in s.err, "a bad file's LOG line: %r" % s.err)

    # A start with a bad file fails; --hba names another file.
    open(hba, "w").write("host all all 10.0.0.0/99 trust\n")
    p = subprocess.run([MSQLD, "--listen", "127.0.0.1:0", "--data", data], capture_output=True, text=True, timeout=60)
    check(p.returncode != 0 and "could not load" in p.stderr and "invalid CIDR mask" in p.stderr,
          "a bad pg_hba.conf at the start: %s %r" % (p.returncode, p.stderr))
    other = os.path.join(WORK, "other_hba.conf")
    open(other, "w").write("host all all 127.0.0.1/32 reject\n")
    s = Server("--data", data, "--hba", other)
    e = login_pw(s.port, "postgres", "postgres", None)
    check(e.get("C") == "28000" and "rejects" in e.get("M", ""), "--hba FILE: %s" % e)
    s.stop()


def predefined_section():
    data = os.path.join(WORK, "data_predef")
    shutil.rmtree(data, ignore_errors=True)
    s = Server("--data", data)
    pg = connect(s.port, "postgres")
    for r in ("ann", "bob", "mon"):
        q(pg, "CREATE ROLE %s LOGIN" % r)
    q(pg, "GRANT pg_signal_backend, pg_read_all_stats TO mon")
    q(pg, "CREATE DATABASE app")
    ann = connect(s.port, "app", "ann")
    q(ann, "SELECT 'ann was here'")
    bob = connect(s.port, "postgres", "bob")
    mon = connect(s.port, "postgres", "mon")
    ann_oid = q(pg, "SELECT oid FROM pg_roles WHERE rolname = 'ann'")[0][0]

    e = error_of(bob, "SELECT pg_cancel_backend(%d)" % ann.pid)
    check(e.get("C") == "42501" and e.get("M") == "permission denied to cancel query" and "pg_signal_backend" in e.get("D", ""),
          "another role's session, another database's: %s" % e)
    e = error_of(bob, "SELECT pg_terminate_backend(%d)" % pg.pid)
    check(e.get("C") == "42501" and e.get("M") == "permission denied to terminate process" and "SUPERUSER" in e.get("D", ""),
          "a superuser's session: %s" % e)
    check(q(mon, "SELECT pg_cancel_backend(%d)" % ann.pid) == [["t"]], "pg_signal_backend's member cancels another role's")
    e = error_of(mon, "SELECT pg_cancel_backend(%d)" % pg.pid)
    check(e.get("C") == "42501", "but not a superuser's: %s" % e)

    rows = q(bob, "SELECT usesysid, usename, query, state FROM pg_stat_activity WHERE pid = %d" % ann.pid)
    check(rows == [[ann_oid, "ann", "<insufficient privilege>", None]], "another role's activity hidden: %s" % rows)
    rows = q(mon, "SELECT query FROM pg_stat_activity WHERE pid = %d" % ann.pid)
    check(rows == [["SELECT 'ann was here'"]], "pg_read_all_stats shows it: %s" % rows)
    rows = q(bob, "SELECT state FROM pg_stat_activity WHERE pid = pg_backend_pid()")
    check(rows == [["active"]], "its own: %s" % rows)
    for c in (ann, bob, mon, pg):
        c.terminate()
    s.stop()


def migration_section():
    data = os.path.join(WORK, "data_old")
    shutil.rmtree(data, ignore_errors=True)
    os.makedirs(data)
    s = Server("--db", os.path.join(data, "app.mdb"), "--superuser-for-unknown")
    pg = connect(s.port, "postgres")
    q(pg, "CREATE ROLE ann LOGIN PASSWORD 'pw'")
    q(pg, "CREATE TABLE t (a int)")
    q(pg, "INSERT INTO t VALUES (1)")
    q(pg, "ALTER TABLE t OWNER TO ann")
    pg.terminate()
    s.stop()
    check(not os.path.exists(os.path.join(data, "global")), "--db FILE makes no cluster")

    s = Server("--data", data)
    import select
    ready, _, _ = select.select([s.p.stderr], [], [], 10)
    said = s.p.stderr.readline() if ready else ""
    check("1 role taken into the cluster" in said, "the start says the roles were taken: %r" % said)
    try:
        ann = Client(s.port, user="ann", password="pw", params={"database": "app"})
        check(q(ann, "SELECT a FROM t") == [["1"]], "ann logs in with the file's password and owns its table")
        ann.terminate()
    except PgError as e:
        check(False, "ann's login after the migration: %s" % e.fields)
    pg = connect(s.port, "app")
    check(q(pg, "SELECT pg_get_userbyid(relowner) FROM pg_class WHERE relname = 't'") == [["ann"]], "the owner kept")
    q(pg, "CREATE DATABASE other")
    o = connect(s.port, "other")
    e = error_of(o, "DROP ROLE ann")
    check(e.get("C") == "2BP01" and "1 object in database app" in e.get("D", ""), "the role is the cluster's: %s" % e)
    for c in (pg, o):
        c.terminate()
    s.stop()


def locale_section():
    # L1 (docs/sql-fts-extensions-design.md): a new database's locale, the
    # server's (--locale, C.UTF-8 by default) unless CREATE DATABASE names one;
    # a copy keeps its template's; kept across a restart.
    data = os.path.join(WORK, "data_locale")
    shutil.rmtree(data, ignore_errors=True)
    s = Server("--data", data, "--superuser-for-unknown")
    pg = connect(s.port, "postgres")
    loc = "SELECT datlocprovider, datctype FROM pg_database WHERE datname = current_database()"
    check(q(pg, loc) == [["b", "C.UTF-8"]], "postgres, made by the server, is C.UTF-8")
    check(q(pg, "SELECT lower('ПРИВЕТ'), 'Мир' ILIKE 'мир'") == [["привет", "t"]], "Unicode's case in a C.UTF-8 database")
    q(pg, "CREATE DATABASE plain LOCALE 'C'")
    q(pg, "CREATE DATABASE uni LOCALE_PROVIDER builtin BUILTIN_LOCALE 'C.UTF-8' TEMPLATE template0")
    q(pg, "CREATE DATABASE ctype LC_COLLATE 'C' LC_CTYPE 'C.UTF-8'")
    q(pg, "CREATE DATABASE dflt")
    check(q(pg, "SELECT datname, datlocprovider, datctype FROM pg_database WHERE datname IN ('plain', 'uni', 'ctype', 'dflt') ORDER BY 1")
          == [["ctype", "b", "C.UTF-8"], ["dflt", "b", "C.UTF-8"], ["plain", "c", "C"], ["uni", "b", "C.UTF-8"]],
          "each database's locale in pg_database")
    e = error_of(pg, "CREATE DATABASE bad LOCALE 'ru_RU.UTF-8'")
    check(e.get("C") == "0A000", "another locale is refused: %s" % e)
    p = connect(s.port, "plain")
    check(q(p, "SELECT lower('ПРИВЕТ'), lower('ABC'), 'ёж' ~ '^[[:alpha:]]+$'") == [["ПРИВЕТ", "abc", "f"]],
          "a C database's ASCII case and classes")
    q(p, "CREATE TABLE t (x text)")
    p.terminate()
    e = error_of(pg, "CREATE DATABASE copy2 TEMPLATE plain LOCALE 'C.UTF-8'")
    check(e.get("C") == "22023" and "template0" in e.get("H", ""), "another locale than the template's: %s" % e)
    q(pg, "CREATE DATABASE copy1 TEMPLATE plain")
    check(q(pg, "SELECT datctype FROM pg_database WHERE datname = 'copy1'") == [["C"]], "a copy keeps its template's locale")
    pg.terminate()
    s.stop()

    s = Server("--data", data, "--superuser-for-unknown", "--locale", "C")
    pg = connect(s.port, "postgres")
    check(q(pg, "SELECT datname, datctype FROM pg_database WHERE datname IN ('postgres', 'plain', 'uni') ORDER BY 1")
          == [["plain", "C"], ["postgres", "C.UTF-8"], ["uni", "C.UTF-8"]], "the locales kept across a restart")
    q(pg, "CREATE DATABASE c2")
    check(q(pg, "SELECT datctype FROM pg_database WHERE datname = 'c2'") == [["C"]], "--locale C: a new database's C")
    u = connect(s.port, "uni")
    check(q(u, "SELECT upper('ёж')") == [["ЁЖ"]], "uni still C.UTF-8 under --locale C")
    u.terminate()
    pg.terminate()
    s.stop()
    r = subprocess.run([MSQLD, "--listen", "127.0.0.1:0", "--locale", "de_DE"], capture_output=True, text=True, timeout=60)
    check(r.returncode == 2 and "--locale C.UTF-8 or C" in r.stderr, "--locale of another: %s" % r.stderr)


def main():
    data = os.path.join(WORK, "data")
    shutil.rmtree(data, ignore_errors=True)

    s = Server("--data", data)
    check(os.path.exists(os.path.join(data, "global", "catalog.mdb")), "the cluster's system database is made")
    e = login_error(s.port, "postgres", "nobody")
    check(e.get("C") == "28000" and e.get("M") == 'role "nobody" does not exist', "a user that is no role: %s" % e)

    pg = connect(s.port, "postgres")
    q(pg, "CREATE DATABASE app")
    q(pg, "CREATE DATABASE other")
    q(pg, "CREATE ROLE alice LOGIN")
    app = connect(s.port, "app")
    check(q(app, "SELECT rolname FROM pg_roles WHERE rolname = 'alice'") == [["alice"]], "a role is every database's")
    q(app, "CREATE TABLE t (x int)")
    q(app, "INSERT INTO t VALUES (1)")
    q(app, "GRANT SELECT ON t TO alice")
    a = connect(s.port, "app", "alice")
    check(q(a, "SELECT current_user, x FROM t") == [["alice", "1"]], "alice reads app's table")
    check(error_of(a, "INSERT INTO t VALUES (2)").get("C") == "42501", "alice may not insert")

    # CONNECT (C4).
    q(app, "REVOKE CONNECT ON DATABASE app FROM PUBLIC")
    e = login_error(s.port, "app", "alice")
    check(e.get("C") == "42501" and e.get("M") == 'permission denied for database "app"'
          and e.get("D") == "User does not have CONNECT privilege.", "CONNECT revoked: %s" % e)
    check(login_error(s.port, "other", "alice") == {}, "another database's CONNECT is its own")
    q(app, "GRANT CONNECT ON DATABASE app TO alice")
    check(login_error(s.port, "app", "alice") == {}, "CONNECT granted")

    # DROP ROLE counts the other databases' references.
    e = error_of(pg, "DROP ROLE alice")
    # (CL5: app's CONNECT for alice is the cluster's, a shared object's line.)
    check(e.get("C") == "2BP01" and e.get("D") == "privileges for database app\n1 object in database app",
          "DROP ROLE across databases: %s" % e)

    # A role statement with rows of the database (two phases), from a database
    # whose home is another thread than the cluster's.
    q(app, "BEGIN")
    q(app, "CREATE ROLE bob")
    q(app, "CREATE TABLE u (y int)")
    q(app, "GRANT SELECT ON u TO bob")
    q(app, "COMMIT")
    check(q(pg, "SELECT rolname FROM pg_roles WHERE rolname = 'bob'") == [["bob"]], "bob made in app, seen in postgres")
    o = connect(s.port, "other")
    q(o, "CREATE ROLE carol")
    check(q(app, "SELECT count(*) FROM pg_roles WHERE rolname IN ('bob', 'carol')") == [["2"]], "roles of three databases")
    q(o, "BEGIN")
    q(o, "CREATE ROLE dave")
    q(o, "ROLLBACK")
    check(q(app, "SELECT count(*) FROM pg_roles WHERE rolname = 'dave'") == [["0"]], "a rolled back role is no one's")

    # CL5: a database's attributes. erin (CREATEDB) makes a database: its owner.
    q(pg, "CREATE ROLE erin LOGIN CREATEDB")
    er = connect(s.port, "postgres", "erin")
    q(er, "CREATE DATABASE erins")
    check(q(app, "SELECT pg_get_userbyid(datdba), datconnlimit, datallowconn, datistemplate FROM pg_database WHERE datname = 'erins'")
          == [["erin", "-1", "t", "f"]], "the creator owns the database, seen from another")
    e = error_of(a, "ALTER DATABASE erins SET work_mem = '1MB'")
    check(e.get("C") == "42501" and e.get("M") == "must be owner of database erins", "not the owner: %s" % e)
    e = error_of(a, "CREATE DATABASE alices")
    check(e.get("C") == "42501" and e.get("M") == "permission denied to create database", "no CREATEDB: %s" % e)
    # Its CONNECT revoked and granted from the postgres database (its owner's).
    q(er, "REVOKE CONNECT ON DATABASE erins FROM PUBLIC")
    check(login_error(s.port, "erins", "alice").get("C") == "42501", "CONNECT of another database revoked")
    q(er, "GRANT CONNECT ON DATABASE erins TO alice")
    check(login_error(s.port, "erins", "alice") == {}, "CONNECT of another database granted")
    check(q(app, "SELECT has_database_privilege('alice', 'erins', 'CONNECT'), has_database_privilege('bob', 'erins', 'CONNECT')")
          == [["t", "f"]], "has_database_privilege of another database")
    # Settings at a login: the database's, then the role's in it.
    q(er, "ALTER DATABASE erins SET work_mem = '7MB'")
    q(er, "ALTER DATABASE erins SET search_path = s0")
    q(pg, "ALTER ROLE alice IN DATABASE erins SET search_path = s1")
    x = connect(s.port, "erins", "alice")
    check(q(x, "SHOW work_mem") == [["7MB"]] and q(x, "SHOW search_path") == [["s1"]], "the settings of the database and the role")
    x.terminate()
    x = connect(s.port, "erins", "erin")
    check(q(x, "SHOW search_path") == [["s0"]], "the database's setting for another role")
    x.terminate()
    rs = q(pg, "SELECT d.datname, CASE WHEN s.setrole = 0 THEN '-' ELSE pg_get_userbyid(s.setrole) END, s.setconfig::text"
               " FROM pg_db_role_setting s JOIN pg_database d ON d.oid = s.setdatabase ORDER BY 2")
    check(rs == [["erins", "-", "{work_mem=7MB,search_path=s0}"], ["erins", "alice", "{search_path=s1}"]], "pg_db_role_setting: %s" % rs)
    # CONNECTION LIMIT: a superuser not counted.
    q(er, "ALTER DATABASE erins CONNECTION LIMIT 1")
    x = connect(s.port, "erins", "alice")
    e = login_error(s.port, "erins", "erin")
    check(e.get("C") == "53300" and e.get("M") == 'too many connections for database "erins"', "CONNECTION LIMIT: %s" % e)
    check(login_error(s.port, "erins", "postgres") == {}, "a superuser past the limit")
    x.terminate()
    check(logs_in_soon(s.port, "erins", "erin") == {}, "a free connection")
    # ALLOW_CONNECTIONS false: no one's, a superuser's either.
    q(er, "ALTER DATABASE erins WITH ALLOW_CONNECTIONS false CONNECTION LIMIT -1")
    e = login_error(s.port, "erins", "postgres")
    check(e.get("C") == "55000" and e.get("M") == 'database "erins" is not currently accepting connections', "ALLOW_CONNECTIONS: %s" % e)
    q(er, "ALTER DATABASE erins ALLOW_CONNECTIONS true IS_TEMPLATE true")
    e = error_of(er, "DROP DATABASE erins")
    check(e.get("C") == "55000" and e.get("M") == "cannot drop a template database", "IS_TEMPLATE: %s" % e)
    # OWNER TO and REASSIGN OWNED (the cluster's shared objects).
    q(pg, "ALTER DATABASE erins OWNER TO alice")
    check(q(o, "SELECT pg_get_userbyid(datdba) FROM pg_database WHERE datname = 'erins'") == [["alice"]], "ALTER DATABASE OWNER TO")
    e = error_of(pg, "DROP ROLE alice")
    check(e.get("C") == "2BP01" and "owner of database erins" in e.get("D", "").split("\n"), "a database's owner: %s" % e)
    acl = q(o, "SELECT datacl::text FROM pg_database WHERE datname = 'erins'")
    check(acl == [["{=T/alice,alice=CTc/alice}"]], "the ACL's old owner's items the new owner's (aclnewowner): %s" % acl)
    for c in (pg, app, a, o, er):
        c.terminate()
    s.stop()

    # A restart: the roles, the grants, the two-phase commit's table.
    s = Server("--data", data)
    app = connect(s.port, "app")
    check(q(app, "SELECT rolname FROM pg_roles WHERE rolname IN ('alice', 'bob', 'carol') ORDER BY 1")
          == [["alice"], ["bob"], ["carol"]], "the roles after a restart")
    check(q(app, "SELECT count(*) FROM u") == [["0"]], "the two-phase commit's table after a restart")
    check(login_error(s.port, "app", "alice") == {}, "alice logs in after a restart")
    at = q(app, "SELECT pg_get_userbyid(datdba), datistemplate, datacl::text FROM pg_database WHERE datname = 'erins'")
    check(at == [["alice", "t", "{=T/alice,alice=CTc/alice}"]], "a database's attributes after a restart: %s" % at)
    x = connect(s.port, "erins", "alice")
    check(q(x, "SHOW work_mem") == [["7MB"]], "the database's settings after a restart")
    x.terminate()
    e = login_error(s.port, "app", "nobody")
    check(e.get("C") == "28000", "still no unknown users: %s" % e)
    s.stop()

    # --superuser-for-unknown: the behaviour before.
    s = Server("--data", data, "--superuser-for-unknown")
    check(login_error(s.port, "app", "nobody") == {}, "--superuser-for-unknown lets an unknown user in")
    s.stop()

    # --superuser at the cluster's making: the bootstrap superuser's name.
    data2 = os.path.join(WORK, "data2")
    shutil.rmtree(data2, ignore_errors=True)
    s = Server("--data", data2, "--superuser", "admin")
    check(login_error(s.port, "postgres", "admin") == {}, "the bootstrap superuser by --superuser")
    e = login_error(s.port, "postgres", "postgres")
    check(e.get("C") == "28000", "postgres is no role of a cluster made with --superuser admin: %s" % e)
    ad = connect(s.port, "postgres", "admin")
    check(q(ad, "SELECT current_user, usesuper FROM pg_user WHERE usename = current_user") == [["admin", "t"]],
          "the bootstrap superuser's name in pg_user")
    s.stop()
    s = Server("--data", data2)
    check(login_error(s.port, "postgres", "admin") == {}, "the cluster keeps its superuser's name")
    s.stop()

    hba_section()
    predefined_section()
    migration_section()
    locale_section()

    if failures:
        sys.stderr.write("%d failure(s)\n" % len(failures))
        sys.exit(1)
    print("cluster: ok")


main()
