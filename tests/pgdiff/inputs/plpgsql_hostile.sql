-- Series 11, K-R6 (docs/fk-functions-review.md): PL/pgSQL against PostgreSQL 19: nested
-- exception blocks and what they undo, RAISE and ASSERT forms, records and %ROWTYPE,
-- dynamic EXECUTE, plans across DDL, loops and labels, RETURN NEXT / QUERY, OUT and
-- INOUT, scoping and constants, CASE, a missing RETURN; slices assigned.
create table t (a int primary key, b text);
insert into t values (1, 'x'), (2, 'y');
-- nested exceptions, rethrow, GET STACKED DIAGNOSTICS
create function ex1(n int) returns text language plpgsql as $$
declare m text; st text; d text; c text;
begin
  begin
    begin
      if n = 1 then raise exception 'inner %', n using errcode = '22012', detail = 'det', hint = 'hin'; end if;
      if n = 2 then perform 1 / 0; end if;
      if n = 3 then insert into t values (1, 'dup'); end if;
      return 'none';
    exception when division_by_zero then
      get stacked diagnostics m = message_text, st = returned_sqlstate, d = pg_exception_detail, c = pg_exception_context;
      raise notice 'caught % % % [%]', m, st, d, c;
      raise;
    end;
  exception when others then
    get stacked diagnostics m = message_text, st = returned_sqlstate;
    return 'outer ' || st || ' ' || m;
  end;
end $$;
select ex1(1), ex1(2), ex1(3), ex1(4);
-- exception undoes writes of the block only
create function ex2() returns int language plpgsql as $$
begin
  insert into t values (10, 'a');
  begin
    insert into t values (11, 'b');
    insert into t values (1, 'dup');
  exception when unique_violation then
    insert into t values (12, 'c');
  end;
  return (select count(*) from t);
end $$;
select ex2();
select a from t order by a;
-- RAISE forms
create function rz() returns void language plpgsql as $$
begin
  raise notice 'a % b %', 1, null;
  raise warning using message = 'msg', detail = 'dd';
  raise sqlstate 'P0042' using message = 'custom';
end $$;
select rz();
create function rz2() returns void language plpgsql as $$
begin raise 'too few % %', 1; end $$;
create function rz3() returns void language plpgsql as $$
begin raise exception using errcode = 'unique_violation'; end $$;
select rz3();
create function rz4() returns void language plpgsql as $$
begin raise division_by_zero; end $$;
select rz4();
-- assert
create function as1(x int) returns int language plpgsql as $$ begin assert x > 0, 'x must be positive: ' || x; return x; end $$;
select as1(1);
select as1(-1);
set plpgsql.check_asserts = off;
select as1(-1);
reset plpgsql.check_asserts;
-- records, row types, %ROWTYPE
create function rec1() returns text language plpgsql as $$
declare r record; tr t%rowtype; s text := '';
begin
  for r in select * from t order by a loop s := s || r.a || r.b; end loop;
  select * into tr from t where a = 2;
  s := s || '|' || tr.b;
  select * into strict tr from t where a = 999;
  return s;
exception when no_data_found then return s || ' nodata';
end $$;
select rec1();
create function rec2() returns text language plpgsql as $$
declare r record;
begin
  return r.a;
end $$;
select rec2();
create function rec3() returns int language plpgsql as $$
declare tr t%rowtype;
begin
  select * into strict tr from t;
  return 1;
end $$;
select rec3();
create function rec4() returns text language plpgsql as $$
declare r record;
begin
  select 1 as x into r;
  return r.y;
end $$;
select rec4();
-- dynamic EXECUTE
create function dy(tbl text, k int) returns text language plpgsql as $$
declare v text;
begin
  execute format('select b from %I where a = $1', tbl) into v using k;
  return v;
end $$;
select dy('t', 1), dy('t', 999);
select dy('nothere', 1);
select dy('t; drop table t', 1);
create function dy2() returns int language plpgsql as $$
declare n int;
begin
  execute 'update t set b = b where a > 0';
  get diagnostics n = row_count;
  return n;
end $$;
select dy2();
create function dy3() returns text language plpgsql as $$
declare v text;
begin
  execute 'select b from t' into strict v;
  return v;
end $$;
select dy3();
-- cache invalidation on DDL
create function ci() returns int language plpgsql as $$ begin return (select count(*) from t); end $$;
select ci();
alter table t add column c int;
select ci();
create function ci2() returns text language plpgsql as $$ declare r t%rowtype; begin select * into r from t where a = 1; return r.c::text || r.b; end $$;
select ci2();
alter table t drop column c;
select ci2();
drop table t cascade;
create table t (a int, b text);
select ci();
-- FOUND, loops, labels
create function lp() returns text language plpgsql as $$
declare s text := ''; i int;
begin
  <<outer>>
  for i in 1..3 loop
    for j in reverse 3..1 by 2 loop
      continue outer when j = 1 and i = 2;
      s := s || i || j || ',';
      exit outer when i = 3;
    end loop;
  end loop;
  perform 1 where false;
  s := s || found::text;
  while length(s) < 30 loop s := s || '.'; end loop;
  foreach i in array array[5, 6] loop s := s || i; end loop;
  return s;
end $$;
select lp();
create function lp2() returns int language plpgsql as $$
declare i int;
begin
  for i in 1..0 loop return 99; end loop;
  for i in 1..10 by 0 loop end loop;
  return 0;
end $$;
select lp2();
-- RETURN NEXT / QUERY
create function rn() returns setof int language plpgsql as $$
begin
  return next 1;
  return query select 2 union all select 3;
  return next null;
  return;
end $$;
select * from rn();
create function rn2() returns table (x int, y text) language plpgsql as $$
begin
  x := 1; y := 'a'; return next;
  return query execute 'select 2, ''b''';
end $$;
select * from rn2();
-- out params, inout
create function io(inout a int, out b int) language plpgsql as $$ begin b := a * 2; a := a + 1; end $$;
select * from io(5);
-- variable scoping, constant, not null
create function sc() returns int language plpgsql as $$
declare x int := 1; c constant int := 5; nn int not null := 0;
begin
  declare x int := 2; begin x := x + 1; end;
  nn := null;
  return x;
end $$;
select sc();
create function sc2() returns int language plpgsql as $$
declare c constant int := 5; begin c := 6; return c; end $$;
-- case statement
create function cs(x int) returns text language plpgsql as $$
begin
  case x when 1 then return 'one'; when 2, 3 then return 'few'; end case;
end $$;
select cs(1), cs(3);
select cs(9);
-- control reaching end without RETURN
create function noret(x int) returns int language plpgsql as $$ begin if x > 0 then return 1; end if; end $$;
select noret(1);
select noret(0);
-- slices
create function ars() returns text language plpgsql as $$
declare a int[] := '{1,2,3}';
begin
  a[5] := 9;
  a[1:2] := '{7,8}';
  a[2:3] := array[20, 30, 40];
  return a::text;
end $$;
select ars();
create function ar3() returns text language plpgsql as $$
declare a int[] := '{1,2,3}';
begin a[1:3] := '{7,8}'; return a::text; end $$;
select ar3();
create function ar4() returns text language plpgsql as $$
declare a int[] := '{1,2,3}';
begin a[3:1] := '{7,8}'; return a::text; end $$;
select ar4();
create function ar5() returns text language plpgsql as $$
declare a text[];
begin a[1:2] := array['x', null]; a[4:5] := '{p,q}'; return a::text; end $$;
select ar5();
create function ar6() returns text language plpgsql as $$
declare a int[] := '{1,2}';
begin a[1:2] := null; return a::text; end $$;
select ar6();
