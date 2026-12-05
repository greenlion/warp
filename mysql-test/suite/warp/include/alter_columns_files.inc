# The files of test.t1 that an ALTER TABLE in place named, with the number of
# partitions that have them, and the transaction logs of ALTER TABLE.
perl;
  use File::Find;
  my $data = "$ENV{MYSQLTEST_VARDIR}/mysqld.1/data";
  my %names;
  find(sub { $names{$_}++ if /^~alter~/ && $File::Find::dir =~ m{/p\d+$}; }, "$data/test/t1.data");
  print "$_ in $names{$_} partitions\n" foreach sort keys %names;
  opendir(my $dh, $data) or die "can not open $data";
  my $logs = 0;
  foreach my $log (grep { /^\d+\.txlog$/ } readdir($dh)) {
    open(my $fh, "<", "$data/$log") or next;
    binmode $fh;
    read($fh, my $first, 1);
    close $fh;
    $logs++ if defined($first) && $first eq "\x07";
  }
  closedir($dh);
  print "transaction logs of ALTER TABLE: $logs\n";
EOF
