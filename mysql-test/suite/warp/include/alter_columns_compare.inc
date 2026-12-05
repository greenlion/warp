# Compares the WARP table t1, whose columns were changed in place, with t2,
# which had the same changes made by copying the table: the same columns
# and the same rows.
--disable_query_log
SELECT (SELECT COUNT(*) FROM information_schema.columns
        WHERE table_schema = 'test' AND table_name = 't1') AS columns_t1,
       (SELECT COUNT(*) FROM (
          (SELECT ordinal_position, column_name, column_type, is_nullable, column_default, extra
           FROM information_schema.columns WHERE table_schema = 'test' AND table_name = 't1'
           EXCEPT ALL
           SELECT ordinal_position, column_name, column_type, is_nullable, column_default, extra
           FROM information_schema.columns WHERE table_schema = 'test' AND table_name = 't2')
          UNION ALL
          (SELECT ordinal_position, column_name, column_type, is_nullable, column_default, extra
           FROM information_schema.columns WHERE table_schema = 'test' AND table_name = 't2'
           EXCEPT ALL
           SELECT ordinal_position, column_name, column_type, is_nullable, column_default, extra
           FROM information_schema.columns WHERE table_schema = 'test' AND table_name = 't1')) c)
       AS different_columns;
SELECT (SELECT COUNT(*) FROM t1) AS rows_t1, (SELECT COUNT(*) FROM t2) AS rows_t2,
       (SELECT COUNT(*) FROM ((SELECT * FROM t1 EXCEPT ALL SELECT * FROM t2)
                              UNION ALL
                              (SELECT * FROM t2 EXCEPT ALL SELECT * FROM t1)) d) AS different_rows;
--enable_query_log
