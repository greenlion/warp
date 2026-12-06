# The tables of the schema test: their columns, as the data dictionary has
# them, and their rows, as the engine has them.
--disable_query_log
--let $adt_count = `SELECT COUNT(*) FROM information_schema.tables WHERE table_schema = 'test'`
--let $adt_i = 1
if (!$adt_count)
{
  --echo no tables
}
while ($adt_i <= $adt_count)
{
  --let $adt_table = query_get_value(SELECT table_name AS t FROM information_schema.tables WHERE table_schema = 'test' ORDER BY table_name, t, $adt_i)
  --let $adt_engine = `SELECT engine FROM information_schema.tables WHERE table_schema = 'test' AND table_name = '$adt_table'`
  --let $adt_columns = `SELECT GROUP_CONCAT(column_name ORDER BY ordinal_position) FROM information_schema.columns WHERE table_schema = 'test' AND table_name = '$adt_table'`
  --let $adt_rows = `SELECT CONCAT(COUNT(*), ' rows, sum of id ', IFNULL(SUM(id), 0)) FROM $adt_table`
  --echo table $adt_table ($adt_columns) $adt_engine: $adt_rows
  --inc $adt_i
}
--enable_query_log
