# SYNCHRONOUS materialized views with common table expressions and derived
# tables, maintained by the WARP_MVIEW daemon.
#   $base_engine   the engine of the base tables
#   $view_engine   the engine of the views
--let $cte_refreshes = `SELECT VARIABLE_VALUE + 0 FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Warp_mview_full_refreshes'`
--source suite/warp/include/mview_cte_setup.inc
--let $inv_columns = c1, c2, c3, ROUND(c4, 3), ROUND(c5, 6), c6, c7, c8, ROUND(c9, 3), ROUND(c10, 6)

--echo # the inventory query (TPC-DS q39)
--disable_query_log
eval CREATE MATERIALIZED VIEW mv_inv ENGINE=$view_engine REFRESH SYNCHRONOUS AS $inv_query;
--enable_query_log
--let $mview = mv_inv
--let $mview_select = $inv_query
--let $mview_columns = $inv_columns
--let $mview_column_names = (c1, c2, c3, c4, c5, c6, c7, c8, c9, c10)
--source suite/warp/include/mview_cte_check.inc

--echo # rows of a group change: its deviation and its mean
UPDATE inventory SET inv_quantity_on_hand = inv_quantity_on_hand + 500 WHERE inv_item_sk = 3 AND inv_warehouse_sk = 1;
--source suite/warp/include/mview_cte_check.inc
--echo # groups that pass the condition of the common table expression, and stop passing it
UPDATE inventory SET inv_quantity_on_hand = 100 WHERE inv_item_sk IN (5, 6, 7) AND inv_warehouse_sk = 2;
--source suite/warp/include/mview_cte_check.inc
UPDATE inventory SET inv_quantity_on_hand = IF(inv_date_sk MOD 3 = 0, 5000, 0) WHERE inv_item_sk IN (5, 6) AND inv_warehouse_sk = 2;
--source suite/warp/include/mview_cte_check.inc
--echo # rows are deleted: groups go away
DELETE FROM inventory WHERE inv_item_sk = 9;
--source suite/warp/include/mview_cte_check.inc
DELETE FROM inventory WHERE inv_warehouse_sk = 3 AND inv_item_sk BETWEEN 10 AND 20 AND inv_date_sk < 1012;
--source suite/warp/include/mview_cte_check.inc
--echo # rows are inserted: new groups, and more rows of groups
INSERT INTO item VALUES (31, 'item31'), (32, 'item32');
INSERT INTO inventory SELECT d_date_sk, i_item_sk, w_warehouse_sk, IF(d_dom = 2, 3000, d_dom)
  FROM date_dim, item, warehouse WHERE i_item_sk IN (9, 31, 32) AND d_year = 2001;
--source suite/warp/include/mview_cte_check.inc
--echo # the dimension tables change: the name of a warehouse (a group column),
--echo # the month and the year of dates, an item goes away
UPDATE warehouse SET w_warehouse_name = 'north-2' WHERE w_warehouse_sk = 1;
--source suite/warp/include/mview_cte_check.inc
UPDATE date_dim SET d_moy = 1 WHERE d_date_sk IN (1006, 1007);
--source suite/warp/include/mview_cte_check.inc
UPDATE date_dim SET d_year = 2001 WHERE d_date_sk BETWEEN 1024 AND 1030;
--source suite/warp/include/mview_cte_check.inc
DELETE FROM item WHERE i_item_sk = 12;
--source suite/warp/include/mview_cte_check.inc
--echo # several tables in one transaction, and a transaction that is rolled back
BEGIN;
UPDATE inventory SET inv_quantity_on_hand = 7 WHERE inv_item_sk = 15;
UPDATE date_dim SET d_moy = 2 WHERE d_date_sk = 1001;
DELETE FROM warehouse WHERE w_warehouse_sk = 2;
INSERT INTO warehouse VALUES (2, 'south-2');
COMMIT;
--source suite/warp/include/mview_cte_check.inc
BEGIN;
DELETE FROM inventory WHERE inv_item_sk < 10;
ROLLBACK;
INSERT INTO inventory VALUES (1006, 1, 1, 4000);
--source suite/warp/include/mview_cte_check.inc
--echo # many changes
UPDATE inventory SET inv_quantity_on_hand = (inv_quantity_on_hand * 7 + inv_item_sk) MOD 1000;
--source suite/warp/include/mview_cte_check.inc
DELETE FROM inventory WHERE inv_date_sk MOD 2 = 0;
--source suite/warp/include/mview_cte_check.inc

--echo # the daemon did not refresh the view completely, and nothing is stale
--disable_query_log
eval SELECT VARIABLE_VALUE - $cte_refreshes AS full_refreshes FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Warp_mview_full_refreshes';
--enable_query_log
SELECT VARIABLE_VALUE AS stale_views FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Warp_mview_stale_views';
