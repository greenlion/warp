# The standard deviation and the variance in SYNCHRONOUS materialized
# views: maintained from the number of the values, their sum and the sum of
# their squares.
#   $base_engine   the engine of the base table
#   $view_engine   the engine of the views
--let $sd_refreshes = `SELECT VARIABLE_VALUE + 0 FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Warp_mview_full_refreshes'`
--disable_query_log
eval CREATE TABLE m (id INT NOT NULL PRIMARY KEY, grp INT, part INT, i INT, d DECIMAL(8,2), f DOUBLE) ENGINE=$base_engine;
SET SESSION cte_max_recursion_depth = 100000;
INSERT INTO m WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM n WHERE x < 400)
  SELECT x, x MOD 9, x MOD 4, IF(x MOD 13 = 0, NULL, (x * 37) MOD 101 - 20), ((x * 53) MOD 997) / 7, (x * 11 MOD 50) / 3 FROM n;
--enable_query_log
--let $q1 = SELECT grp, STD(i) AS s_pop, STDDEV(i) AS s_pop2, STDDEV_POP(d) AS d_pop, STDDEV_SAMP(i) AS s_samp, VARIANCE(i) AS v_pop, VAR_POP(d) AS dv_pop, VAR_SAMP(d) AS dv_samp, AVG(i) AS mean, COUNT(*) AS n FROM m GROUP BY grp
--let $c1 = grp, ROUND(s_pop, 8), ROUND(s_pop2, 8), ROUND(d_pop, 8), ROUND(s_samp, 8), ROUND(v_pop, 6), ROUND(dv_pop, 6), ROUND(dv_samp, 6), mean, n
--let $q2 = SELECT STDDEV_SAMP(i + part) AS s, VAR_SAMP(d * 2) AS v FROM m
--let $c2 = ROUND(s, 8), ROUND(v, 6)
--let $q3 = SELECT grp, part, STDDEV_SAMP(f) AS s, MAX(i) AS hi FROM m GROUP BY grp, part
--let $c3 = grp, part, ROUND(s, 8), hi
--disable_query_log
eval CREATE MATERIALIZED VIEW sd1 ENGINE=$view_engine REFRESH SYNCHRONOUS AS $q1;
eval CREATE MATERIALIZED VIEW sd2 ENGINE=$view_engine REFRESH SYNCHRONOUS AS $q2;
eval CREATE MATERIALIZED VIEW sd3 ENGINE=$view_engine REFRESH SYNCHRONOUS AS $q3;
--enable_query_log
--echo # the values of exact numbers come from the count, the sum and the sum of
--echo # squares; the ones of DOUBLE values are stored and computed again
SELECT table_name, column_name, generation_expression FROM information_schema.columns
  WHERE table_schema = 'test' AND table_name IN ('sd1', 'sd2', 'sd3') AND column_name IN ('s_samp', 'dv_pop', 'v', 's')
  ORDER BY table_name, ordinal_position;

--let $sd_check = suite/warp/include/mview_sync_stddev_check.inc
--source $sd_check
--echo # values change, become NULL and are NULL no more
UPDATE m SET i = i + 7 WHERE id MOD 5 = 0;
--source $sd_check
UPDATE m SET i = NULL, d = d * 3 WHERE grp = 2;
--source $sd_check
UPDATE m SET i = id WHERE grp = 2 AND part = 1;
--source $sd_check
--echo # groups of one row and of no rows: the deviation of a sample is NULL
DELETE FROM m WHERE grp = 4 AND id > 4;
--source $sd_check
DELETE FROM m WHERE grp = 4;
--source $sd_check
DELETE FROM m WHERE grp = 5 AND id <> 5;
INSERT INTO m VALUES (1000, 20, 0, 5, 5.50, 5.5), (1001, 21, 0, NULL, NULL, NULL);
--source $sd_check
INSERT INTO m VALUES (1002, 20, 1, 9, 9.25, 1.5), (1003, 21, 1, 3, 2.00, 2.5);
--source $sd_check
--echo # rows move to other groups, many rows change, all rows go
UPDATE m SET grp = grp + 1 WHERE id MOD 3 = 0;
--source $sd_check
UPDATE m SET i = (i * 3 + id) MOD 60, d = d + id / 100, f = f * 1.5;
--source $sd_check
DELETE FROM m;
--source $sd_check
INSERT INTO m VALUES (1, 1, 1, 10, 1.25, 0.5), (2, 1, 1, 20, 2.50, 1.5), (3, 1, 2, 60, 9.75, 4.5);
--source $sd_check
--echo # no view was refreshed completely
--disable_query_log
eval SELECT VARIABLE_VALUE - $sd_refreshes AS full_refreshes FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Warp_mview_full_refreshes';
--enable_query_log
DROP MATERIALIZED VIEW sd1, sd2, sd3;
DROP TABLE m;
