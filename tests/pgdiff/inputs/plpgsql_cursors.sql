-- F6 (docs/sql-functions-design.md 8.6): PL/pgSQL cursors: bound and unbound, arguments, FETCH directions, refcursor results, errors.
create table ct (id int, v text);
insert into ct select i, 'v' || i from generate_series(1, 5) i;
create function c1() returns text language plpgsql as $$
declare
  c cursor for select id, v from ct order by id;
  r record; s text := '';
begin
  open c;
  loop
    fetch c into r;
    exit when not found;
    s := s || r.id || ',';
  end loop;
  close c;
  return s;
end $$;
select c1();
create function c2(lo int) returns text language plpgsql as $$
declare
  c scroll cursor (x int, y int) for select id from ct where id >= x and id <= y order by id;
  i int; s text := '';
begin
  open c(lo, y := 4);
  fetch last from c into i; s := s || i;
  fetch prior from c into i; s := s || i;
  fetch first from c into i; s := s || i;
  fetch absolute 3 from c into i; s := s || i;
  fetch relative -1 from c into i; s := s || i;
  move forward 2 from c;
  fetch c into i; s := s || coalesce(i::text, 'null') || found;
  close c;
  for r in c(1, 2) loop s := s || '/' || r.id; end loop;
  return s;
end $$;
select c2(1);
create function c3() returns refcursor language plpgsql as $$
declare r refcursor;
begin
  open r for select v from ct where id > 3 order by id;
  return r;
end $$;
begin;
select c3();
fetch all in "<unnamed portal 1>";
commit;
create function c4(name refcursor) returns refcursor language plpgsql as $$
begin
  open name for execute 'select id * $1 from ct order by 1' using 10;
  return name;
end $$;
begin;
select c4('mycur');
fetch 2 from mycur;
move forward 1 in mycur;
fetch next from mycur;
close mycur;
commit;
select * from pg_cursors;
-- errors
create function e1() returns void language plpgsql as $$
declare c cursor for select 1;
begin open c; open c; end $$;
select e1();
create function e2() returns void language plpgsql as $$
declare c refcursor;
begin fetch c into c; end $$;
select e2();
create function e3() returns void language plpgsql as $$
declare c cursor (a int) for select a;
begin open c; end $$;
create function e4() returns void language plpgsql as $$
declare c refcursor; x int;
begin fetch forward 2 from c into x; end $$;
create function e5() returns void language plpgsql as $$
declare c refcursor;
begin open c for insert into ct values (9, 'x'); end $$;
select e5();
create function e6() returns void language plpgsql as $$
declare c cursor for select 1;
begin close c; end $$;
select e6();
create function e7() returns void language plpgsql as $$
declare c no scroll cursor for select id from ct;  x int;
begin open c; fetch c into x; fetch prior from c into x; end $$;
select e7();
do $$
declare c cursor (a int, b int) for select a + b;
x int;
begin open c(1, 2, 3); end $$;
do $$
declare c cursor (a int, b int) for select a + b;
x int;
begin open c(a := 1, a := 2); end $$;
do $$
declare c cursor (a int, b int) for select a + b;
x int;
begin open c(b := 1, a := 2); fetch c into x; raise notice '%', x; end $$;
