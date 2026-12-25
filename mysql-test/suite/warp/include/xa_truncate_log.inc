# Prepares the XA transaction 'cut' on t1 (WARP) and i1 (InnoDB), stops the
# server and cuts its transaction log short.  The files of the
# prepared transaction are kept in $MYSQLTEST_VARDIR/tmp/xa_cut.
--disable_warnings
XA START 'cut';
DELETE FROM t1 WHERE id IN (2,3);
INSERT INTO t1 VALUES (4,40);
eval INSERT INTO i1 VALUES ($xa_i1);
XA END 'cut';
XA PREPARE 'cut';
--enable_warnings
--source include/shutdown_mysqld.inc
--echo # the last record of the transaction log loses half of its row id
--perl
use strict;
use File::Copy;
my $dir = "$ENV{MYSQLTEST_VARDIR}/mysqld.1/data";
my @logs = glob("$dir/*.txlog");
die "expected one transaction log, found " . scalar(@logs) unless @logs == 1;
my $size = -s $logs[0];
truncate($logs[0], $size - 4) or die "truncate: $!";
my $save = "$ENV{MYSQLTEST_VARDIR}/tmp/xa_cut";
mkdir $save;
unlink glob("$save/*");
copy($_, $save) or die "copy: $!" for ($logs[0], "$dir/warp_xa.log");
EOF
--source include/start_mysqld.inc
