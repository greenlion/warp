# WarpSQL changelog

## After WARP 2.0 beta 8

- **A row change no longer refreshes a `REFRESH SYNCHRONOUS` view completely.**
  This happened for `ON` conditions that accept missing rows (such as
  `d.k = COALESCE(c.k, 0)`), tables used five or more times, seven or more outer
  joins in a view with aggregation, and `JSON` columns, also with partial
  updates.
- **Every table of a materialized view must have a `PRIMARY KEY`.** A `UNIQUE`
  key is not enough. Existing views of tables without one are no longer
  maintained: add the key and create the view again.
- The hidden tables of views with `GROUP BY` in a common table expression or
  derived table have a `PRIMARY KEY` over the `GROUP BY` columns. Existing views
  of this kind have to be created again.
- **`REFRESH SYNCHRONOUS` is refused** for a view without aggregation if the
  `PRIMARY KEY` of a base table contains a `FLOAT`. Use `REFRESH MANUAL`.
  Existing views of this kind keep working, but their dumps must be changed to
  `REFRESH MANUAL` before they are restored.
- **Views kept wrong rows after an `UPDATE` that only changed a `JSON` value.**
- **A view could be refreshed again and again after one change.**
- **A query returned wrong rows or an error if its materialized view was replaced
  or dropped just after the query was rewritten.**
- Views from before this version have to be created again to get the first
  change, if they have such an `ON` condition or outer joins with aggregation.

## WARP 2.0 beta 8 (unreleased)

### New features

- **Parallel aggregation of any expression of the columns of one table**:
  `SUM(a = 'x')`, `SUM(CASE ...)`, `SUM(a / b)`, `MIN(UPPER(s))`,
  `MAX(d + INTERVAL i DAY)`, `COUNT(DISTINCT i % 5)`. Comparisons, `AND`, `OR`,
  `NOT`, `IN`, `BETWEEN`, `IS NULL`, `CASE`, `IF`, `COALESCE` and `+ - * / %`
  are evaluated by the worker threads; for any other built-in function MySQL
  evaluates the expression once for the distinct values of its columns.
  Subqueries, stored and loadable functions, functions that are not
  deterministic, and `MIN` and `MAX` of `TIMESTAMP`, `ENUM`, `SET` and `JSON`
  are left to MySQL, and so are some expressions above a join. A warning is
  given once for a value, not for every row. Three sums of `column = 'value'`
  over 28 million rows: 52 s to 2.5 s.
- **WARP returns free memory to the operating system**: the C library keeps the
  memory that the threads of WARP free. A background thread returns it when the
  memory outside of the FastBit cache has grown by more than a quarter of
  `warp_cache_size` (and more than 1 GB). A view of 364 million rows built with
  a cache of 20 GB leaves the server with 17 GB of private memory instead of
  30 GB. The 13 rewritten SSB queries with a warm cache took 64.5 s instead of
  63.4 s, which is within the variation between runs.
  Status variables: `Warp_memory_releases`, `Warp_memory_released_bytes` and
  `Warp_memory_release_microseconds`.
- **Skip indexes**: the metadata of a partition has the smallest and the
  largest value of its columns, and a scan does not read the partitions that
  can not have a row that the `WHERE` clause selects. Numbers, dates and times,
  `DECIMAL` and strings have a range; `ENUM`, `SET`, `JSON`, `TEXT` and `BLOB`
  do not, and neither does a partition whose smallest or largest string of the
  column is longer than 128 bytes. `IS NULL` skips the partitions without a
  NULL. Parallel aggregation, star aggregation and the parallel hash join use
  the ranges too.
- **Star aggregation and the parallel hash join also skip the partitions that
  have no key of a small table in the range of the join column**: a condition
  on a dimension (`d_year = 1993`) skips partitions of the fact table when it
  was loaded in the order of the join column. Star Schema Benchmark at scale
  factor 200, `lineorder` loaded in the order of `lo_orderdatekey`, 13 queries
  with a warm cache: 19.9 s to 12.7 s.
- The gain depends on the order of the rows: a column whose values are in the
  order of the load skips partitions, a column with random values does not. On
  a table of 2 million rows in partitions of 100,000 rows, the first query for
  one value of an ordered column, which builds the bitmap indexes, takes 50 ms
  instead of 530 ms, and the next ones about 2 ms instead of 4 ms. Loading
  rows takes about 3% longer.

- **Opening the partitions of a table is faster**: the time was quadratic in
  the number of partitions, and their metadata is now read by up to 8 threads.
  1362 partitions: 220 ms to 18 ms.
- **Join views are filled with less memory**: the sessions that fill a view
  share the rows of the tables that the first table is joined to, a string of
  these rows takes the space of its value and not of its column, and the
  generated `mv$row_id` is not locked and remembered for every row.
- **Star aggregation of many groups takes less memory**: the threads add their
  groups to one table instead of keeping a copy each, and the rows of the
  result are made when they are read. 5.6 million groups with 8 threads: less
  than 2 GB instead of more than 4 GB until the groups are ready.
- **Star aggregation groups by integer columns of the large table too**, not
  only by columns of the dimensions, if the columns have at most 1,048,576
  combinations of values according to the metadata of the partitions. A
  query such as `SELECT d_year, lo_discount, SUM(lo_extendedprice *
  lo_discount) ... GROUP BY d_year, lo_discount` was joined by the engine but
  aggregated by MySQL in one thread.
- **The background purge does not read partitions that have nothing to
  remove**: it read two columns of every partition each `warp_purge_interval`
  (60 seconds) and pushed the partitions out of the cache. It now reads a
  partition once after the server starts, and again only if its files changed
  or rows of it were deleted. A shutdown waits for one partition instead of
  the whole table.
- **All collations of utf8mb4 and utf8mb3**: string columns can have a case or
  accent insensitive collation, `utf8mb4_0900_ai_ci` (the default of the server)
  included. Conditions, joins, `GROUP BY`, `DISTINCT`, unique keys, foreign keys
  and skip indexes compare in it. The stored data does not change. The other
  character sets still need a binary or case sensitive collation.
  - `LIKE` is pushed down for `utf8mb4_bin` only; the server evaluates it for the
    other collations.
  - The columns of a new materialized view of WARP have the collation of the
    base table, instead of a binary one.
- **Faster scans of tables with many partitions**: releasing a partition looked
  at all files in the cache with the lock of the cache held, so the threads of
  a query on thousands of partitions waited for each other. It looks only at the
  files of the partition now.
- **`ENUM` columns in conditions and groups**: `<`, `<=`, `>`, `>=`, `BETWEEN`
  and `IN` of an `ENUM` column and strings are evaluated with the dictionary and
  the bitmaps of the column, as `=` was, and in every utf8 collation. A `GROUP
  BY` an `ENUM` column is aggregated in parallel. `ENUM` is the type for string
  columns with few values that queries filter on.
- **`ORDER BY` in materialized views**: `CREATE MATERIALIZED VIEW` and
  `REFRESH MATERIALIZED VIEW` sort the rows that they fill the view with, so
  that queries with a condition on the first columns skip partitions.
  - The maintenance sorts the rows of every batch that it inserts, but does not
    move the rows that are there: the order drifts until the next `REFRESH`.
  - A query of the view needs an `ORDER BY` of its own to get sorted rows.
  - If the first `ORDER BY` column is an integer column of the first table,
    `mview_populate_threads` sessions fill ranges of its values and sort
    each. Otherwise one session sorts all rows. `sort_buffer_size` applies.
- **Foreign keys**: `FOREIGN KEY` clauses of WARP tables were ignored without a
  warning. They are now stored and checked, with `ON DELETE` and `ON UPDATE`
  (`CASCADE`, `SET NULL`, `RESTRICT`), by the foreign key checks of the server.
  - The parent of a row is looked for in memory: loading 1.5 million rows into a
    table with 4 foreign keys takes 7.2 s instead of 4.5 s. Deleting a parent or
    changing its key scans the child table.
  - Both tables must be WARP tables, neither partitioned, and the columns must
    have the same type.
  - `ALTER TABLE ... ADD FOREIGN KEY` copies the table to check its rows. With
    `foreign_key_checks = OFF` it does not copy or check them. `DROP FOREIGN
    KEY` does not copy the table.
  - `ALTER TABLE` that only adds foreign keys with `foreign_key_checks = OFF`
    changes no row: the materialized views of the table are not refreshed.
  - The keys are not checked with `innodb_native_foreign_keys = ON`, and are
    ignored in new tables with `warp_atomic_ddl = OFF`.
- **Query rewrite uses the foreign keys of WARP tables**: a view that joins a
  large table to all its dimensions answers the queries that join some of them,
  or none, if the columns of the foreign keys are `NOT NULL` or the query does
  not want the rows with a `NULL`. `mview_rewrite_use_foreign_keys` turns it
  off. Turn it off if rows were written with `foreign_key_checks = OFF` and may
  have no parent: the results can be different.
