-- psql's describe commands (docs/sql-testing-plan.md, V2) over every kind of
-- object the engine has: tables with keys, checks, defaults and indexes, a
-- clustered table, views, schemas.
CREATE SCHEMA shop;
CREATE TABLE customers(id integer PRIMARY KEY, name text NOT NULL, city varchar(40), born date);
CREATE TABLE shop.orders(
    id bigint PRIMARY KEY,
    customer integer NOT NULL,
    amount numeric(10, 2) CHECK (amount > 0),
    placed timestamp NOT NULL DEFAULT '2026-01-01 00:00:00',
    note text DEFAULT 'none',

    UNIQUE (customer, placed)
);
CREATE INDEX orders_amount ON shop.orders(amount DESC);
CREATE UNIQUE INDEX customers_name ON customers(name);
CREATE TABLE notes(k text, v bytea, f float8, b boolean, i interval, PRIMARY KEY (k));
CREATE VIEW paris AS SELECT id, name FROM customers WHERE city = 'Paris';
CREATE VIEW shop.big AS SELECT * FROM shop.orders WHERE amount > 100;
INSERT INTO customers VALUES (1, 'Ann', 'Paris', '1990-01-01');

\d
\dt
\dt shop.*
\dt+
\di
\di shop.*
\dv
\dv+
\dn
\dn+
\d customers
\d+ customers
\d shop.orders
\d+ shop.orders
\d notes
\d paris
\d+ paris
\d shop.big
\d customers_pkey
\d customers_name
\d shop.orders_amount
\d nonexistent
\d+
\dS pg_class
\l
\du
\dg
\dT
\dD
\df
\df upper
\dx
\dp
\dp customers
\dd
\dc
\dC
\do
\dy
\des
\dconfig
\conninfo
\encoding
\x on
\d customers
\x off

-- The catalog's constraints, as drivers read them.
SELECT conname, contype, conkey FROM pg_constraint c JOIN pg_namespace n ON n.oid = c.connamespace
WHERE n.nspname IN ('public', 'shop') ORDER BY conname;
SELECT constraint_name, constraint_type FROM information_schema.table_constraints
WHERE table_schema IN ('public', 'shop') ORDER BY constraint_name;
SELECT constraint_name, column_name, ordinal_position FROM information_schema.key_column_usage
WHERE table_schema IN ('public', 'shop') ORDER BY 1, 3;
