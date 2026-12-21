-- A server that is not a standby: pg_is_in_recovery() false, the replay's
-- positions and time NULL (a backup tool's check before pg_dump).
SELECT pg_is_in_recovery();
SELECT pg_typeof(pg_is_in_recovery());
SELECT CASE WHEN pg_is_in_recovery() THEN 'standby' ELSE 'primary' END AS role;
SELECT pg_last_wal_receive_lsn() IS NULL, pg_last_wal_replay_lsn() IS NULL, pg_last_xact_replay_timestamp() IS NULL;
SELECT pg_is_in_recovery() FROM generate_series(1, 2);
SELECT count(*) FROM (SELECT 1 WHERE NOT pg_is_in_recovery()) s;
BEGIN READ ONLY;
SELECT pg_is_in_recovery();
COMMIT;
SELECT pg_is_in_recovery(1);
SELECT pg_catalog.pg_is_in_recovery();
