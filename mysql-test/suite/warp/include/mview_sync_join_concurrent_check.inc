# Checks the views of mview_sync_join_concurrent_warp.test.  The number of
# rows depends on the interleaving of the writers, so only the differences
# are printed.
--let $mview_no_rows = 1
--let $mview = j_inner
--let $mview_select = $sel_inner
--source suite/warp/include/mview_sync_check.inc
--let $mview = j_where
--let $mview_select = $sel_where
--source suite/warp/include/mview_sync_check.inc
--let $mview = j_left
--let $mview_select = $sel_left
--source suite/warp/include/mview_sync_check.inc
--let $mview_no_rows = 0
