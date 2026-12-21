-- Series 11, K-R1 (docs/fk-functions-review.md): the foreign keys' laws L1-L3 against
-- hostile statements; an action's statement fires the child's triggers (PostgreSQL 19's
-- batched RI query: STATEMENT once, BEFORE ROW, AFTER ROW); text referencing character(n).
create schema k1;
set search_path = k1;
-- swap keys in one statement, NO ACTION vs RESTRICT
create table p (id int primary key);
create table c (pid int references p on update no action);
create table cr (pid int references p on update restrict);
insert into p values (1), (2);
insert into c values (1), (2);
select * from p order by 1;
insert into cr values (1);
update p set id = id;
-- self reference CASCADE chain
create table t (id int primary key, up int references t on delete cascade on update cascade);
insert into t values (1, null), (2, 1), (3, 2), (4, 3);
update t set id = id * 10 where id = 1;
select * from t order by 1;
delete from t where id = 10;
select count(*) from t;
-- self reference, row referencing itself, key change
insert into t values (5, 5);
update t set id = 6 where id = 5;
select * from t;
delete from t where id = 6;
-- cycle of cascades between two tables
create table a (id int primary key, b_id int);
create table b (id int primary key, a_id int references a on delete cascade);
alter table a add foreign key (b_id) references b on delete cascade;
insert into a values (1, null);
insert into b values (1, 1);
update a set b_id = 1;
delete from a where id = 1;
select (select count(*) from a), (select count(*) from b);
-- set null / set default cycles
create table sd_p (id int primary key);
insert into sd_p values (0), (1);
create table sd_c (pid int default 0 references sd_p on delete set default);
insert into sd_c values (1);
delete from sd_p where id = 1;
select * from sd_c;
delete from sd_p where id = 0;
-- set default to missing parent
create table sd_c2 (pid int default 9 references sd_p on delete set default);
insert into sd_p values (5);
insert into sd_c2 values (5);
delete from sd_p where id = 5;
-- column-list SET NULL
create table m (a int, b int, primary key (a, b));
create table mc (a int, b int, foreign key (a, b) references m on delete set null (b));
insert into m values (1, 1);
insert into mc values (1, 1);
delete from m;
select * from mc;
-- cross-type keys
create table pb (id bigint primary key);
create table cb (pid int references pb, pn numeric references pb);
insert into pb values (3000000000), (1);
create table pt (k text primary key);
create table ct (k varchar(3) references pt on update cascade);
insert into pt values ('abc');
insert into ct values ('abc');
update pt set k = 'abcd';
select * from ct;
-- update same row twice via join
create table q (id int primary key);
create table qc (id int references q);
insert into q values (1), (2);
insert into qc values (1);
select * from q order by 1;
-- delete and reinsert in one statement via CTE
select * from q order by 1;
-- MATCH FULL with update setting part to null
create table mf (a int, b int, foreign key (a, b) references m match full);
insert into m values (2, 2);
insert into mf values (2, 2);
update mf set a = null;
update mf set a = null, b = null;
-- upsert changing parent key
create table up (id int primary key, v int);
create table upc (id int references up);
insert into up values (1, 0);
insert into upc values (1);
insert into up values (1, 1) on conflict (id) do update set id = 2;
-- delete parent and child in one statement
select * from up;
create schema k2;
set search_path = k2;
create table p (id int primary key, u int unique);
create table c (x int references p(u) on delete cascade on update set null);
insert into p values (1, null), (2, 20);
insert into c values (null), (20);
delete from p where u is null;
update p set u = 21;
select * from c order by x;
-- BEFORE trigger on child modifying cascade result
create table bp (id int primary key);
create table bc (id int primary key, pid int references bp on update cascade on delete set null, note text);
create function bc_trg() returns trigger language plpgsql as $$
begin
  new.note := coalesce(new.note, '') || tg_op || ':' || coalesce(new.pid::text, 'null') || ';';
  return new;