- **`mysqldump` dumps materialized views** as `CREATE MATERIALIZED VIEW`, after
  all tables and all other views of all databases. It dumped them, and their
  internal tables, as ordinary tables that were not maintained after a restore.
  - The views are filled when they are created: their rows are not in the dump.
  - Until then an ordinary view has the name, so that views that read a
    materialized view can be created before it. The dump drops the materialized
    views of a database before it loads its tables.
  - `--ignore-views` and `--no-create-info` leave them out, and so does `--xml`.
    With `--tab` each view has a `.sql` file and no data file. Restore such a
    dump in this order: the `.sql` files of the tables, their `.txt` files with
    `mysqlimport`, the `.sql` files of the materialized views, those of the
    ordinary views. A `REFRESH MANUAL` view that is created before the rows are
    loaded is empty until it is refreshed.
- **`mysqlbinlog` supports materialized views**: with `--disable-log-bin` the
  output ends with `REFRESH MATERIALIZED VIEW` for the `REFRESH SYNCHRONOUS`
  views that its statements created, because a server cannot maintain them from
  changes that are not in its binary log. `--skip-materialized-views` leaves
  out the statements of materialized views, for servers that do not have them;
  their GTIDs become empty transactions.
- **`KILL` ends more statements early**: rows that a killed `INSERT ... SELECT`
  or `CREATE MATERIALIZED VIEW` has buffered are not written any more, and the
  aggregations stop while the groups of the threads are merged.
- **The first use of a table with an `AUTO_INCREMENT` column is faster** after
  the server was started: the largest value is taken from the metadata of the
  partitions, the column is not read. This also applies to join views, which
  have a generated `mv$row_id`.

### Upgrade notes

- Materialized views: some corrections are part of the definition that is stored
  when a view is created. Create views again that have an outer join whose
  columns another `ON` condition reads, `GROUP BY` or `MIN` or `MAX` of `FLOAT`,
  `SUM` or `AVG` of `FLOAT` or `DOUBLE`, `JSON_ARRAYAGG`, or, in WARP, strings of
  `utf16`, `ucs2`, `utf32` or a case-insensitive collation of a character set
  with one byte per character. Also create views again that group by an
  expression with the collation of the connection (`DATE_FORMAT`, `HEX`), or
  have `MIN` or `MAX` of one, if the session that created them had another
  collation than `utf8mb4_0900_ai_ci`.
- A `SYNCHRONOUS` materialized view in WARP cannot group by a string of a
  case-insensitive collation of a character set other than `utf8mb3`, `utf8mb4`, `utf16`, `ucs2`
  and `utf32` (`latin1_swedish_ci`): the groups were wrong. Use `ENGINE=InnoDB`,
  `REFRESH MANUAL` or `CONVERT(... USING utf8mb4)`.
- Views are computed with `div_precision_increment = 4` and
  `lc_time_names = 'en_US'`, whatever the session that creates them has set.
- **`warp_partition_max_rows` is 128,000 by default** (was 1,000,000). The
  partitions that exist keep their size; the background purge merges and fills
  small partitions up to the new size only.

- **Existing partitions have no ranges and are read as before.**
  `OPTIMIZE TABLE` adds the ranges. An older version reads the new partitions
  and ignores the ranges.
- **`FLOAT` and `DOUBLE` columns written by earlier versions have inexact
  values**: a `FLOAT` was rounded to 6 digits, a `DOUBLE` could differ in its
  last digits. New rows are exact. The lost digits can not be restored, also
  not by `OPTIMIZE TABLE`: load the data again to correct it.
- **`FOREIGN KEY` clauses now take effect**: a `CREATE TABLE` whose parent does
  not exist fails, and so does writing a row without a parent. Tables that were
  created before have no foreign keys, add them with `ALTER TABLE`.
- **Replace `mysqld` and the plugins together**: the fixes of the joins on a
  range and of `XA COMMIT` are in the server.

### Bug fixes

- **Queries that a random query generator found**: `IN` and `EXISTS` with an
  index and the LooseScan strategy returned rows repeatedly (an index of WARP
  returns its rows in the order of the key when the server needs that);
  parallel aggregation made one group of all rows when it grouped by a virtual
  generated column; the parallel hash join returned all rows, or an error, for
  `IN` and `BETWEEN` with a zero date or a very early date together with a later
  one; and `IN` with an invalid date string and an expression lost rows with a
  zero date.
- **Index merge** (`i1 = 1 OR i2 = 3` with an index on each column, chosen with
  `FORCE INDEX`, a hint or a low `warp_index_min_rows`): the other conditions of
  the `WHERE` clause were not evaluated, and a multi-table `DELETE` removed rows
  that did not match them; after an `UPDATE` or a purge rows were returned
  twice, or were missing when both conditions had to be true; and with small
  tables no rows were found at all. Foreign keys with the same name in two
  databases do not wait for each other any more.
- **Estimates of ranges**: the optimizer was given the rows of the whole table
  in addition to the ones of the range, and `BETWEEN` and `>=` were estimated
  like `=`. It has the right numbers now, for the order of the joins. A range or
  a lookup with constants costs as much as the scan that it is for WARP, so that
  the parallel scan is still used.
- **A join while its table was purged** failed now and then with "Out of memory":
  the parallel hash join read the rows of its result by their numbers without
  waiting for the purge, which changes them.
- **Materialized views**: a group of the year 0000 (`GROUP BY YEAR(d)` with zero
  dates) was written as the year 2000 when a `MIN` or `MAX` was calculated again;
  and an `XA COMMIT` of a transaction that changed no table of a view refreshed
  all views. A view that is grouped by an expression with the collation of the
  connection (`DATE_FORMAT`), or has `MIN` or `MAX` of one, was not maintained without errors if that was not
  `utf8mb4_0900_ai_ci`; such a view has to be created again.
- `SHOW CREATE MATERIALIZED VIEW` printed the tables with the name of the
  database also when that is the current one: the statement, run in another
  database, made a view of the tables of the first one.
- `DROP MATERIALIZED VIEW IF EXISTS` failed for the name of an ordinary view. It
  gives a note, as `DROP TABLE IF EXISTS` does. The name of a table is still an
  error.
- **The daemon of the materialized views kept base tables locked** while it tried
  an update again after a deadlock or a lock wait timeout: writes to the tables
  were blocked, for ever if a `REFRESH` waited for one of them.
- Views with an outer join and `MIN`, `MAX` or `COUNT(DISTINCT)` missed the new
  group with `NULL` when the last match of a row went away. Views of a common
  table expression or derived table that reads a table without a primary key
  counted a row with `NULL` more than once if a batch changed it repeatedly.
- A view that was refreshed is not refreshed again for the same rows, and the
  server does not end when a thread for the maintenance cannot be started.
- The lock of a bitmap file was released after the file was closed, which could
  release the lock of another file.
- **Memory that was never released**: the inner table of a nested loop join, and
  a table of a derived table or subquery that is computed for every outer row,
  lost the partition list of every scan but the last. A join of tables of 2000
  and 50 rows lost 23 MB for each execution, until the server ended. A `LEFT
  JOIN ... WHERE b.pk IS NULL` could also return rows that have a match.
- Rows of WARP tables: an UPDATE or DELETE that read the rows through an index
  could change the wrong row, a condition that was pushed down could lose rows,
  a failed statement in a transaction could leave some of its changes, and
  strings with NUL characters were cut.
- Transactions: a statement of a READ COMMITTED transaction could see a part of
  the changes of another transaction. `SELECT ... FOR UPDATE` that waited for a
  row returned the row as it was before the wait; it now fails with
  `ER_LOCK_DEADLOCK` and the transaction can be started again. After a crash,
  the rows of an `UPDATE` that was not in the binary log could be there twice.
- A statement that cannot get a row lock reports `ER_LOCK_WAIT_TIMEOUT` (1205),
  and `ER_QUERY_INTERRUPTED` (1317) after `KILL`, instead of `ER_GET_ERRNO`
  (1030).
- Joins: wrong results with semijoins and derived tables, a CTE that is read
  twice, unsigned values, and `SUM` and `AVG` of a date above a parallel join.
- Several sessions that read an `ENUM` or `SET` column of a partition for the
  first time at the same moment could miss rows or fail. A session could wait
  for ever when another one had unloaded an index from the cache.
- Query rewrite: wrong results for equal strings or numbers that are not
  identical (`'abc'` and `'ABC'`), `x = x`, views without `GROUP BY` and a
  condition that no row satisfies, constants in `GROUP BY` and `ORDER BY`,
  `HAVING` without `GROUP BY`, the variance of `DOUBLE` values, and statements
  that are the text of a view with another `sql_mode` or a temporary table. In
  a `REPEATABLE READ` transaction a view is used only if it has what the
  snapshot has. Privileges are those of the statement that is rewritten.
- Materialized views: `TIMESTAMP'...'` in the query crashed the server, and
  `DROP` or `ALTER TABLE` during `CREATE MATERIALIZED VIEW` could wait for ever.
