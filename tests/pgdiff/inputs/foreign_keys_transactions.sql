-- Series 11, K-R2 (docs/fk-functions-review.md): foreign keys against transactions:
-- deferred checks with savepoints, EXCEPTION blocks, a procedure's COMMIT, a function's
-- statement outside a block, SET CONSTRAINTS in a function, ON COMMIT, PREPARE.
create table p (id int primary key);
create table c (pid int references p deferrable initially deferred);
create table ci (pid int references p deferrable initially immediate);
-- deferred violation fixed before commit
begin;
insert into c values (1);
insert into p values (1);
commit;
-- deferred violation rolled back to a savepoint
begin;
savepoint a;
insert into c values (2);
rollback to a;
commit;
select * from c order by 1;
-- deferred violation after a savepoint released
begin;
savepoint a;
insert into c values (3);
release a;
commit;
-- violation inside savepoint, parent inserted in outer
begin;
savepoint a;
insert into c values (4);
release a;
insert into p values (4);
commit;
-- parent removed in savepoint, rolled back
begin;
savepoint a;
delete from p where id = 4;
rollback to a;
commit;
select * from p order by 1;
-- set constraints immediate mid-transaction
begin;
insert into c values (5);
set constraints all immediate;
rollback;
begin;
insert into c values (5);
insert into p values (5);
set constraints c_pid_fkey immediate;
set constraints c_pid_fkey deferred;
delete from p where id = 5;
commit;
-- immediate made deferred
begin;
set constraints ci_pid_fkey deferred;
insert into ci values (6);
insert into p values (6);
commit;
begin;
set constraints all deferred;
insert into ci values (7);
commit;
-- EXCEPTION block catching an immediate FK error
create function f1() returns text language plpgsql as $$
begin
  begin
    insert into ci values (99);
  exception when foreign_key_violation then
    return 'caught ' || sqlerrm;
  end;
  return 'no';
end $$;
select f1();
-- EXCEPTION block: deferred check queued inside a block that is rolled back
create function f2() returns text language plpgsql as $$
begin
  begin
    insert into c values (98);
    raise exception 'boom';
  exception when others then
    null;
  end;
  return 'ok';
end $$;
begin;
select f2();
commit;
select count(*) from c where pid = 98;
-- deferred check queued in a block that commits normally
create function f3() returns text language plpgsql as $$
begin
  begin
    insert into c values (97);
  exception when others then
    null;
  end;
  return 'ok';
end $$;
begin;
select f3();
commit;
-- procedure with COMMIT: deferred checks at each commit
create procedure pr() language plpgsql as $$
begin
  insert into c values (96);
  insert into p values (96);
  commit;
  insert into c values (95);
  commit;
end $$;
call pr();
select * from c where pid >= 95 order by 1;
create procedure pr2() language plpgsql as $$
begin
  insert into c values (94);
  rollback;
  insert into p values (94);
  insert into c values (94);
end $$;
call pr2();
select * from c where pid = 94;
-- cascade inside a savepoint rolled back
create table pc (id int primary key);
create table cc (pid int references pc on delete cascade);
insert into pc values (1), (2);
insert into cc values (1), (2), (2);
begin;
savepoint s;
delete from pc where id = 2;
select count(*) from cc;
rollback to s;
select count(*) from cc;
delete from pc where id = 1;
commit;
select * from cc order by 1;
-- temp tables
create temp table tp (id int primary key);
create temp table tc (pid int references tp on delete cascade);
create table bad (pid int references tp);
create temp table bad2 (pid int references p);
insert into tp values (1);
insert into tc values (1);
delete from tp;
select count(*) from tc;
-- on commit delete rows parent with permanent... temp child
create temp table tp2 (id int primary key) on commit delete rows;
create temp table tc2 (pid int references tp2);
begin;
insert into tp2 values (1);
insert into tc2 values (1);
commit;
select count(*) from tc2;
-- a function outside a transaction block: its deferred keys checked at the statement's end
create function f4(k int) returns int language plpgsql as $$
begin
  insert into c values (k);
  insert into p values (k);
  return k;
end $$;
select f4(90);
create function f5(k int) returns int language plpgsql as $$
begin
  insert into c values (k);
  return k;
end $$;
select f5(89);
select count(*) from c where pid in (89, 90);
create function f6(k int) returns int language plpgsql as $$
begin
  set constraints all immediate;
  insert into c values (k);
  insert into p values (k);
  return k;
end $$;
select f6(88);
select f6(87) from (values (1)) v;
set constraints all immediate;
insert into c values (86);
delete from p where id = 90;
-- both ON COMMIT DELETE ROWS: taken
create temp table tp3 (id int primary key) on commit delete rows;
create temp table tc3 (pid int references tp3) on commit delete rows;
begin;
insert into tp3 values (1);
insert into tc3 values (1);
commit;
select count(*) from tc3;
-- the child ON COMMIT DROP
create temp table tp4 (id int primary key) on commit delete rows;
begin;
create temp table tc4 (pid int references tp4) on commit drop;
insert into tp4 values (1);
insert into tc4 values (1);
commit;
-- prepared transaction with deferred check
begin;
insert into c values (93);
prepare transaction 'x';
