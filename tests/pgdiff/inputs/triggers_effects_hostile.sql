-- Series 11, K-R7 (docs/fk-functions-review.md): what triggers do against PostgreSQL 19:
-- a row trigger's view of its table, BEFORE DELETE skipping, TRUNCATE, ON CONFLICT, DDL
-- in a trigger, a trigger changing its own row, COPY, names, temporary tables.
create table t (a int primary key, b int);
insert into t select g, g * 10 from generate_series(1, 5) g;
-- visibility: BEFORE ROW sees rows updated earlier in the statement? AFTER ROW sees all
create function seen() returns trigger language plpgsql as $$
begin
  raise notice '% % sum=%', tg_when, new.a, (select sum(b) from t);
  return new;
end $$;
create trigger t_b before update on t for each row execute function seen();
create trigger t_a after update on t for each row execute function seen();
update t set b = b + 1 where a <= 3;
drop trigger t_b on t; drop trigger t_a on t;
-- BEFORE DELETE returning NULL skips
create function keep() returns trigger language plpgsql as $$ begin if old.a = 2 then return null; end if; return old; end $$;
create trigger t_keep before delete on t for each row execute function keep();
delete from t where a <= 3;
select a from t order by a;
drop trigger t_keep on t;
-- TRUNCATE triggers
create function tr() returns trigger language plpgsql as $$ begin raise notice 'truncate % %', tg_when, tg_level; return null; end $$;
create trigger t_tr before truncate on t for each statement execute function tr();
create trigger t_tr2 after truncate on t for each statement execute function tr();
create trigger t_trr before truncate on t for each row execute function tr();
-- ON CONFLICT: which triggers fire
create function oc() returns trigger language plpgsql as $$ begin raise notice '% % % %', tg_name, tg_when, tg_op, coalesce(new.a, old.a); return coalesce(new, old); end $$;
create trigger o_bi before insert on t for each row execute function oc();
create trigger o_bu before update on t for each row execute function oc();
create trigger o_ai after insert on t for each row execute function oc();
create trigger o_au after update on t for each row execute function oc();
insert into t values (4, 0) on conflict (a) do update set b = excluded.b + 1;
insert into t values (4, 0) on conflict (a) do nothing;
insert into t values (9, 0) on conflict (a) do nothing;
drop trigger o_bi on t; drop trigger o_bu on t; drop trigger o_ai on t; drop trigger o_au on t;
-- trigger doing DDL on its own table
create function ddl() returns trigger language plpgsql as $$ begin drop table t; return new; end $$;
create trigger t_ddl before insert on t for each row execute function ddl();
insert into t values (50, 0);
drop trigger t_ddl on t;
create function ddl2() returns trigger language plpgsql as $$ begin alter table t add column z int; return new; end $$;
create trigger t_ddl2 after insert on t for each row execute function ddl2();
insert into t values (51, 0);
drop trigger t_ddl2 on t;
-- trigger updating the same row again (AFTER)
create function again() returns trigger language plpgsql as $$
begin
  if new.b < 1000 then update t set b = b + 1000 where a = new.a; end if;
  return null;
end $$;
create trigger t_again after update on t for each row execute function again();
update t set b = 1 where a = 4;
select * from t where a = 4;
drop trigger t_again on t;
-- COPY fires triggers
create function cp() returns trigger language plpgsql as $$ begin new.b := new.b * 2; return new; end $$;
create trigger t_cp before insert on t for each row execute function cp();
copy t from stdin;
60	5
61	6
\.
select * from t where a >= 60 order by a;
drop trigger t_cp on t;
-- statement trigger fires on zero rows
create function st() returns trigger language plpgsql as $$ begin raise notice 'stmt % %', tg_when, tg_op; return null; end $$;
create trigger t_st after delete on t for each statement execute function st();
delete from t where false;
drop trigger t_st on t;
-- trigger names: duplicate, rename, replace
create trigger dup before insert on t for each row execute function cp();
create trigger dup before insert on t for each row execute function cp();
create or replace trigger dup after insert on t for each row execute function st();
alter trigger dup on t rename to dup2;
select tgname, tgtype from pg_trigger where tgrelid = 't'::regclass order by 1;
drop trigger dup2 on t;
drop trigger nothere on t;
-- triggers on temp tables
create temp table tt (a int);
create trigger tt_t before insert on tt for each row execute function cp();
-- SQL language trigger functions refused
create function sqltrig() returns trigger language sql as 'select null';
-- trigger with arguments of all kinds
create trigger args before insert on t for each row execute function oc(1, 'two', 3.5, null);
create trigger args before insert on t for each row execute function oc(1, 'two', 3.5, true);
