# The files that an ALTER TABLE in place of test.t1 leaves behind: none.
perl;
  use File::Find;
  my $data = "$ENV{MYSQLTEST_VARDIR}/mysqld.1/data";
  my $left = 0;
  find(sub { $left++ if /^~alter~/; }, "$data/test/t1.data") if -d "$data/test/t1.data";
  $left++ if -e "$data/test/t1.data.alter";
  opendir(my $dh, $data) or die "can not open $data";
  my @logs = grep { /^warp_ddl\.\d+\.log$/ } readdir($dh);
  closedir($dh);
  print "files of the ALTER TABLE that are left: $left, DDL logs: " . scalar(@logs) . "\n";
EOF
