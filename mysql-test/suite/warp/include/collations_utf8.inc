--echo #
--echo # Every collation of utf8mb3 and utf8mb4, the case insensitive ones
--echo # included: the same statements on a WARP and on an InnoDB table have to
--echo # give the same result
--echo #
SET NAMES utf8mb4;
call mtr.add_suppression("MY-015655");
SET SESSION warp_parallel_join_min_rows = 0;
CREATE TABLE pool (k INT PRIMARY KEY, s VARCHAR(40), bmp INT) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin;
INSERT INTO pool VALUES
 (1,'',1),(2,' ',1),(3,'a',1),(4,'A',1),(5,'a ',1),(6,'A  ',1),(7,'á',1),(8,'Á',1),(9,_utf8mb4 x'61CC81',1),
 (10,'b',1),(11,'B',1),(12,'ß',1),(13,'ss',1),(14,'SS',1),(15,'æ',1),(16,'ae',1),(17,'AE',1),(18,'i',1),(19,'I',1),
 (20,'ı',1),(21,'İ',1),(22,'ch',1),(23,'CH',1),(24,'cz',1),(25,'d',1),(26,'か',1),(27,'カ',1),(28,'が',1),
 (29,_utf8mb4 x'E2808B',1),(30,_utf8mb4 x'61E2808B',1),(31,_utf8mb4 x'6120E2808B',1),(32,_utf8mb4 x'6109',1),
 (33,'abcdefghijklmnopqrstuvwxyz1',1),(34,'ABCDEFGHIJKLMNOPQRSTUVWXYZ1',1),(35,'abcdefghijklmnopqrstuvwxyz2',1),
 (36,'中',1),(37,'中文',1),(38,'ö',1),(39,'oe',1),(40,'o',1),(41,'z',1),(42,'Å',1),(43,'aa',1),(44,'ñ',1),(45,'n',1),
 (46,'ll',1),(47,'l',1),(48,'ł',1),(49,'я',1),(50,'Я',1),(51,'ё',1),(52,'е',1),(53,'😀',0),(54,'😁',0),(55,'a😀',0),
 (56,'it''s',1),(57,'a\\b',1),(58,'A%',1);
CREATE TABLE conds (n INT AUTO_INCREMENT PRIMARY KEY, c VARCHAR(200)) ENGINE=InnoDB;
INSERT INTO conds (c) VALUES
 ('s = #1'),('s <> #1'),('s < #1'),('s <= #1'),('s > #1'),('s >= #1'),('s <=> #1'),('c = #1'),('c > #1'),
 ('s BETWEEN #1 AND #2'),('s NOT BETWEEN #1 AND #2'),('s IN (#1, #2, #3)'),('s NOT IN (#1, #2)'),
 ('s LIKE #1'),('s LIKE CONCAT(#1, ''%'')'),('s = #1 OR c = #2'),('s = c'),('s < c'),('n = #1'),('n >= #2'),('n IS NULL OR n < #3');

DELIMITER |;
CREATE PROCEDURE run(IN q TEXT)
BEGIN
  SET @run = q; PREPARE st FROM @run; EXECUTE st; DEALLOCATE PREPARE st;
END|
CREATE PROCEDURE same(IN coll VARCHAR(64), IN what TEXT, IN q TEXT)
BEGIN
  /* q reads the table @t and sets @r */
  CALL run(REPLACE(q, '@t', 'w')); SET @w = @r;
  CALL run(REPLACE(q, '@t', 'i')); SET @i = @r;
  SET @checked = @checked + 1;
  IF NOT (@w <=> @i) THEN
    SET @wrong = @wrong + 1;
    IF @wrong <= 20 THEN SELECT coll, what, LEFT(@w, 200) AS warp, LEFT(@i, 200) AS innodb; END IF;
  END IF;
