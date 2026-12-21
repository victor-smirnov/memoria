-- Series 11, K-R3 (docs/fk-functions-review.md): DDL around foreign keys: dropped
-- columns and keys, renames, TRUNCATE, NOT VALID, DROP ... CASCADE, a unique index's key
-- in information_schema, DROP SCHEMA's DETAIL and NOTICE.
create table p (id int primary key, u int unique, v text);
create table c (id int primary key, pid int references p, pu int, constraint c_pu foreign key (pu) references p(u) on delete cascade);
insert into p values (1, 10, 'a'), (2, 20, 'b');
insert into c values (1, 1, 10), (2, 2, 20);
-- column type change under a key
-- drop referenced column / referencing column
alter table p drop column u;
alter table p drop column u cascade;
select conname from pg_constraint where conrelid = 'c'::regclass order by 1;
alter table c drop column pid;
select conname from pg_constraint where conrelid = 'c'::regclass order by 1;
-- rename
alter table p rename column id to pk;
alter table p rename to p2;
select pg_get_constraintdef(oid) from pg_constraint where contype = 'f' order by 1;
alter table c add foreign key (id) references p2;
insert into c values (3, 3);
select conname, pg_get_constraintdef(oid) from pg_constraint where conrelid in ('c'::regclass, 'p2'::regclass) order by 1;
-- drop the primary key the fk uses
alter table p2 drop constraint p_pkey;
alter table p2 drop constraint p_pkey cascade;
select conname from pg_constraint where conrelid = 'c'::regclass order by 1;
-- truncate
create table tp (id int primary key);
create table tc (pid int references tp);
insert into tp values (1);
insert into tc values (1);
truncate tp;
truncate tp, tc;
insert into tp values (1);
insert into tc values (1);
truncate tp cascade;
select count(*) from tc;
truncate tc;
-- truncate restart identity on self-ref
create table sr (id int primary key, up int references sr);
insert into sr values (1, null), (2, 1);
truncate sr;
-- not valid / validate
create table vp (id int primary key);
create table vc (pid int);
insert into vc values (5);
alter table vc add constraint vc_fk foreign key (pid) references vp not valid;
select convalidated from pg_constraint where conname = 'vc_fk';
insert into vc values (6);
alter table vc validate constraint vc_fk;
insert into vp values (5);
alter table vc validate constraint vc_fk;
select convalidated from pg_constraint where conname = 'vc_fk';
-- drop table with dependants
create table dp (id int primary key);
create table dc (pid int references dp);
drop table dp;
drop table dp cascade;
\d dc
drop table dc;
-- drop both in one statement
create table dp (id int primary key);
create table dc (pid int references dp);
drop table dp, dc;
-- fk to a unique index vs a unique constraint vs non-unique
create table up (a int, b int);
create unique index on up (a);
create table uc (a int references up(a));
create table uc2 (b int references up(b));
-- fk to partial unique index
create table pp (a int);
-- fk with column list in different order than unique
create table op (a int, b int, unique (b, a));
create table oc (x int, y int, foreign key (x, y) references op (a, b));
insert into op values (1, 2);
insert into oc values (1, 2);
insert into oc values (2, 1);
-- duplicate columns
create table dd (x int, foreign key (x, x) references op (a, b));
-- fk referencing itself via unique on same table
create table self2 (a int unique, b int references self2(a));
insert into self2 values (1, 1), (2, 1);
insert into self2 values (3, 4);
-- alter add fk when data violates
create table ap (id int primary key);
create table ac (pid int);
insert into ac values (1);
alter table ac add foreign key (pid) references ap;
-- add column with references and default
insert into ap values (7);
alter table ac add column q int default 7 references ap;
alter table ac add column r int default 8 references ap;
select * from ac;
-- information_schema
select constraint_name, unique_constraint_name, match_option, update_rule, delete_rule from information_schema.referential_constraints order by 1;
select table_name, column_name, constraint_name from information_schema.key_column_usage where table_name in ('oc', 'c') order by 1, 2;
-- views over referenced tables, drop column referenced elsewhere
create table vv (id int primary key);
create table vvc (id int references vv);
-- schema drop cascade
create schema s1;
create table s1.p (id int primary key);
create table s1c (pid int references s1.p);
drop schema s1;
drop schema s1 cascade;
\d s1c
create schema k3;
set search_path = k3;
create schema s1;
create table s1.p (id int primary key);
create table s1c (pid int references s1.p);
create function s1.f(int) returns int language sql as 'select 1';
create view s1.v as select * from s1.p;
create view vo as select * from s1.p;
create sequence s1.q;
create table s1.t (id serial);
drop schema s1;
drop schema s1 cascade;
create schema s2;
drop schema s2;
reset search_path;
