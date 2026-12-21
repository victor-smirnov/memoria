-- Q-R34 (docs/sql-ctr-review.md): arithmetic and casts: NaN divided by zero, a
-- NaN exponent, avg's float8_accum overflow, shift counts, DEC.
select 'NaN'::float8 / 0, 'NaN'::float4 / 0::int2, 'NaN'::float8 / 0::float8;
select x / y from (values ('NaN'::float8, 0::float8), (1, 2)) v(x, y);
select 1::float8 / 0;
select 0::float8 / 0;
select power(-2::float8, 'NaN'), power('NaN'::float8, 0), power(1::float8, 'NaN'), power('NaN'::float8, 'NaN');
select power('NaN'::float8, 2), power(2::float8, 'NaN'), 'NaN'::float8 ^ 0;
select avg(x) from (values (1e200::float8), (1::float8)) v(x);
select avg(x) from (values (2e154::float8), (0::float8)) v(x);
select avg(x) from (values (1e100::float8), (1::float8)) v(x);
select avg(x), avg(x::float4) from (values (1.5::float8), (2.5), ('Infinity')) v(x);
select i, avg(x) over (order by i) from (values (1, 1e200::float8), (2, 1)) v(i, x);
select 1 << 2::int8;
select 1::int8 >> 2::int8;
select 1::int8 << 2::int2, 1::int2 << 3, 1 << 2;
select 1.5::dec, '2.25'::dec(4, 1), cast(3 as dec);
