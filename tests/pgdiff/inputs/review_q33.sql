-- Q-R33 (docs/sql-ctr-review.md): window functions and aggregates: bigint
-- variances, RANGE frames past int8's range and with infinite offsets, min/max
-- of arrays, float variances of Infinity and NaN, ntile's first count.
select var_pop(v), var_samp(v), stddev(v), stddev_pop(v) from (values (9223372036854775807::int8), (9223372036854775807), (-9223372036854775807)) t(v);
select var_pop(v), var_samp(v) from (select (case when i % 2 = 0 then 3000000000000000000 else -3000000000000000000 end)::int8 v from generate_series(1, 30) i) t;
select var_pop(v) over (order by i rows between unbounded preceding and current row) from (values (1, 9223372036854775807::int8), (2, 9223372036854775807), (3, -9223372036854775807)) t(i, v) order by i;
select variance(v) from (values (1::int8), (2), (3), (4)) t(v);
select v, count(*) over (order by v desc range between 9223372036854775807 preceding and current row) from (values (1::int8), (2), (3)) t(v) order by v;
select v, count(*) over (order by v desc range between 1 preceding and current row) from (values (-9223372036854775807::int8), (3), (9223372036854775807)) t(v) order by v;
select v, count(*) over (order by v desc range between 5 following and unbounded following) from (values (-9223372036854775807::int8), (3), (9223372036854775807)) t(v) order by v;
select v, count(*) over (order by v range between 9223372036854775807 preceding and 9223372036854775807 following) from (values (-9223372036854775807::int8), (3), (9223372036854775807)) t(v) order by v;
select v, w, sum(w) over (order by v range between 'Infinity' preceding and 'Infinity' following) from (values ('Infinity'::float8, 1), ('NaN', 10), (5, 100), ('-Infinity', 1000)) t(v, w) order by v;
select v, w, sum(w) over (order by v desc range between 'Infinity' preceding and 'Infinity' following) from (values ('Infinity'::float8, 1), ('NaN', 10), (5, 100), ('-Infinity', 1000)) t(v, w) order by v;
select v, max(v) over (order by v range between unbounded preceding and 'Infinity' following) from (values ('Infinity'::float8), ('NaN'), (5), ('-Infinity')) t(v) order by v;
select v, w, sum(w) over (order by v range between 'Infinity' preceding and current row) from (values ('Infinity'::numeric, 1), ('NaN', 10), (5, 100), ('-Infinity', 1000)) t(v, w) order by v;
select v, w, sum(w) over (order by v range between current row and 'Infinity' following) from (values ('Infinity'::numeric, 1), ('NaN', 10), (5, 100), ('-Infinity', 1000)) t(v, w) order by v;
create table q33 (x int, t text, d date);
insert into q33 values (3, 'b', '2024-01-02'), (1, 'a', '2024-01-01'), (2, null, null);
select min(array[x]), max(array[x]), min(array[t]), max(array[d]) from q33;
select pg_typeof(min(array[x])), pg_typeof(max(array[t])), pg_typeof(max(array[d])) from q33;
select x, max(array[x]) over (order by x) from q33 order by x;
select stddev(v), variance(v) from (values ('Infinity'::float8), (1)) t(v);
select var_pop('Infinity'::float8), var_pop('NaN'::float8), stddev_samp(v) from (values (1::float8), (2)) t(v);
select i, stddev_pop(f) over (order by i rows between current row and current row) from (values (1, 'NaN'::float8), (2, 'Infinity'), (3, 1)) t(i, f) order by i;
select variance(v) from (values (1e200::float8), (-1e200)) t(v);
select var_pop(v) from (values (1e154::float8), (-1e154)) t(v);
select sum(v::float4) from (values (3e38), (3e38)) t(v);
select sum(v::float4) from (values (1.5), (2.25)) t(v);
select i, ntile(v) over (order by i) from (values (1, null::int), (2, 2), (3, 3), (4, 1)) t(i, v) order by i;
select i, ntile(v) over (order by i) from (values (1, null::int), (2, null), (3, 3), (4, 1), (5, 1)) t(i, v) order by i;
select i, ntile(v) over (partition by i % 2 order by i) from (values (1, null::int), (2, 2), (3, 3), (4, 1), (5, 2), (6, 5)) t(i, v) order by i;
select i, ntile(v) over (order by i) from (values (1, null::int), (2, 0)) t(i, v) order by i;
