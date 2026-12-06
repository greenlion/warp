# The files of test.t1 that an ALTER TABLE in place named, with the number of
# partitions that have them, and the DDL logs (the log of the ALTER TABLE).
perl;
  use File::Find;
  my $data = "$ENV{MYSQLTEST_VARDIR}/mysqld.1/data";
  my %names;
  find(sub { $names{$_}++ if /^~alter~/ && $File::Find::dir =~ m{/p\d+$}; }, "$data/test/t1.data");
  print "$_ in $names{$_} partitions\n" foreach sort keys %names;
  opendir(my $dh, $data) or die "can not open $data";
  my $logs = grep { /^warp_ddl\.\d+\.log$/ } readdir($dh);
  closedir($dh);
  print "DDL logs: $logs\n";
EOF
