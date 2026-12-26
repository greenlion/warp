# Queries that a random query generator found.  $engine: the results of WARP
# must be the ones of InnoDB.
eval SET default_storage_engine = $engine;

--echo # a virtual column, and a condition on the column that it is computed from
CREATE TABLE t (id INT NOT NULL, i1 INT, g1 INT GENERATED ALWAYS AS (id % 7) VIRTUAL, s1 INT GENERATED ALWAYS AS (id % 7) STORED);
CREATE TABLE d (k INT PRIMARY KEY, c INT, v INT GENERATED ALWAYS AS (c * 2) VIRTUAL);
INSERT INTO t (id, i1) VALUES (0, 0), (1, 1), (2, 2), (9, 9), (3, 3);
INSERT INTO d (k, c) VALUES (0, 5), (1, 6), (2, 5), (3, 7), (9, 7);
SELECT g1, SUM(i1) FROM t WHERE id > 0 GROUP BY g1 ORDER BY g1;
SELECT g1, SUM(i1) FROM t GROUP BY g1 ORDER BY g1;
SELECT s1, SUM(i1) FROM t WHERE id > 0 GROUP BY s1 ORDER BY s1;
SELECT MAX(g1), COUNT(DISTINCT g1), SUM(g1) FROM t WHERE id > 0;
--sorted_result
SELECT DISTINCT g1 FROM t WHERE id > 0;
SELECT g1 + 1 AS e, COUNT(*) FROM t WHERE id > 0 GROUP BY e ORDER BY e;
SELECT g1, SUM(d.c) FROM t JOIN d ON t.i1 = d.k WHERE t.id > 0 GROUP BY g1 ORDER BY g1;
SELECT d.v, SUM(t.i1) FROM t JOIN d ON t.i1 = d.k WHERE d.c > 5 GROUP BY d.v ORDER BY d.v;
SELECT d.v, g1, COUNT(*) FROM t JOIN d ON t.i1 = d.k WHERE d.c > 4 AND t.id > 0 GROUP BY d.v, g1 ORDER BY d.v, g1;
SELECT t.id, g1, d.v FROM t JOIN d ON t.i1 = d.k WHERE d.c > 4 AND t.id > 0 ORDER BY t.id;
SELECT g1, COUNT(*) FROM t WHERE g1 = 2 AND id > 0 GROUP BY g1;
DROP TABLE t, d;

