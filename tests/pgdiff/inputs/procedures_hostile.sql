-- Series 11, K-R8 (docs/fk-functions-review.md): procedures and transactions against
-- PostgreSQL 19: COMMIT and ROLLBACK in loops, a loop's query across commits, an error
-- after a commit, COMMIT in an exception block, in a function, in a transaction block,
-- nested CALLs, SET TRANSACTION after COMMIT, COMMIT AND CHAIN, INOUT, DO, cursors
-- across COMMIT, deferred keys at a procedure's COMMIT, SQL procedures.
create table t (a int primary key, b text);
-- COMMIT / ROLLBACK in loops
create procedure p1() language plpgsql as $$
begin
  for i in 1..6 loop
    insert into t values (i, 'p1');
    if i % 2 = 0 then commit; else rollback; end if;
  end loop;
end $$;
call p1();
select a from t order by a;
-- loop over a query across commits (cursor held)
create procedure p2() language plpgsql as $$
declare r record;
begin
  for r in select a from t order by a loop
    update t set b = 'p2:' || r.a where a = r.a;
    commit;
  end loop;
end $$;
call p2();
select * from t order by a;
-- error after a commit: the committed part stays
create procedure p3() language plpgsql as $$
begin
  insert into t values (10, 'kept');
  commit;
  insert into t values (11, 'lost');
  perform 1 / 0;
end $$;
call p3();
select a from t where a >= 10 order by a;
-- COMMIT inside an exception block
create procedure p4() language plpgsql as $$
begin
  begin
    insert into t values (20, 'x');
    commit;
  exception when others then
    raise notice 'caught %', sqlerrm;
  end;
end $$;
call p4();
-- COMMIT in a function
create function f5() returns int language plpgsql as $$ begin commit; return 1; end $$;
select f5();
-- CALL inside a transaction block: COMMIT refused
begin;
call p1();
rollback;
-- procedure called from a function: no transaction control
create procedure p6() language plpgsql as $$ begin commit; end $$;
create function f6() returns int language plpgsql as $$ begin call p6(); return 1; end $$;
select f6();
-- nested CALL with commit
create procedure p7() language plpgsql as $$ begin insert into t values (30, 'n'); call p6(); insert into t values (31, 'n'); rollback; end $$;
call p7();
select a from t where a >= 30 order by a;
-- SET in procedure with commit, transaction characteristics
create procedure p8() language plpgsql as $$
begin
  set transaction isolation level repeatable read;
  commit;
  set transaction isolation level repeatable read;
  raise notice '%', current_setting('transaction_isolation');
  commit;
  raise notice '%', current_setting('transaction_isolation');
end $$;
call p8();
-- COMMIT AND CHAIN
create procedure p9() language plpgsql as $$
begin
  set transaction isolation level repeatable read;
  commit and chain;
  raise notice '%', current_setting('transaction_isolation');
  rollback;
end $$;
call p9();
-- procedure with SET clause and commit
create procedure p10() language plpgsql set work_mem = '2MB' as $$ begin commit; end $$;
call p10();
-- OUT params of procedures
create procedure p11(inout x int, out y text) language plpgsql as $$ begin x := x * 2; y := 'y' || x; end $$;
call p11(5, null);
do $$ declare a int := 3; b text; begin call p11(a, b); raise notice '% %', a, b; end $$;
-- DO with commit
do $$ begin insert into t values (40, 'do'); commit; insert into t values (41, 'do'); rollback; end $$;
select a from t where a >= 40 order by a;
-- cursor opened before commit
create procedure p12() language plpgsql as $$
declare c cursor for select a from t order by a; v int;
begin
  open c;
  fetch c into v;
  commit;
  fetch c into v;
  raise notice 'v %', v;
end $$;
call p12();
-- deferred FK checked at commit in procedure
create table pk (id int primary key);
create table fk (id int references pk deferrable initially deferred);
create procedure p13() language plpgsql as $$
begin
  insert into fk values (1);
  commit;
end $$;
call p13();
select count(*) from fk;
-- savepoints not allowed in PL
create procedure p14() language plpgsql as $$ begin savepoint s; end $$;
-- transaction control in SQL procedures
create procedure p15() language sql as $$ insert into t values (50, 's'); commit; $$;
call p15();
-- security definer refused commit
create procedure p16() language plpgsql security definer as $$ begin commit; end $$;
call p16();
