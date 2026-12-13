-- Q-R36 (docs/sql-ctr-review.md): text and bytea: E'' escapes, trim by
-- characters, quote_ident's keywords, whole characters in messages, position of bytea.
select E'😀'::bytea, E'\U0001F600', E'\U0000D83D\uDE00', E'café', E'\xc3\xa9';
select E'\xff';
select E'\200';
select E'\777';
select E'\0';
select E'\x00';
select E'\u0000';
select E'\uD800';
select E'\uDC00';
select E'\uD83Dx';
select E'\U00110000';
select E'\u';
select E'\u00';
select E'\U0000004';
select E'\xc3';
select E'\xed\xa0\x80';
select E'\xf4\x90\x80\x80';
select E'\xe0\x80\x80';
select E'\xc1\xbf';
create table q36 (t text);
insert into q36 values (E'\xff');
select count(*) from q36;
select ltrim('日', '本')::bytea, trim(both 'è' from 'éa')::bytea, rtrim('aé', 'è')::bytea, btrim('日本日x日本', '日本');
select ltrim('ééx', 'é'), rtrim('xéé', 'é'), btrim('  x  '), ltrim('xx', ''), btrim('', 'x');
select jsonb_path_query('"日"', '$.ltrim("本")'), jsonb_path_query('"本日本"', '$.btrim("本")');
select quote_ident(w) from unnest(array['user', 'any', 'char', 'int', 'time', 'values', 'to', 'row', 'some', 'authorization',
  'binary', 'collation', 'overlaps', 'similar', 'window', 'variadic', 'trim', 'position', 'substring', 'coalesce',
  'drop', 'explain', 'abort', 'select', 'Foo', 'foo', 'a b', 'x"y', '']) w;
select '\xé1'::bytea;
select decode('é', 'hex');
select decode('aé', 'hex');
select decode('é', 'base64');
select position('\x0203'::bytea in '\x01020304'::bytea), position('\x05'::bytea in '\x0102'::bytea), position(''::bytea in '\x01'::bytea);
select position('日' in 'a日本'), strpos('a日本', '本');
