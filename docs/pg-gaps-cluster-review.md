# Series 13: adversarial review of the PostgreSQL gaps (G1–G16) and the cluster (CL1–CL8)

Status: started 2026-12-17 (the user: «Давай теперь основательно всё состязательно
тестировать. G1-G16 и CL1-CL8»). Rounds H-R1 to H-R15 over docs/sql-pg-gaps-design.md
(G1–G16) and docs/msqld-cluster-design.md (CL1–CL8). Each round tries to break what its
part promises: hostile inputs compared with PostgreSQL 19 by pgdiff where PostgreSQL has
the feature, failures and races where it is the stores' or the server's. It fixes what
breaks, with a test, and logs what held. A round's inputs are kept in tests/pgdiff/inputs
(`*_hostile.sql`), its known differences in tests/pgdiff/expected.

## Plan

| round | focus |
|---|---|
| H-R1 | G1, G6: UPDATE ... FROM / DELETE ... USING (a row joined twice, self-joins, LATERAL, RETURNING of both sides), MERGE (every action, a row matched twice, NOT MATCHED BY SOURCE, RETURNING merge_action(), triggers, constraints, generated columns), data-modifying CTEs (one row changed by two, RETURNING fed on, snapshots) |
| H-R2 | G2: ALTER TABLE on data and dependents: a column's type under indexes, FKs, views, generated columns, defaults, CHECKs, RLS policies; constraints added over bad rows; a failed ALTER's rollback; reopen of both stores |
| H-R3 | G3: enums (ADD VALUE BEFORE/AFTER, order, in a transaction), domains (CHECK over NULL, in arrays and composites, ALTER DOMAIN over data, defaults), composites (nested, ALTER TYPE ADD/DROP ATTRIBUTE, in keys), DROP ... CASCADE |
| H-R4 | G4, G5: generated columns (expressions over each other, UPDATE, COPY, ALTER, inheritance of defaults, triggers seeing them), uuid, error fields and CONTEXT against PostgreSQL's |
| H-R5 | G7: roles and privileges as an attacker: grant-option chains, REVOKE CASCADE / RESTRICT, SET ROLE / SESSION AUTHORIZATION escapes, SECURITY DEFINER and search_path, default privileges, owners' implicit rights, column privileges, functions and sequences, views as their owners |
| H-R6 | G8, G9: WINDOW clause (inheritance, frames, EXCLUDE with peers and ties), AT TIME ZONE (DST edges, offsets, names), interval qualifiers, infinite intervals in arithmetic, "char" |
| H-R7 | G10, G11: expression and partial indexes (planner use against results, NULLs, DESC NULLS FIRST, unique partial), COMMENT ON, WITH; materialized views (REFRESH CONCURRENTLY over duplicates, NO DATA, dependents, privileges) |
| H-R8 | G12, G13: multidimensional arrays (bounds, slices, concatenation of dimensions, input/output, functions), advisory locks (session/transaction, shared/exclusive, counts, across msqld sessions and workers), EXPLAIN EXECUTE, CTAS EXECUTE |
| H-R9 | G14: ranges and multiranges: bounds, empty, infinite, canonical forms, operators, aggregates, indexes and keys, input syntax |
| H-R10 | G15: collations: ICU and deterministic ones, nondeterministic equality in keys, GROUP BY, DISTINCT, LIKE, indexes, ORDER BY, CREATE COLLATION options |
| H-R11 | G16: row-level security as an attacker: leaky functions, views, COPY, FK and ON CONFLICT, RETURNING, MERGE, triggers, policies combining, FORCE, BYPASSRLS, row_security off |
| H-R12 | CL2, CL3: two-phase commits across the stores: crashes at every step, in-doubt resolution, savepoints, rollbacks, roles referred to and dropped concurrently |
| H-R13 | CL4, CL5: msqld's cluster: concurrent role statements across databases and workers, DROP ROLE / DROP OWNED races, database attributes (CONNECTION LIMIT under load, ALLOW_CONNECTIONS, templates), branches |
| H-R14 | CL6: pg_hba.conf hostile: the parser (fuzzed lines, includes loops, regexes), each method's bypass attempts, reload races, TLS / non-TLS rules |
| H-R15 | CL7, CL8: predefined roles' escapes (pg_signal_backend against superusers, pg_database_owner's ownership chains), migration hostile (conflicting roles, a crash in the middle, branches, many databases) |

## H-R1: G1, G6 (2026-12-17)

Input: tests/pgdiff/inputs/dml_join_hostile.sql, 212 units equal to PostgreSQL 19. It
covers UPDATE ... FROM and DELETE ... USING (a row joined twice, self-joins, LATERAL,
RETURNING of both sides, a FROM name shadowed in a subquery), multiple-column SET, MERGE
(every action, a row matched twice, NOT MATCHED BY SOURCE, RETURNING, WHEN conditions)
and data-modifying CTEs (one row changed by two, snapshots), plus PostgreSQL's
errorMissingRTE cases.

Defects fixed:

1. The main statement saw its CTEs' writes, and two CTEs updated one row twice.
   PostgreSQL uses one snapshot. Fix: snapshot work tables and `Engine::StmtRows`
   (docs/sql-pg-gaps-design.md, G6).
2. A reference to a relation that is not visible gave plain "missing FROM-clause entry".
   PostgreSQL gives its HINTs and DETAILs: the alias to use, an entry that cannot be
   referenced from this part, LATERAL to mark, 42P10 for a DML target inside LATERAL.
   Fix: `Binder::missing_rte`, with positions on `*` items too.
3. `SET (a, b) = (...) | ROW(...) | (SELECT ...)` was a syntax error. It is now
   PostgreSQL's MultiAssignRef: the subquery is run once, and count mismatches and
   bad sources give 42601 at their positions.
4. `UPDATE t ... FROM s` with `(SELECT s.v FROM s ...)` in SET or RETURNING read the
   outer s in place of the subquery's own s, so the result came out NULL.
   Fix: `shadowed` in the FROM rewrite.
5. MERGE `RETURNING *` put the target before the source. Fixed: source first, as in
   PostgreSQL.
6. MERGE RETURNING of the source's columns with an INSERT action was refused (0A000).
   It now works: the INSERT's query passes the source columns through.
7. A MERGE action read the relation its clause has no row of, which set NULLs in every
   row. It is now 42P01 "invalid reference to FROM-clause entry".
8. Messages that differed from PostgreSQL's:
   - an SRF, aggregate or window function in a MERGE WHEN condition;
   - an aggregate in UPDATE's SET ("... in UPDATE");
   - the HINT for `SET t.c`;
   - CREATE VIEW with a data-modifying WITH.

