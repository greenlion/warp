# The server is killed in the commit of a DDL statement on a WARP table.
#   $ddl        the statement
#   $ddl_pause  where its commit waits when the server is killed, see
#               warp_ddl_pause
#   $ddl_no_binlog  the server has no binary log
#   $ddl_before1, $ddl_before2, $ddl_before3  statements of the same
#               connection before it ($ddl is the COMMIT of their transaction)
#   $ddl_sync_commit_off  warp_sync_commit is OFF
# Shows the tables after the restart, whether the binary log has the
# statement, and what the statement left behind.
# The tables before the statement: t1 (3 rows) and t2 (2 rows) of WARP, i1
# (2 rows) of InnoDB.
--disable_query_log
--disable_warnings
DROP TABLE IF EXISTS t1, t2, t3, t4, t5, i1;
--enable_warnings
CREATE TABLE t1 (id INT NOT NULL, v INT, s VARCHAR(20), KEY k_id (id)) ENGINE=WARP DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin;
INSERT INTO t1 VALUES (1, 10, 'one'), (2, 20, 'two'), (3, 30, 'three');
CREATE TABLE t2 (id INT NOT NULL, w INT) ENGINE=WARP;
INSERT INTO t2 VALUES (10, 1), (20, 2);
CREATE TABLE i1 (id INT PRIMARY KEY) ENGINE=InnoDB;
INSERT INTO i1 VALUES (1), (2);
--enable_query_log
if (!$ddl_no_binlog)
{
  --let $adc_file = query_get_value(SHOW BINARY LOG STATUS, File, 1)
  --let $adc_pos = query_get_value(SHOW BINARY LOG STATUS, Position, 1)
}
--disable_query_log
eval SET GLOBAL warp_ddl_pause = $ddl_pause;
--enable_query_log
if ($ddl_sync_commit_off)
{
  --disable_query_log
  SET GLOBAL warp_sync_commit = OFF;
  --enable_query_log
}
connect (ddl, localhost, root,,);
--disable_query_log
--disable_warnings
if ($ddl_before1)
{
  --echo # $ddl_before1
  eval $ddl_before1;
}
if ($ddl_before2)
{
  --echo # $ddl_before2
  eval $ddl_before2;
}
if ($ddl_before3)
{
  --echo # $ddl_before3
  eval $ddl_before3;
}
--enable_warnings
--enable_query_log
--echo # $ddl: the server is killed at pause $ddl_pause
--disable_query_log
send_eval $ddl;
--enable_query_log
connection default;
let $wait_condition = SELECT COUNT(*) = 1 FROM information_schema.processlist
                      WHERE state = 'WARP: DDL is paused';
--source include/wait_condition.inc
--source include/kill_and_restart_mysqld.inc
disconnect ddl;
--let $ddl_before1 =
--let $ddl_before2 =
--let $ddl_before3 =
if (!$ddl_no_binlog)
{
  --let $adc_event = query_get_value(SHOW BINLOG EVENTS IN '$adc_file' FROM $adc_pos LIMIT 1, Event_type, 1)
  if ($adc_event == 'No such row')
  {
    --echo the binary log does not have the statement
  }
  if ($adc_event != 'No such row')
  {
    --echo the binary log has the statement
  }
}
--source suite/warp/include/atomic_ddl_tables.inc
--source suite/warp/include/atomic_ddl_leftovers.inc
# the tables are written
--disable_query_log
--let $adc_count = `SELECT COUNT(*) FROM information_schema.tables WHERE table_schema = 'test'`
--let $adc_i = 1
while ($adc_i <= $adc_count)
{
  --let $adc_table = query_get_value(SELECT table_name AS t FROM information_schema.tables WHERE table_schema = 'test' ORDER BY table_name, t, $adc_i)
  eval INSERT INTO $adc_table (id) VALUES (1000);
  --inc $adc_i
}
--enable_query_log
