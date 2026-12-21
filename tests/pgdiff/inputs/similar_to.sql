-- F65 R3: SIMILAR TO, similar_to_escape, substring by a pattern (docs/sql-regex-design.md).
SELECT 'abc' SIMILAR TO 'abc', 'abc' SIMILAR TO 'a', 'abc' SIMILAR TO '_b_', 'abc' SIMILAR TO '%(b|d)%', 'abc' SIMILAR TO '(b|c)%';
SELECT 'abd' SIMILAR TO 'a[bc]d', 'a.c' SIMILAR TO 'a.c', 'abc' SIMILAR TO 'a.c', 'a+' SIMILAR TO 'a+', 'aa' SIMILAR TO 'a+', 'ab' SIMILAR TO 'a{2}b';
SELECT 'abc' NOT SIMILAR TO 'a%', 'abc' NOT SIMILAR TO 'b%', NULL SIMILAR TO 'a', 'a' SIMILAR TO NULL;
SELECT 'a_c' SIMILAR TO 'a#_c' ESCAPE '#', 'abc' SIMILAR TO 'a#_c' ESCAPE '#', 'a%' SIMILAR TO 'a\%', 'a%' SIMILAR TO 'a!%' ESCAPE '!';
SELECT 'a\b' SIMILAR TO 'a\b' ESCAPE '', 'ab' SIMILAR TO 'a%' ESCAPE '', 'a' SIMILAR TO 'a' ESCAPE NULL;
SELECT 'a' SIMILAR TO 'a' ESCAPE 'xy';
SELECT 'aéb' SIMILAR TO 'a_b', 'a%b' SIMILAR TO 'aé%b' ESCAPE 'é', 'aéb' SIMILAR TO '%é%';
SELECT 'a[b' SIMILAR TO 'a[[]b', 'a]b' SIMILAR TO 'a[]]b', 'a^b' SIMILAR TO 'a[^^]b', 'a^b' SIMILAR TO 'a^b', 'a$b' SIMILAR TO 'a$b', 'a(b' SIMILAR TO 'a\(b';
SELECT 'abc' SIMILAR TO 'a(b)c', 'abc' SIMILAR TO 'a(b|x)*c', 'abbbc' SIMILAR TO 'ab*c';
SELECT similar_to_escape('a%b_c(d)'), similar_to_escape('a#%b', '#'), similar_to_escape('a\b', ''), similar_to_escape('[a.^$\]'), similar_to_escape(NULL);
SELECT similar_escape('x%', NULL), similar_escape(NULL, '#'), similar_escape('x#%', '#');
SELECT similar_to_escape('a#"b#"c#"d#"e#"f', '#');
SELECT substring('foobar' from 'o.b'), substring('foobar' from 'o(.)b'), substring('foobar' from 'x'), substring('foobar' from 'o(x)?b'), substring('foobar', 'b.');
SELECT substring('foobar' similar '%#"o_b#"%' escape '#'), substring('foobar' similar '#"o_b#"%' escape '#'), substring('foobar' from '%#"o_b#"%' for '#');
SELECT substring('Thomas' similar '%#"o#"_m%' escape '#'), substring('abcdefg' similar 'a#"%#"g' escape '#'), substring('abcdefg' similar 'a*#"%#"g*' escape '#');
SELECT substring('abc' from 2), substring('abc' from 2 for 1), substring('abc', 2, 1), substring('abc' for 2);
SELECT substring('foobar' similar '%' escape NULL), substring(NULL similar 'a' escape '#');
SELECT 'abc' SIMILAR TO 'b' = false AS f, 1 AS similar;