Held: ON CONFLICT with FROM-like sources, MERGE with triggers, generated columns, FKs,
and a row matched twice (21000). rowsecurity.sql: four units are now equal (the G6 gap).

## H-R3: G3 (2026-12-17)

Input: tests/pgdiff/inputs/types_hostile.sql, 191 units, 190 equal to PostgreSQL 19 (one
known difference). It covers:
- enums: ADD VALUE BEFORE / AFTER / IF NOT EXISTS, in a transaction, ordering, in arrays
  and composites, RENAME VALUE under data;
- domains: NOT NULL and CHECK over NULL, nested domains, arrays of a domain, ALTER DOMAIN
  over data, defaults, COPY, RENAME CONSTRAINT, functions of them;
- composites: nested, in keys, in arrays, NULL fields, field assignment in INSERT and
  UPDATE, ALTER TYPE's attribute commands under data, a type made later;
- DROP ... CASCADE of each.

Defects fixed:

1. An enum value added in a transaction was usable before the commit; PostgreSQL refuses
   it (55P04, the HINT).
2. An array of a domain did not check its elements, and its literal's error had no
   position.
3. COPY's error over a domain column had the line's CONTEXT; PostgreSQL's names the
   column.
4. DROP TYPE / DOMAIN ... CASCADE was refused (0A000) whenever something depended on the
   type.
5. ALTER TYPE ADD / DROP / ALTER / RENAME ATTRIBUTE was a syntax error (the design said
   0A000).
6. INSERT INTO t (c.f) and UPDATE ... SET c.f.g were syntax errors.
7. RENAME VALUE did not rewrite an enum's values inside a composite. ADD VALUE did not
   reach a composite's attribute of the enum (the attribute kept the old description).
8. `DROP FUNCTION f(int)` dropped `f(d)`, where d is a domain over int.
9. pg_constraint had no rows for the domains' constraints.
10. RENAME CONSTRAINT on a domain used another's words.
11. A dependent object's attributes were listed first attribute first; PostgreSQL lists
    the last first.
12. A cast chain over a column (`m::text::mood`) named its column `mood`; PostgreSQL
    names it `m`.
13. A composite's SQL with its ALTERs appended would have failed a load once a type an
    ALTER named was dropped. Found by the round's unit test. Fix: the CREATE TYPE is made
    again.
14. A domain's checks are bound over the checked value as their column 0, but the
    walkers over a query's columns went into them. A domain cast that was not folded
    (under a nondeterministic collation, in HAVING) then failed with `column "d.value"
    must appear in the GROUP BY clause`, and a join's column map could move the check's
    column. Fix: `row_args`, so the walkers stop at the value.

Seven units of other corpora became equal (plpgsql_record, identity_review, rangetypes,
multirangetypes): DROP ... CASCADE and the dependents' order.

Held:
- enum order after BEFORE / AFTER in keys and indexes;
- domain checks over NULL (a CHECK is not violated by NULL; NOT NULL is);
- ALTER DOMAIN ADD CONSTRAINT over bad rows, NOT VALID and VALIDATE;
- nested composites' text input and output (quotes, empty fields);
- record comparison with NULL fields;
- a composite in a primary key;
- the state after ROLLBACK.

## H-R15: CL7, CL8 (2026-12-17)

Input:
- tests/pgdiff/inputs/predefined_hostile.sql (212 units, 211 equal to PostgreSQL 19), the
  predefined roles as an attacker's ladder:
  - pg_database_owner's ownership chains (members of the owner, NOINHERIT members, an
    owner changed, pg_database_owner as a database's owner);
  - pg_signal_backend against superusers, under SET ROLE and SET SESSION AUTHORIZATION;
  - pg_read_all_data / pg_write_all_data on catalogs, schemas without USAGE, row
    security and sequences;
  - membership options (INHERIT FALSE, SET FALSE, ADMIN, CREATEROLE);
  - cycles through the predefined roles' own memberships;
  - reserved names, comments, REASSIGN / DROP OWNED of predefined roles;
  - pg_checkpoint, pg_maintain.
- tests/unit/sql_cluster_hostile_test.cpp [hr15], CL8's migration:
  - two files whose own memberships make a loop together;
  - a file's SUPERUSER role of a name the cluster has;
  - a crash at each phase of a migration;
  - six files of overlapping roles joined in turn.

Defects fixed:

1. **A non-superuser cancelled and terminated a superuser's session.** Under SET ROLE
   p_eve, `pg_cancel_backend(pg_backend_pid())` cancelled and `pg_terminate_backend`
   ended the superuser's session: its own pid skipped the checks. Under SET SESSION
   AUTHORIZATION the session counted as the new role's. PostgreSQL's counts as the role
   it logged in as (proc->roleId), so a superuser's session acting as another role was
   that role's to signal, and pg_stat_activity showed it as that role. Now: the own pid
   is checked like another's, and a session's role is its login role (usename too).
2. **DROP OWNED BY pg_database_owner dropped what it owns** (a schema and its table).
   REASSIGN OWNED BY a predefined role took its objects. Both are now 2BP01, as for
   PostgreSQL's pinned roles.
