-- Review Q-R30 (docs/sql-ctr-review.md): CREATE TABLE LIKE, TABLE name, a
-- default's coercion (F82), datetime punctuation (F81), COPY FREEZE (F84).

-- LIKE: a bad option at its word; a unique index copied as an index
create table s(a int not null default 5, b text default 'x' check (b <> 'bad'), c numeric(5,2), primary key (a));
create unique index s_b on s(b);
create table t8 (like s including nothing);
create table t8 (like s including defaults excluding nothing);
create table t12 (like s including indexes);
insert into t12 values (1,'a',1), (2,'a',1);
insert into t12 values (1,'a',1), (1,'b',1);
select indexname from pg_indexes where tablename = 't12' order by 1;
create table t13 (like s including all);
insert into t13 values (1,'a',1), (2,'a',1);
insert into t13 values (3, 'bad', 1);
insert into t13(b) values ('d');
select * from t13 order by a;
create table t14 (z int, like s, y int);
select attname, attnum from pg_attribute where attrelid = 't14'::regclass and attnum > 0 order by attnum;
create table t15 (like nosuch);
create table t16 (like s including);

-- TABLE name
insert into s values (1, 'p', 1.5), (2, 'q', 2.5);
table s order by a;
table s order by a desc limit 1;
table s union all table s order by 1, 2;
with x as (table s) table x order by 1;
select * from (table s) q order by a;
select 1 where exists (table s);
table nosuch;

-- A default's type: checked at CREATE, its value at the insert
create table d1 (c smallint default 100000);
insert into d1 default values;
create table d2 (c int default null::text);
create table d3 (c int default '5'::text);
create table d4 (c int default null::int);
insert into d4 default values;
select * from d4;
create table d5 (c int default 1.5);
insert into d5 default values;
select * from d5;
create table d6 (c numeric(3,1) default 123.45);
insert into d6 default values;
create table d7 (c varchar(2) default 'abcd');
insert into d7 default values;
create table d8 (c int default 'x');
create table d9 (c text default 1 + 1);
insert into d9 default values;
select * from d9;
create table d10 (c date default '2020-01-01');
insert into d10 default values;
select * from d10;
create table d11 (a int);
insert into d11 values (1);
alter table d11 add column c smallint default 100000;
create table d12 (a int);
alter table d12 add column c smallint default 100000;
alter table d12 add column e int default 'x'::text;
insert into d12(a) values (1);

-- Dates' and intervals' punctuation
select '@2022-07-04'::date, '2022-07-04@'::date, '_2022-07-04'::date, '2022-07-04_'::date;
select '2022_07_04'::date, '2022/07/04'::date, '2022.07.04'::date, '2022#07#04'::date, '2022*07*04'::date;
select '2022/07/04 10:00'::timestamp, '2022.07.04 10:00:01.5'::timestamp;
select '2022:07:04'::date;
select '1.5'::date;
select '20(22)-07-04'::date;
select '20220704'::date, '(20220704)'::date, '220704'::date, '700101'::date, '20220704 10:00'::timestamp;
select '(1 day)'::interval, '1 day,'::interval, '1, day'::interval, '"1 day"'::interval;
select '1 day; 2 hours'::interval, '@ 1 day'::interval, '[2 hours]'::interval;
select '(2022-07-04)'::date, '''2022-07-04'''::date, '2022-07-04 (10:00)'::timestamp;

-- COPY FREEZE: CREATE TABLE AS's table; an open cursor
begin;
create table f1 as select 1 as a;
copy f1 from stdin (freeze);
2
\.
commit;
select * from f1 order by a;
begin;
create table f4 (a int);
declare c cursor for select 1;
copy f4 from stdin (freeze);
1
\.
rollback;
begin;
create table f5 (a int);
declare c cursor for select 1;
close c;
copy f5 from stdin (freeze);
1
\.
commit;
select * from f5;
begin;
truncate f1;
copy f1 from stdin (freeze);
5
\.
commit;
select * from f1;
