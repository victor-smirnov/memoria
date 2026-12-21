-- G1 (docs/sql-pg-gaps-design.md): UPDATE ... FROM, DELETE ... USING.
CREATE TABLE acc (id int PRIMARY KEY, bal int CHECK (bal >= 0), note text);
CREATE TABLE pay (id int, amt int, note text);
INSERT INTO acc VALUES (1, 100, 'a'), (2, 200, 'b'), (3, 300, 'c'), (4, 400, NULL);
INSERT INTO pay VALUES (1, 10, 'x'), (2, 20, 'y'), (2, 20, 'y'), (9, 1, 'z'), (NULL, 5, 'n');

-- the joined row's values; a target row joined twice written once
UPDATE acc SET bal = bal + p.amt FROM pay p WHERE acc.id = p.id RETURNING acc.id, bal, p.amt;
SELECT * FROM acc ORDER BY id;
-- an alias without AS; the FROM item unaliased
UPDATE acc a SET bal = a.bal - 1 FROM pay WHERE a.id = pay.id AND pay.amt > 15;
SELECT * FROM acc ORDER BY id;
-- no WHERE: every target row, when FROM has a row
UPDATE acc SET bal = bal + 1 FROM (SELECT 1) AS one(x);
SELECT * FROM acc ORDER BY id;
-- an empty FROM: no row
UPDATE acc SET bal = 0 FROM pay WHERE false;
UPDATE acc SET bal = 0 FROM (SELECT 1 WHERE false) AS e(x);
SELECT * FROM acc ORDER BY id;
-- a subquery, a join, a function in FROM
UPDATE acc SET bal = s.k * 1000 FROM (SELECT 3 AS k) s WHERE acc.id = s.k RETURNING *;
UPDATE acc SET note = p.note || '/' || g FROM pay p JOIN generate_series(1, 2) g ON g = p.id WHERE acc.id = p.id RETURNING acc.id, acc.note;
UPDATE acc SET bal = 7 FROM pay p LEFT JOIN acc x ON x.id = p.id WHERE acc.id = 4 AND x.id IS NULL AND p.id = 9 RETURNING acc.id, acc.bal;
-- the target in FROM again under another name
UPDATE acc SET bal = acc.bal + o.bal FROM acc o WHERE o.id = acc.id + 1 AND acc.id = 1 RETURNING acc.id, acc.bal, o.bal;
SELECT * FROM acc ORDER BY id;
-- a scalar subquery reading the FROM item
UPDATE acc SET bal = (SELECT p.amt + 1) FROM pay p WHERE p.id = acc.id AND p.amt = 10 RETURNING acc.id, bal;
-- RETURNING *: the target's columns, then FROM's
UPDATE acc SET note = 'r' FROM pay p WHERE acc.id = p.id AND p.amt = 10 RETURNING *;
UPDATE acc SET note = 'q' FROM pay p WHERE acc.id = p.id AND p.amt = 10 RETURNING p.*, acc.id;
-- a table with no key: rows of equal values both written
CREATE TABLE nk (a int, b int);
INSERT INTO nk VALUES (1, 1), (1, 1), (2, 2), (NULL, 0);
UPDATE nk SET b = b + p.amt FROM pay p WHERE nk.a = p.id RETURNING a, b;
UPDATE nk SET b = -1 FROM pay p WHERE nk.a IS NULL AND p.id IS NULL RETURNING a, b;
SELECT * FROM nk ORDER BY a, b;
-- parameters
PREPARE u(int) AS UPDATE acc SET bal = $1 + p.amt FROM pay p WHERE p.id = 9 AND acc.id = 4 RETURNING bal;
EXECUTE u(1000);
EXECUTE u(2000);
DEALLOCATE u;
-- constraints still hold
UPDATE acc SET bal = -p.amt FROM pay p WHERE acc.id = p.id;
UPDATE acc SET id = p.id + 1 FROM pay p WHERE acc.id = p.id AND p.id = 1;
SELECT * FROM acc ORDER BY id;

-- DELETE ... USING
DELETE FROM acc USING pay WHERE acc.id = pay.id AND pay.amt = 10 RETURNING acc.*;
DELETE FROM acc a USING pay p WHERE a.id = p.id RETURNING a.id, p.amt;
DELETE FROM acc USING pay p, (SELECT 4 AS k) s WHERE acc.id = s.k AND p.id = 9 RETURNING *;
SELECT * FROM acc ORDER BY id;
DELETE FROM nk USING pay WHERE false;
DELETE FROM nk USING pay;
SELECT count(*) FROM nk;

-- errors
UPDATE acc SET bal = 0 WHERE 1;
SELECT 1 FROM acc WHERE id + 1;
UPDATE acc SET bal = 0 FROM pay WHERE id = 1;
UPDATE acc SET bal = note FROM pay WHERE acc.id = pay.id;
UPDATE acc SET bal = 0 FROM pay WHERE nosuch = 1;
UPDATE acc SET bal = 0 FROM nosuch WHERE true;
UPDATE acc SET bal = 0 FROM acc WHERE true;
DELETE FROM acc USING acc WHERE true;
UPDATE acc SET bal = 0 FROM pay WHERE pay.amt;
UPDATE acc SET nosuch = 0 FROM pay;