END|
CREATE PROCEDURE check_collation(IN coll VARCHAR(64), IN nr INT)
BEGIN
  DECLARE done INT DEFAULT 0;
  DECLARE v_n INT; DECLARE v_c TEXT; DECLARE v_max INT;
  DECLARE cur CURSOR FOR SELECT n, c FROM conds;
  DECLARE CONTINUE HANDLER FOR NOT FOUND SET done = 1;
  SET @cs = SUBSTRING_INDEX(coll, '_', 1);
  DROP TABLE IF EXISTS w, i, p, wd, id, wu, iu;
  CALL run(CONCAT('CREATE TABLE w (id INT, s VARCHAR(40), c CHAR(30), n VARCHAR(40) NULL, g INT, KEY(s)) ENGINE=WARP CHARACTER SET ', @cs, ' COLLATE ', coll));
  CALL run(CONCAT('CREATE TABLE i (id INT, s VARCHAR(40), c CHAR(30), n VARCHAR(40) NULL, g INT) ENGINE=InnoDB CHARACTER SET ', @cs, ' COLLATE ', coll));
  CALL run(CONCAT('CREATE TABLE p (k INT, s VARCHAR(40)) ENGINE=InnoDB CHARACTER SET ', @cs, ' COLLATE ', coll));
  CALL run(CONCAT('INSERT INTO p SELECT k, s FROM pool', IF(@cs = 'utf8mb4', '', ' WHERE bmp')));
  SET @cond = IF(@cs = 'utf8mb4', '', ' WHERE p.bmp AND q.bmp');
  CALL run(CONCAT('INSERT INTO i SELECT p.k * 100 + q.k, p.s, q.s, IF((p.k + q.k) % 7 = 0, NULL, p.s), q.k FROM pool p JOIN pool q ON q.k IN (1 + p.k * 3 % 58, 1 + p.k * 5 % 58, p.k)', @cond));
  INSERT INTO w SELECT * FROM i;
  /* the small tables of the joins */
  CREATE TABLE wd ENGINE=WARP SELECT DISTINCT g FROM w;
  CREATE TABLE id ENGINE=InnoDB SELECT g FROM wd;

  OPEN cur;
  conditions: LOOP
    FETCH cur INTO v_n, v_c;
    IF done THEN LEAVE conditions; END IF;
    SET @a = 1 + (nr * 7 + v_n * 5) % IF(@cs = 'utf8mb4', 58, 52);
    SET @k = 0;
    WHILE @k < 3 DO
      SET @q1 = (SELECT QUOTE(s) FROM pool WHERE k = @a);
      SET @q2 = (SELECT QUOTE(s) FROM pool WHERE k = 1 + (@a * 11) % 52);
      SET @q3 = (SELECT QUOTE(s) FROM pool WHERE k = 1 + (@a * 23) % 52);
      SET @where = REPLACE(REPLACE(REPLACE(v_c, '#1', @q1), '#2', @q2), '#3', @q3);
      CALL same(coll, @where, CONCAT('SELECT CONCAT(COUNT(*), '':'', IFNULL(SUM(id), 0)) INTO @r FROM @t WHERE ', @where));
      SET @a = 1 + (@a + 17) % IF(@cs = 'utf8mb4', 58, 52);
      SET @k = @k + 1;
    END WHILE;
  END LOOP;
  CLOSE cur;

  /* without the string 31 here and in the joins: the hash and the comparison functions of the
     server disagree about it in the PAD SPACE collations of UCA, and the
     results of an InnoDB table depend on the plan */
  SET @k = 0;
  WHILE @k < 2 DO
    SET SESSION warp_parallel_aggregation = @k;
    CALL same(coll, 'group by', 'SELECT GROUP_CONCAT(x ORDER BY x) INTO @r FROM (SELECT CONCAT(COUNT(*), ":", SUM(id)) COLLATE utf8mb4_bin AS x FROM @t WHERE id DIV 100 <> 31 GROUP BY s) a');
    CALL same(coll, 'group by, join', 'SELECT GROUP_CONCAT(x ORDER BY x) INTO @r FROM (SELECT CONCAT(COUNT(*), ":", SUM(id)) COLLATE utf8mb4_bin AS x FROM @t JOIN @td USING (g) WHERE id DIV 100 <> 31 GROUP BY s) a');
    CALL same(coll, 'count distinct, join', 'SELECT CONCAT(COUNT(DISTINCT s), ":", COUNT(DISTINCT c), ":", COUNT(DISTINCT n)) INTO @r FROM @t JOIN @td USING (g)');
    CALL same(coll, 'min and max, join', 'SELECT CONCAT((SELECT COUNT(*) FROM i WHERE s = lo), ":", (SELECT COUNT(*) FROM i WHERE s = hi)) INTO @r FROM (SELECT MIN(s) lo, MAX(s) hi FROM @t JOIN @td USING (g)) a');
    SET @k = @k + 1;
  END WHILE;
  CALL same(coll, 'join of strings', 'SELECT CONCAT(COUNT(*), ":", SUM(a.id), ":", SUM(b.id)) INTO @r FROM @t a JOIN @t b ON a.s = b.c WHERE a.id DIV 100 <> 31 AND b.id % 100 <> 31');
  CALL same(coll, 'semi join', 'SELECT CONCAT(COUNT(*), ":", SUM(id)) INTO @r FROM @t a WHERE a.id DIV 100 <> 31 AND a.s IN (SELECT c FROM @t b WHERE b.g < 20)');
  CALL same(coll, 'window order', 'SELECT CONCAT(COUNT(*), ":", SUM(r * id)) INTO @r FROM (SELECT id, RANK() OVER (ORDER BY s, c) r FROM @t) a');
  CALL same(coll, 'index', 'SELECT /*+ JOIN_ORDER(p, a) INDEX(a s) */ CONCAT(COUNT(*), ":", SUM(a.id)) INTO @r FROM p JOIN @t a ON a.s = p.s WHERE p.k <> 31 AND a.id DIV 100 <> 31');

  /* unique keys: the duplicates are found in the collation.  One row at a
     time, in the same order */
  CALL run(CONCAT('CREATE TABLE wu (s VARCHAR(40) NOT NULL PRIMARY KEY, k INT) ENGINE=WARP CHARACTER SET ', @cs, ' COLLATE ', coll));
  CALL run(CONCAT('CREATE TABLE iu (s VARCHAR(40) NOT NULL PRIMARY KEY, k INT) ENGINE=InnoDB CHARACTER SET ', @cs, ' COLLATE ', coll));
  CALL run(CONCAT('INSERT IGNORE INTO wu SELECT s, k FROM pool', IF(@cs = 'utf8mb4', '', ' WHERE bmp'), ' ORDER BY k'));
  CALL run(CONCAT('INSERT IGNORE INTO iu SELECT s, k FROM pool', IF(@cs = 'utf8mb4', '', ' WHERE bmp'), ' ORDER BY k'));
  CALL same(coll, 'unique key', 'SELECT GROUP_CONCAT(k ORDER BY k) INTO @r FROM @tu');

  /* changes found by a string */
  UPDATE w SET g = -1 WHERE s = 'A'; UPDATE i SET g = -1 WHERE s = 'A';
  UPDATE w SET s = 'SS' WHERE s = 'b'; UPDATE i SET s = 'SS' WHERE s = 'b';
  DELETE FROM w WHERE s IN ('I', 'n'); DELETE FROM i WHERE s IN ('I', 'n');
  CALL same(coll, 'changes', 'SELECT CONCAT(COUNT(*), ":", SUM(id), ":", SUM(g), ":", SUM(CRC32(s))) INTO @r FROM @t');
