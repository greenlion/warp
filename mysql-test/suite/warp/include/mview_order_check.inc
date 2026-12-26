# Rows of $mview after the row id $from that are out of the order $order_columns
# (LAG over the row ids, the order in which the rows were inserted)
--disable_query_log
eval SELECT COUNT(*) > 0 AS has_rows, COALESCE(SUM(p < r), 0) AS out_of_order FROM (SELECT r, LAG(r) OVER (ORDER BY id) + 1 AS p FROM (SELECT `mv\$row_id` AS id, ROW_NUMBER() OVER (ORDER BY $order_columns) AS r FROM $mview WHERE `mv\$row_id` > $from) a) b WHERE p IS NOT NULL;
--enable_query_log
