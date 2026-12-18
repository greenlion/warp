# SYNCHRONOUS materialized views with common table expressions and derived
# tables of many shapes, maintained by the WARP_MVIEW daemon.
#   $base_engine   the engine of the base tables
#   $view_engine   the engine of the views
--let $cte_refreshes = `SELECT VARIABLE_VALUE + 0 FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Warp_mview_full_refreshes'`
--disable_query_log
eval CREATE TABLE t1 (id INT NOT NULL PRIMARY KEY, grp INT, v INT) ENGINE=$base_engine;
eval CREATE TABLE t2 (id INT NOT NULL PRIMARY KEY, grp INT, w INT) ENGINE=$base_engine;
SET SESSION cte_max_recursion_depth = 100000;
INSERT INTO t1 WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM n WHERE x < 60) SELECT x, x MOD 7, x MOD 11 FROM n;
INSERT INTO t2 WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM n WHERE x < 20) SELECT x, x MOD 9, x * 10 FROM n;
--enable_query_log

--echo # 1: a derived table without aggregation
SET @shape1 = 'SELECT d.id, d.v2 FROM (SELECT id, v * 2 AS v2 FROM t1 WHERE v > 5) d';
--echo # 2: an aggregation of a derived table that is an aggregation
SET @shape2 = 'SELECT cnt, COUNT(*) AS n, SUM(total) AS s FROM (SELECT grp, COUNT(*) AS cnt, SUM(v) AS total FROM t1 GROUP BY grp) d GROUP BY cnt';
--echo # 3: a table joined with a derived table that is an aggregation
SET @shape3 = 'SELECT t2.id, t2.w, d.total FROM t2 JOIN (SELECT grp, SUM(v) AS total FROM t1 GROUP BY grp) d ON d.grp = t2.grp';
--echo # 4: the same with an outer join
SET @shape4 = 'SELECT t2.id, d.total FROM t2 LEFT JOIN (SELECT grp, SUM(v) AS total FROM t1 GROUP BY grp) d ON d.grp = t2.grp';
--echo # 5: two common table expressions, the second reads the first
SET @shape5 = 'WITH a AS (SELECT grp, SUM(v) AS s FROM t1 GROUP BY grp), b AS (SELECT grp, s * 2 AS s2 FROM a WHERE s > 30) SELECT a.grp, a.s, b.s2 FROM a JOIN b ON a.grp = b.grp';
--echo # 6: a derived table in a derived table, MAX of sums
SET @shape6 = 'SELECT x.grp, x.m FROM (SELECT grp, MAX(total) AS m FROM (SELECT grp, id MOD 3 AS part, SUM(v) AS total FROM t1 GROUP BY grp, id MOD 3) i GROUP BY grp) x';
--echo # 7: an aggregation without GROUP BY of a derived table
SET @shape7 = 'SELECT COUNT(*) AS c, SUM(total) AS s, MIN(total) AS lo FROM (SELECT grp, SUM(v) AS total FROM t1 GROUP BY grp) d';
--echo # 8: a derived table of one row
SET @shape8 = 'SELECT t2.id, d.c FROM t2, (SELECT COUNT(*) AS c, SUM(v) AS s FROM t1) d';
--echo # 9: a WHERE on the columns of a derived table and of a table
SET @shape9 = 'SELECT t2.id, d.total FROM t2, (SELECT grp, SUM(v) AS total FROM t1 GROUP BY grp) d WHERE d.grp = t2.grp AND d.total > 30 AND t2.w < 150';
--echo # 10: a common table expression that is read twice, and DISTINCT
SET @shape10 = 'WITH g AS (SELECT grp, COUNT(*) AS c FROM t1 GROUP BY grp) SELECT DISTINCT g1.c, g2.c AS c2 FROM g g1, g g2 WHERE g1.grp < g2.grp';
--echo # 11: a derived table joined with a derived table, both of two tables
SET @shape11 = 'SELECT a.grp, a.s, b.n FROM (SELECT t1.grp, SUM(t1.v + t2.w) AS s FROM t1 JOIN t2 ON t1.grp = t2.grp GROUP BY t1.grp) a JOIN (SELECT t2.grp, COUNT(*) AS n FROM t2 GROUP BY t2.grp) b ON a.grp = b.grp';
--let $shapes = 11