END|
CREATE PROCEDURE check_all()
BEGIN
  DECLARE done INT DEFAULT 0; DECLARE v_coll VARCHAR(64); DECLARE v_nr INT DEFAULT 0;
  DECLARE cur CURSOR FOR SELECT collation_name FROM information_schema.collations
    WHERE character_set_name IN ('utf8mb3', 'utf8mb4') AND id % 4 = @part ORDER BY id;
  DECLARE CONTINUE HANDLER FOR NOT FOUND SET done = 1;
  OPEN cur;
  l: LOOP
    FETCH cur INTO v_coll;
    IF done THEN LEAVE l; END IF;
    SET v_nr = v_nr + 1;
    CALL check_collation(v_coll, v_nr);
  END LOOP;
  CLOSE cur;
  SELECT v_nr AS collations, @checked AS checked, @wrong AS wrong;
END|
DELIMITER ;|
SET SESSION group_concat_max_len = 1000000;
SET @checked = 0, @wrong = 0;
--disable_warnings
eval SET @part = $part;
CALL check_all();
--enable_warnings
DROP TABLE IF EXISTS w, i, p, wd, id, wu, iu;
DROP PROCEDURE check_all;
DROP PROCEDURE check_collation;
DROP PROCEDURE same;
DROP PROCEDURE run;
DROP TABLE pool, conds;
