# Statements that find their rows with two indexes (index merge), and that read
# an index in its order.  The results of WARP must be the ones of InnoDB.
eval SET default_storage_engine = $engine;
SET cte_max_recursion_depth = 100000;

--echo # the other conditions of the WHERE clause
CREATE TABLE t (pk INT PRIMARY KEY, i1 INT, i2 INT NOT NULL, v INT, KEY (i1), KEY (i2));
INSERT INTO t WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM s WHERE n < 300) SELECT n, n % 50, n % 60, n % 4 FROM s;
--sorted_result
SELECT /*+ INDEX_MERGE(t i1, i2) */ pk FROM t WHERE (i1 = 1 OR i2 = 3) AND v < 2;
--sorted_result
SELECT /*+ INDEX_MERGE(t i1, i2) */ pk FROM t WHERE (i1 = 1 OR i2 = 3) AND pk < 4;
SELECT COUNT(*) FROM t FORCE INDEX (i1, i2) WHERE (i1 = 1 OR i2 = 3) AND v < 2;
SELECT /*+ INDEX_MERGE(t i1, i2) */ COUNT(*), SUM(v) FROM t WHERE i1 = 3 AND i2 = 3 AND v = 3;
SELECT COUNT(*) FROM t a FORCE INDEX (i1, i2) JOIN t b ON a.v = b.pk WHERE (a.i1 = 1 OR a.i2 = 3) AND a.v > 1;
SELECT COUNT(*), COUNT(a.pk) FROM t b LEFT JOIN t a FORCE INDEX (i1, i2) ON (a.i1 = 1 OR a.i2 = 3) AND a.v = 3 WHERE b.pk < 4;
--enable_info
UPDATE t FORCE INDEX (i1, i2) SET v = v + 10 WHERE (i1 = 1 OR i2 = 3) AND v < 2;
SELECT SUM(v) FROM t;
DELETE /*+ INDEX_MERGE(t i1, i2) */ FROM t WHERE (i1 = 1 OR i2 = 3) AND v = 10;
DELETE a FROM t a FORCE INDEX (i1, i2), t b WHERE (a.i1 = 1 OR a.i2 = 3) AND a.v = 3 AND b.pk = 1;
UPDATE t a FORCE INDEX (i1, i2), t b SET a.v = 50 WHERE (a.i1 = 1 OR a.i2 = 3) AND a.v = 11 AND b.pk = 2;
--disable_info
SELECT COUNT(*), SUM(v) FROM t;
DROP TABLE t;

--echo # rows that are not in the order of their row ids
CREATE TABLE t (pk INT PRIMARY KEY, i1 INT, i2 INT NOT NULL, v INT, KEY (i1), KEY (i2));
INSERT INTO t WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM s WHERE n < 3000) SELECT n, n % 5, n % 7, 0 FROM s;
UPDATE t SET v = v + 1 WHERE i2 = 3;
UPDATE t SET v = v + 1 WHERE i1 = 4;
UPDATE t SET v = v + 1 WHERE i2 = 6;
UPDATE t SET v = v + 1 WHERE i1 = 1;
--let $n= 2
while ($n)
{
  SELECT /*+ INDEX_MERGE(t i1, i2) */ COUNT(*), COUNT(DISTINCT pk) FROM t WHERE i1 = 1 OR i2 = 3;
  SELECT /*+ INDEX_MERGE(t i1, i2) */ COUNT(*), COUNT(DISTINCT pk) FROM t WHERE i1 = 4 OR i2 = 6;
  SELECT /*+ INDEX_MERGE(t i1, i2) */ COUNT(*), COUNT(DISTINCT pk) FROM t WHERE i1 = 1 AND i2 = 3;
  SELECT /*+ INDEX_MERGE(t i1, i2) */ COUNT(*), COUNT(DISTINCT pk) FROM t WHERE i1 < 1 OR i2 > 5;
  SELECT COUNT(*) FROM t FORCE INDEX (i1, i2) WHERE i1 = 1 OR i2 = 3;
  if ($n == 2)
  {
    --disable_result_log
    OPTIMIZE TABLE t;
    --enable_result_log
  }
  --dec $n
}
UPDATE /*+ INDEX_MERGE(t i1, i2) */ t SET v = v + 1 WHERE i1 = 1 OR i2 = 3;
UPDATE /*+ INDEX_MERGE(t i1, i2) */ t SET v = v + 1 WHERE i1 = 4 AND i2 = 6;
SELECT COUNT(*), SUM(v) FROM t;
DROP TABLE t;

--echo # with partitions
CREATE TABLE t (pk INT NOT NULL, i1 INT, i2 INT NOT NULL, v INT, KEY (i1), KEY (i2)) PARTITION BY HASH (pk) PARTITIONS 3;
INSERT INTO t WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM s WHERE n < 300) SELECT n, n % 9, n % 10, 0 FROM s;
UPDATE t SET v = v + 1 WHERE i2 = 3;
SELECT /*+ INDEX_MERGE(t i1, i2) */ COUNT(*), COUNT(DISTINCT pk) FROM t WHERE (i1 = 1 OR i2 = 3) AND v = 1;
SELECT /*+ INDEX_MERGE(t i1, i2) */ COUNT(*), COUNT(DISTINCT pk) FROM t WHERE i1 = 1 AND i2 = 3;
UPDATE t FORCE INDEX (i1, i2) SET v = 5 WHERE (i1 = 1 OR i2 = 3) AND v = 0;
SELECT COUNT(*), SUM(v) FROM t;
DROP TABLE t;

--echo # an index in its order, with values of all kinds
CREATE TABLE s (pk INT PRIMARY KEY, a INT, b VARCHAR(300) COLLATE utf8mb4_0900_ai_ci, c DATETIME, tx TEXT, j JSON, e DECIMAL(20,5), KEY (a, b, c));
INSERT INTO s WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 400)
  SELECT n, NULLIF(n % 5, 4), IF(n % 11 = 0, NULL, CONCAT(IF(n % 2, 'b', 'B'), REPEAT('x', (n * 7) % 20))), '2024-01-01' + INTERVAL (n * 13) % 40 DAY, IF(n % 13 = 0, NULL, REPEAT(n, n % 30)), JSON_OBJECT('n', n), n / 7 FROM r;
CREATE TABLE o (id INT PRIMARY KEY, a INT, b VARCHAR(300) COLLATE utf8mb4_0900_ai_ci);
INSERT INTO o SELECT pk, a, b FROM s WHERE pk < 60;
SET optimizer_switch = 'materialization=off,firstmatch=off,duplicateweedout=off,loosescan=on';
SELECT COUNT(*), SUM(id) FROM o WHERE a IN (SELECT a FROM s WHERE a < 3 AND tx <> '' AND e > 5) AND a < 3;
SELECT COUNT(*), SUM(id) FROM o WHERE b IN (SELECT b FROM s WHERE s.a = 2 AND JSON_EXTRACT(j, '$.n') > 20);
SELECT COUNT(*), SUM(id) FROM o WHERE (a, b) IN (SELECT a, b FROM s WHERE a > 0 AND CHAR_LENGTH(tx) > 10) AND a > 0;
SELECT COUNT(*), SUM(id) FROM o WHERE (a, b) IN (SELECT a, b FROM s WHERE a BETWEEN 1 AND 2 AND c > '2024-01-10') AND a BETWEEN 1 AND 2;
SET optimizer_switch = DEFAULT;
DROP TABLE s, o;
SET cte_max_recursion_depth = DEFAULT;