--echo # zero and very early dates in IN and BETWEEN
SET sql_mode = '';
CREATE TABLE t (pk INT NOT NULL, i1 INT, dt DATE, dn DATETIME, tm TIME, ts TIMESTAMP NULL);
CREATE TABLE u (pk INT, i1 INT);
INSERT INTO t VALUES (1, 1, '0001-01-01', '0001-01-01', '00:00:00', '1970-01-02'), (2, 2, '1969-12-31', '1969-12-31', '-10:00:00', '2001-01-01'), (5, 5, '9999-12-31', '9999-12-31', '100:00:00', '2030-01-01'), (6, 2, 0, 0, NULL, 0);
INSERT INTO u VALUES (1, 1), (2, 2), (5, 5);
--let $n= 2
while ($n)
{
  --sorted_result
  SELECT t.pk FROM t, u WHERE t.i1 = u.i1 AND t.dt IN ('0001-01-01', '9999-12-31');
  --sorted_result
  SELECT t.pk FROM t, u WHERE t.i1 = u.i1 AND t.dt IN ('9999-12-31', '0001-01-01', '1969-12-31');
  --sorted_result
  SELECT t.pk FROM t, u WHERE t.i1 = u.i1 AND t.dt NOT IN ('9999-12-31', '0000-00-00');
  --sorted_result
  SELECT t.pk FROM t, u WHERE t.i1 = u.i1 AND t.dt BETWEEN '0000-00-00' AND '2020-01-01';
  --sorted_result
  SELECT t.pk FROM t, u WHERE t.i1 = u.i1 AND t.dn BETWEEN '0000-00-00 00:00:00' AND '2020-01-01';
  --sorted_result
  SELECT t.pk FROM t, u WHERE t.i1 = u.i1 AND t.dn NOT BETWEEN '0000-00-00 00:00:00' AND '2020-01-01';
  --sorted_result
  SELECT t.pk FROM t, u WHERE t.i1 = u.i1 AND t.tm IN ('00:00:00', '100:00:00');
  --sorted_result
  SELECT t.pk FROM t, u WHERE t.i1 = u.i1 AND t.tm BETWEEN '-20:00:00' AND '00:00:00';
  --sorted_result
  SELECT t.pk FROM t, u WHERE t.i1 = u.i1 AND t.ts IN (0, '2030-01-01');
  SELECT SUM(t.pk) FROM t, u WHERE t.i1 = u.i1 AND t.dt IN ('0001-01-01', '9999-12-31');
  SELECT i1, SUM(pk) FROM t WHERE dt IN ('0001-01-01', '9999-12-31') GROUP BY i1 ORDER BY i1;
  SELECT i1, SUM(pk) FROM t WHERE dn BETWEEN 0 AND '2020-01-01' GROUP BY i1 ORDER BY i1;
  --echo # a condition that is true for all rows
  SELECT i1, SUM(pk) FROM t WHERE pk IS NOT NULL GROUP BY i1 ORDER BY i1;
  SELECT SUM(t.pk) FROM t, u WHERE t.i1 = u.i1 AND t.pk IS NOT NULL;
  if ($n == 2)
  {
    --echo # again, prepared
    PREPARE s FROM 'SELECT SUM(t.pk) FROM t, u WHERE t.i1 = u.i1 AND t.dt IN (?, ?)';
    SET @a = '0001-01-01', @b = '9999-12-31';
    EXECUTE s USING @a, @b;
    EXECUTE s USING @b, @b;
    EXECUTE s USING @a, @b;
    DEALLOCATE PREPARE s;
    --echo # and after an update
    UPDATE t SET dt = '1000-01-01' WHERE dt = '9999-12-31';
  }
  --dec $n
}
DROP TABLE t, u;

--echo # an invalid string and an expression that is not constant
CREATE TABLE t (i INT, d DATETIME(3), n DATETIME NOT NULL, ts TIMESTAMP(6) NULL);
INSERT INTO t VALUES (1, 0, '2010-01-01', 0), (2, '2020-01-01', '2010-01-01', '2020-01-01');
--disable_warnings
SELECT i FROM t WHERE d IN (CONCAT('4', '8'), TIMEDIFF(n, '2027-09-07'));
SELECT i FROM t WHERE ts IN (CONCAT('4', '8'), FROM_DAYS(n));
SELECT i FROM t WHERE d BETWEEN '2020-01-01' AND n + INTERVAL 20 YEAR;
--enable_warnings
DROP TABLE t;
SET sql_mode = DEFAULT;

--echo # an antijoin that scans its inner table again after a scan that ended early
CREATE TABLE x3 (pk INT PRIMARY KEY, ti TINYINT);
CREATE TABLE x2 (pk INT PRIMARY KEY, i1 INT);
INSERT INTO x3 VALUES (1,-128),(2,1),(4,-1),(6,0),(7,127),(8,1),(9,127),(10,3),(11,2),(12,3),(13,2),(15,1),(16,1),(17,5),(19,-1),(20,127),(21,0),(22,NULL),(23,NULL),(24,1),(26,NULL),(27,0),(28,NULL),(29,NULL),(30,3),(32,-1),(33,127),(34,1),(35,3),(37,-128),(38,-128),(39,127),(40,5),(41,NULL),(42,NULL),(43,127),(45,0),(46,-1),(48,5),(49,-1),(50,NULL),(51,2),(52,-128),(53,-1),(54,0),(55,-128),(56,NULL),(59,-1),(60,-1),(5,-1),(18,NULL),(31,3),(44,5),(57,5);
INSERT INTO x2 VALUES (1,3),(2,10),(4,-2),(6,8),(7,8),(8,17),(9,-2),(10,20),(11,15),(12,5),(13,19),(14,1),(15,12),(16,6),(17,6),(19,14),(21,10),(22,11),(23,-2),(24,14),(25,4),(5,1),(18,NULL);
SET optimizer_switch = 'block_nested_loop=off';
SELECT COUNT(*) FROM x3 a LEFT JOIN x2 b ON a.ti = b.i1 WHERE b.pk IS NULL;
SET optimizer_switch = DEFAULT;
DROP TABLE x3, x2;