- The maintenance of `SYNCHRONOUS` materialized views: missing or extra rows
  when an `ON` condition reads the columns of an outer joined table that has no
  match (these views are refreshed completely when that table changes), wrong
  groups of `FLOAT` values, wrong sums of `DOUBLE` values after a large value was
  deleted, errors and full refreshes for `SUM` and `AVG` of `UNSIGNED` values
  and `JSON_ARRAYAGG`, wrong strings in WARP views of `utf16`, `ucs2` and
  `utf32` columns. A `TRUNCATE` was missed if the name was written in an unusual
  way or if it was the second one, and so were changes in statement format
  through a view, a trigger or a stored function, and changes of tables without
  transactions in a transaction that was rolled back. The daemon notices
  `RESET BINARY LOGS AND GTIDS`.
- A join whose condition is pushed down lost rows if a key of the smaller table was not unique, and compared signed with unsigned keys wrongly.
- A row that a rolled back transaction had changed could be seen twice, or be reported as a duplicate key, when it was changed again while another transaction was open.
- Parallel aggregation: MIN and MAX of a DECIMAL without values returned 0 instead of NULL, COUNT(NULL) counted the rows, and COUNT and AVG were wrong with a subquery in the select list. HAVING with DOUBLE(M,D) and with large unsigned constants, div_precision_increment above 27 and PAD_CHAR_TO_FULL_LENGTH are handled.
- Parallel aggregation: products of large decimals could wrap around. They are calculated in 128 bits, and in 256 bits if they do not fit, for the 65 digits that MySQL supports. DOUBLE and BIGINT values that are out of range are an error (ER_DATA_OUT_OF_RANGE).
- A query that uses the parallel hash join no longer fails with "Out of memory"
  (error 1041, "could not read the rows of the parallel hash join" in the error
  log) when another connection inserts rows into the table that is probed: the
  rows of the result were read without the lock of the partition.
- **`ENUM` columns read as empty strings**: when the FastBit cache was full
  while the dictionary and the bitmaps of an `ENUM` column were made, the values
  that could not be read were taken to be empty strings, and the files gave
  wrong results from then on. A small buffer is always available now, nothing is
  written when a column can not be read, and files that were written like that
  are found and made again.
- **A statement that changes data does not fail because `warp_cache_size` is
  small**: `INSERT`, `LOAD DATA`, `UPDATE`, `DELETE`, `ALTER TABLE` and the
  creation and maintenance of materialized views ended with "Out of memory"
  (error 1041) when the FastBit cache was full, even of files that nobody used.
  Such files are removed from the cache first, and when that is not enough the
  statement uses more memory than `warp_cache_size` while it needs it. A
  `SELECT` keeps the limit, but unused files are removed for it too.
- A query with a full cache could return too few rows without an error: the
  partitions whose metadata could not be read were skipped.
- Threads that waited for a file that another thread was reading waited forever
  when the reading failed, or got an error when the file was removed from the
  cache before they ran.
- **`COUNT(DISTINCT)` with `GROUP BY` and `ORDER BY`**: with the parallel
  aggregation, a query that is sorted by something else than its groups (`GROUP
  BY a ORDER BY COUNT(DISTINCT b)`) returned the groups of the wrong column, and
  one that is sorted by its groups (`GROUP BY a ORDER BY a`) returned them in
  another order.
- An `ENUM` column compared with a string with spaces at the end found no rows
  in a `PAD SPACE` collation.
- **`FLOAT` and `DOUBLE` columns store the value that was inserted.**
  Comparisons near a stored value were wrong before. `IN` lists on `FLOAT`
  columns do not round their constants any more.
- **Joins that lost rows**: a join of a `FLOAT`, `DOUBLE` or `DECIMAL` column
  with an integer column, and a join with a condition on two columns of one
  table (`t.int_col = t.float_col`).
- **Star aggregation returned `NULL` or 0 for a column of the large table that
  is not in the `GROUP BY`**, also when MySQL removes it because the condition
  makes it constant: `lo_quantity` in `SELECT lo_quantity, d_year,
  SUM(lo_revenue) ... WHERE lo_quantity = 7 GROUP BY lo_quantity, d_year`. The
  sums were correct.
- **Joins with `<=>` lost the rows that are NULL on both sides** when the other
  table had a condition, when the key came from an outer join, when a derived
  table with `GROUP BY` was joined, or when the engine joined through an index
  lookup. Joins with `=` were not affected.
- **The server crashed when the FastBit cache was full while the rows of a
  parallel hash join were read.** The statement now fails with "Out of memory"
  (error 1041).
- **Query rewrite did not find a view through a foreign key that can be NULL**
  when the query excludes the rows with a `NULL`, unless
  `mview_rewrite_use_filter_tree` was `OFF`.
- **Views were filled twice**: when a materialized view was created before the
  daemon had read the last DDL statement on one of its tables in the binary
  log, the daemon refreshed the view although it had the change. Views store
  the position at which they were filled now. A view of an earlier version has
  none until its next `REFRESH MATERIALIZED VIEW`.
- **The session that creates or refreshes a materialized view is in the process
  list** with its user, host and statement. It was shown as "unauthenticated
  user" without a text, or not at all, and its user could not `KILL` it without
  the privilege for the sessions of others.
- **Joins that read an `ENUM` column failed with "Out of memory"** (error
  1041): the parallel hash join could not read an `ENUM` column of its largest
  table. If the rows of such a join can not be read, the error log has the
  reason. For older versions: `SET warp_parallel_hash_join = OFF`.
