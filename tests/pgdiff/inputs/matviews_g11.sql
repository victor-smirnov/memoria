-- G11: materialized views (docs/sql-pg-gaps-design.md)
create table mvt (id int primary key, type text not null, amt numeric not null);
insert into mvt values (1, 'x', 2), (2, 'x', 3), (3, 'y', 5), (4, 'y', 7), (5, 'z', 11);
create materialized view mvt_tm as select type, sum(amt) as totamt from mvt group by type with no data;
select relispopulated from pg_class where oid = 'mvt_tm'::regclass;
select * from mvt_tm order by type;
refresh materialized view mvt_tm;
select relispopulated from pg_class where oid = 'mvt_tm'::regclass;
create unique index mvt_tm_type on mvt_tm (type);
select * from mvt_tm order by type;
create materialized view mvt_tvm as select type, totamt from mvt_tm order by type;
select * from mvt_tvm;
create materialized view mvt_tmm as select sum(totamt) as grandtot from mvt_tm;
create materialized view mvt_tvmm as select sum(totamt) as grandtot from mvt_tvm;
create materialized view mvt_mvs (n) as select count(*) from mvt;
select * from mvt_mvs;
insert into mvt values (6, 'z', 13), (7, 'z', 17);
select * from mvt_tm order by type;
refresh materialized view mvt_tm;
refresh materialized view concurrently mvt_tm;
select * from mvt_tm order by type;
refresh materialized view concurrently mvt_tvm;
refresh materialized view concurrently mvt_tm with no data;
refresh materialized view mvt_tm with no data;
select * from mvt_tm;
refresh materialized view concurrently mvt_tm;
refresh materialized view mvt_tm with data;
select * from mvt_tmm;
refresh materialized view mvt_tmm;
select * from mvt_tmm;
-- writes refused
insert into mvt_tm values ('w', 1);
update mvt_tm set totamt = 0;
delete from mvt_tm;
truncate mvt_tm;
copy mvt_tm from stdin;
w	1
\.
alter table mvt_tm add column c int;
-- names
create materialized view mvt_tm as select 1;
create materialized view if not exists mvt_tm as select 1;
refresh materialized view mvt;
refresh materialized view no_such_mv;
drop view mvt_tm;
drop table mvt_tm;
drop materialized view mvt;
drop materialized view no_such_mv;
drop materialized view if exists no_such_mv;
alter materialized view mvt_tvmm rename to mvt_tvmm2;
alter materialized view mvt rename to mvt2;
select matviewname, ispopulated, hasindexes from pg_matviews order by 1;
\dm
\d mvt_tm
\d+ mvt_mvs
alter materialized view mvt_mvs rename column n to cnt;
alter table mvt_mvs rename column cnt to cnt2;
select * from mvt_mvs;
alter materialized view mvt_mvs owner to current_user;
alter materialized view if exists no_such_mv rename to x;
select table_name from information_schema.tables where table_name like 'mvt%' order by 1;
select tablename from pg_tables where tablename like 'mvt%' order by 1;
comment on materialized view mvt_mvs is 'counts';
select obj_description('mvt_mvs'::regclass, 'pg_class');
comment on materialized view mvt is 'no';
-- dependencies
drop table mvt;
alter table mvt drop column amt;
alter table mvt rename column amt to amount;
select * from mvt_mvs;
alter table mvt rename to mvt_base;
refresh materialized view mvt_mvs;
select * from mvt_mvs;
alter table mvt_base rename to mvt;
-- refused queries
create temp table mvt_tmp (a int);
create materialized view mvt_bad as select * from mvt_tmp;
create materialized view mvt_bad as with w as (insert into mvt values (99, 'q', 0) returning id) select * from w;
-- an unpopulated one read when made
create materialized view mvt_np as select 1 as one with no data;
create materialized view mvt_np2 as select * from mvt_np;
create materialized view mvt_np3 as select * from mvt_np with no data;
select relname, relispopulated from pg_class where relname like 'mvt_np%' order by 1;
drop materialized view mvt_np cascade;
-- the owner refreshes
create role mvt_r;
grant select on mvt to mvt_r;
set role mvt_r;
refresh materialized view mvt_mvs;
reset role;
drop role mvt_r;
drop table mvt cascade;
select count(*) from pg_class where relname like 'mvt%';