--echo # LooseScan: the rows of an index in the order of its key
CREATE TABLE t (pk INT PRIMARY KEY, i INT NOT NULL, x INT, KEY (i));
INSERT INTO t VALUES (1,5,1),(2,7,1),(3,5,1),(4,7,1),(5,5,1),(6,9,1),(7,7,1),(8,9,1);
CREATE TABLE s (pk INT PRIMARY KEY, a INT, b INT, d INT, v VARCHAR(20) COLLATE utf8mb4_bin, tx TEXT, KEY (a, b), KEY (v), KEY dd (d));
INSERT INTO s SELECT pk + 10 * i, pk % 2, NULLIF(i, 7), (pk * 5) % 4, CONCAT('v', (pk * 3) % 5), REPEAT(pk, 50) FROM t;
CREATE TABLE p (pk INT NOT NULL, i INT NOT NULL, tx TEXT, KEY (i)) PARTITION BY HASH (pk) PARTITIONS 3;
INSERT INTO p SELECT pk, i, REPEAT(i, 20) FROM t;
SET optimizer_switch = 'materialization=off,firstmatch=off,duplicateweedout=off,loosescan=on';
SELECT COUNT(*) FROM t a WHERE EXISTS (SELECT 1 FROM t b FORCE INDEX (i) WHERE a.i = b.i AND b.x = 1) AND a.i > 1;
SELECT COUNT(*) FROM t a WHERE a.i IN (SELECT b.i FROM t b FORCE INDEX (i) WHERE b.x = 1) AND a.i > 1;
SELECT COUNT(*) FROM t a WHERE a.i IN (SELECT b.i FROM t b FORCE INDEX (i));
SELECT COUNT(*) FROM t a WHERE a.i IN (SELECT b.i FROM t b FORCE INDEX (i) WHERE b.i IN (5, 9) AND b.x = 1);
--sorted_result
SELECT a.pk FROM t a WHERE a.i IN (SELECT s.b FROM s FORCE INDEX (a) WHERE s.a = 1 AND s.tx <> '');
--sorted_result
SELECT a.pk FROM s a WHERE a.v IN (SELECT s.v FROM s FORCE INDEX (v) WHERE s.v > 'v0' AND s.tx LIKE '%1%');
--sorted_result
SELECT a.pk FROM s a WHERE a.d IN (SELECT s.d FROM s FORCE INDEX (dd) WHERE s.d < 3 AND s.tx <> "") AND a.d < 3;
--sorted_result
SELECT a.pk FROM t a WHERE a.i IN (SELECT p.i FROM p FORCE INDEX (i) WHERE p.i > 1 AND p.tx <> '') AND a.i > 1;
--sorted_result
SELECT a.pk, c.pk FROM t a, t c WHERE a.i IN (SELECT b.i FROM t b FORCE INDEX (i) WHERE b.i > 5 AND b.x = 1) AND a.pk = c.i;
SET optimizer_switch = DEFAULT;
SELECT COUNT(*) FROM t a WHERE a.i IN (SELECT b.i FROM t b WHERE b.x = 1) AND a.i > 1;
SELECT COUNT(*) FROM t a WHERE a.i IN (SELECT p.i FROM p WHERE p.i > 1 AND p.tx <> '') AND a.i > 1;
SELECT MIN(i), MAX(i) FROM p WHERE i > 5;
SELECT DISTINCT i FROM t WHERE i > 5 ORDER BY i;
SELECT i, COUNT(*) FROM p WHERE i > 1 GROUP BY i ORDER BY i DESC;
DROP TABLE t, s, p;
