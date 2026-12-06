# What a DDL statement on a WARP table may leave behind in the data
# directory: its DDL log, the directory of a table that it dropped, the
# directory of the table that ALTER TABLE copies the rows to.  None.
perl;
  use File::Find;
  my $data = "$ENV{MYSQLTEST_VARDIR}/mysqld.1/data";
  opendir(my $dh, $data) or die "can not open $data";
  my @logs = grep { /^warp_ddl\.\d+\.log$/ } readdir($dh);
  closedir($dh);
  my ($dropped, $temporary, $altered) = (0, 0, 0);
  find(sub {
    $dropped++ if /\.dropped$/;
    $temporary++ if /^#sql.*\.data$/;
    $altered++ if /^~alter~/ || /\.data\.alter$/;
  }, $data);
  print "DDL logs: " . scalar(@logs) . ", dropped directories: $dropped, " .
        "directories of ALTER TABLE: $temporary, files of ALTER TABLE in place: $altered\n";
EOF
