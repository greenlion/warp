# every view of mview_cte_shapes.inc has the rows of its query
# (the number of rows is not printed: while the daemon replaces the rows
# of a view once more, a WARP table can be seen without them for a moment)
--let $mview_no_rows = 1
--let $_shape = 1
while ($_shape <= $shapes)
{
  --let $mview = s$_shape
  --let $_shape_query = \$shape$_shape
  --let $mview_select = `SELECT @shape$_shape`
  --source suite/warp/include/mview_sync_check.inc
  --inc $_shape
}
--let $mview_no_rows = 0