--let $_shape = 1
--disable_query_log
while ($_shape <= $shapes)
{
  --let $_shape_sql = `SELECT @shape$_shape`
  eval CREATE MATERIALIZED VIEW s$_shape ENGINE=$view_engine REFRESH SYNCHRONOUS AS $_shape_sql;
  --inc $_shape
}
--enable_query_log
--source suite/warp/include/mview_cte_shapes_check.inc

--echo # rows change
UPDATE t1 SET v = v + 20 WHERE id IN (3, 14, 25);
--source suite/warp/include/mview_cte_shapes_check.inc
UPDATE t1 SET grp = grp + 1 WHERE id BETWEEN 30 AND 40;
--source suite/warp/include/mview_cte_shapes_check.inc
UPDATE t2 SET w = w - 5, grp = (grp + 2) MOD 9 WHERE id MOD 4 = 0;
--source suite/warp/include/mview_cte_shapes_check.inc
--echo # rows are deleted: groups get smaller and go away
DELETE FROM t1 WHERE grp = 2;
--source suite/warp/include/mview_cte_shapes_check.inc
DELETE FROM t1 WHERE id MOD 5 = 0;
--source suite/warp/include/mview_cte_shapes_check.inc
DELETE FROM t2 WHERE id IN (1, 2, 3);
--source suite/warp/include/mview_cte_shapes_check.inc
--echo # rows are inserted: new groups
INSERT INTO t1 VALUES (100, 2, 50), (101, 2, 1), (102, 20, 7), (103, NULL, 9);
--source suite/warp/include/mview_cte_shapes_check.inc
INSERT INTO t2 VALUES (100, 20, 5), (101, NULL, 6), (102, 2, 7);
--source suite/warp/include/mview_cte_shapes_check.inc
--echo # both tables in one transaction
BEGIN;
UPDATE t1 SET v = 0 WHERE grp = 3;
DELETE FROM t2 WHERE grp = 3;
INSERT INTO t1 VALUES (200, 3, 99);
INSERT INTO t2 VALUES (200, 3, 11);
COMMIT;
--source suite/warp/include/mview_cte_shapes_check.inc
--echo # many changes, and all the rows of a table
UPDATE t1 SET v = (v * 3 + id) MOD 40, grp = (grp + id) MOD 6;
--source suite/warp/include/mview_cte_shapes_check.inc
DELETE FROM t1;
--source suite/warp/include/mview_cte_shapes_check.inc
INSERT INTO t1 VALUES (1, 1, 1), (2, 1, 2), (3, 2, 40);
--source suite/warp/include/mview_cte_shapes_check.inc

--echo # the daemon did not refresh a view completely, and nothing is stale
--disable_query_log
eval SELECT VARIABLE_VALUE - $cte_refreshes AS full_refreshes FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Warp_mview_full_refreshes';
--enable_query_log
SELECT VARIABLE_VALUE AS stale_views FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Warp_mview_stale_views';

--let $_shape = 1
--disable_query_log
while ($_shape <= $shapes)
{
  eval DROP MATERIALIZED VIEW s$_shape;
  --inc $_shape
}
--enable_query_log
SELECT COUNT(*) AS tables_left FROM information_schema.tables WHERE table_schema = 'test' AND table_name NOT IN ('t1', 't2');
DROP TABLE t1, t2;
# The daemon reads the binary log after the fact: wait until it has read
# the DROP, or it may take it for a DROP of the tables of the same name
# that the next test creates and refresh their views.
--source suite/warp/include/mview_sync_wait.inc