- **Joins on a range of an indexed column, and some joins with `LIMIT`, read
  the large table once** and not again for each row of the other table ("Index
  range scan ... re-planned for each iteration"). An index that is named with
  `FORCE INDEX` is still used.
- Temporary WARP tables that a killed server left in `tmpdir` are removed at startup.
- **`XA COMMIT` of a transaction whose WARP log is missing or truncated**
  (`ER_XAER_RMERR`) ends the transaction. It stayed in `XA RECOVER` until the
  server was restarted, and a second `XA COMMIT` was written to the binary log
  with the same GTID, after which the server did not start after a crash. None
  of the WARP changes are applied, the other engines commit their part, and
  the XID is free.

### New variables and status counters

| Name | Kind | Default |
|---|---|---|
| `warp_skip_indexes` | session variable | ON |
| `Warp_partitions_checked` | status | |
| `Warp_partitions_skipped` | status | |
| `Warp_memory_releases` | status | |
| `Warp_memory_released_bytes` | status | |
| `Warp_memory_release_microseconds` | status | |

`warp_partition_max_rows` has a new default: 128,000 (was 1,000,000).

## WARP 2.0 beta 7 (2026-12-06)

Changes since WARP 2.0 beta 6 (`a496847f5a7`, 2026-12-06): 30 commits on
`trunk`, through `eac2b6c4555`. Every change is also on the `9.7` branch.

### Highlights

- **Atomic DDL**: a DDL statement on a WARP table, the change of the data
  dictionary and the binary log are one transaction. A statement that fails,
  or a server that stops in the middle of one, leaves the table as it was or
  as the statement makes it, never in between.
- **Two-phase commit of the rows**: after a crash WARP, InnoDB and the binary
  log have the same transactions. `CREATE TABLE ... SELECT` is atomic with its
  rows.
- **XA transactions**: `XA PREPARE`, `XA COMMIT` and `XA ROLLBACK` work with
  tables of WARP, from any session and after a restart of the server.
- **Materialized views with common table expressions and derived tables**,
  maintained from the binary log row by row as the other views, and used by
  the query rewrite.
- **Savepoints**: `SAVEPOINT` and `ROLLBACK TO SAVEPOINT` work in a
  transaction with tables of WARP.
- **`CREATE TABLE ... SELECT` into a WARP table works with GTIDs.**
- **REPEATABLE READ is a real snapshot**: the rows of a transaction that
  commits after a REPEATABLE READ transaction began are not seen by it, and
  `START TRANSACTION WITH CONSISTENT SNAPSHOT` takes a WARP snapshot.
- **Writers are not blocked while a materialized view of WARP tables is
  refreshed.** `REFRESH MATERIALIZED VIEW` of a WARP view of WARP tables, an
  aggregate or a join view, locks the base tables only while it makes its
  snapshot. The WARP_MVIEW daemon updates WARP aggregate views and WARP
  join views with a WHERE from a snapshot instead of locking their base
  tables for the whole update.
- **Prepared XA transactions keep their locks across a restart**, row locks
  and unique key locks, and a damaged log is never partly committed.
- **Concurrent UPDATE and DELETE of one row are safe**: a statement that
  waited for a row that another transaction changed is rolled back instead
  of writing a second version of the row.
- **The WARP_MVIEW daemon keeps up with bulk loads, in bounded memory.** With
  an aggregate view of the Q4.1 query of the Star Schema Benchmark, the load
  of the fact table at scale factor 10 (60 million rows, 16 sessions,
  16.5 s) is in the view 25.6 s after the load began instead of 73 s, and
  the server needs at most 10 GB instead of 26 GB. The memory of the changed
  rows that the daemon holds is limited by `warp_mview_batch_memory`
  whatever the size of the load or of a transaction.

### Upgrade notes

- **Replace `mysqld` and the plugins together.** The server, `mview_refresh.so`
  and `mview_rewrite.so` share the description of a materialized view, which
  has more fields: a server with a plugin of another build stops when it
  starts (`cannot create std::vector larger than max_size()`).
- **A name that the select list of a materialized view has twice is not an
  error any more**: the later column gets a number (`k`, `k_2`), with a note.
- **A server without a binary log uses `tc.log`.** WARP is now an engine with
  two phases, as InnoDB is; with two such engines and no binary log the
  server coordinates the transactions with the file `tc.log`, which is synced
  by the `COMMIT` of every transaction, of InnoDB alone too. The cost was not
  measured. `warp_atomic_ddl = OFF` gives the behaviour of beta 6.
- **A commit of rows has one more sync when the binary log is on**: the
  prepare. A single connection that inserts one row per transaction needed
  12.2 ms per insert instead of 8.7 ms (2,000 inserts). The prepares of the
  same moment share the sync. With `warp_sync_commit = OFF` nothing changes
  (2.5 ms).
- **The transactions of WARP end with an `Xid` event in the binary log**, not
  with a `COMMIT` query event, and `CREATE TABLE ... SELECT` is logged as
  `CREATE TABLE ... START TRANSACTION`, its rows and an `Xid` event.
- **End every ALTER TABLE before the upgrade**: an ALTER TABLE in place that
  did not end on a server of beta 6 (it stopped in the middle of it) is not
  undone by beta 7, its log has another format.
- New files in the data directory: `warp_xa.log`, and `warp_ddl.<n>.log`
  while a DDL statement runs.
- **An UPDATE or DELETE can fail with `ER_LOCK_DEADLOCK`** (1213) where it
  wrote a wrong row before: when it waited for the lock of a row that the
  other transaction updated or deleted and committed. The transaction is
  rolled back; retry it, as after any deadlock.
- **`DELETE` without `WHERE` deletes the rows one by one** in the
  transaction of the statement; it emptied the table at once before, which
  other sessions saw before the COMMIT. Use `TRUNCATE TABLE` to empty a
  table fast.
- **REPEATABLE READ and SERIALIZABLE transactions see fewer rows**: those of
  transactions that were open when they began stay invisible until they end.
  Applications that relied on seeing them must use READ COMMITTED.
- **`warp_lock_wait_timeout` is exact**: a timeout of two seconds expired
  after about 1.4 seconds before.
- **The WARP_MVIEW daemon locks the base tables of aggregate views for a
  large backlog without waiting for its allowance of lock time**
  (`warp_mview_pin_duty_percent`): when the changed rows that it has read
  need more than half of `warp_mview_batch_memory` (default 1 GB), it locks
  them at once, only for as long as it takes to open its snapshot. Set
  `warp_mview_batch_memory = 0` for the behaviour of beta 6 (no limit).
- **The daemon uses more threads**: `warp_mview_decode_threads` (default 8)
  decode the row events of a large transaction, and a large batch of an
  aggregate view applied in a snapshot uses `warp_mview_apply_threads`
  sessions (default 8), which hold a snapshot each while the batch is
  applied.

### New features

- **Atomic DDL** (`d462fdb00d1`). `CREATE TABLE`, `DROP TABLE`,
  `RENAME TABLE`, `TRUNCATE TABLE` and `ALTER TABLE` (a copy, or in place) of
  a WARP table are committed or rolled back as a whole, with the data
  dictionary and the binary log, also when the server stops in the middle.
  - What a statement does to the directory of a table is written to a DDL
    log (`warp_ddl.<n>.log`) before it is done, and is done in a way that can
    be undone: the directory of a dropped table gets another name and is
    removed when the transaction commits. The directories are renamed and
    removed with the calls of the file system, not with `mv` and `rm` of a
    shell.
  - WARP takes part in the transaction of the statement
    (`HTON_SUPPORTS_ATOMIC_DDL`) in two phases. When the server starts, a
    statement that was not prepared is undone, one that was committed is
    finished, and for one that was prepared the transaction coordinator of the
    server (the binary log, or `tc.log`) says which.
  - A `RENAME TABLE` of several tables, a `CREATE TABLE ... SELECT` and an
    `ALTER TABLE` that fail leave no table, directory or file behind. A
    `DROP TABLE` of tables of WARP and InnoDB is one statement of the binary
    log.
  - With GTIDs, `CREATE TABLE ... SELECT` into a WARP table was refused
    (`ER_GTID_UNSAFE_CREATE_SELECT`); it is one transaction now.
  - The ALTER TABLE in place is an operation of the DDL log, it has no log of
    its own any more.
  - `warp_atomic_ddl = OFF` (set when the server starts) keeps WARP out of
    the transaction: every change of a table is logged and committed by
    itself, the server commits the data dictionary on its own, as before.
    Temporary tables are not logged.
- **Two-phase commit of the rows** (`fa8293d62ed`). A transaction that
  changed rows of WARP is prepared before the binary log (or `tc.log`) has it,
  and committed after. When the server stops between the two, the transaction
  is committed when the server starts if the binary log has it, and rolled
  back if not: the rows of WARP, the rows of InnoDB of the same transaction,
  the binary log (and so the replicas, the materialized views and RAPID)
  agree.
  - The rows of `CREATE TABLE ... SELECT` and of an `ALTER TABLE` that copies
    the table are prepared and committed with the DDL statement.
  - A prepare is a record in `warp_xa.log` with the transaction id and the
    XID; the transaction log of a transaction that deleted rows is synced and
    kept until the transaction ends.
  - `warp_sync_commit = OFF`: the prepare of a transaction that only inserted
    is not synced. It is used after a crash of the server, not after a crash
    of the system, where such a transaction can be lost as before.
- **XA transactions** (`01847d1ce1e`). `XA START` ... `XA END`, `XA PREPARE`,
  `XA COMMIT` and `XA ROLLBACK` with tables of WARP, alone or with tables of
  InnoDB. A transaction that `XA PREPARE` prepared belongs to no session: it
  is committed or rolled back by its XID, by any session, also when the
  session that prepared it is gone, after a restart of the server and after
  a crash (`XA RECOVER` lists it). `xa_detach_on_prepare = OFF` works too.
  - The rows that a prepared transaction changed are locked until it ends.
    After a restart of the server they are not: another session can change
    them before the transaction is committed.
  - A DDL statement on a table of a prepared transaction that was found when
    the server started is not blocked.
  - Not tested: the XA transactions that a replica applies.
- **Savepoints** (`3525387d13d`). `SAVEPOINT`, `ROLLBACK TO SAVEPOINT` and
  `RELEASE SAVEPOINT` in a transaction with tables of WARP; `SAVEPOINT`
  failed before ("SAVEPOINT is not implemented"). The rows that the
  transaction inserted, updated and deleted after the savepoint are as they
  were at the savepoint, the transaction goes on and can go back to the
  savepoint again. With InnoDB tables in the transaction both engines go back
  to the savepoint.
  - The row locks that were taken after the savepoint stay until the
    transaction ends, as they do in InnoDB.

### Materialized views

- **Common table expressions and derived tables** (`fcd573a555c`).
  `CREATE MATERIALIZED VIEW` accepts a definition with common table
  expressions and derived tables, for example the inventory query of TPC-DS
  (q39): a common table expression that is read twice, over a derived table
  that is an aggregation of a join of four tables. A `REFRESH SYNCHRONOUS`
  view of that kind is maintained by the WARP_MVIEW daemon from the binary
  log, row by row.
  - Every common table expression and derived table is a materialized view
    of its own, a hidden one (its table is named `mv$d...`), and the view
    reads their tables. A common table expression that is read twice is one
    hidden view. A hidden view can have hidden views.
  - `REFRESH`, `ALTER` and `DROP MATERIALIZED VIEW` do to the hidden views
    what they do to the view. A hidden view cannot be refreshed, altered or
    dropped alone, and its table cannot be changed. `SHOW CREATE VIEW` shows
    the definition with the queries of the hidden views.
  - The daemon changes a hidden view from the binary log and gives the rows
    that it changed to the views that read it, in the same batch. A view is
    refreshed completely with its hidden views (a statement without row
    events on a base table, a view that is SYNCHRONOUS again), and when the
    server stopped between the change of a hidden view and of the views
    that read it.
  - The user must be allowed to read the tables of the common table
    expressions and derived tables.
  - Not supported: recursive common table expressions, lists of column
    names of common table expressions and derived tables, `LATERAL`, set
    operations, subqueries that are not tables of the FROM clause.
  - A hidden view stores the rows of its query: a view with them needs the
    space of all of them.
- **Query rewrite** (MVIEW_REWRITE). The query of a common table expression
  or a derived table of a statement is answered by the hidden view of the
  same query. A statement that is the query of a view with hidden views, as
  it was written when the view was made (white space, the letter case of
  keywords and a semicolon do not matter) and in a session with the same
  default schema, reads the view; its columns have the names of the
  statement. A statement that differs in anything else is not answered by
  the view itself, only its common table expressions and derived tables are.
- **The standard deviation and the variance are maintained with deltas**
  (`2cf4877acdc`). `STD`, `STDDEV`, `STDDEV_POP`, `STDDEV_SAMP`, `VARIANCE`, `VAR_POP`
  and `VAR_SAMP` of integers and of `DECIMAL` values of up to 13 digits are
  computed from the number of the values, their sum and the sum of their
  squares, which the view keeps. A view with these functions was changed by
  computing its changed groups again from the base tables, which were locked
  meanwhile; it is now changed by adding the changes of the rows, as a view
  with `SUM` and `COUNT`. The values of `FLOAT` and `DOUBLE` columns, and of
  longer numbers, are computed again as before. The query rewrite answers
  these functions from the same columns, also for coarser groups. A view
  that was made before has to be dropped and made again to be maintained
  this way.
- **Fix**: the daemon forgot that a view had to be refreshed (a view that is
  SYNCHRONOUS again after `ALTER MATERIALIZED VIEW`) when the list of the
  views changed again before the refresh was done.
- **REFRESH of an aggregate WARP view of WARP tables does not block writers**
  (`5b39a128f25`). The view and state tables are emptied, a WARP snapshot is
  started, the binary log position is noted, and the base tables are
  unlocked (DDL still waits) before the view is filled from the snapshot.
- **The same for join views** (`1e115a1e3dc`). The parallel fill keeps
  working: every fill session starts its snapshot while the base tables
  are still locked. Views that read other materialized views, views with
  common table expressions or derived tables, views with tables of
  other engines and `CREATE MATERIALIZED VIEW` keep the locks.
- **A REFRESH records where it let writers in** (`1e115a1e3dc`): in the
  definition (`writers_file`, `writers_pos`). When a stale view is refreshed
  and the daemon has read past that position, it may have skipped changes of
  the view, and it refreshes the view again.
- **The daemon updates WARP aggregate views of WARP tables from a consistent
  snapshot** (`f84ba4ebf14`), as it did for InnoDB views: the base tables
  are locked only while the snapshot is made. **WARP join views with a
  WHERE** are updated in the same snapshot (`1e115a1e3dc`); InnoDB join views
  keep the lock (InnoDB reads `INSERT ... SELECT` with locking reads).
- **A REFRESH that commits while the daemon makes its snapshot is not
  missed** (`1e115a1e3dc`): the daemon takes the lock of every view of the
  snapshot in its transaction and starts again when the views changed.
  Otherwise it applied the changes to the contents from before the REFRESH.

#### Large batches of the daemon

Measured with the load of `lineorder` of the Star Schema Benchmark at scale
factor 10 (60 million rows, 16 `LOAD DATA` sessions, 16.5 s) and a WARP
aggregate view of query Q4.1 (a join of the fact table with four dimension
tables): the time from the start of the load until the view has every row,
and the most memory the server used. The view equals its query after every
run; no view was refreshed completely.

| Commit | View current after | Server memory |
|---|---|---|
| `b11a66f8979` | 73 s | |
| `25baa208a03` | 60 s | |
| `d02b11592e2` | 41 s | |
| `f905ec128fc` | 29 s | 26 GB |
| `c4e07f1a41b` | 27 s | 17 GB |
| `7cf230235e6` | 33 s | 7 GB |
| `eac2b6c4555` | 25.6 s | 10 GB |

- **A large batch in a snapshot is applied by several sessions**
  (`b11a66f8979`). The `warp_mview_apply_threads` sessions open their
  snapshots with the one of the daemon, while the base tables are still
  locked: they see the tables as the daemon does, and writers go on while
  the sessions apply the batch. Before, a view applied in a snapshot was
  applied by the daemon alone.
- **The binary log is read faster** (`25baa208a03`): the rows of a batch are
  added to it without moving the earlier ones again, and integers are
  written as text without `snprintf`.
- **The rows of a delta table are written through its handler**
  (`d02b11592e2`) when all their values are integers or NULL, as the applier
  of row events does, instead of with `INSERT` statements whose values were
  parsed. A prepared statement was tried and was slower.
- **The row events of a large transaction are decoded by several threads**
  (`f905ec128fc`, `warp_mview_decode_threads`). The first events of a
  transaction are decoded by the daemon; the rows of the transaction are
  taken in the order of its events.
- **A changed column takes 16 bytes instead of 40** (`c4e07f1a41b`): an
  integer is kept as its value, a short literal in place, a longer one in
  memory of its own.
- **The memory of a batch is bounded** (`7cf230235e6`,
  `warp_mview_batch_memory`). When the changed rows that the daemon has
  read need more, it locks the base tables of the aggregate views, opens
  their snapshot and reads on up to the position noted under the lock;
  meanwhile the rows are written to the delta tables of the views and freed
  ("staged"). The views are changed incrementally when everything is read,
  never refreshed completely for this. Rows are staged only for tables whose
  every followed view is an aggregate view of the snapshot changed by
  deltas (tested with WARP views of WARP tables); the rows of an XA
  transaction wait for its `XA COMMIT`.
  A batch whose staged rows cannot be used as they are (an error, the
  snapshot was given up, a transaction that ends with `ROLLBACK`) is read
  again from the binary log without staging (`Warp_mview_stage_rereads`).
- **Staging does not stop the reader** (`eac2b6c4555`): the rows of the
  table that goes through the `warp_mview_apply_threads` sessions are loaded
  into their delta tables by a thread of its own while the binary log is
  read, and the change of the view is computed once, when everything is
  read.
- **Fix** (`f905ec128fc`): a copied row event whose column bitmaps were
  cleared decoded empty rows without end, until the server ran out of
  memory. A row image that does not advance is an error now.

### Bug fixes

- **A write that waited for a row lock changed a row that another transaction
  had replaced** (`c22c6582268`). An UPDATE wrote a second version of the row
  (a spurious duplicate key, or two rows and a lost update without a unique
  key), an UPDATE of a deleted row brought it back, and a DELETE of an
  updated row deleted the old version and kept the new one. The transaction
  is rolled back with `ER_LOCK_DEADLOCK`.
- **REPEATABLE READ saw the commits of older transactions**
  (`1ee2f455f83`). A writer that began before a REPEATABLE READ transaction
  and committed during it became visible in its middle: two reads returned
  `(1,2)` and then `(1,3,4)`. Its deletes too. The parallel aggregation, the
  parallel join and star queries use the same snapshot.
- **`START TRANSACTION WITH CONSISTENT SNAPSHOT` did not take a WARP
  snapshot** (`9bb575acbcb`): WARP made it when the transaction first read a
  WARP table, so rows committed in between were seen.
- **`DELETE` without `WHERE` was not transactional** (`b21edcc43f9`): other
  sessions saw the table empty before the COMMIT, and with
  `warp_atomic_ddl = OFF` a ROLLBACK did not bring the rows back.
  `ALTER TABLE ... TRUNCATE PARTITION` still recreates the partition.
- **Prepared XA transactions lost their row locks at a restart**
  (`505ca67a65c`). Another session could update a row that the prepared
  transaction had updated; after `XA COMMIT` the row was there twice.
- **Prepared XA transactions lost their unique key locks at a restart**
  (`5812158ea66`). Another session could insert the key of a row the prepared
  transaction had inserted; after `XA COMMIT` the table had two rows with one
  PRIMARY KEY.
- **`XA COMMIT` of a recovered transaction with a damaged log committed part
  of it** (`f831b22d704`) and reported success: the deletes after the damaged
  record were lost, and an updated row could keep its old and new versions.
  The whole log is read first; nothing is applied when it is damaged.
- **A lock upgrade did not check every holder** (`c8c6ca7bd93`): two sessions
  could hold `LOCK IN SHARE MODE` on a row, and one of them could then take
  `FOR UPDATE` while the other still held its lock.
- **Row lock waits timed out early and could not be killed** (`4d7950b222f`):
  a second of `warp_lock_wait_timeout` was counted as 100 million
  nanoseconds, and the first retry, which does not sleep, was counted too.
  A killed session went on waiting.
- **Parallel string MIN and MAX ignored the collation** (`fe3518810df`): with
  a binary PAD SPACE collation `'a'` sorted before `'a'` followed by a tab,
  and serial and parallel queries returned opposite values. Also in the
  parallel join aggregation.

### Code cleanup

- **RAPID: the binary log consumer compiles without warnings** (`2f8a93bab7b`), there
  were nine. The decoding of the TIME, DATETIME and TIMESTAMP columns of the
  servers before 5.6.4 is removed: this server has no such columns and never
  writes them to its binary log, the code was not reached.

### Tests

- `warp.atomic_ddl`: statements that fail, the binary log, locked tables,
  temporary tables, `DROP DATABASE`.
- `warp.atomic_ddl_crash`: the server is killed at four points of the commit
  of seven DDL statements (28 cases).
- `warp.atomic_ddl_no_binlog`: the same with `tc.log` (10 cases).
- `warp.atomic_ddl_off`: `warp_atomic_ddl = OFF`.
- `warp.xa_rows_crash`: the server is killed when the rows are prepared and
  before they are committed, for ten transactions (20 cases).
- `warp.xa_transactions`: XA transactions that are committed and rolled back
  by the session that prepared them and by another one, after the session is
  gone, after a restart and after the server was killed.
- `warp.savepoints`: inserts, updates and deletes after a savepoint, several
  savepoints, a savepoint before the first change of WARP, unique keys, the
  binary log, a restart.
- `warp.mview_cte`: CREATE, REFRESH, ALTER and DROP of views with common
  table expressions and derived tables, statements that fail, privileges.
- `warp.mview_cte_sync_innodb`, `_warp`: the inventory query of TPC-DS (q39)
  through 15 changes of its four tables.
- `warp.mview_cte_shapes_innodb`, `_warp`: eleven shapes of views (an
  aggregation of an aggregation, joins with tables, an outer join, common
  table expressions that read each other, derived tables in derived tables),
  143 comparisons of the views with their queries.
- `warp.mview_cte_sync_refresh`: TRUNCATE TABLE, REFRESH MANUAL and back, a
  restart and a killed server.
- `warp.mview_cte_rewrite`: the query rewrite with hidden views.
- `warp.mview_sync_stddev_innodb`, `_warp`: the standard deviation and the
  variance through changes, NULL values, groups of one row and of none.
- New: `warp.review_delete`, `warp.review_delete_off`, `warp.review_timeout`,
  `warp.review_upgrade`, `warp.review_collation`, `warp.review_snapshot`,
  `warp.review_xa`, `warp.review_xa_unique`, `warp.review_xa_truncated`,
  `warp.review_null_join` (`fbc34d7ee90`), `warp.review_update_conflict`,
  `warp.consistent_snapshot`, `warp.mview_sync_agg_concurrent_warp`,
  `warp.mview_sync_join_concurrent_warp`, `warp.mview_sync_stale_refresh_warp`
  and `warp.mview_refresh_snapshot_warp`.
- `warp.mview_sync_parallel_snapshot_warp`: a large batch applied by several
  sessions in the snapshot while a writer changes the dimension table.
- `warp.mview_sync_batch_memory_warp`: staging with a limit of 1 MB, by the
  daemon alone and by several sessions, many transactions and one large one,
  updates and deletes, a batch that is read again, no limit.
- `warp.mview_cte_shapes*` wait for the daemon at their end
  (`d6616096ade`): the daemon read the `DROP TABLE` of one test late and
  refreshed the same-named views of the next one.
- The suites: 147 tests of WARP pass on `trunk` and `9.7`.

### New variables and status counters

| Name | Kind | Default |
|---|---|---|
| `warp_atomic_ddl` | variable, set at startup | ON |
| `warp_ddl_pause` | variable, for tests | 0 |
| `warp_mview_decode_threads` | variable | 8 |
| `warp_mview_batch_memory` | variable, bytes | 1073741824 (1 GB) |
| `Warp_mview_stages` | status counter | |
| `Warp_mview_stage_rereads` | status counter | |

## WARP 2.0 beta 6 (2026-12-06)

Changes since `v26.10.0-warp-2.0-beta5` (2026-11-17): 11 commits on `trunk`,
through `cf01372dd1c` (2026-12-05), and a merge of MySQL 26.10.0.1
(`bb6368a4055`; MySQL 9.7.4.1 on the `9.7` branch). Every change is also on
the `9.7` branch.

### Highlights

- **ALTER TABLE adds, drops and moves columns in place**: a column is added
  to a WARP table of 10 million rows in 0.16 s instead of 10.7 s, while the
  table is read and written.
- **Materialized views are always maintained incrementally**, by several
  sessions for large changes.
- **RAPID loads a table with several sessions**: 10 million rows of an InnoDB
  table in 6.7 s instead of 47.0 s, of a WARP table in 1.0 s instead of 7.8 s.
- **RAPID: fixes for tables that could not be loaded** (BINARY, VARBINARY and
  UNSIGNED columns) **and for changes that were lost or applied twice**.
- **Fix for wrong values of ENUM columns** after OPTIMIZE TABLE or a purge.

### Upgrade notes

- **`warp_mview_full_refresh_threshold` is removed.** Remove the setting
  from the configuration of the server and from scripts that set it.
  The changes of the base tables are always applied to the views, a view is
  no longer refreshed completely because many rows changed.
- **`warp_partition_max_rows` is a session variable.** `SET GLOBAL` changes
  the value of the sessions that connect afterwards, not of the session that
  runs it: a script that sets it and then loads a table in the same
  connection needs `SET SESSION` too.
- **RAPID: a table with a BIT column has to be loaded again**
  (`ALTER TABLE ... SECONDARY_UNLOAD`, then `SECONDARY_LOAD`): the column is a
  number in DuckDB now.
- **ALTER TABLE of a WARP table uses ALGORITHM=INPLACE by default** when it
  only adds, drops or moves columns (see below). `ALGORITHM=COPY` still copies
  the table.

### New features

- **Columns are added, dropped and moved in place** (`9cffde47570`).
  `ALTER TABLE ... ALGORITHM=INPLACE, LOCK=NONE` (and the default algorithm)
  adds, drops and moves the columns of a WARP table without copying it. The
  files of a new column are written to every partition with the default value
  of the column, or NULL; the files of a dropped column are removed; the files
  of the columns that get another position are renamed (they are named after
  the position, `c` + ordinal); the metadata of every partition and of the
  table is written again. The table is read and written while the files of
  the new columns are written, and the rows that are written meanwhile get
  their values when the change is committed. On a table of 10 million rows:
  add a column 0.16 s (copy: 10.7 s), add a column in front and drop one
  0.34 s (copy: 11.1 s), drop a column 0.12 s.
  - The ALTER has a transaction log (`<id>.txlog`) with the table and the new
    positions of its columns, written before anything is changed, and a commit
    record when every file has its new name. An ALTER that fails or is killed
    is undone by the statement; an ALTER that did not end is undone when the
    server starts, unless it has its commit record.
  - Still copied: partitioned tables; new columns whose value is not the same
    for every row (AUTO_INCREMENT, generated columns, DEFAULT
    CURRENT_TIMESTAMP, a DATE NOT NULL without a default); a change that also
    adds or changes a UNIQUE or PRIMARY KEY, or the type or the nullability of
    a column.
  - The engine does not have atomic DDL: a server that stops after the engine
    committed and before the data dictionary is changed has the new files and
    the old definition of the table.
  - The purge and the merge of partitions leave a table alone while it is
    altered.
- **WARP_MVIEW: the changes are always applied to the views, by several
  sessions** (`eb09bc1c06e`). `warp_mview_full_refresh_threshold` and its
  limits are gone. When all the tables of a view are WARP tables, the
  temporary table with the changed rows is a WARP table too, so the parallel
  hash join of the engine is used to apply them. The changes of a large batch
  of one table are applied by `warp_mview_apply_threads` sessions (default 8).
  Status: `Warp_mview_parallel_applies`. Loading 60 million rows of SSB
  `lineorder` (scale factor 10) with a view of query 4.1: 97 s until the view
  is current (33 s without a view).

- **RAPID: a table is loaded by several sessions** (`3392b55e64f`).
  `ALTER TABLE ... SECONDARY_LOAD` divides the rows of the table into ranges
  of an integer column: the first column of an index (the PRIMARY KEY first),
  or any integer column of a WARP table, the one with the most values between
  its smallest and its largest. `rapid_load_threads` sessions (0, the default:
  one per CPU, at most 32) read ranges and append the rows to the DuckDB table
  through an appender of their own. The table is loaded by the session of the
  statement, as before, when it has no such column, when it has fewer than
  about 100,000 rows, under LOCK TABLES, with `rapid_load_threads = 1`, and
  when the sessions fail (a warning says why; a WARP table needs enough
  `warp_cache_size` for the scans of the sessions). 10 million rows, one
  session and eight: InnoDB 47.0 s and 6.7 s, WARP 7.8 s and 1.0 s. Status:
  `Rapid_parallel_loads`, `Rapid_load_sessions`,
  `Rapid_parallel_load_failures`.

- **`warp_partition_max_rows` is a session variable** (`9cdb4f64cdd`). A
  session that writes a table uses its own value; the background work that
  has no session (the purge and the merge of partitions) uses the global
  value. The sessions of the WARP_MVIEW daemon that apply a part of a large
  batch set it to 65000 for themselves: their delta tables have more
  partitions, which the engine reads with a thread each.

- **`warp_dedicated_server`** (`cf01372dd1c`). A global variable that can only
  be set when the server starts (`--warp-dedicated-server=ON`). When it is ON,
  `warp_cache_size` is 80 percent of the memory of the machine, or of the
  memory limit of the container that the server runs in, and the error log
  says which size was chosen. A `warp_cache_size` that is set is kept, with a
  warning. The `--server-memory` option of the server is not used.

### Performance

- **A new partition is written without the lock of the structure of the
  table** (`03df47b74d8`). The lock is only held until the lock of the new
  partition is taken, so the connections that load a table create their
  partitions at the same time. A load of 8 files in parallel: 29 s to 26 s.

### Bug fixes

- **An ENUM column with one value was read wrong after its partition was
  rewritten** (`ccef3cf9cf1`). FastBit took a dictionary with a single entry
  to mean that every row has that value and made the index without reading
  the data and without writing the `.int` file. After OPTIMIZE TABLE or a
  purge, the rows of a partition in which every row has the same ENUM value
  were returned with another value (`'y'` as `'x'`). Wrong results.

- **RAPID: changes of rows of many types, BINARY and UNSIGNED columns**
  (`8321ec8df00`).
  - The UPDATEs and DELETEs that came through the binary log found no row in
    a table with a FLOAT, a DOUBLE, an ENUM or a SET column: the row was
    looked for by all its columns, with values that the table of DuckDB did
    not have. A row is found by its PRIMARY KEY, or without one by the
    columns that are compared exactly, and the values are written with all
    their digits, with the names of an ENUM and a SET, and unsigned integers
    as such. The changes were lost without an error.
  - A table with a BINARY or VARBINARY column could not be loaded: they are
    BLOBs in DuckDB now, hexadecimal literals are translated and a BLOB of a
    result is its bytes.
  - A table with an UNSIGNED integer column could not be loaded: UTINYINT,
    USMALLINT, UINTEGER and UBIGINT are used.
  - The changes of a table from before its load were applied again when the
    reader of the binary log was behind: a table without a PRIMARY KEY had
    its rows twice.
  - A backslash in a string that came through the binary log was stored
    twice; BLOB and TEXT values are written as bytes.
- **RAPID: a JSON value that comes through the binary log is stored as its
  text** (`61e3a09fe7f`). It was stored in the binary format of the row
  event. The thread that reads the binary log has a session now, which the
  code of the server that writes JSON as text uses.
- **RAPID: a BIT column is a number** (`28799164172`). It was the bytes of
  the value after the load of the table and a number, read with its bytes in
  the wrong order, after a change that came through the binary log. It is a
  UBIGINT, and a bit or hexadecimal literal (`b'101'`, `0x03`) is a number
  when it is compared or computed with one.
- **RAPID: ORDER BY of an ENUM or a SET column sorts as MySQL does**
  (`2e3f5505d41`): by the number of the value of the ENUM and by the bits of
  the values of the SET. The names were sorted as text. The ORDER BY of a set
  operation (UNION) still sorts the names.

### Tests

- `warp.alter_columns_inplace`: every column type, compared with the same
  change made by `ALGORITHM=COPY`.
- `warp.alter_columns_concurrent`: a table of 10 million rows that is read
  and written during ADD COLUMN and DROP COLUMN, a killed ALTER.
- `warp.alter_columns_crash`: the server is killed while the files of the
  new columns are written, and in the commit of the ALTER.
- `warp.mview_sync_parallel`: changes applied by several sessions.
- `warp.dedicated_server`: the size of the cache with the variable, with a
  `warp_cache_size` that is set, and without it.
- `rapid.parallel_load`: InnoDB and WARP tables loaded by several sessions,
  compared with the table of the primary engine.
- `rapid.binlog_types`: rows of many types inserted, updated and deleted,
  with and without a PRIMARY KEY, compared with InnoDB.
- `rapid.json_bit_set`: JSON, BIT, ENUM and SET columns after the load and
  after changes that come through the binary log, compared with InnoDB.

### New variables and status counters

| Name | Kind | Default |
|---|---|---|
| `warp_mview_apply_threads` | variable | 8 |
| `warp_alter_pause` | variable, for tests | 0 |
| `rapid_load_threads` | session variable | 0 (one per CPU, at most 32) |
| `warp_partition_max_rows` | now a session variable | 1000000 |
| `warp_dedicated_server` | variable, set at startup | OFF |
| `Rapid_parallel_loads`, `Rapid_load_sessions`, `Rapid_parallel_load_failures` | status | |
| `Warp_mview_parallel_applies` | status | |
| `warp_mview_full_refresh_threshold` | removed | |

## WARP 2.0 beta 5 (2026-11-17)

Changes since `v26.10.0-warp-2.0-beta4` (2026-11-14): 34 commits on `trunk`,
through `a99afb09a9b` (2026-11-17). Every change is also on the `9.7` branch.

### Highlights

- **MVIEW_REWRITE**, a new plugin that answers queries from materialized
  views, including the common table expressions, subqueries and derived
  tables of a statement.
- **RAPID**, a secondary engine that runs queries in DuckDB 2.0.0 and keeps
  its tables current from the binary log. WARP and InnoDB tables can use it.
- **Star aggregation a block of rows at a time**: the 13 queries of the Star
  Schema Benchmark at scale factor 100 take 4.04 s instead of 9.51 s.  
- On the SSB at scale factor 100 WARP is 19% faster than ClickHouse.
- **Faster loads**: 600 million rows of SSB `lineorder` load in 346 s instead
  of about 1000 s.
- **Fixes for lost rows and wrong results** (LOCK TABLES, triggers,
  REPLACE ... SELECT, pushed conditions, subqueries of engine joins).

### Upgrade notes

- **The WARP_MVIEW daemon moved to its own library.** A server that has the
  plugin installed has it from `ha_warp.so`, which no longer contains it:

  ```sql
  UNINSTALL PLUGIN warp_mview;
  INSTALL PLUGIN warp_mview SONAME 'mview_refresh.so';
  ```

  Where it is loaded by an option, use
  `--plugin-load-add=WARP_MVIEW=mview_refresh.so`. The plugin name, its
  variables (`warp_mview_*`) and status counters (`Warp_mview_*`) are
  unchanged.
- **`warp_adjust_table_stats_for_joins` is now OFF by default.** Turn it on
  per session for star schema workloads that need it.  Place PRIMARY KEYs on
  dimension tables to achieve the same result as this variable.
- **Materialized views with TIMESTAMP columns should be created again.**
  Views are now computed in UTC and marked as time zone dependent; views
  created before have no mark.
- **Join views have a new column**, `mv$row_id` (INVISIBLE AUTO_INCREMENT
  PRIMARY KEY).

### New features

#### MVIEW_REWRITE: answer queries from materialized views

- **Add MVIEW_REWRITE** (`e3133fc3578`). A post-parse query rewrite plugin,
  `mview_rewrite.so`, rewrites a SELECT to read a materialized view when the
  view can compute it. The view matching follows Goldstein and Larson,
  "Optimizing Queries Using Materialized Views" (SIGMOD 2001): equijoin, range
  and residual subsumption tests, compensating predicates, extra tables of the
  view removed through foreign keys, aggregate views read directly or rolled
  up, and a view replacing part of the tables of a query block. A filter tree
  limits the views that are tested. SYNCHRONOUS views are used while the
  daemon maintains them, and a session that has committed a change waits for
  the daemon to apply it (read your writes); MANUAL views only with
  `mview_rewrite_use_manual_views`. Variables: `mview_rewrite_enabled`,
  `_use_manual_views`, `_use_foreign_keys`, `_partial`, `_use_filter_tree`,
  `_trace`. Status: `Mview_rewrite_statements`, `_rewritten`, `_candidates`,
  `_registry_loads`, `_views`.
- **Common table expressions are rewritten** (`fd2f0c86a58`). Each common
  table expression that is one query block is matched to the views as if it
  were a statement of its own and replaced in the text of the statement; the
  rest of the statement may be anything. Recursive ones, ones with set
  operations or their own WITH clause are left alone. TPC-DS scale factor 1
  with views for the common table expressions: query 81 6.9 s to 0.4 s,
  query 30 5.3 s to 2.1 s, query 31 0.19 s to 0.02 s.
- **Subqueries and derived tables are rewritten** (`54f303e9c39`). The same
  is done for IN, EXISTS and scalar subqueries in any clause and for derived
  tables, the outer ones first. Correlated subqueries and LATERAL derived
  tables are left as they are. A view that is nearly as large as the table it
  replaces can make a query slower (TPC-DS query 65); the plugin does not
  check the size.

#### Materialized views

- **Base tables without a PRIMARY KEY** (`12d443257b5`). CREATE MATERIALIZED
  VIEW no longer requires a PRIMARY KEY on every base table. A table instance
  is maintained by its PRIMARY KEY, a UNIQUE key of NOT NULL columns, or all
  of its columns that compare exactly; key columns may be nullable. A table
  with no usable column gets a full refresh of its views on every change.
- **Join views are filled by several sessions** (`116cd29dc04`). A join view
  is filled by `mview_populate_threads` sessions (default: one per CPU, at
  most 32) over ranges of an integer column of the root table; they commit
  together or all roll back. Aggregate views are still filled by one session.
  Status: `Mview_populate_parallel`, `Mview_populate_sessions`.
- **INVISIBLE AUTO_INCREMENT PRIMARY KEY on join views** (`435e0b7cd1e`).
  Every join view gets the column `mv$row_id`; the key columns of the table
  instances keep their secondary indexes.
- **Views are computed in UTC** (`b5ac998e668`). The statements that fill a
  view and the sessions of the daemon run in UTC, so that a TIMESTAMP is one
  point in time also where daylight saving time repeats an hour. A view that
  reads a TIMESTAMP is marked, and MVIEW_REWRITE only uses it for sessions in
  UTC.
- **The daemon is a library of its own, `mview_refresh.so`** (`306caf97977`).
  It does not need the WARP storage engine: a server can have the daemon
  without WARP. See the upgrade notes.

#### RAPID secondary engine (DuckDB)

- **Add the RAPID secondary engine** (`b5e059ad476`). `ALTER TABLE ...
  SECONDARY_ENGINE=RAPID` and `SECONDARY_LOAD` run queries in DuckDB and keep
  the loaded tables current from the binary log. DuckDB 2.0.0 is downloaded
  and built with the plugin (`-DRAPID_DUCKDB_VERSION`, `-DRAPID_DUCKDB_URL`);
  its sources are not in the tree. See `storage/rapid/README.duckdb`.
- **The statement for DuckDB is written from the resolved query**
  (`061c80db88e`). Instead of the text MySQL prints for the optimized query,
  RAPID walks the resolved query and writes semijoins as EXISTS, and derived
  tables, common table expressions, set operations, ROLLUP and window
  functions as they were written; the differences between MySQL and DuckDB
  (NULL ordering, DECIMAL types of division and AVG, and others) are written
  out. A killed statement interrupts the query in DuckDB. `rapid_trace_sql`
  shows the statement. All 99 queries of TPC-DS run (20 before fixing query 
  generation); 86 have the reference result.
- **WARP tables can have a secondary engine** (`5f88b1dff35`). `ALTER TABLE t
  SECONDARY_ENGINE = RAPID` works for a WARP table and does not copy it. In
  the server, SECONDARY_LOAD no longer requires an engine with atomic DDL, and
  `SECONDARY_ENGINE = NULL` is no longer refused.
- **A hook for secondary engines after a statement is resolved**
  (`8c8463697d5`). `handlerton::secondary_engine_resolved` is called when a
  statement has been resolved and before it is optimized.

### Performance

- **Star aggregation a block of rows at a time** (`a99afb09a9b`). Fact rows
  are processed 2048 at a time: the join keys of a dimension are looked up for
  the block, the most selective dimension first, and the SUM arguments are
  computed column-wise without overflow checks when the column types rule an
  overflow out. Dimension lookups use a table indexed by the key (with a
  bitmap when few keys match) or an open addressing hash table. Partitions
  whose rows are all visible to the transaction are not checked row by row.
  New session variable `warp_star_aggregation_blocks` (default ON). SSB scale
  factor 100, 13 queries: 9.51 s to 4.04 s.
- **Index lookups of a statement are answered from memory** (`19d39512de4`).
  When a statement has made enough lookups of whole keys in an index to pay
  for a scan, the rows are read once and kept by key. New session variable
  `warp_lookup_cache_size` (256M, 0 disables); status `Warp_lookup_caches`.
- **Row ids are reserved in the state file in blocks** (`eff7139ff94`). The
  state file was written with fsync for every batch of 4096 row ids; it now
  reserves 16 million at a time. Loading SSB scale factor 100 `lineorder`
  with 16 connections takes 346 s instead of about 1000 s. Also fixes a race
  in which two connections could get the same batch.
- **Row locks are released without scanning all locks** (`92768085cad`). A
  commit walked the row locks of every open transaction under the engine
  mutex; it now releases only its own. With 10.5 million locks held, 20
  single-row commits take 0.64 s instead of 9.68 s.
- **The log of a transaction that deleted nothing is not read at commit**
  (`6b1c009ff27`). Group commit read the whole log of every transaction with a
  system call per inserted row.
- **Strings, NULL markers and row ids of a scan are read from the column
  arrays** (`692161460ad`). A scan of 2.88 million rows of TPC-DS
  `store_sales` takes 1.0 s instead of 2.4 s.
- **A division by a constant is aggregated in the engine when it is exact**
  (`910c48e5f20`). `SUM(x / 2)`, `/ 4`, `/ 100`, `/ 0.5` no longer leave the
  aggregation to MySQL. TPC-DS query 4: 16 s to 1.6 s.
- **A join of the engine that is read for distinct values returns a row once**
  (`cf9821e3079`). For an IN subquery or a materialization that removes
  duplicates, the parallel hash join returns each row of the build table
  once. TPC-DS query 14 with `semijoin=off`: 250 s to 11 s.
- **Scans are limited to the keys of derived tables** (part of
  `5a526271033`). With `warp_semi_key_pushdown`, the operands of a UNION
  derived table read by a key, and a table inner joined with a materialized
  derived table or CTE, are limited to the keys. TPC-DS query 54: 11 s to
  0.7 s.

### Optimizer statistics

- **`warp_adjust_table_stats_for_joins` is OFF by default** (`30e2327458c`).
  The option gives wrong join estimates for queries with subqueries and
  derived tables (TPC-DS query 95: more than 900 s with it, 2.4 s without).
- **The small row count is not given to a fact table of a subquery**
  (`e3fbfdd44f3`). With the option ON, an instance of the fact table in a
  semijoin or antijoin nest keeps its real row count when another instance is
  in the same query block outside of one.
- **A statement with a materialized view is left alone** (`659394ed08c`).
  With the option ON, no table is adjusted when a table of the statement is a
  materialized view. TPC-DS query 59 with a view: 29 s to 0.05 s.

### Bug fixes

- **Rows written under LOCK TABLES, by triggers and by REPLACE ... SELECT
  were lost** (`e0d37c7426f`). Rows inserted while tables were locked were
  never visible again, an INSERT after `ALTER TABLE ... DISABLE KEYS` (what
  mysqldump writes) crashed the server, REPLACE ... SELECT lost its rows, and
  rows of tables with triggers and of statements in triggers and stored
  functions were dropped when the table was closed.
- **Conditions that FastBit cannot parse are not pushed** (`5a526271033`).
  A condition whose values are columns (`c IN (d, 5)`, `c BETWEEN x.lo AND
  x.hi`) made the scan return every row: wrong results. New status
  `Warp_invalid_pushed_conditions`.
- **The subquery of a join of the engine uses the engine for its own plans**
  (`bdb4821c592`). A parallel aggregation inside such a subquery returned no
  keys, so the IN of the outer query found nothing (wrong result), and a
  parallel hash join inside it ran as a nested loop.
- **Parallel aggregation returns the columns that are not grouped**
  (`8305ab93741`). A column read above the aggregation that MySQL had removed
  from the GROUP BY (constant through a condition) was returned as NULL.
- **WARP_MVIEW: a view that reads no column of a table is maintained**
  (`282d803911b`). A `SELECT COUNT(*) FROM t` view was marked STALE and never
  used.
- **WARP_MVIEW: a statement on a table of another schema is not one on a
  base table** (`31a782f3bb4`). DDL on a table of the same name in another
  schema refreshed every view of the base table completely.
- **RAPID: a TIMESTAMP is the same point in time when loaded and through the
  binary log** (`262ce0389ee`). Rows that came through the binary log differed
  from loaded rows by the offset of the session time zone.
- **Compiler warnings of the WARP engine** (`ad13e7f353b`). Three were bugs:
  a short read at commit could set a wrong bit in the delete bitmap, the
  recovery of a sparse bitmap read the commit marker without checking the
  read, and FastBit never took the string "1" as true.

### Tests

- **Test of a WARP table with the secondary engine RAPID** (`0927eaa828f`):
  `rapid.warp_primary`.
- **`warp.mview_rewrite_cte` without the notes of EXPLAIN FORMAT=TREE**
  (`70fb7fcedf1`): the notes differ between server versions.
- **`warp.mview_sync_warp` counts its own full refreshes** (`a79c74949a9`):
  the counter is server-wide and an earlier test could change it.

### New variables and status counters

| Name | Kind | Default |
|---|---|---|
| `mview_rewrite_enabled`, `mview_rewrite_use_manual_views`, `mview_rewrite_use_foreign_keys`, `mview_rewrite_partial`, `mview_rewrite_use_filter_tree`, `mview_rewrite_trace` | variables | see `plugin/mview_rewrite/README` |
| `mview_populate_threads` | variable | 0 (one per CPU, at most 32) |
| `warp_lookup_cache_size` | session variable | 256M |
| `warp_star_aggregation_blocks` | session variable | ON |
| `rapid_trace_sql` | session variable | OFF |
| `Mview_rewrite_statements`, `_rewritten`, `_candidates`, `_registry_loads`, `_views` | status | |
| `Mview_populate_parallel`, `Mview_populate_sessions` | status | |
| `Warp_lookup_caches`, `Warp_invalid_pushed_conditions` | status | |