3. **pg_maintain reached a schema without USAGE.** REFRESH MATERIALIZED VIEW, VACUUM,
   ANALYZE and REINDEX of `s.x` checked MAINTAIN only. They now check the schema's USAGE
   first (RangeVarGetRelidExtended's LookupExplicitNamespace).
4. **COMMENT ON ROLE failed in every database of a cluster** with "no catalog object of
   OID ...": the role's object is the cluster's. A predefined role's failed anywhere.
   Role comments are now the cluster's (pg_shdescription): written there, read by every
   database. A predefined role's comment lives in its `predefrole` object.
5. **CL8: memberships from two files closed a loop.** Each file's were loop-free alone
   (six files: k3 ∈ k2 ∈ k1 ∈ k0 ∈ k4 ∈ k3). A membership that would close a loop is
   now not taken, with a line on stderr (AddRoleMems' check).
6. **CL8: files made alone all have OID 5**, and the cluster keeps databases'
   attributes by OID. Joined to one embedded cluster, the files shared an owner, an ACL
   (CONNECT) and ALLOW_CONNECTIONS. A database joined with the OID of another store's
   now gets a new one, and its own attributes follow. msqld numbers its own (L3).
7. **Messages:**
   - a non-superuser's write to a catalog is "permission denied for table pg_authid"
     (it was the superuser's message);
   - ALTER ROLE pg_x RENAME has RenameRole's DETAIL;
   - PostgreSQL 18's pg_signal_autovacuum_worker (6392) is there (no effect: no
     autovacuum).

Held:
- pg_read_all_data still under row security, and it reads pg_authid as PostgreSQL's;
- pg_write_all_data has no INSERT / UPDATE / DELETE / TRUNCATE on catalogs, and no
  TRUNCATE at all;
- INHERIT FALSE gives the privileges only after SET ROLE; SET FALSE refuses SET ROLE;
- a NOINHERIT member of the database's owner owns only after SET ROLE;
- the pg_database_owner chain follows an ALTER DATABASE OWNER at once;
- pg_database_owner takes no members and owns no database;
- the predefined roles' own memberships refuse loops;
- ADMIN, and CREATEROLE without ADMIN, are PostgreSQL's;
- across a migration:
  - the cluster's attributes are kept against a file's SUPERUSER, CREATEROLE,
    BYPASSRLS, LOGIN and password;
  - at both images of the migration's two phases, the migration is all there or not at
    all, and joined again the roles, owners, ACLs and memberships are the same, with
    each role once;
  - with six files, the first file a role is in decides its attributes, each file's
    owner, grants and database owner are its own, and DROP ROLE of any of them is
    refused.

Known: unit 197 (no regrole type).

## Series 13 in sum

15 rounds over G1–G16 and CL1–CL8, 2026-12-17. Fifteen pgdiff inputs and four msqld /
unit suites were written as attacks. Each round's defects were fixed in its commit:
- leaks of hidden rows and privilege escapes (RLS, policies after RENAME, MAINTAIN past
  USAGE, signals to superusers' sessions);
- concurrency (a thread's statement state restored by a foreign fiber, login counting,
  DROP ROLE across databases);
- pg_hba.conf's reading, ported from hba.c and checked against PostgreSQL's on 404 files
  and 1200 logins;
- migration loops and database-OID collisions;
- many smaller divergences from PostgreSQL 19's messages and semantics.

## H-R14: CL6 (2026-12-17)

Input: tests/pgdiff/hbadiff.py (ctest `hbadiff`), against PostgreSQL 19, in three parts.
1. pg_hba_file_rules of 404 files, each written as both servers' pg_hba.conf: 104 by
   hand and 300 random lines of the format's tokens. The handwritten ones attack:
   - quotes, continuations, comments and `@file` lists;
   - includes and their loops, `include_dir` with a directory, a dangling symlink and
     `.conf` in it, an included directory, an `@file` of itself;
   - NUL and CR bytes, a line of 20000 names;
   - addresses and masks, methods and options;
   - patterns ARE takes and ECMAScript does not.
2. 1200 logins (four roles, five databases, TLS required and refused) under 30 files of
   random rules. Their tokens are:
   - keywords quoted and not, `+role`, `/regex`, `@file`;
   - the loopback's addresses and masks;
   - hostssl, hostnossl and hostnogssenc;
   - trust, reject and password methods.
   Both servers take TLS.
3. msqld alone: logins while pg_hba.conf flips under SIGHUP among two rule sets and a
   file with an error.

Before the fix, 195 of 384 files differed. Defects fixed (pgwire/hba.cpp is now hba.c's
reading ported token for token):

1. **The tokenizer was not PostgreSQL's**:
   - A quote anywhere made a token a name: `al"l"` was no keyword. In PostgreSQL only a
     token that starts with a quote is.
   - An unclosed quote was the line's error. PostgreSQL's runs to the line's end
     (`... 127.0.0.1/32 "trust` is a rule).
   - Empty list items were kept as tokens: `a,,b` gave `""`.
   - A line's leading commas were not skipped.
   - `@file` was expanded in the database and user fields only. PostgreSQL's expands it
     in every field, and an `@file`'s include lines too.
   - A continuation joined lines with a blank: `tru\` then `st` was two tokens.
   - A `\` on the file's last line dropped the line.
   - A CR inside a line was a blank.
   - A NUL ended the line. In PostgreSQL's (fgets, strlen) a NUL joins the line to the
     next one.
   - An `include` line was taken by its first field being one unquoted token. In
     PostgreSQL's it is any line of two fields whose first token's text is `include`
     (`"include"` too, `include a,b` includes a). `include a b` is an invalid
     connection type.
2. **Addresses were inet_pton's.** `127.1/32` was refused; PostgreSQL's getaddrinfo
   takes it as 127.0.0.1. The address column showed the text as written; now it shows
   the address.
3. **`/regex` was std::regex's ECMAScript**:
   - `(?i)`, `***=`, `[[:<:]]` and `a{,3}` failed the file;
   - `^\m` matched otherwise.
   It is now PostgreSQL's ARE, the ported engine with the C collation
   (`sql::auth_regex_error`, `auth_regex_search`), as hba.c's. A quoted `"/^a"` is a
   pattern too, as in PostgreSQL.
4. **`local` and `hostgssenc` lines failed the whole file**, so PostgreSQL's own
   pg_hba.conf, with `local all all peer`, could not be used. They are now rules that
   match nothing, with a note in the error column. `hostssl` without TLS gets
   PostgreSQL's note "hostssl record cannot match because SSL is disabled".
5. **The checks ran in another order, with other messages.** These now follow
   PostgreSQL's:
   - host name with a CIDR mask;
   - `invalid IP mask "...": Name or service not known`;
   - "multiple values specified for host address";
   - `clientcert` / `clientname` only on hostssl, and their values;
   - every option of PostgreSQL's methods, with "is only valid for authentication
     methods ...";
   - peer, cert and gss against the connection type;
   - ldap's and radius' required arguments;
   - "could not open file ...: No such file or directory";
   - include_dir's "could not open directory".
   msqld's own refusals (a host name, a method it has not, client certificates) come
   after PostgreSQL's checks, so a line PostgreSQL refuses gets its error.

Held:
- every reachable file, including include loops and an `@file` of itself, ends at
  PostgreSQL's nesting bound;
- under random rules, no login PostgreSQL refuses got into msqld, and none PostgreSQL
  lets in was refused (all 1200 equal, with and without TLS);
- in about 2000 logins during flips, the file with an error was never taken: x1, let in
  only by it, was refused every time;
- each login saw one rule set, never a mix.

Known differences, all lines PostgreSQL takes as rules: host names, the methods msqld has
not (ident, peer, ldap, ...), client certificates, and `local` / `hostgssenc` shown with
their note. 10 of the 404 files differ only in these.

## H-R13: CL4, CL5 (2026-12-17)

Input: tests/msqld/cluster_hostile_test.py (ctest `msqld.cluster_hostile`): msqld
--data on four threads against many client threads. It covers:
- nine clients over three databases making, dropping, granting and revoking eight roles
  at random, in and out of transactions;
- DROP ROLE in one database racing GRANTs, CREATE TABLE ... OWNER TO, REASSIGN OWNED
  and DROP OWNED in another;
- bursts of logins against a database's and a role's CONNECTION LIMIT, a limit lowered
  under its sessions, ALLOW_CONNECTIONS false with a session in, a template with a
  session in (55006) and without;
- a Query of several statements (one implicit transaction) with role statements;
- three rounds of SIGKILL while four databases' clients commit a role and a row
  together, checked after the restart.

Defects fixed:

1. **A thread's statements failed with 54001 "stack depth limit exceeded ... 0 kB are
   left" forever** after a cluster operation ran on it. A cluster operation runs on the
   cluster's home thread (`run_at`) in a fiber with no statement of its own. When it
   waited (StackSuspend), it set aside the state of whichever statement owned that
   thread — stack bounds, catalog session, float digits, regex state — and put it back
   at its end, by when that statement had ended. The thread kept stale stack bounds and
   a stale session scope: every later statement of every session on it failed (54001,
   and once XX000). A StackSuspend in a fiber without the thread's statement lock now
   touches nothing.
2. **CONNECTION LIMIT was passed by a burst of logins**: 16 at once against a role's
   limit of 2 got 11 in. The count was of the sessions in the registry, and a session
   entered it after the check. The server now checks and counts a login in one step,
   per database and per role across all databases (PostgreSQL's role limit is the
   cluster's).

Held:
- under the random role load, only the expected errors (42710, 42704, 40001, 55P03,
  40P01, 2BP01, 0LP01);
- every database sees one set of roles;
- no ACL item and no owner outlives its role, during the races and after a restart;
- a limit lowered under its sessions keeps them and refuses new logins;
- a session in a database closed to logins goes on;
- a template in use is refused 55006;
- a Query's statements are one transaction;
- after each SIGKILL, in every database, the rows and the roles of the two-phase commits
  are equal sets and every acknowledged commit is there (L2).

Open: role statements on a database branch other than main (CL3: committed after the
cluster) were not attacked here.

## H-R12: CL2, CL3 (2026-12-17)

Input: tests/unit/sql_cluster_hostile_test.cpp, `[hr12]` (5 cases). PostgreSQL has no
counterpart to compare with: the attacks are on law L2 (a transaction that writes roles
and rows has both or neither) and L3 (no reference outlives its role). They are:
- savepoints: released inside others, nested, rolled back to after a role statement that
  failed with nothing written, and after one that failed halfway (`DROP ROLE old1,
  nosuch`);
- autocommitted role statements that fail halfway (DROP ROLE, GRANT role of two members);
- PL/pgSQL EXCEPTION blocks around CREATE ROLE and GRANT, caught and not;
- a procedure's COMMIT and ROLLBACK between role statements and rows, with crash images
  at both phases of its COMMIT;
- waits between the cluster's writer and two databases' writers in one thread;
- every kind of new reference (owner, table and column grants, default privileges, a
  policy's role, a schema's owner, a function's owner, a sequence's grant) made while
  another database drops the role;
- DROP ROLE from another database of the same process.

Defect fixed:

1. **DROP ROLE from database b dropped a role that database a's committed objects
   referred to**, when the databases were joined to a cluster by the embedded API
   (`Database::set_cluster`), i.e. without msqld's hook. It left a dangling grant (L3).
   The cluster now keeps the databases joined to it in the process. DROP ROLE asks them
   when no server answers, with PostgreSQL's DETAIL "1 object in database a".

Held:
- a released savepoint's role writes belong to the one around it (ROLLBACK TO the outer
  one: 0A000);
- a failed role statement that wrote nothing can be rolled back to;
- an autocommitted role statement that failed halfway leaves nothing;
- a procedure's COMMIT is a two-phase commit of its own: a crash after its prepare
  drops both, after its decision keeps both; its ROLLBACK drops both;
- the waits end in 40P01 or 55P03, never a hang, and the writers are free afterwards;
- each kind of new reference to a role dropped meanwhile fails its commit with 40001,
  and none survives.

Open:
- Rolling a role statement back to a savepoint is refused (0A000), as CL3 states, and
  PostgreSQL allows it. This covers ROLLBACK TO after a role statement that failed
  halfway, and a PL/pgSQL EXCEPTION block that catches an error after a role statement:
  the whole call fails, and nothing of it is kept.
- A database on a branch other than main commits after the cluster (CL3), so a crash
  between the two keeps the role without the rows.
- No regrole type.

## H-R11: G16 (2026-12-17)

Input: tests/pgdiff/inputs/rls_hostile.sql, 228 units, 222 equal to PostgreSQL 19 (6 known
differences in expected/rls_hostile.sql.diffs). Four roles attack a table with permissive,
restrictive and per-command policies:
- leaks through NOTICE-raising and erroring functions in WHERE, ORDER BY, the select list,
  FILTER, HAVING, EXISTS, joins' ON, LATERAL, CTEs, OFFSET 0 subqueries and windows;
- point lookups by the key of a hidden row;
- set operations against an unprotected table;
- COPY TO of the table and of a query;
- row_security = off;
- UPDATE, DELETE and INSERT reaching hidden rows or moving a row out of sight;
- ON CONFLICT on a hidden row's key;
- MERGE matched and not matched;
- FOR UPDATE, TRUNCATE;
- a prepared statement executed under other roles;
- a cursor fetched after SET LOCAL ROLE, savepoints over role changes;
- SET ROLE and SET SESSION AUTHORIZATION escapes;
- views owned by the table's owner and security_invoker views;
- SECURITY DEFINER functions;
- policies reading another table with its own policies, and their recursion;
- FORCE;
- policy DDL by a non-owner and its errors, pg_policy / pg_policies / pg_class;
- column renames and drops under policies.

No hidden row reached a function, an error, a COPY, a RETURNING or an ON CONFLICT
outcome beyond what PostgreSQL itself reveals.

Defects fixed:

1. **RENAME COLUMN left the policies naming the old column**: every later read of the
   table by a role they applied to failed. A view over the table was also refused as its
   reader, because its shape was bound with the policies.
2. DROP COLUMN of a column a policy reads was taken, leaving a broken policy; now 2BP01
   with the policies in the DETAIL, or CASCADE.
3. DROP TABLE's 2BP01 named relations unqualified outside the search path.

Held:
- the policies run below every predicate of the query: no function saw a hidden row;
- division by zero and casts over hidden rows raised nothing;
- WHERE id = <hidden> returned nothing;
- UPDATE / DELETE skip hidden rows; INSERT / UPDATE's WITH CHECK and the restrictive
  policy's 42501;
- ON CONFLICT DO UPDATE of a hidden row's 42501 (USING expression), as PostgreSQL's;
- MERGE's checks;
- FOR UPDATE through the UPDATE policies;
- TRUNCATE's privilege error;
- prepared statements per role;
- role escapes refused;
- owner views bypass, invoker views and definer functions as PostgreSQL's;
- policies over a protected table compose;
- 42P17 recursion;
- FORCE and row_security = off for the owner;
- the policy DDL's errors in PostgreSQL's order.

Open (listed differences):
- the order and number of calls of a side-effecting function over visible rows (the
  plans differ);
- a cursor's current_user after SET ROLE;
- TABLESAMPLE;
- regrole[].

The MERGE notice order in rowsecurity.sql (units 79, 84, 85, 87, 89) stays listed. Our
join reads MERGE's source first, while PostgreSQL's hash join reads its target's first
row before it builds the hash. The order of a side-effecting function's calls is the
plan's, so this is not a defect.

## H-R10: G15 (2026-12-17)

Input: tests/pgdiff/inputs/collations_hostile.sql, 150 units, 141 equal to PostgreSQL 19 (9
known differences in expected/collations_hostile.sql.diffs, 6 of them the unique-key gap and
what follows from it). It covers:
- derivation through operators, COALESCE, GREATEST, CASE, arrays, IN, ANY, LIKE, BETWEEN,
  aggregates, ORDER BY, set operations, VALUES, subqueries and CTEs;
- nondeterministic collations (case- and accent-insensitive) in GROUP BY, DISTINCT,
  DISTINCT ON, count(DISTINCT), =, IN lists, IN subqueries, NOT IN, ANY, joins, USING,
  UNION / INTERSECT / EXCEPT, windows, LIKE, the searches, min / max, array_agg DISTINCT,
  arrays and rows, ß and digraphs;
- unique keys of a nondeterministic collation;
- case mappings under C, ICU, Turkish and pg_c_utf8, regex classes, ILIKE;
- columns, CTAS, views, ALTER TYPE, domains with a collation;
- CREATE / ALTER / DROP COLLATION and their errors, pg_collation;
- SQL and PL/pgSQL functions' arguments.

Defects fixed:

1. **An IN list ignored a nondeterministic collation**: `x IN ('apple', 'banana')`
   under a case-insensitive collation returned 2 of 5 rows; `NOT IN` returned rows it
   should not.
2. **array_agg(DISTINCT x)** under a nondeterministic collation kept values equal by it.
3. `varchar || text` dropped the varchar's collation. A conflict of implicit collations
   was taken as "C": a comparison that should fail ran, and CREATE TABLE AS of it took a
   collation PostgreSQL refuses to derive.
4. VALUES with explicit collations that differ between rows was taken.
5. `CASE x COLLATE "C" WHEN y COLLATE "POSIX"` failed as a clash; PostgreSQL's
   CaseTestExpr is implicit.
6. A set operation's explicit clash had no position.
7. `collation for (1)` had a position.
8. ALTER COLUMN TYPE int COLLATE "C" was placed at the type.
9. DROP COLLATION "C"'s message did not quote the name.

Held:
- every explicit / implicit derivation error and its position in expressions;
- ORDER BY under C, ICU and numeric ICU (kn);
- GROUP BY / DISTINCT / UNION / joins / windows under nondeterministic collations;
- LIKE's MatchText, and the refusals of ILIKE, regexes and starts_with;
- the case mappings (Turkish i, ß, final sigma, digraphs);
- CREATE COLLATION's checks, IF NOT EXISTS, RENAME, DROP with dependents;
- domains' and columns' collations;
- functions' arguments.

Open (listed differences):
- BETWEEN's COLLATE bounds;
- INTERSECT's representative of a class;
- unique keys of nondeterministic collations;
- regcollation.

## H-R9: G14 (2026-12-17)

Input: tests/pgdiff/inputs/ranges_hostile.sql, 182 units, 179 equal to PostgreSQL 19 (3
known differences in expected/ranges_hostile.sql.diffs).

It covers:
- canonical forms at the subtypes' edges: int4 and int8 extremes, infinite dates and
  timestamps, NaN bounds;
- input syntax: whitespace, quotes, escapes, malformed text, multirange lists with empty
  and overlapping members;
- every operator with empty and unbounded operands, set operations that would split,
  range_merge;
- the aggregates with NULLs, empties and windows;
- keys, DISTINCT and GROUP BY over equal values written differently, ON CONFLICT, COPY
  both ways;
- user ranges over float8, text with "C", int4[] and a domain, and their errors;
- polymorphic SQL functions, arrays of ranges, JSON;
- the casts between range types.

Defects fixed (all bind time):

1. A constructor took any cast of its bounds: int4range(1.5, 2.5) was [2,3);
   PostgreSQL has no such function.
2. `@>` / `<@` with an element of another type (int4range @> bigint or numeric,
   numrange @> integer) was coerced; PostgreSQL has no operator.
3. min and max of ranges existed.
4. Casts between range types (int4range::numrange, ::int8range) were taken.
5. CREATE TYPE AS RANGE with an option of a number value was a syntax error.
6. A json subtype gave our own message, not DefineRange's opclass error.
7. A user range over a domain did not check the bounds (posr(0, 3) with posint).
8. An unknown literal in UNION beside a range lost the type's identity (mod): '[1,1]'
   was kept as a different row from [1,2).
9. `int4range(1, 5)::int4multirange::text` was named "text", not "int4range".

Held:
- canonicalization at int4's and int8's maximum (overflow errors);
- empty from equal exclusive bounds;
- the input parser's errors;
- '{}' and empty members of multiranges;
- range - range that would split (22000);
- range + range not adjacent (22000);
- the aggregates;
- ordering of empty and unbounded ranges;
- keys of equal ranges written differently (23505);
- COPY FROM of a range's text;
- DROP TYPE with a dependent column (2BP01) and CASCADE;
- pg_type and pg_range rows;
- anyrange, anymultirange and anycompatiblerange functions, and the 42P13 of a range
  result without a range argument.

Open (listed differences):
- COPY TO's order on a keyed table;
- a domain over the subtype in `@>`;
- UNION's "could not convert" message.

## H-R8: G12, G13 (2026-12-17)

Input: tests/pgdiff/inputs/arrays_advisory_hostile.sql, 250 units, 246 equal to
PostgreSQL 19 (4 known differences in expected/arrays_advisory_hostile.sql.diffs). It
covers:
- array input and output at the edges: int4 bounds, 6 and 7 dimensions, malformed nesting,
  empty dimensions, quoting;
- comparisons of shapes;
- subscripts and slices with lower bounds, NULL, unknown, numeric and bigint subscripts;
- assignment that grows, shrinks or goes out of range, slices, INSERT's subscripted
  targets;
- `||`, array_append and array_cat across dimensions;
- the functions refused over many dimensions;
- trim_array, array_reverse, array_sort, array_fill, unnest, generate_subscripts;
- array_agg of arrays, ARRAY(SELECT ...), JSON;
- DISTINCT, GROUP BY, keys and COPY over shapes;
- PL/pgSQL FOREACH SLICE and assignments;
- advisory locks in one session: counts, shared and exclusive, the extreme keys, NULLs,
  transactions, savepoints, a PL/pgSQL EXCEPTION block, pg_locks, lock_timeout,
  deadlock_timeout;
- EXPLAIN EXECUTE and CREATE TABLE AS EXECUTE: column lists, WITH NO DATA, IF NOT EXISTS,
  TEMP, UNLOGGED, bad arguments, a DML target, DEALLOCATE.

Defects fixed:

1. **CREATE TEMP TABLE ... AS EXECUTE lost the table at the next failing statement**
   ("Container ... is not found"). The prepared statement ran through execute(), which
   ended the statement's own transaction. The table made after it was then an
   uncommitted write of the session store. It now runs inside the statement.
2. An array subscript of numeric, unknown ('2') or bigint type was refused; PostgreSQL
   coerces it to int4 by assignment.
3. `INSERT INTO t (a[1], a[2])` was refused as "specified more than once".
4. `array_cat(NULL::int[], '{{1}}')` found no function.
5. unnest of several arrays in FROM found no function.
6. The 7-subscript error had a position (PostgreSQL's has none).
7. `CREATE TABLE ... AS EXECUTE ... WITH NO DATA`'s tag was "CREATE TABLE AS", not
   "SELECT 0".
8. CREATE UNLOGGED TABLE was a syntax error; UNLOGGED VIEW and MATERIALIZED VIEW now give
   PostgreSQL's errors.
9. SHOW deadlock_timeout gave "1000", not "1s".

Held:
- array_in's errors and dimension prefixes;
- the comparisons of shapes;
- slices outside an array and empty slices;
- growth with NULLs between, the lower bound moving down;
- 2202E for a multidimensional assignment outside the array;
- `||` across N and N-1 dimensions with the left's lower bounds;
- array_agg's 2202E;
- FOREACH SLICE and its errors;
- the advisory lock counts and their release at commit, rollback, ROLLBACK TO and an
  EXCEPTION block's end;
- pg_advisory_unlock's WARNINGs for transaction locks;
- pg_locks' columns.

Open (listed differences):
- EXPLAIN ANALYZE of DML;
- EXPLAIN (FORMAT json);
- a bigint subscript's position.

Advisory locks across sessions were not tested by this input (pgdiff is one session);
tests/unit/sql_advisory_test.cpp covers waits, lock_timeout and deadlocks.

## H-R7: G10, G11 (2026-12-17)

Input: tests/pgdiff/inputs/indexes_matviews_hostile.sql, 312 units, 296 equal to
PostgreSQL 19 (16 known differences, listed in expected/indexes_matviews_hostile.sql.diffs).
It covers:
- expression keys and their uniqueness: insert, update, COPY, ON CONFLICT;
- partial unique indexes and inference with a WHERE;
- DESC NULLS FIRST options and operator classes;
- the planner's results through expression and partial indexes;
- columns renamed, retyped and dropped under expression indexes;
- WITH and SET / RESET storage parameters on tables and indexes;
- COMMENT ON every object kind and obj_description;
- materialized views: REFRESH (CONCURRENTLY, NO DATA, over duplicates), writes,
  dependents, privileges, temporary objects, NULLS NOT DISTINCT.

Defects fixed:

1. **REFRESH MATERIALIZED VIEW read without the owner's privileges.** A user with MAINTAIN
   could refresh a matview whose owner had lost SELECT on its base table, and so get rows
   the owner may no longer read. REFRESH now binds as the owner and checks the owner's
   privileges.
2. ON CONFLICT DO NOTHING without a target raised a derived unique index's 23505.
   PostgreSQL treats every unique index as an arbiter.
3. `ON CONFLICT ((expr), ...)` and `ON CONFLICT (cols) WHERE predicate` were syntax errors.
   They now infer the expression and partial unique indexes; a predicate matches when the
   target's WHERE implies it.
4. Derived unique indexes were checked by name, not in creation order, so a row violating
   two of them named the wrong one.
5. `CREATE UNIQUE INDEX ... NULLS NOT DISTINCT` was a syntax error.
6. Index definitions:
   - an expression key that is a bare column (`(a)`) stayed an expression; PostgreSQL makes
     it a column key, which changes indkey and the name;
   - repeated key names in a generated name were not numbered (expr, expr1);
   - text_pattern_ops was dropped from the definition.
7. Index errors:
   - the Key DETAIL of an expression index had ruleutils' non-pretty parentheses;
   - a missing column in CREATE INDEX had no position;
   - a derived index's error in COPY had no CONTEXT line.
8. Storage parameters were checked but not kept: pg_class.reloptions was empty.
   - ALTER INDEX ... SET / RESET was missing.
   - RESET refused unknown names.
   - WITH (oids = false) was refused.
9. COMMENT ON DATABASE of another name gave an error, not PostgreSQL's WARNING.
10. A regclass literal naming nothing had no position when it was a call's argument.
11. Materialized views:
   - RENAME COLUMN of a column a matview reads was refused;
   - five messages differed from PostgreSQL's: REFRESH of a view, MERGE into a matview,
     FOR UPDATE on one, ALTER MATERIALIZED VIEW's column actions, CREATE UNLOGGED
     MATERIALIZED VIEW;
   - ALTER ... SET STATISTICS was a syntax error.

Held:
- expression and partial indexes' results against sequential reads;
- NULLs in unique expression keys;
- a partial unique index's rows outside its predicate;
- columns renamed under expression indexes, and the index rewritten;
- a dropped column's indexes dropped;
- REFRESH CONCURRENTLY's checks and its duplicate refusal;
- WITH NO DATA and reads of an unpopulated matview;
- writes refused (INSERT, UPDATE, DELETE, TRUNCATE, COPY FROM);
- dependents dropped depth first and DROP's DETAIL;
- MAINTAIN versus ownership;
- temporary objects refused in a matview;
- volatile functions evaluated at REFRESH.

Open (listed differences):
- int2vector;
- deparse of the bound form (`''::text`, implicit casts, pretty pg_matviews definitions);
- COMMENT ON built-in functions and types;
- ALTER ... SET SCHEMA of relations;
- the collation check order in ALTER COLUMN TYPE under an expression index;
- the role postgres and server files (environment).

Costs: docs/sql-pg-gaps-design.md, "G10 and G11 after H-R7" (insert -0.004 %,
keyed-insert +0.0003 %).

## H-R6: G8, G9 (2026-12-17)

Input: tests/pgdiff/inputs/window_time_hostile.sql, 213 units, 193 equal to PostgreSQL 19
(20 known differences, listed in expected/window_time_hostile.sql.diffs). It covers:
- named windows: inheritance of PARTITION BY and ORDER BY, the override and copy errors;
- ROWS, RANGE and GROUPS frames with offsets, EXCLUDE CURRENT ROW / GROUP / TIES over peers;
- first_value, last_value, nth_value under exclusion;
- RANGE over numeric, float (Infinity, NaN), date, timestamp, timestamptz, interval, time;
- every frame error, offsets that are NULL, negative, NaN, of a column, of a subquery;
- window functions misplaced (WHERE, GROUP BY, UPDATE, nested, in a definition);
- AT TIME ZONE at DST edges, offsets, POSIX zones, abbreviations, intervals, AT LOCAL;
- interval qualifiers and typmods, in columns too;
- infinite intervals in arithmetic, comparisons, aggregates, extract, to_char, date_bin;
- "char": input, output, casts, ordering, COPY.

Defects fixed:

1. RANGE with an offset over date, time, timestamp, timestamptz and interval was refused.
   PostgreSQL has in_range functions for each. The engine now implements their rules:
   - a date moves as its midnight;
   - a time moves by the offset's time part;
   - an infinite offset against an infinite key takes every row.
2. A negative or NaN RANGE offset gave ROWS's message. PostgreSQL's is "invalid preceding
   or following size in window function". An offset of the wrong type was not named, and
   the SQLSTATE was 42883, not 0A000.
3. Frame errors were at the function's position; gram.y puts them at the bound's.
   `ROWS 1 FOLLOWING` had the BETWEEN message.
4. A column in a frame offset reported "column does not exist". PostgreSQL reports
   "argument of ROWS must not contain variables" (42P10).
5. string_agg and json_object_agg were refused as window functions (slt review_q11 pinned
   the refusal; it now checks the values).
6. A window function in an OVER's definition had the nested-call message.
   Aggregate ORDER BY had another message.
7. make_interval existed only as parameter names: every call failed. Its seventh
   argument (secs) would not have been read by the strict call path (six slots).
8. date_bin was missing.
9. A timestamptz's text with a zone's name or abbreviation ("EST", "Asia/Kathmandu",
   "PST8PDT") was a syntax error.
10. interval(7), timestamp(8), time(7) kept their precision (format_type showed it).
    PostgreSQL makes it 6.
11. max("char") compared bytes ('\377' after 'z'). PostgreSQL has no max("char"), so it
    compares the values as text.

Held:
- the named-window rules and their errors at the definition;
- EXCLUDE in every mode with peers and ties;
- RANGE over infinities and NaN of floats and numerics, DESC keys, NULL keys;
- ntile, lag and lead edges;
- window functions refused in WHERE, GROUP BY, UPDATE and FILTER;
- AT TIME ZONE with offsets, POSIX zones, interval zones, abbreviations, infinite values;
- interval qualifiers in every form, YEAR TO MONTH through SECOND(p);
- infinite intervals in + - * /, against timestamps, in min / max / sum / avg, justify_*,
  date_trunc, to_char (NULL), isfinite;
- "char" input (\ooo, empty), output, casts to int and text, ordering, COPY.

Open (listed differences):
- **the session's TimeZone**: `SET TimeZone` changes SHOW only. timestamptz values are
  shown and read in UTC, and timestamptz ± interval adds days in UTC. Units 78–87 differ.
  This is the open TZ stage of docs/sql-json-design.md, and the largest gap this round
  found;
- ordered-set and hypothetical-set aggregates (WITHIN GROUP);
- timetz;
- the precision WARNING (no notices at bind time);
- numeric Infinity (extract of an infinite interval);
- interval_hash;
- "char" || unknown (PostgreSQL: ambiguous);
- the peers' order of a ROWS frame over NULL keys (unspecified);
- a typed literal's error position;
- a window argument's GROUP BY error has no position.

Costs: docs/sql-pg-gaps-design.md, "G8 and G9 after H-R6" (window probes in sql_bench:
+0.25 %, +0.02 %, +0.49 %).

## H-R5: G7 (2026-12-17)

Input: tests/pgdiff/inputs/roles_privs_hostile.sql, 516 units, 515 equal to PostgreSQL 19
(one known difference: automatically updatable views are not built). It covers:
- grant-option chains, REVOKE RESTRICT / CASCADE, GRANT OPTION FOR, GRANTED BY;
- column privileges in SELECT, UPDATE, INSERT, ON CONFLICT, RETURNING and COPY;
- the owner's implicit rights after revoking its own;
- NOINHERIT;
- SET ROLE / SESSION AUTHORIZATION escapes, SET LOCAL across savepoints;
- role grants with ADMIN, INHERIT and SET options;
- ALTER ROLE as a non-superuser;
- SECURITY DEFINER functions trying to change the role, search_path shadowing;
- default privileges;
- sequences' USAGE / SELECT / UPDATE;
- views as their owners and as invokers, nested both ways;
- EXECUTE through PUBLIC;
- schema USAGE and CREATE;
- TRUNCATE, REFERENCES and TRIGGER;
- ownership transfer, DROP ROLE / OWNED / REASSIGN.

Defects fixed:

1. `CREATE SCHEMA s AUTHORIZATION r` ignored r: the creator owned the schema, so r could
   not create in it.
2. A security hole: after a `set_config('role', ..., true)` refused inside a SECURITY
   DEFINER function, the session stayed the function's owner. The SET LOCAL had remembered
   the owner's role as the value to put back at the statement's end. A function's SET
   clause value leaked the same way through SET LOCAL. Fix: a setting a call puts back is
   not remembered as the transaction's.
3. ON CONFLICT DO UPDATE SET c = EXCLUDED.secret read a column without SELECT on it. The
   SET was bound after the privilege check.
4. GRANTED BY took only the current user. PostgreSQL 19 takes a role whose privileges the
   user has.
5. REVOKE of a role membership left the memberships granted through its ADMIN option.
   PostgreSQL refuses (2BP01) or cascades.
6. ALTER ROLE BYPASSRLS by a role without CREATEROLE named the wrong rule: the checks were
   by the attributes changed, not by those given, and in another order.
7. A qualified name skipped its schema's USAGE in these places:
   - a function call;
   - `'s.t'::regclass`, nextval('s.seq'), to_regclass (made NULL);
   - DROP / ALTER of a table, type or function.
   PostgreSQL refuses each with `permission denied for schema`.
8. The schema's owner could not drop another role's object in its schema.
9. `ALTER DEFAULT PRIVILEGES FOR ROLE r` asked SET ROLE (PostgreSQL asks r's privileges,
   with its own message). The entries were not sorted.
10. Views had no options: WITH (security_invoker) and ALTER VIEW SET were syntax errors. A
    security_invoker view is now the reader's, nested in an owner's view too.
11. pg_proc had no proconfig.
12. A PL/pgSQL function's CONTEXT name was not qualified outside the search path.
13. `permission denied for schema` had a position for CREATE VIEW (PostgreSQL's: CREATE
    TABLE only).
14. DROP ROLE named the role's own default privileges `privileges for`; PostgreSQL says
    `owner of`.

37 units of rowsecurity.sql became equal (its security_invoker views).

Held:
- the grant-option chain's ACLs at each step, and REVOKE CASCADE through them;
- WARNINGs for grants without options;
- column privileges in every statement but COPY's order (heap order, not tested);
- SET ROLE / SESSION AUTHORIZATION refusals, SET LOCAL ROLE's rollback, ROLLBACK TO's role;
- role-grant circularity;
- SECURITY DEFINER's current_user / session_user and nested invoker functions;
- a prepared statement checked again after a REVOKE;
- EXECUTE revoked from PUBLIC (in defaults, checks, views);
- REFERENCES on a column;
- TRUNCATE refused;
- REASSIGN / DROP OWNED.

## H-R4: G4, G5 (2026-12-17)

Input: tests/pgdiff/inputs/generated_uuid_hostile.sql, 226 units, 223 equal to PostgreSQL
19 (three known differences of the deparser and the planner). It covers:
- generated columns STORED and VIRTUAL over domains, collations, arrays, keys, foreign
  keys, triggers, COPY, ON CONFLICT, MERGE, ALTER TABLE, LIKE;
- uuid input, order, keys, casts and functions;
- error fields from RAISE USING;
- CONTEXT of inlined SQL functions.

Defects fixed:

1. VIRTUAL columns accepted an index, a primary key, a unique constraint, a foreign key,
   a domain type, a user-defined type, and a user-defined function in the expression.
   PostgreSQL refuses each (0A000).
2. A foreign key over a generated column accepted ON UPDATE / ON DELETE actions that
   would write it (42601 in PostgreSQL).
3. A system column in a generation expression was a missing column. `tableoid` failed.
4. A BEFORE trigger saw the generated columns' old or computed values in NEW; PostgreSQL
   shows NULL.
5. DROP COLUMN's DETAIL named one generated column and the order was the first first.
   ALTER TYPE named the last column, not the first recorded (`gen_seq`).
6. DROP EXPRESSION on a VIRTUAL column lacked the DETAIL.
7. LIKE had these gaps:
   - INCLUDING GENERATED was ignored, so the copy's column was plain and NULL;
   - LIKE dropped a domain column's domain;
   - INCLUDING INDEXES of an expression index was a syntax error (the key's column -1
     was read as a name).
8. `multiple primary keys` had no position. PostgreSQL's is at the second key.
9. `uuid::bytea` and `bytea::uuid` (PostgreSQL 19) were refused.
10. RAISE ... USING COLUMN / CONSTRAINT / DATATYPE / TABLE / SCHEMA were dropped. GET
    STACKED DIAGNOSTICS read them empty.
11. "during inlining" was given for an error of a volatile function a constant-argument
    SQL function calls. PostgreSQL's planner does not evaluate it.
12. The deparser wrote `coalesce(...)`; ruleutils writes COALESCE, NULLIF, GREATEST,
    LEAST.

One unit of plpgsql_regress became equal (stacked diagnostics' object fields).

Held:
- generated values after UPDATE of other columns, ON CONFLICT DO UPDATE, MERGE, COPY
  FROM and a cascaded FK;
- 428C9 for a value given;
- a generated column with its own collation (COLLATE "C" order);
- uuid's order as bytes, input forms (braces, no hyphens, upper case) and their refusals;
- uuidv7's monotonic order in a statement;
- uuid_extract_version and uuid_extract_timestamp.

## H-R2: G2 (2026-12-17)

Input: tests/pgdiff/inputs/alter_hostile.sql, 227 units, all equal to PostgreSQL 19. It
covers:
- several actions, one of which fails;
- type changes under keys, foreign keys, defaults, generated columns, views and indexes
  (including expression and partial ones);
- constraints added over bad rows, NOT VALID and VALIDATE;
- keys dropped under foreign keys, identity columns, zero-column tables;
- renames, rollbacks and savepoints;
- views over a changed table;
- RENAME CONSTRAINT;
- the order of the actions in one statement.

Defects fixed:

1. A statement's actions ran in the written order. PostgreSQL runs them pass by pass, so
   `SET NOT NULL, DROP NOT NULL` left the column nullable here and NOT NULL there. Fix:
   `alter_pass`.
2. ALTER TYPE bound the table's checks before converting the column. An impossible cast
   then reported a check's operator error in place of PostgreSQL's 42804 and its hint.
   Fix: the conversion and the default are checked first.
3. ADD PRIMARY KEY over rows with both duplicates and NULLs reported the NULLs.
   PostgreSQL reports the duplicates (its index build comes before the NOT NULL scan).
4. A key named as an existing relation (another key's index) gave 42710 in place of
   42P07.
5. RENAME COLUMN of a column a view reads was refused; PostgreSQL renames it under the
   view. Fix: the views' texts are rewritten (docs/sql-pg-gaps-design.md, G2, H-R2).
6. A view over `*` showed columns added to the table later; PostgreSQL expands `*` when
   the view is made. Fix: the expansion is kept in the view's text.
7. ALTER TABLE ... RENAME CONSTRAINT was a syntax error.
8. A NOT NULL constraint's name followed the table's later renames. PostgreSQL keeps the
   name chosen when the constraint was made.
9. Positions differed from PostgreSQL's: an error in SET DEFAULT, or in an index
   expression under ALTER TYPE, carried a position there and none in PostgreSQL.

Held:
- an error undoes the whole statement;
- ADD COLUMN IF NOT EXISTS and DROP IF EXISTS;
- identity columns under ALTER TYPE;
- the last column dropped, then added again;
- a dropped foreign key under DROP COLUMN CASCADE;
- unique partial indexes under ALTER TYPE;
- the state after ROLLBACK and ROLLBACK TO.
