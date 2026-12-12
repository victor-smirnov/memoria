-- F57: dollar-quoted strings with a tag.
SELECT $$a$$, $q$b$$c'd$q$, $_$$$_$, $q$$q$ = '' AS e;
SELECT $tag$one; two$tag$ AS semi;
SELECT $x$
line2$x$ AS m;
SELECT $a$ $b$ inner $b$ $a$;
SELECT $абв$utf$абв$;
SELECT 'x' AS a$b;
SELECT length($q$/* not a comment */$q$), $q$-- nor this$q$;
SELECT $q$a$q$ || $r$b$r$, $Q$x$Q$;
SELECT $q$a$q$::int;
SELECT 1 FROM $q$t$q$;
CREATE TABLE dq(t text);
INSERT INTO dq VALUES ($v$it's$v$), ($v$back\slash$v$);
SELECT t FROM dq ORDER BY t;
SET application_name = $a$dollar app$a$;
SHOW application_name;
SELECT $q$x$Q$;
SELECT 1, $$open;
