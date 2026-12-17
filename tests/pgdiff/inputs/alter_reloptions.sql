-- ALTER TABLE SET | RESET (storage parameters): checked as CREATE TABLE's
-- WITH, kept nowhere (pg_class.reloptions not compared). A test harness's
-- install (autovacuum off on every table) runs them in a DO block.
CREATE TABLE ro (a int PRIMARY KEY, s text);
ALTER TABLE ro SET (autovacuum_enabled = false, toast.autovacuum_enabled = false);
ALTER TABLE ro SET (fillfactor = 70);
ALTER TABLE ro RESET (fillfactor, autovacuum_enabled);
ALTER TABLE ro SET (autovacuum_enabled);
ALTER TABLE IF EXISTS ro SET (parallel_workers = 2);
ALTER TABLE ONLY ro SET (vacuum_truncate = off);
ALTER TABLE IF EXISTS nowhere SET (fillfactor = 70);
ALTER TABLE nowhere SET (fillfactor = 70);
ALTER TABLE ro SET (fillfactor = 5);
ALTER TABLE ro SET (fillfactor = 'x');
ALTER TABLE ro SET (foo = 1);
ALTER TABLE ro SET (bar.fillfactor = 70);
ALTER TABLE ro SET (fillfactor = 70, fillfactor = 80);
ALTER TABLE ro RESET (fillfactor = 70);
ALTER TABLE ro SET (autovacuum_enabled = maybe);
ALTER TABLE ro ADD COLUMN b int, SET (fillfactor = 60);
SELECT column_name FROM information_schema.columns WHERE table_name = 'ro' ORDER BY ordinal_position;
DO $$
DECLARE t text;
BEGIN
  FOR t IN SELECT tablename FROM pg_tables WHERE schemaname = 'public' AND tablename = 'ro' LOOP
    EXECUTE format('ALTER TABLE public.%I SET (autovacuum_enabled = false, toast.autovacuum_enabled = false)', t);
  END LOOP;
END $$;
INSERT INTO ro VALUES (1, 'x', 2);
SELECT * FROM ro;
DROP TABLE ro;
