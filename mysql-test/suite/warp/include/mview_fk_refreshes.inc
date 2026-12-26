# Runs $alter and shows how many views the daemon refreshed for it
--source suite/warp/include/mview_sync_wait.inc
--let $_before = query_get_value(SHOW GLOBAL STATUS LIKE 'Warp_mview_full_refreshes', Value, 1)
eval $alter;
--source suite/warp/include/mview_sync_wait.inc
--source suite/warp/include/mview_sync_check.inc
--let $_after = query_get_value(SHOW GLOBAL STATUS LIKE 'Warp_mview_full_refreshes', Value, 1)
--disable_query_log
eval SELECT $_after - $_before AS views_refreshed;
--enable_query_log
