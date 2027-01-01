# Materialized views whose common table expression or derived table has one row
# per group: the table of it has a PRIMARY KEY, its group columns or a digest
# of them, by which the daemon finds the rows of the view that reads it.
#   $view_engine, $base_engine
--let $mview_columns = *
--let $mview_column_names =
--let $check = suite/warp/include/mview_cte_check.inc

eval CREATE TABLE b (id INT PRIMARY KEY, nn INT NOT NULL, nv VARCHAR(20) NOT NULL,
  i INT, s VARCHAR(20), ls VARCHAR(2000), t TEXT, f FLOAT, d DOUBLE, dc DECIMAL(20,6),
  bt BIT(10), e ENUM('a','b,c'), da DATE, dt DATETIME(3), ts TIMESTAMP(3) NULL,
  tm TIME(2), y YEAR, vb VARBINARY(20)) ENGINE=$base_engine
  DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin;
CREATE TABLE o (id INT PRIMARY KEY, v INT) ENGINE=InnoDB;
INSERT INTO o VALUES (1, 1), (2, 2), (3, 3), (4, 4);
INSERT INTO b VALUES
 (1, 1, 'x', 1, 'a', REPEAT('l', 1500), 't', 0.1, 0.1, 1.5, b'1100000101', 'a', '2024-01-01', '2024-01-01 01:02:03.5', '2023-10-29 00:30:00.5', '-10:00:00.5', 2024, X'FF00'),
 (2, 1, 'x', 1, 'a', REPEAT('l', 1500), 't', 0.1, 0.1, 1.5, b'1100000101', 'a', '2024-01-01', '2024-01-01 01:02:03.5', '2023-10-29 00:30:00.5', '-10:00:00.5', 2024, X'FF00'),
 (3, 2, 'x', 2, 'a,b', CONCAT(REPEAT('l', 1500), 'm'), 't,', 0.10000001, 0.1 + 1e-16, 1.500001, b'1100000111', 'b,c', '2024-01-02', '2024-01-01 01:02:03.501', '2023-10-29 01:30:00.5', '10:00:00.5', 2023, X'FF01'),
 (4, 2, '', NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL),
 (5, 3, '-', 0, '', '', '', 0, 0, 0, 0, NULL, NULL, NULL, NULL, '00:00:00', 0, '');

--disable_query_log
--let $n = 1
--let $last = 19
while ($n <= $last)
{
  --let $g = `SELECT ELT($n, 'nn', 'nn, nv', 'nn, nv, i', 'i', 's', 'ls', 't', 'f', 'd', 'dc', 'bt', 'e', 'da', 'dt', 'ts', 'tm', 'y', 'vb', 'i, s, da')`
  eval CREATE MATERIALIZED VIEW v$n ENGINE=$view_engine REFRESH SYNCHRONOUS AS WITH q AS (SELECT $g, COUNT(*) AS n, SUM(id) AS x FROM b GROUP BY $g) SELECT o.id, q.n, q.x FROM q LEFT JOIN o ON o.v = q.n;
  --echo GROUP BY $g
  --inc $n
}
eval CREATE MATERIALIZED VIEW v0 ENGINE=$view_engine REFRESH SYNCHRONOUS AS WITH q AS (SELECT COUNT(*) AS n, SUM(id) AS x FROM b) SELECT o.id, q.n, q.x FROM q LEFT JOIN o ON o.v = q.n - 3;
--enable_query_log
--echo # the keys of the hidden tables
SELECT k, COUNT(*) FROM (SELECT GROUP_CONCAT(COLUMN_NAME ORDER BY SEQ_IN_INDEX) AS k FROM information_schema.STATISTICS WHERE TABLE_SCHEMA = 'test' AND TABLE_NAME LIKE 'mv$d%' AND INDEX_NAME = 'PRIMARY' GROUP BY TABLE_NAME) x GROUP BY k ORDER BY k;
SELECT COUNT(*) AS tables_without_a_key FROM information_schema.TABLES t WHERE TABLE_SCHEMA = 'test' AND TABLE_NAME NOT LIKE '%mv_state' AND TABLE_NAME LIKE 'mv$d%' AND NOT EXISTS (SELECT 1 FROM information_schema.STATISTICS s WHERE s.TABLE_SCHEMA = t.TABLE_SCHEMA AND s.TABLE_NAME = t.TABLE_NAME AND INDEX_NAME = 'PRIMARY');

--source suite/warp/include/mview_sync_wait.inc
--let $before = query_get_value(SHOW GLOBAL STATUS LIKE 'Warp_mview_full_refreshes', Value, 1)
--let $step = 0
while ($step < 6)
{
  if ($step == 1)
  {
    INSERT INTO b SELECT id + 10, nn, nv, i, s, ls, t, f, d, dc, bt, e, da, dt, ts, tm, y, vb FROM b;
  }
  if ($step == 2)
  {
    UPDATE o SET v = 5 - v;
    DELETE FROM b WHERE id IN (1, 4, 14);
  }
  if ($step == 3)
  {
    SET SESSION time_zone = '+05:00';
    UPDATE b SET i = NULL, s = NULL, ls = NULL, t = NULL, f = NULL, d = NULL, dc = NULL, bt = NULL, e = NULL, da = NULL, dt = NULL, ts = NULL, tm = NULL, y = NULL, vb = NULL WHERE id = 3;
    UPDATE b SET nn = nn + 1, nv = 'y' WHERE id > 10;
    SET SESSION time_zone = DEFAULT;
  }
  if ($step == 4)
  {
    BEGIN;
    INSERT INTO b (id, nn, nv) VALUES (20, 1, 'x'), (21, 9, 'x');
    UPDATE o SET v = 2 WHERE id = 4;
    DELETE FROM b WHERE id = 2;
    INSERT INTO b (id, nn, nv, i, f) VALUES (22, 1, 'x', 1, 0.1);
    COMMIT;
  }
  if ($step == 5)
  {
    DELETE FROM b;
  }
  --echo # step $step
  --let $n = 0
  while ($n <= $last)
  {
    --disable_query_log
    --let $g = `SELECT ELT($n + 1, '', 'nn', 'nn, nv', 'nn, nv, i', 'i', 's', 'ls', 't', 'f', 'd', 'dc', 'bt', 'e', 'da', 'dt', 'ts', 'tm', 'y', 'vb', 'i, s, da')`
    --enable_query_log
    --let $mview = v$n
    --let $mview_select = SELECT o.id, q.n, q.x FROM (SELECT COUNT(*) AS n, SUM(id) AS x FROM b GROUP BY $g) q LEFT JOIN o ON o.v = q.n
    if (!$n)
    {
      --let $mview_select = SELECT o.id, q.n, q.x FROM (SELECT COUNT(*) AS n, SUM(id) AS x FROM b) q LEFT JOIN o ON o.v = q.n - 3
    }
    --source $check
    --inc $n
  }
  --inc $step
}
--let $after = query_get_value(SHOW GLOBAL STATUS LIKE 'Warp_mview_full_refreshes', Value, 1)
--disable_query_log
eval SELECT $after - $before AS full_refreshes;
--let $n = 0
while ($n <= $last)
{
  eval DROP MATERIALIZED VIEW v$n;
  --inc $n
}
--enable_query_log
DROP TABLE b, o;
