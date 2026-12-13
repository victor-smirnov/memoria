-- Q-R38 (docs/sql-ctr-review.md): DML: a prepared RETURNING's result fixed,
-- constraints row at a time, TRUNCATE of a view, ON CONSTRAINT (a view's and
-- a catalog's DML: msqld_test's review_q38: PostgreSQL's simple views are updatable).
create table q38t(id int primary key, v text);
prepare q38a(int) as insert into q38t values ($1, 'a') returning *;
prepare q38u as update q38t set v = 'b' returning *;
prepare q38d as delete from q38t where id = 99 returning *;
prepare q38s as select * from q38t;
execute q38a(1);
execute q38s;
alter table q38t add column w int default 5;
execute q38a(2);
execute q38u;
execute q38d;
select * from q38t order by id;
deallocate q38a;
prepare q38a(int) as insert into q38t values ($1, 'a') returning *;
execute q38a(2);
drop table q38t;
create table q38t(k int primary key, w text);
execute q38s;
create table q38c(id int primary key, a int check (a > 0), n int not null);
insert into q38c values (1, 1, 1);
insert into q38c values (1, 1, 1), (2, -1, 1);
insert into q38c values (1, 1, 1), (2, 1, null);
insert into q38c values (2, -1, 1), (1, 1, 1);
insert into q38c select * from (values (1, 1, 1), (2, -1, 1)) v;
insert into q38c values (3, 3, 3), (4, -4, 4) on conflict (id) do nothing;
select * from q38c order by id;
create view q38v as select * from q38c;
truncate q38v;
create unique index q38ui on q38c(a);
insert into q38c values (9, 1, 9) on conflict on constraint q38ui do nothing;
insert into q38c values (9, 9, 9) on conflict on constraint q38c_a_check do nothing;
insert into q38c values (1, 9, 9) on conflict on constraint q38c_pkey do nothing;
select * from q38c order by id;
