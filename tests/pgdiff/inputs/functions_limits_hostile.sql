-- Series 11, K-R10 (docs/fk-functions-review.md): resources and limits against PostgreSQL 19:
-- large VARIADIC, many arguments, overloads and triggers, large sets, recursion within the
-- stack's budget, long strings, many subtransactions, statement_timeout, many cursors.
-- huge VARIADIC
create function vsum(variadic xs int[]) returns bigint language sql as $$ select sum(x) from unnest(xs) x $$;
select vsum(variadic (select array_agg(g) from generate_series(1, 200000) g));
select vsum(1, 2, 3);
select vsum(variadic null::int[]);
select vsum(variadic '{}'::int[]);
-- a function with many arguments
create function many(a1 int, a2 int, a3 int, a4 int, a5 int, a6 int, a7 int, a8 int, a9 int, a10 int,
  a11 int, a12 int, a13 int, a14 int, a15 int, a16 int, a17 int, a18 int, a19 int, a20 int) returns int
  language sql as $$ select a1 + a20 $$;
select many(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20);
-- many overloads
do $$ begin for i in 1..200 loop execute format('create function ov(x int, y%s int default 0) returns int language sql as ''select %s''', i, i); end loop; end $$;
select count(*) from pg_proc where proname = 'ov';
-- many triggers on one table
create table t (a int);
create function tinc() returns trigger language plpgsql as $$ begin new.a := new.a + 1; return new; end $$;
do $$ begin for i in 1..300 loop execute format('create trigger tr%s before insert on t for each row execute function tinc()', lpad(i::text, 3, '0')); end loop; end $$;
insert into t values (0);
select a from t;
insert into t select 0 from generate_series(1, 2000);
select count(*), min(a), max(a) from t;
-- a set-returning PL/pgSQL function with many rows
create function big_set(n int) returns setof int language plpgsql as $$ begin for i in 1..n loop return next i; end loop; end $$;
select count(*), sum(x) from big_set(300000) x;
create function big_q(n int) returns table (x int, s text) language plpgsql as $$ begin return query select g, repeat('x', 100) from generate_series(1, n) g; end $$;
select count(*), sum(length(s)) from big_q(200000);
-- deep but bounded PL/pgSQL recursion
create function fact(n int) returns numeric language plpgsql as $$ begin if n <= 1 then return 1; end if; return n * fact(n - 1); end $$;
select length(fact(150)::text);
create function fib(n int) returns int language sql as $$ select case when n < 2 then n else fib(n - 1) + fib(n - 2) end $$;
select fib(18);
-- large strings through functions
create function grow(s text, n int) returns text language plpgsql as $$ begin for i in 1..n loop s := s || s; end loop; return s; end $$;
select length(grow('ab', 22));
-- exceptions in a loop: many subtransactions
create table u (a int primary key);
create function many_ex(n int) returns int language plpgsql as $$
declare c int := 0;
begin
  for i in 1..n loop
    begin
      insert into u values (i % 100);
    exception when unique_violation then c := c + 1;
    end;
  end loop;
  return c;
end $$;
select many_ex(20000);
select count(*) from u;
-- a long-running function interrupted by statement_timeout
create function spin() returns int language plpgsql as $$ declare x int := 0; begin loop x := x + 1; end loop; end $$;
set statement_timeout = '200ms';
select spin();
create function sql_spin() returns bigint language sql as $$ select count(*) from generate_series(1, 1000000000) $$;
select sql_spin();
reset statement_timeout;
select 1;
-- cursors left open in a function
create function opener(n int) returns int language plpgsql as $$
declare c refcursor;
begin
  for i in 1..n loop
    open c for select g from generate_series(1, 10) g;
    close c;
  end loop;
  return n;
end $$;
select opener(5000);
