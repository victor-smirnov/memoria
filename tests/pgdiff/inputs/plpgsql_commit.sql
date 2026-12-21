-- F6 (docs/sql-functions-design.md 8.6): COMMIT and ROLLBACK in procedures and DO; where they are refused; timestamps.
create table tt (a int);
create procedure p1() language plpgsql as $$
begin
  for i in 0..9 loop
    insert into tt values (i);
    if i % 2 = 0 then commit; else rollback; end if;
  end loop;
end $$;
call p1();
select * from tt order by a;
truncate tt;
do $$ begin insert into tt values (100); commit; insert into tt values (101); rollback; end $$;
select * from tt;
begin;
call p1();
rollback;
do $$ begin commit; end $$;
create function f1() returns int language plpgsql as $$ begin commit; return 1; end $$;
select f1();
create procedure p2() language plpgsql as $$
begin
  insert into tt values (200);
  begin
    commit;
  exception when others then
    raise notice 'caught %', sqlerrm;
  end;
end $$;
call p2();
select * from tt order by a;
create procedure p3() language plpgsql as $$ begin call p1(); end $$;
truncate tt;
call p3();
select count(*) from tt;
create procedure p4() language plpgsql as $$
declare r record;
begin
  for r in select a from tt order by a loop
    insert into tt values (r.a + 1000);
    commit;
  end loop;
end $$;
call p4();
select count(*) from tt;
create procedure p5() language plpgsql as $$
declare c cursor for select a from tt order by a; x int;
begin
  c := 'p5_cursor';
  open c;
  commit;
  fetch c into x;
end $$;
call p5();
create procedure p6() language plpgsql as $$
declare c cursor for select a from tt where a < 10 order by a; n int := 0;
begin
  for r in c loop
    n := n + 1;
    commit;
  end loop;
  raise notice 'n = %', n;
end $$;
call p6();
create procedure p7() language plpgsql as $$ begin set local work_mem = '7MB'; commit; raise notice '%', current_setting('work_mem'); end $$;
call p7();
create function f2() returns trigger language plpgsql as $$ begin commit; return new; end $$;
create trigger t2 before insert on tt for each row execute function f2();
insert into tt values (1);
drop trigger t2 on tt;
do $$ begin execute 'commit'; end $$;
do $$ begin savepoint x; end $$;
create procedure p8() language plpgsql as $$ begin insert into tt values (-1); commit and chain; insert into tt values (-2); rollback and chain; end $$;
call p8();
select * from tt where a < 0;
do $$ declare t1 timestamptz; s1 timestamptz; begin
t1 := transaction_timestamp(); s1 := statement_timestamp(); perform pg_sleep(0.01); commit;
raise notice '% % %', transaction_timestamp() > t1, statement_timestamp() = s1, now() = transaction_timestamp(); end $$;
create procedure pt() language plpgsql as $$ declare t1 timestamptz; s1 timestamptz; begin
t1 := transaction_timestamp(); s1 := statement_timestamp(); perform pg_sleep(0.01); commit;
raise notice '% % %', transaction_timestamp() > t1, statement_timestamp() = s1, now() = transaction_timestamp(); end $$;
call pt();