end $$;
create trigger bc_b before update on bc for each row execute function bc_trg();
insert into bp values (1), (2);
insert into bc values (1, 1, ''), (2, 2, '');
update bp set id = 10 where id = 1;
delete from bp where id = 2;
select * from bc order by id;
-- BEFORE trigger cancelling a cascade's change
create function bc_skip() returns trigger language plpgsql as $$ begin return null; end $$;
create trigger bc_s before delete on bc for each row execute function bc_skip();
create table dp (id int primary key);
alter table bc add column did int references dp on delete cascade;
insert into dp values (7);
update bc set did = 7;
delete from dp;
select * from bc order by id;
-- BEFORE trigger making the cascaded row invalid
create function bc_bad() returns trigger language plpgsql as $$ begin new.pid := 999; return new; end $$;
create trigger bc_z before update on bc for each row execute function bc_bad();
update bp set id = 11 where id = 10;
select * from bp order by 1;
drop trigger bc_z on bc;
drop trigger bc_s on bc;
-- long chain of cascades
create table l0 (id int primary key);
create table l1 (id int primary key references l0 on delete cascade on update cascade);
create table l2 (id int primary key references l1 on delete cascade on update cascade);
create table l3 (id int primary key references l2 on delete cascade on update cascade);
create table l4 (id int primary key references l3 on delete cascade on update cascade);
insert into l0 select generate_series(1, 1000);
insert into l1 select * from l0;
insert into l2 select * from l1;
insert into l3 select * from l2;
insert into l4 select * from l3;
update l0 set id = id + 1000;
select min(id), max(id), count(*) from l4;
delete from l0 where id % 2 = 0;
select count(*) from l4;
-- AFTER trigger on child seeing cascaded deletes
create table log (m text);
create function l4_log() returns trigger language plpgsql as $$ begin insert into log values (tg_op || old.id); return null; end $$;
create trigger l4_a after delete on l4 for each row when (old.id < 1010) execute function l4_log();
delete from l0 where id < 1010;
select * from log order by 1;
-- float keys: -0 and 0, NaN
create table fp (f float8 primary key);
create table fc (f float8 references fp on update cascade);
insert into fp values (0), ('NaN');
insert into fc values (-0.0), ('NaN');
update fp set f = -0.0 where f = 0;
select f::text from fc order by 1;
-- text keys with trailing spaces and char(n)
create table cp (k char(3) primary key);
create table cc (k varchar references cp);
insert into cp values ('a');
insert into cc values ('a'), ('a  ');
insert into cc values ('a ');
-- array keys
create table ap (k int[] primary key);
create table ac (k int[] references ap);
insert into ap values ('{1,2}');
insert into ac values ('{1,2}');
insert into ac values ('{2,1}');
-- composite unique with null
create table np (a int, b int, unique (a, b));
create table nc (a int, b int, foreign key (a, b) references np (a, b) match full);
insert into np values (1, null);
insert into nc values (1, null);
insert into nc values (null, null);
create schema k3;
set search_path = k3;
create table p (id int primary key);
create table c (id int, pid int references p on delete cascade on update cascade);
create table log (m text, n serial);
create function lg() returns trigger language plpgsql as $$ begin insert into log(m) values (tg_when || ' ' || tg_level || ' ' || tg_op || coalesce(' ' || old.id, '') || coalesce(' ' || new.id, '')); return coalesce(new, old); end $$;
create trigger b_s before delete or update on c for each statement execute function lg();
create trigger a_s after delete or update on c for each statement execute function lg();
create trigger b_r before delete or update on c for each row execute function lg();
create trigger a_r after delete or update on c for each row execute function lg();
insert into p values (1), (2), (3);
insert into c values (10, 1), (11, 1), (20, 2);
update p set id = id + 100;
select m from log order by n;
delete from log;
delete from p where id in (101, 102);
select m from log order by n;
delete from log;
delete from p where id = 103;
select m from log order by n;
create schema k4;
set search_path = k4;
create table p (id int primary key);
create table c (id int primary key, pid int references p on delete cascade on update cascade);
insert into p values (1), (2), (3);
insert into c values (10, 1), (20, 2), (30, 3);
create function c_err() returns trigger language plpgsql as $$
begin
  if old.id = 20 then raise exception 'no deleting %', old.id; end if;
  return old;
end $$;
create trigger c_e before delete on c for each row execute function c_err();
delete from p where id = 2;
delete from p where id = 1;
select * from c order by 1;
drop trigger c_e on c;
-- trigger deletes another parent during the cascade
create function c_more() returns trigger language plpgsql as $$
begin
  delete from p where id = old.pid + 1;
  return old;
end $$;
create trigger c_m after delete on c for each row execute function c_more();
delete from p where id = 2;
select * from p order by 1;
select * from c order by 1;
drop trigger c_m on c;
-- cascade where child trigger re-inserts a row referencing deleted parent
create function c_back() returns trigger language plpgsql as $$
begin
  insert into c values (old.id + 1000, old.pid);
  return old;
end $$;
create trigger c_b after delete on c for each row execute function c_back();
delete from p where id = 3;
select * from c order by 1;
select * from p order by 1;
drop trigger c_b on c;
-- statement trigger raising in a cascade
create function c_stmt() returns trigger language plpgsql as $$ begin raise exception 'stmt %', tg_op; end $$;
create trigger c_s before update on c for each statement execute function c_stmt();
update p set id = id + 1 where id = 50;
update p set id = id where id = 50;
update p set id = 7777 where id = 999;
create schema k5;
set search_path = k5;
create table cp (k char(3) primary key);
create table cc (k varchar references cp on update cascade on delete cascade);
create table ct (k text references cp on delete set null);
insert into cp values ('a'), ('b ');
insert into cc values ('a'), ('a  '), ('a '), ('b');
insert into ct values ('a  '), ('b');
insert into cc values ('c');
insert into cc values ('a   ');
update cp set k = 'z' where k = 'a';
select k, length(k), octet_length(k) from cc order by 1, 3;
delete from cp where k = 'b';
select k, length(k) from cc order by 1, 2;
select k from ct order by 1;
select conname, pg_get_constraintdef(oid) from pg_constraint where contype = 'f' and connamespace = 'k5'::regnamespace order by 1;
reset search_path;
