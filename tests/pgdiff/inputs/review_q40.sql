-- Q-R40 (docs/sql-ctr-review.md): an IN list's items of the operand's common
-- type (select_common_type), with and without an index.
create table q40r(k real, d double precision, n numeric, i int, b bigint, s smallint);
insert into q40r values (0.1, 0.1, 0.1, 1, 1, 1), (2, 2, 2, 2, 2, 2), (2.5, 2.5, 2.5, 3, 3000000000, 3), (null, null, null, null, null, null);
select k from q40r where k in (0.1, 2) order by k;
select k from q40r where k not in (0.1, 5) order by k;
select 0.1::real in (2, 0.1), 0.1::real in (0.1), 0.1::real = 0.1, 0.1::real in (0.1::real, 2);
select k from q40r where k in (0.1, 2, null) order by k;
select k from q40r where k not in (0.1, null);
select d from q40r where d in (0.1, 2.5) order by d;
select n from q40r where n in (0.1, 2, 2.50) order by n;
select i from q40r where i in (1, 2.5, 3) order by i;
select i from q40r where i in (1.0, 2.0) order by i;
select b from q40r where b in (3000000000, 1) order by b;
select s from q40r where s in (1, 3000000000) order by s;
select i from q40r where i in (0.1::real, 2) order by i;
select pg_typeof(k), k in (0.1, 2) from q40r where k = 2;
create index q40rk on q40r(k);
create index q40ri on q40r(i);
select k from q40r where k in (0.1, 2) order by k;
select k from q40r where k not in (0.1, 5) order by k;
select i from q40r where i in (1, 2.5, 3) order by i;
select k from q40r where k in (0.1, 2) and i in (1, 2) order by k;
