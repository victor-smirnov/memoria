-- msqld was stopped (it writes the database to its file then) and started
-- again on the same file: the data are there.
SELECT count(*) AS orders, sum(amount) AS total FROM orders;
SELECT id, name, city FROM customers ORDER BY id;
\di
