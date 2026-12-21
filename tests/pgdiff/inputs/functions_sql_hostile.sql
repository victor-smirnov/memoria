-- Series 11, K-R5 (docs/fk-functions-review.md): SQL functions: SETOF, OUT, TABLE, STRICT,
-- volatility (refused at the call), the last statement, results' types, recursion,
-- dependencies of views, defaults and checks on a function (DROP's 2BP01 and CASCADE).
create table t (a int, b text);
insert into t values (1, 'x'), (2, 'y'), (3, null);
-- SETOF, OUT, TABLE
create function s1() returns setof t language sql as $$ select * from t order by a $$;
select * from s1();
select s1();
select (s1()).a;
select a from s1() where b is not null;
create function s2(out x int, out y text) returns setof record language sql as $$ select a, b from t order by a $$;
select * from s2();
select x from s2() order by x desc;
create function s3(n int) returns table (i int, sq int) language sql as $$ select g, g * g from generate_series(1, n) g $$;
select * from s3(3);
select s3(2);
select * from s3(0);
select * from s3(null);
-- STRICT
create function st(a int) returns int language sql strict as $$ select 1 $$;
select st(null), st(1);
create function sts(a int) returns setof int language sql strict as $$ select 1 union all select 2 $$;
select * from sts(null);
select count(*) from (select sts(null)) x;
-- volatility
create function vol() returns int language sql volatile as $$ select (random() * 0)::int + 1 $$;
create function imm(a int) returns int language sql immutable as $$ select a * 2 $$;
select imm(2), vol();
create function bad_imm() returns int language sql immutable as $$ insert into t values (9, 'z'); select 1 $$;
create function bad_stable() returns int language sql stable as $$ update t set a = a; select 1 $$;
select bad_imm();
select bad_stable();
-- last statement semantics
create function last1() returns int language sql as $$ select 1; select 2 $$;
select last1();
create function last_dml() returns int language sql as $$ insert into t values (10, 'q') returning a $$;
select last_dml();
create function last_void() returns void language sql as $$ delete from t where a = 10 $$;
select last_void();
create function no_rows() returns int language sql as $$ select a from t where false $$;
select no_rows(), no_rows() is null;
create function many_rows() returns int language sql as $$ select a from t order by a desc $$;
select many_rows();
-- type mismatch of the result
create function badret() returns int language sql as $$ select 'x'::text $$;
create function badret2() returns int language sql as $$ select 1, 2 $$;
create function okret() returns bigint language sql as $$ select 1 $$;
select okret(), pg_typeof(okret());
create function numret() returns numeric language sql as $$ select 1.5::float8 $$;
create function txtret() returns text language sql as $$ select 1 $$;
-- recursion
create function fact(n int) returns numeric language sql as $$ select case when n <= 1 then 1 else n * fact(n - 1) end $$;
select fact(20);
create function inf(n int) returns int language sql as $$ select inf(n + 1) $$;
-- polymorphic SQL with SETOF
create function rep(x anyelement, n int) returns setof anyelement language sql as $$ select x from generate_series(1, n) $$;
select * from rep('a'::text, 3);
select * from rep(1.5, 2);
-- function changed while used
create function chg() returns int language sql as $$ select 1 $$;
create view vchg as select chg() as c;
select * from vchg;
create or replace function chg() returns int language sql as $$ select 2 $$;
select * from vchg;
create or replace function chg() returns text language sql as $$ select 'x' $$;
drop function chg();
drop function chg() cascade;
-- parameter names shadowing columns
create function shadow(a int) returns int language sql as $$ select a from t where t.a = shadow.a $$;
select shadow(2);
create function shadow2(a int) returns int language sql as $$ select a from t where a = a limit 1 $$;
select shadow2(2);
-- errors' CONTEXT
create function e1(x int) returns int language sql as $$ select 1 / x $$;
select e1(0);
create function e2(x int) returns int language sql as $$ select e1(x) + 1 $$;
select e2(0);
-- return a composite
create function comp() returns t language sql as $$ select 5, 'five' $$;
select comp();
select * from comp();
create function comp_null() returns t language sql as $$ select * from t where false $$;
select comp_null(), comp_null() is null;
select * from comp_null();
-- defaults referencing other functions
create function dflt(a int default imm(3)) returns int language sql as $$ select a $$;
select dflt(), dflt(1);
-- in a check constraint / default / index
create table tc (a int default imm(5), b int check (imm(b) > 0));
insert into tc (b) values (1);
insert into tc (b) values (-1);
select * from tc;
drop function imm(int);
create view vimm as select imm(1) as x;
create view vimm2 as select x from vimm;
drop function imm(int) cascade;
\d tc
insert into tc (b) values (-5);
select * from tc order by b;
-- sql function with set returning in from with lateral
select t.a, s.i from t, lateral s3(t.a) s order by 1, 2;
-- BEGIN ATOMIC body
create function at1(a int) returns int begin atomic select a + 1; end;
select at1(1);
create function at2() returns int begin atomic insert into t values (11, 'r'); select 7; end;
select at2();
select count(*) from t where a = 11;
drop table t;
drop table t cascade;
