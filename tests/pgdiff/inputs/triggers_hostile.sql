-- Series 11, K-R7 (docs/fk-functions-review.md): triggers against PostgreSQL 19: order,
-- BEFORE's row changed, skipped, colliding, of another shape; recursion; TG_ variables;
-- WHEN; UPDATE OF; dropped and misused functions; errors; DISABLE; INSTEAD OF; FK actions.
create table t (a int primary key, b text, n int default 0);
create table log (id serial, tg text);
-- order of triggers: by name, BEFORE then AFTER, ROW and STATEMENT
create function lg() returns trigger language plpgsql as $$
begin
  insert into log (tg) values (tg_name || ' ' || tg_when || ' ' || tg_level || ' ' || tg_op || ' ' || coalesce(tg_argv[0], '-'));
  if tg_level = 'ROW' then
    if tg_op = 'DELETE' then return old; end if;
    return new;
  end if;
  return null;
end $$;
create trigger z_bs before insert or update or delete on t for each statement execute function lg('zbs');
create trigger a_bs before insert or update or delete on t for each statement execute function lg('abs');
create trigger m_br before insert or update or delete on t for each row execute function lg('mbr');
create trigger b_br before insert or update or delete on t for each row execute function lg('bbr');
create trigger c_ar after insert or update or delete on t for each row execute function lg('car');
create trigger c_as after insert or update or delete on t for each statement execute function lg();
insert into t values (1, 'x'), (2, 'y');
update t set b = b || '!' where a = 1;
delete from t where a = 2;
update t set b = b where false;
select tg from log order by id;
truncate log;
drop trigger z_bs on t; drop trigger a_bs on t; drop trigger m_br on t; drop trigger b_br on t; drop trigger c_ar on t; drop trigger c_as on t;
-- BEFORE changes the row; NULL skips it
create function mod() returns trigger language plpgsql as $$
begin
  if new.a < 0 then return null; end if;
  new.b := upper(new.b);
  new.n := new.n + 1;
  return new;
end $$;
create trigger t_mod before insert or update on t for each row execute function mod();
insert into t values (5, 'five'), (-1, 'neg');
select * from t order by a;
update t set b = 'again' where a = 5;
select * from t order by a;
insert into t values (5, 'dup') on conflict (a) do update set b = excluded.b;
select * from t order by a;
drop trigger t_mod on t;
-- BEFORE changes the key to collide
create function bump() returns trigger language plpgsql as $$ begin new.a := 1; return new; end $$;
create trigger t_bump before insert on t for each row execute function bump();
insert into t values (77, 'collide');
drop trigger t_bump on t;
-- BEFORE returning wrong row type / changing type
create function wrong() returns trigger language plpgsql as $$
declare r record;
begin select 1 as x into r; return r; end $$;
create trigger t_wrong before insert on t for each row execute function wrong();
insert into t values (8, 'w');
drop trigger t_wrong on t;
-- recursion: a trigger that inserts into its own table
create function rec() returns trigger language plpgsql as $$
begin
  if new.a < 103 then insert into t values (new.a + 1, 'r'); end if;
  return new;
end $$;
create trigger t_rec after insert on t for each row execute function rec();
insert into t values (100, 'r');
select a from t where a >= 100 order by a;
drop trigger t_rec on t;
-- TG_ variables
create function vars() returns trigger language plpgsql as $$
begin
  raise notice '% % % % % % % %', tg_name, tg_when, tg_level, tg_op, tg_relname, tg_table_name, tg_table_schema, tg_nargs;
  raise notice 'argv %', tg_argv;
  return coalesce(new, old);
end $$;
create trigger t_vars before update on t for each row execute function vars('a', 'b c', 3);
update t set n = n where a = 1;
drop trigger t_vars on t;
-- WHEN conditions
create trigger t_when before update on t for each row when (old.b is distinct from new.b) execute function vars();
update t set n = n + 1 where a = 1;
update t set b = 'changed' where a = 1;
drop trigger t_when on t;
create trigger t_when2 before insert on t for each row when (old.a > 0) execute function vars();
create trigger t_when3 before insert on t for each statement when (new.a > 0) execute function vars();
-- UPDATE OF columns
create trigger t_of after update of b on t for each row execute function vars();
update t set n = 9 where a = 1;
update t set b = b where a = 1;
drop trigger t_of on t;
-- trigger on a dropped function
create function gone() returns trigger language plpgsql as $$ begin return new; end $$;
create trigger t_gone before insert on t for each row execute function gone();
drop function gone();
drop function gone() cascade;
insert into t values (300, 'ok');
-- trigger function called directly
select lg();
-- non-trigger function as trigger
create function nt() returns int language sql as 'select 1';
create trigger t_nt before insert on t for each row execute function nt();
-- AFTER trigger raising error rolls back the statement
create function boom() returns trigger language plpgsql as $$ begin raise exception 'boom %', new.a; end $$;
create trigger t_boom after insert on t for each row execute function boom();
insert into t values (400, 'b');
select count(*) from t where a = 400;
drop trigger t_boom on t;
-- disable / enable
create trigger t_dis before insert on t for each row execute function boom();
alter table t disable trigger t_dis;
insert into t values (401, 'd');
alter table t enable trigger t_dis;
insert into t values (402, 'd');
alter table t disable trigger all;
insert into t values (403, 'd');
alter table t enable trigger all;
drop trigger t_dis on t;
-- INSTEAD OF on views
create view v as select a, b from t;
create function vins() returns trigger language plpgsql as $$
begin
  if tg_op = 'INSERT' then insert into t (a, b) values (new.a, new.b || '/v'); return new;
  elsif tg_op = 'UPDATE' then update t set b = new.b || '/u' where a = old.a; return new;
  else delete from t where a = old.a; return old; end if;
end $$;
create trigger v_io instead of insert or update or delete on v for each row execute function vins();
insert into v values (500, 'via');
update v set b = 'upd' where a = 500;
select * from t where a = 500;
delete from v where a = 500;
select count(*) from t where a = 500;
insert into v values (501, 'x') returning *;
create trigger v_bad before insert on v for each row execute function vins();
create trigger t_io instead of insert on t for each row execute function vins();
-- triggers and FK actions
create table p (id int primary key);
create table c (id int primary key, pid int references p on delete cascade on update cascade);
insert into p values (1), (2);
insert into c values (10, 1), (20, 2);
create function cl() returns trigger language plpgsql as $$
begin raise notice 'c % % old % new %', tg_when, tg_op, old, new; return coalesce(new, old); end $$;
create trigger c_b before update or delete on c for each row execute function cl();
create trigger c_a after update or delete on c for each row execute function cl();
update p set id = 3 where id = 1;
delete from p where id = 2;
select * from c order by id;
