# Joins and the aggregation above them, with the tables of the engine $engine.
# The results of WARP must be the ones of InnoDB.
eval SET default_storage_engine = $engine;
CREATE TABLE n (i INT NOT NULL);
SET cte_max_recursion_depth = 100000;
INSERT INTO n WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 3000) SELECT i FROM s;

--echo # a table that is read by index lookups, and a derived table joined to it
CREATE TABLE t1 (id INT PRIMARY KEY, k INT, a INT, KEY (k));
CREATE TABLE t2 (id INT PRIMARY KEY, k INT, g INT);
INSERT INTO t1 SELECT i, i % 60, i % 60 FROM n;
INSERT INTO t2 SELECT i, i % 60, i % 10 FROM n WHERE i <= 300;
--disable_result_log
ANALYZE TABLE t1, t2;
--enable_result_log
SELECT COUNT(*), SUM(d.c) FROM t2 JOIN t1 ON t1.k = t2.k
  JOIN (SELECT k, COUNT(*) c FROM t1 GROUP BY k) d ON d.k = t1.a WHERE t2.g = 2;
DROP TABLE t1, t2;

--echo # a CTE that is read twice
CREATE TABLE f (k INT NOT NULL, v INT);
CREATE TABLE d (id INT NOT NULL, o INT NOT NULL);
INSERT INTO d VALUES (1, 3), (2, 4);
INSERT INTO f SELECT i % 30, 1 FROM n WHERE i <= 900;
--sorted_result
WITH c AS (SELECT k, SUM(v) s FROM f GROUP BY k)
  SELECT d.id, c1.s, (SELECT COUNT(*) FROM c) cnt FROM d JOIN c c1 ON c1.k = d.id;
--sorted_result
WITH c AS (SELECT k, SUM(v) s FROM f GROUP BY k)
  SELECT d.id, c1.s, c2.s FROM d JOIN c c1 ON c1.k = d.id JOIN c c2 ON c2.k = d.o;
DROP TABLE f, d;

--echo # LEFT JOIN, groups of a NOT NULL column of the inner table
CREATE TABLE t1 (a INT);
CREATE TABLE t2 (id INT NOT NULL, x INT NOT NULL);
INSERT INTO t1 VALUES (1), (1), (2), (7), (8), (9), (NULL);
INSERT INTO t2 VALUES (1, 10), (2, 20);
--sorted_result
SELECT t2.x, COUNT(*), COUNT(t2.x) FROM t1 LEFT JOIN t2 ON t1.a = t2.id GROUP BY t2.x;
DROP TABLE t1, t2;

--echo # an inner join with a derived table
CREATE TABLE t1 (id INT NOT NULL, k INT NOT NULL);
CREATE TABLE t2 (id INT NOT NULL, b INT NOT NULL, s INT NOT NULL);
CREATE TABLE t3 (id INT PRIMARY KEY, s INT);
INSERT INTO t1 SELECT i, i % 60 FROM n WHERE i <= 900;
INSERT INTO t2 SELECT id, id % 40, id % 20 FROM t1 WHERE id <= 300;
INSERT INTO t3 VALUES (6, -5), (19, -1), (30, 29), (40, 5);
--sorted_result
SELECT d.dk, COUNT(*) FROM t1 JOIN t2 ON t1.k = t2.b
  JOIN (SELECT s dk, COUNT(*) c FROM t3 WHERE t3.id IN (6, 30, 19) GROUP BY s) d ON t2.s = d.c GROUP BY d.dk;
DROP TABLE t1, t2, t3;

--echo # a table of the join that a subquery reads too
CREATE TABLE t1 (id INT NOT NULL, su INT);
CREATE TABLE t3 (id INT PRIMARY KEY, su INT, g INT);
INSERT INTO t1 SELECT i, i % 30 FROM n WHERE i <= 900;
INSERT INTO t3 SELECT id, id % 30, id % 7 FROM t1 WHERE id <= 40;
SELECT COUNT(*) FROM t1 r0 JOIN t3 r1 ON r0.id = r1.id
  WHERE r1.g = 3 AND r0.su IN (SELECT s.su FROM t3 s WHERE s.g <> 1 GROUP BY s.su);
DROP TABLE t1, t3;

--echo # expressions above a join
CREATE TABLE t1 (k INT NOT NULL, dt DATE, d DECIMAL(10,3), x DECIMAL(15,0), y DECIMAL(15,0));
CREATE TABLE t2 (k INT NOT NULL, f DOUBLE);
INSERT INTO t1 VALUES (1, '2020-02-01', 0.007, 4294967296, 4294967296), (1, '2020-02-02', 1, 0, 0);
INSERT INTO t2 VALUES (1, 0.007);
SELECT COUNT(NULL), COUNT(1 + NULL) FROM t1 JOIN t2 USING (k);
SELECT SUM(dt), AVG(dt) FROM t1 JOIN t2 USING (k);
SELECT MIN(dt), MAX(dt) FROM t1 JOIN t2 USING (k);
SELECT SUM(dt + 1.5) FROM t1 JOIN t2 USING (k);
SELECT SUM(CASE WHEN dt IN (20200201, 20200301) THEN 1 ELSE 0 END) FROM t1 JOIN t2 USING (k);
SELECT SUM(CASE WHEN d = f THEN 1 ELSE 0 END) FROM t1 JOIN t2 USING (k);
--sorted_result
SELECT x * y, COUNT(*) FROM t1 JOIN t2 USING (k) GROUP BY x * y;
DROP TABLE t1, t2;

--echo # decimals of more than 38 digits above a join
CREATE TABLE t1 (k INT NOT NULL, x DECIMAL(20,0), y DECIMAL(30,10));
CREATE TABLE t2 (k INT NOT NULL, z DECIMAL(20,0));
INSERT INTO t1 VALUES (1, 99999999999999999999, 99999999999999999999.9999999999), (2, -5, 0.5), (1, 7, -1.25);
INSERT INTO t2 VALUES (1, 99999999999999999999), (2, 3), (1, -99999999999999999998);
SELECT SUM(x * z), MIN(x * z), MAX(x * z), AVG(x * z) FROM t1 JOIN t2 USING (k);
SELECT k, SUM(y * z), MIN(y * z), MAX(y * z) FROM t1 JOIN t2 USING (k) GROUP BY k ORDER BY k;
DROP TABLE t1, t2;

--echo # unsigned arithmetic
CREATE TABLE f (k INT NOT NULL, u INT UNSIGNED NOT NULL, v INT UNSIGNED NOT NULL);
CREATE TABLE d (k INT NOT NULL, g INT NOT NULL);
INSERT INTO d VALUES (1, 1), (2, 2);
INSERT INTO f VALUES (1, 1, 2), (1, 10, 2), (2, 4294967295, 1), (2, 1, 1);
--replace_regex /in '.*'/in 'expression'/
--error ER_DATA_OUT_OF_RANGE
SELECT g, SUM(u - v) FROM f JOIN d USING (k) GROUP BY g;
SELECT SUM(u * u) FROM f JOIN d USING (k);
DROP TABLE f, d, n;
SET default_storage_engine = DEFAULT;
