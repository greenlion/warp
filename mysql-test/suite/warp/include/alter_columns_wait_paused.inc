# Waits until an ALTER TABLE in place waits because of warp_alter_pause: after
# it has written the files of its new columns (1), or in its commit (2).
let $wait_condition = SELECT COUNT(*) = 1 FROM information_schema.processlist
                      WHERE state LIKE 'WARP: ALTER TABLE is paused%';
--source include/wait_condition.inc
