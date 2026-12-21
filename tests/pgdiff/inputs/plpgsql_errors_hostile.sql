-- Series 11, K-R6 (docs/fk-functions-review.md): PL/pgSQL's errors against PostgreSQL 19:
-- a loop over a table it changes, handlers in loops, SQLSTATE and SQLERRM, conditions by
-- code, CONTEXT chains through PL/pgSQL and SQL functions, dynamic SQL (quoting, NULL,
-- several commands, parameters), RETURN QUERY's shape and types, pg_context, STRICT.
create table t (a int primary key, b text);
insert into t values (1, 'x'), (2, 'y'), (3, 'z');
-- FOR over a query while modifying the table
create function fm() returns int language plpgsql as $$
declare r record; n int := 0;
begin
  for r in select * from t order by a loop
    insert into t values (r.a + 100, r.b);
    delete from t where a = r.a + 1;
    n := n + 1;
  end loop;
  return n;
end $$;
select fm();
select * from t order by a;
-- exception inside loop with writes, continue
create function fl() returns text language plpgsql as $$
declare i int; s text := '';
begin
  for i in 1..5 loop
    begin
      insert into t values (i, 'n' || i);
      s := s || i || '+';
    exception when unique_violation then
      s := s || i || '-';
      continue;
    end;
  end loop;
  return s;
end $$;
select fl();
select * from t order by a;
-- exception variables restored after handler
create function fv() returns int language plpgsql as $$
declare x int := 1;
begin
  begin
    x := 2;
    perform 1/0;
  exception when others then
    return x;
  end;
end $$;
select fv();
-- sqlstate / sqlerrm in handler
create function fs() returns text language plpgsql as $$
begin
  perform 1/0;
exception when others then
  return sqlstate || ':' || sqlerrm;
end $$;
select fs();
create function fs3() returns text language plpgsql as $$
begin
  return sqlstate;
end $$;
-- handler errors propagate
create function fh() returns text language plpgsql as $$
begin
  perform 1/0;
exception when division_by_zero then
  perform 'x'::int;
end $$;
select fh();
-- condition by sqlstate code, multiple conditions
create function fc(n int) returns text language plpgsql as $$
begin
  if n = 1 then perform 1/0; else perform 'x'::int; end if;
  return 'no';
exception when sqlstate '22012' or invalid_text_representation then
  return 'caught ' || sqlstate;
end $$;
select fc(1), fc(2);
create function fbad() returns text language plpgsql as $$
begin return 1; exception when no_such_condition then return 2; end $$;
-- unhandled condition with RAISE in nested functions: context chain
create function c1() returns int language plpgsql as $$ begin raise exception 'deep' using hint = 'h'; end $$;
create function c2() returns int language plpgsql as $$ begin return c1() + 1; end $$;
create function c3() returns int language sql as $$ select c2() $$;
select c3();
-- trapping query_canceled / assert_failure via others
create function fa() returns text language plpgsql as $$
begin
  assert false;
exception when others then return 'caught assert';
end $$;
select fa();
create function fa2() returns text language plpgsql as $$
begin
  assert false;
exception when assert_failure then return 'caught assert_failure';
end $$;
select fa2();
-- dynamic SQL hazards
create function dq(v text) returns int language plpgsql as $$
declare n int;
begin
  execute 'select count(*) from t where b = ' || quote_literal(v) into n;
  return n;
end $$;
select dq('x'), dq($q$it's$q$), dq(null);
create function dq2(v text) returns int language plpgsql as $$
declare n int;
begin
  execute 'select count(*) from t where b = ' || quote_nullable(v) into n;
  return n;
end $$;
select dq2(null);
create function dq3() returns void language plpgsql as $$
begin execute null; end $$;
select dq3();
create function dq4() returns void language plpgsql as $$
begin execute 'select 1; select 2'; end $$;
select dq4();
create function dq5() returns int language plpgsql as $$
declare n int;
begin execute 'select $1 + $2' into n using 1; return n; end $$;
select dq5();
-- RETURN QUERY with wrong shape
create function rq() returns setof t language plpgsql as $$
begin return query select 1; end $$;
select * from rq();
create function rq2() returns table (a int, b int) language plpgsql as $$
begin return query select 1, 'x'::text; end $$;
select * from rq2();
create function rq3() returns setof int language plpgsql as $$
begin return query select 1::bigint; end $$;
select * from rq3();
-- RETURN in setof function with value
create function rq4() returns setof int language plpgsql as $$
begin return 5; end $$;
-- assigning to OUT in setof
create function sz(out x int, out y int) returns setof record language plpgsql as $$
begin
  for i in 1..3 loop x := i; y := i * i; return next; end loop;
end $$;
select * from sz();
-- big string building
create function big() returns int language plpgsql as $$
declare s text := '';
begin
  for i in 1..20000 loop s := s || 'abcdefghij'; end loop;
  return length(s);
end $$;
select big();
-- GET DIAGNOSTICS pg_context
create function gd() returns text language plpgsql as $$
declare c text;
begin
  get diagnostics c = pg_context;
  return c;
end $$;
create function gd2() returns text language plpgsql as $$ begin return gd(); end $$;
select gd2();
-- strict multiple rows
create function sm() returns int language plpgsql as $$
declare v int;
begin select a into strict v from t; return v; end $$;
select sm();
set plpgsql.print_strict_params = on;
create function sm2(k int) returns int language plpgsql as $$
declare v int;
begin select a into strict v from t where a > k; return v; end $$;
select sm2(0);
reset plpgsql.print_strict_params;
