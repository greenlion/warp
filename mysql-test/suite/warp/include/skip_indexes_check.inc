# Runs the query $q with the skip indexes and prints the number of partitions
# that were not read; then runs it without them: the rows must be the same.
--let $_old= `SELECT VARIABLE_VALUE FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Warp_partitions_skipped'`
--echo $q;
--disable_query_log
SET SESSION warp_skip_indexes = ON;
--let $_file= $MYSQLTEST_VARDIR/tmp/skip_indexes
--output $_file.on
--eval $q
--eval SELECT VARIABLE_VALUE - $_old AS skipped FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Warp_partitions_skipped'
SET SESSION warp_skip_indexes = OFF;
--output $_file.off
--eval $q
SET SESSION warp_skip_indexes = DEFAULT;
--enable_query_log
--cat_file $_file.on
--diff_files $_file.on $_file.off
--remove_file $_file.on
--remove_file $_file.off
