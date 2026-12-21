-- Memoria's SQL engine behind msqld, used from PostgreSQL's own psql.
-- Everything below goes over PostgreSQL's wire protocol; psql does not know
-- it talks to anything else.

SELECT version();

-- A schema: keys, a check, a default, an index.
CREATE TABLE customers(
    id integer PRIMARY KEY,
    name text NOT NULL,
    city text
);
CREATE TABLE orders(
    id integer PRIMARY KEY,
    customer integer NOT NULL,
    amount numeric(10, 2) CHECK (amount > 0),
    placed date NOT NULL,
    note text DEFAULT 'none'
);
CREATE INDEX orders_customer ON orders(customer);

INSERT INTO customers VALUES (1, 'Ann', 'Paris'), (2, 'Bob', 'Berlin'), (3, 'Cid', 'Paris'), (4, 'Dee', NULL);
INSERT INTO orders(id, customer, amount, placed) VALUES
    (1, 1, 12.50, '2026-12-01'), (2, 2, 7.25, '2026-12-01'), (3, 1, 30.00, '2026-12-02'),
    (4, 3, 7.25, '2026-12-03'), (5, 2, 1.00, '2026-12-03'), (6, 1, 4.75, '2026-12-04');

-- psql's describe commands read the catalog (pg_class, pg_attribute, pg_index, ...).
\dt
\d orders

-- Joins and aggregates.
SELECT c.name, count(o.id) AS orders, coalesce(sum(o.amount), 0) AS total
FROM customers c LEFT JOIN orders o ON o.customer = c.id
GROUP BY c.name
ORDER BY total DESC, c.name;

-- Ordered and filtered aggregates.
SELECT city, string_agg(name, ', ' ORDER BY name) AS names, count(*) FILTER (WHERE id > 1) AS after_first
FROM customers GROUP BY city ORDER BY city NULLS LAST;

-- Window functions: a running total per customer, a rank over all.
SELECT id, customer, amount,
       sum(amount) OVER (PARTITION BY customer ORDER BY placed, id) AS running,
       rank() OVER (ORDER BY amount DESC) AS by_amount
FROM orders ORDER BY customer, placed, id;

-- A recursive CTE.
WITH RECURSIVE fib(n, a, b) AS (
    SELECT 1, 0::bigint, 1::bigint
    UNION ALL
    SELECT n + 1, b, a + b FROM fib WHERE n < 10
)
SELECT n, a AS fib FROM fib;

-- Set-returning functions and arrays.
SELECT array_agg(x ORDER BY x DESC) AS down, array_length(array_agg(x), 1) AS n FROM generate_series(1, 5) x;
SELECT d::date AS day, count(o.id) AS orders
FROM generate_series('2026-12-01'::date, '2026-12-05'::date, interval '1 day') d
LEFT JOIN orders o ON o.placed = d::date
GROUP BY d ORDER BY d;

-- The plan: the index on orders(customer) is used.
EXPLAIN SELECT * FROM orders WHERE customer = 2;

-- An upsert, with the rows it wrote returned.
INSERT INTO customers VALUES (2, 'Bob', 'Munich')
ON CONFLICT (id) DO UPDATE SET city = excluded.city
RETURNING *;

-- Errors as PostgreSQL's: SQLSTATE, message, and where in the statement.
\set VERBOSITY verbose
SELECT nmae FROM customers;
INSERT INTO orders VALUES (1, 1, 5.00, '2026-12-05');
INSERT INTO orders VALUES (9, 1, -5.00, '2026-12-05');
\set VERBOSITY default

-- Transactions and savepoints.
BEGIN;
DELETE FROM orders WHERE customer = 1;
SAVEPOINT before_all;
DELETE FROM orders;
SELECT count(*) FROM orders;
ROLLBACK TO SAVEPOINT before_all;
SELECT count(*) FROM orders;
ROLLBACK;
SELECT count(*) FROM orders;

-- A failed statement aborts the transaction, as in PostgreSQL.
BEGIN;
SELECT 1 / 0;
SELECT 1;
ROLLBACK;

-- Cursors.
BEGIN;
DECLARE c CURSOR FOR SELECT id, amount FROM orders ORDER BY id;
FETCH 2 FROM c;
FETCH NEXT FROM c;
CLOSE c;
COMMIT;

-- Prepared statements: SQL's PREPARE and EXECUTE.
PREPARE by_customer(int) AS SELECT id, amount FROM orders WHERE customer = $1 ORDER BY id;
EXECUTE by_customer(2);
EXECUTE by_customer(3);
DEALLOCATE by_customer;

-- Notices.
DROP TABLE IF EXISTS no_such_table;

-- psql's own features work as with PostgreSQL: variables, \gset, \x, csv.
SELECT count(*) AS n, max(amount) AS top FROM orders \gset
\echo :n orders, the largest :top
\x on
SELECT * FROM customers WHERE id = 1;
\x off
\pset format csv
SELECT id, name, city FROM customers ORDER BY id;
\pset format aligned

-- One writer at a time: while this session's transaction writes, another
-- session reads the committed rows at once, and its write waits, here at most
-- lock_timeout.
BEGIN;
UPDATE orders SET note = 'checked' WHERE id = 1;
\! psql -X -q -c "SELECT id, note FROM orders WHERE id = 1"
\! psql -X -q -c "SET lock_timeout = '300ms'" -c "UPDATE orders SET note = 'other' WHERE id = 2"
COMMIT;
\! psql -X -q -c "SELECT id, note FROM orders WHERE id = 1"
