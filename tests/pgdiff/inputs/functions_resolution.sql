-- Series 11, K-R4 (docs/fk-functions-review.md): a call's resolution: overloads, defaults,
-- named arguments, polymorphic against concrete, VARIADIC, search_path against pg_catalog,
-- the DETAILs of a failed lookup, DROP FUNCTION's NOTICE.
create function o(a int) returns text language sql as $$ select 'int' $$;
create function o(a bigint) returns text language sql as $$ select 'bigint' $$;
create function o(a numeric) returns text language sql as $$ select 'numeric' $$;
create function o(a text) returns text language sql as $$ select 'text' $$;
create function o(a float8) returns text language sql as $$ select 'float8' $$;
select o(1), o(1::int2), o(10000000000), o(1.5), o('x'), o(1e1), o(1::real), o(null);
select o('1');
select o(true);
select o(1::smallint + 1::smallint);
create function o2(a int, b int default 5) returns text language sql as $$ select 'a' $$;
create function o2(a int) returns text language sql as $$ select 'b' $$;
select o2(1);
select o2(1, 2);
create function o3(a int, b text default 'x') returns text language sql as $$ select 'x' $$;
create function o3(a int, c int default 1) returns text language sql as $$ select 'y' $$;
select o3(1);
select o3(1, 'q');
select o3(1, 2);
select o3(a => 1, c => 3);
select o3(a => 1, b => 'z');
select o3(b => 'z', a => 1);
select o3(1, b => 'z');
select o3(b => 'z', 1);
select o3(a => 1, a => 2);
select o3(1, a => 2);
select o3(x => 1);
-- anyelement against concrete
create function o4(a anyelement) returns text language sql as $$ select 'any' $$;
create function o4(a int) returns text language sql as $$ select 'int' $$;
select o4(1), o4('x'::text), o4(1.5), o4(1::int8);
select o4('x');
-- variadic vs fixed
create function o5(variadic a int[]) returns text language sql as $$ select 'var' $$;
create function o5(a int, b int) returns text language sql as $$ select 'fix' $$;
select o5(1, 2), o5(1), o5(1, 2, 3), o5(variadic array[1, 2]);
-- search_path resolution
create schema sa;
create schema sb;
create function sa.w() returns text language sql as $$ select 'sa' $$;
create function sb.w() returns text language sql as $$ select 'sb' $$;
set search_path = sa, sb, public;
select w();
set search_path = sb, sa, public;
select w();
set search_path = public;
select w();
select sa.w(), sb.w();
create function sb.w(int) returns text language sql as $$ select 'sb int' $$;
set search_path = sa, sb, public;
select w(1), w();
reset search_path;
-- pg_catalog shadowing
create function abs(int) returns text language sql as $$ select 'mine' $$;
select abs(-1);
select public.abs(-1);
set search_path = public, pg_catalog;
select abs(-1);
reset search_path;
create function lower(int) returns text language sql as $$ select 'mylower' $$;
select lower(1), lower('ABC');
-- unknown + domains
-- implicit cast chain
create function oc(a numeric) returns numeric language sql as $$ select a * 2 $$;
select oc(1), oc(1::int8), oc(1.5::float8);
create function ov(a varchar) returns text language sql as $$ select 'v:' || a $$;
select ov('x'), ov('x'::text), ov(1);
-- record and row types
create table rt (a int, b text);
create function orr(r rt) returns text language sql as $$ select r.b $$;
select orr(t) from (select 1 as a, 'z' as b) t;
insert into rt values (1, 'q');
select orr(rt) from rt;
select orr(rt.*) from rt;
-- ambiguous through casts
create function amb(a int, b numeric) returns text language sql as $$ select '1' $$;
create function amb(a numeric, b int) returns text language sql as $$ select '2' $$;
select amb(1, 1);
select amb(1.0, 1);
-- drop with wrong signature
drop function o(smallint);
drop function o;
drop function o(int), o(bigint);
select o(1);
drop function if exists nothere(int);
drop function nothere;
