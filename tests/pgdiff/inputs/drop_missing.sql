-- T-R1 (docs/session-store-review.md): DROP of a relation not there names it
-- alone, or the schema not there (pg_temp once the session has one).
DROP TABLE IF EXISTS public.nosuch;
DROP TABLE public.nosuch;
DROP TABLE IF EXISTS nosch.nosuch;
DROP TABLE nosch.nosuch;
DROP VIEW IF EXISTS public.nosuch;
DROP INDEX IF EXISTS public.nosuch;
DROP INDEX public.nosuch;
DROP SEQUENCE IF EXISTS public.nosuch;
DROP SEQUENCE public.nosuch;
DROP SEQUENCE IF EXISTS nosch.nosuch;
DROP TABLE IF EXISTS pg_temp.nosuch;
DROP TABLE pg_temp.nosuch;
DROP TABLE IF EXISTS nosuch, public.nosuch2;
CREATE TEMP TABLE here(k int);
DROP TABLE IF EXISTS pg_temp.nosuch;
DROP SEQUENCE pg_temp.nosuch;
