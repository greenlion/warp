# Waits until the materialized view $mview has the rows of its query
# $mview_select, comparing the columns $mview_columns of both (a list of
# expressions: floating point values are rounded, their last digits depend
# on the order in which the rows are added up).  $mview_column_names is
# a list of names for the columns of both, "(c1, c2)", or empty.  Prints
# "<view>: N rows, 0 missing, 0 extra".
--disable_query_log
--let $_mvc_a = SELECT $mview_columns FROM ($mview_select) mvc_q $mview_column_names
--let $_mvc_b = SELECT $mview_columns FROM (SELECT * FROM $mview) mvc_v $mview_column_names
--let $_mvc_diff = SELECT (SELECT COUNT(*) FROM (($_mvc_a) EXCEPT ALL ($_mvc_b)) mvc_x) + (SELECT COUNT(*) FROM (($_mvc_b) EXCEPT ALL ($_mvc_a)) mvc_y)
--let $_mvc_tries = 3000
--let $_mvc_left = `$_mvc_diff`
while ($_mvc_left)
{
  --sleep 0.01
  --dec $_mvc_tries
  --let $_mvc_left = `$_mvc_diff`
  if (!$_mvc_tries)
  {
    --let $_mvc_left = 0
  }
}
--let $_mvc_missing = 0
--let $_mvc_extra = 0
if (!$_mvc_tries)
{
  --let $_mvc_missing = `SELECT COUNT(*) FROM (($_mvc_a) EXCEPT ALL ($_mvc_b)) mvc_x`
  --let $_mvc_extra = `SELECT COUNT(*) FROM (($_mvc_b) EXCEPT ALL ($_mvc_a)) mvc_y`
}
--let $_mvc_rows = `SELECT COUNT(*) FROM $mview`
--echo $mview: $_mvc_rows rows, $_mvc_missing missing, $_mvc_extra extra
if (!$_mvc_tries)
{
  --echo # mview_cte_check.inc: $mview did not become current
  --echo # rows of the query that are missing in the view:
  eval ($_mvc_a) EXCEPT ALL ($_mvc_b) LIMIT 20;
  --echo # rows of the view that are not in the query:
  eval ($_mvc_b) EXCEPT ALL ($_mvc_a) LIMIT 20;
  SELECT VARIABLE_NAME, VARIABLE_VALUE FROM performance_schema.global_status WHERE VARIABLE_NAME LIKE 'Warp_mview%' ORDER BY 1;
}
--enable_query_log
