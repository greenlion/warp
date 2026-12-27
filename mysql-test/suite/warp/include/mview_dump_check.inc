# The databases of mview_mysqldump.test after a restore
SELECT table_schema, table_name, table_type, engine FROM information_schema.tables WHERE table_schema IN ('d1', 'd2') AND table_name NOT LIKE 'mv$d%' ORDER BY 1, 2;
SELECT COUNT(*) AS hidden FROM information_schema.tables WHERE table_schema = 'd1' AND table_name LIKE 'mv$d%';
SELECT * FROM d1.a_agg ORDER BY region;
SELECT * FROM d1.a_v ORDER BY region;
SELECT * FROM d1.`b``man` ORDER BY id;
SELECT * FROM d1.c_cte ORDER BY id;
SELECT * FROM d1.d_other ORDER BY id;
