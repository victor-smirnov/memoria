-- F5 (docs/sql-functions-design.md 7): triggers' firing order, BEFORE ROW's rows,
-- WHEN, UPDATE OF, TRUNCATE, ENABLE/DISABLE and session_replication_role, the
-- catalog, dependencies, whole rows, INSTEAD OF on views, ON CONFLICT, the errors.
create table log (id serial, s text);
create table t (a int, b text);
create function lg() returns trigger language plpgsql as $$
begin
  insert into log(s) values (tg_name || ':' || tg_when || ':' || tg_level || ':' || tg_op || ':' || tg_nargs || ':' || coalesce(tg_argv[0], '-') || ':' || tg_table_name || ':' || pg_trigger_depth());
  if tg_level = 'STATEMENT' then return null; end if;
  if tg_op = 'DELETE' then return old; end if;
  return new;
end $$;
create trigger b1 before insert on t for each statement execute function lg('x', 'y');
create trigger b2 before insert on t for each row execute function lg();
create trigger a1 after insert on t for each row execute function lg('r');
create trigger a2 after insert on t for each statement execute function lg();
insert into t values (1, 'one'), (2, 'two');
select s from log order by id;
-- BEFORE ROW: changed and skipped rows
create function fix() returns trigger language plpgsql as $$
begin
  if new.a < 0 then return null; end if;
  new.b := upper(new.b);
  return new;
end $$;
create table u (a int, b text);
create trigger fix before insert or update on u for each row execute function fix();
insert into u values (1, 'a'), (-1, 'b'), (2, 'c');
select * from u order by a;
update u set b = 'z', a = -a where a = 2;
select * from u order by a;
update u set b = 'q' where a = 1;
select * from u order by a;
-- WHEN and UPDATE OF
truncate log;
create table w (a int, b text, c int);
create trigger wa after update of b on w for each row execute function lg('of b');
create trigger wb after update on w for each row when (old.c is distinct from new.c) execute function lg('when c');
create trigger wc before insert on w for each row when (new.a > 10) execute function lg('when a');
insert into w values (1, 'x', 1), (11, 'y', 1);
update w set c = 2 where a = 1;
update w set b = 'yy' where a = 11;
update w set a = a + 1;
select s from log order by id;
-- TRUNCATE
truncate log;
create trigger tr before truncate on w for each statement execute function lg();
truncate w;
select s from log order by id;
-- enable, disable, replica
truncate log;
alter table t disable trigger b2;
insert into t values (3, 'three');
alter table t disable trigger user;
insert into t values (4, 'four');
alter table t enable replica trigger a1;
insert into t values (5, 'five');
set session_replication_role = replica;
insert into t values (6, 'six');
reset session_replication_role;
alter table t enable always trigger b1;
insert into t values (7, 'seven');
select s from log order by id;
select tgname, tgenabled, tgtype, tgnargs from pg_trigger where tgrelid = 't'::regclass order by tgname;
alter trigger a2 on t rename to a3;
select pg_get_triggerdef(oid) from pg_trigger where tgrelid = 't'::regclass order by tgname;
select pg_get_triggerdef(oid, true) from pg_trigger where tgname = 'wb';
-- dependencies
drop function lg();
alter table w drop column b;
alter table w drop column c cascade;
drop function lg() cascade;
select count(*) from pg_trigger;
-- whole rows
create table r (a int, b int);
create function rr() returns trigger language plpgsql as $$
begin raise notice 'old % new % same %', old, new, row(old.*) = row(new.*); return new; end $$;
create trigger rr before update on r for each row execute function rr();
insert into r values (1, 2);
update r set b = b;
update r set b = 3;
select r.* from r;
-- INSTEAD OF on a view
create table base (id int, v text);
create view bv as select id, v from base;
create function bv_ins() returns trigger language plpgsql as $$
begin insert into base values (new.id * 10, new.v); new.id := new.id * 10; return new; end $$;
create function bv_upd() returns trigger language plpgsql as $$
begin update base set v = new.v where id = old.id; return new; end $$;
create function bv_del() returns trigger language plpgsql as $$
begin delete from base where id = old.id; return old; end $$;
create trigger i instead of insert on bv for each row execute function bv_ins();
create trigger u instead of update on bv for each row execute function bv_upd();
create trigger d instead of delete on bv for each row execute function bv_del();
insert into bv values (1, 'a'), (2, 'b') returning *;
update bv set v = 'bb' where id = 20 returning *;
delete from bv where id = 10 returning *;
select * from base;
select * from bv;
-- ON CONFLICT with row triggers
create table up (k int primary key, v text);
create function upn() returns trigger language plpgsql as $$
begin raise notice '% % % %', tg_name, tg_op, old, new; return new; end $$;
create trigger ub before insert or update on up for each row execute function upn();
create trigger ua after insert or update on up for each row execute function upn();
insert into up values (1, 'a');
insert into up values (1, 'b'), (2, 'c') on conflict (k) do update set v = excluded.v || '!';
select * from up order by k;
-- errors
create table e (a int);
create function ef() returns trigger language plpgsql as $$ begin return new; end $$;
create function nf() returns int language sql as 'select 1';
create trigger x before insert on e for each row execute function nf();
create trigger x before insert on e for each row execute function nosuch();
create trigger x instead of insert on e for each row execute function ef();
create trigger x before truncate on e for each row execute function ef();
create trigger x before insert on e for each row when (old.a > 1) execute function ef();
create trigger x before delete on e for each row when (new.a > 1) execute function ef();
create trigger x before insert on e for each statement when (new.a > 1) execute function ef();
create trigger x before update of zz on e for each row execute function ef();
create trigger x before update of a, a on e for each row execute function ef();
create trigger x before insert or insert on e for each row execute function ef();
create trigger x before insert on e for each row execute function ef();
create trigger x before insert on e for each row execute function ef();
create or replace trigger x after insert on e for each row execute function ef();
drop trigger nosuch on e;
drop trigger if exists nosuch on e;
alter trigger nosuch on e rename to y;
create trigger y before update on e for each row execute function ef();
alter trigger x on e rename to y;
select ef();
create function sqlt() returns trigger language sql as 'select 1';
create function argt(int) returns trigger language plpgsql as $$ begin return new; end $$;
create function badret() returns trigger language plpgsql as $$ begin return 1; end $$;
create trigger br before insert on e for each row execute function badret();
insert into e values (1);
drop trigger br on e;
create function noret() returns trigger language plpgsql as $$ begin end $$;
create trigger nr before insert on e for each row execute function noret();
insert into e values (1);
drop trigger nr on e;
create view ev as select a from e;
create trigger x before insert on ev for each row execute function ef();
create trigger x instead of insert on ev for each statement execute function ef();
create trigger x instead of update of a on ev for each row execute function ef();
create trigger x before truncate on ev for each statement execute function ef();
-- in use, 27000
create function ddl() returns trigger language plpgsql as $$ begin create index on e (a); return new; end $$;
create trigger dd before insert on e for each row execute function ddl();
insert into e values (2);
drop trigger dd on e;
create table sr (id int, n int);
insert into sr values (1, 0), (2, 0);
create function bump() returns trigger language plpgsql as $$ begin update sr set n = n + 1 where id = 2; return old; end $$;
create trigger bump before delete on sr for each row execute function bump();
delete from sr;
delete from sr where id = 2;
select * from sr order by id;
