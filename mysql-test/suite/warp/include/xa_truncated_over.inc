# The XA transaction 'cut' is over in WARP, and nothing of it was applied: it
# is not listed, its files are gone, and its rows, its keys and its XID are free.
XA RECOVER;
--error ER_XAER_NOTA
XA COMMIT 'cut';
--error ER_XAER_NOTA
XA ROLLBACK 'cut';
--perl
my @logs = glob("$ENV{MYSQLTEST_VARDIR}/mysqld.1/data/*.txlog");
print "transaction logs left: ", scalar(grep { m{/[0-9]+\.txlog$} } @logs), "\n";
EOF
SELECT id, v FROM t1 ORDER BY id;
SELECT id FROM i1 ORDER BY id;
SET SESSION warp_lock_wait_timeout=1;
--disable_warnings
XA START 'cut';
UPDATE t1 SET v = v + 1 WHERE id IN (2,3);
INSERT INTO t1 VALUES (4,40);
XA END 'cut';
XA PREPARE 'cut';
XA RECOVER;
XA ROLLBACK 'cut';
--enable_warnings
SET SESSION warp_lock_wait_timeout=DEFAULT;
