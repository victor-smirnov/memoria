-- F7 (docs/sql-functions-design.md 8.7): polymorphic arguments and results, VARIADIC.
create function p_id(x anyelement) returns anyelement language sql as 'select x';
select p_id(1), p_id('a'::text), p_id(2.5), p_id(array[1, 2]), p_id(true);
select pg_typeof(p_id(1::int2)), pg_typeof(p_id('x'::varchar));
select p_id('x');
select p_id(null);
create function p_first(a anyarray) returns anyelement language sql as 'select a[1]';
select p_first(array[3, 4]), p_first(array['x', 'y']), p_first('{5,6}'::int[]);
select p_first(1);
create function p_pair(a anyelement, b anyelement) returns anyarray language sql as 'select array[a, b]';
select p_pair(1, 2), p_pair('a'::text, 'b');
select p_pair(1, 2.5);
select p_pair(1, 'x'::text);
create function p_comp(a anycompatible, b anycompatible) returns anycompatiblearray language sql as 'select array[a, b]';
select p_comp(1, 2.5), p_comp(1, 2), p_comp('a', 'b'), pg_typeof(p_comp(1::int8, 2));
select p_comp(1, 'x'::text);
create function p_nonarray(a anynonarray) returns text language sql as 'select pg_typeof(a)::text';
select p_nonarray(1), p_nonarray('t'::text);
select p_nonarray(array[1]);
create function p_out(x anyelement, out y anyelement, out z anyarray) language sql as 'select x, array[x, x]';
select * from p_out(3);
select * from p_out('q'::text);
create function p_setof(a anyarray) returns setof anyelement language sql as 'select unnest(a)';
select * from p_setof(array[1, 2, 3]);
select p_setof(array['a', 'b']);
create function p_table(a anyelement) returns table (v anyelement, n int) language sql as 'select a, 1 union all select a, 2';
select * from p_table(7);
-- PL/pgSQL
create function pl_swap(inout a anyelement, inout b anyelement) language plpgsql as $$
declare t a%type;
begin
  t := a; a := b; b := t;
end $$;
select * from pl_swap(1, 2);
select * from pl_swap('x'::text, 'y');
create function pl_sum(a anyarray) returns anyelement language plpgsql as $$
declare s a%type;
begin
  s := a;
  return s[1] + s[2];
end $$;
select pl_sum(array[1, 2]), pl_sum(array[1.5, 2.25]);
create function pl_count(variadic a anyarray) returns int language plpgsql as $$
begin
  return coalesce(array_length(a, 1), 0);
end $$;
select pl_count(1, 2, 3), pl_count('a'::text), pl_count(variadic array[1, 2]), pl_count(variadic '{}'::int[]);
create function pl_rec(n int, x anyelement) returns text language plpgsql as $$
begin
  if n = 0 then return pg_typeof(x)::text || ':' || x; end if;
  return pl_rec(n - 1, x);
end $$;
select pl_rec(3, 1), pl_rec(2, 'z'::text), pl_rec(1, 1.5), pl_rec(3, 2);
create function pl_bad(a anyelement) returns int language plpgsql as $$
declare v anyelement;
begin return 1; end $$;
create function pl_bad2() returns anyelement language plpgsql as $$ begin return 1; end $$;
create function pl_bad3(a int) returns anycompatible language sql as 'select 1';
create function pl_bad4(a "any") returns int language plpgsql as $$ begin return 1; end $$;
create function sql_bad5(a "any") returns int language sql as 'select 1';
create function p_std(a anyelement) returns anyelement return a;
-- VARIADIC
create function v_sum(variadic a int[]) returns int language sql as 'select sum(x)::int from unnest(a) x';
select v_sum(1), v_sum(1, 2, 3), v_sum(variadic array[4, 5]);
select v_sum();
select v_sum(variadic 1);
select v_sum(1, 'x');
create function v_join(sep text, variadic parts text[]) returns text language sql as 'select array_to_string(parts, sep)';
select v_join(',', 'a', 'b', 'c'), v_join('-', 'x'), v_join(sep => '+', parts => array['p', 'q']);
create function v_def(variadic a int[] default '{}') returns int language sql as 'select coalesce(array_length(a, 1), 0)';
select v_def(), v_def(1, 2);
create function v_bad(variadic a int) returns int language sql as 'select 1';
create function v_bad2(variadic a int[], b int) returns int language sql as 'select 1';
create function v_ok(variadic a int[], out b int) language sql as 'select 1';
create function v_over(a int) returns text language sql as 'select ''plain''';
create function v_over(variadic a int[]) returns text language sql as 'select ''variadic''';
select v_over(1), v_over(1, 2);
select proname, provariadic::regtype, prorettype::regtype, pg_get_function_arguments(oid) from pg_proc
 where proname in ('v_sum', 'v_join', 'p_first', 'p_comp', 'pl_count', 'v_def') order by 1;
drop function p_id(anyelement);
drop function p_first(anyarray), p_comp(anycompatible, anycompatible);
drop function pl_count(variadic anyarray);
drop function v_sum(int[]);
select p_id(1);
