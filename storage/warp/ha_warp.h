/*  Copyright (c) 2003, 2018, Oracle and/or its affiliates. All rights reserved.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is also distributed with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link the program and your derivative works with the
   separately licensed software that they have included with MySQL.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsuggest-override"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wswitch"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wextra-semi"
#ifndef HA_WARP_HDR
#define HA_WARP_HDR
#define MYSQL_SERVER 1

// system includes
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <string.h>
#include <fcntl.h>
#include <libgen.h>
#include <fstream>  
#include <iostream>  
#include <string> 
#include <thread>
#include <condition_variable>
#include <future>
#include <deque>
#include <functional>
#include <map>
#include <forward_list>
#include <unordered_map>
#include <unordered_set>
#include <shared_mutex>
#include <set>
#include <algorithm>
#include <memory>
#include <vector>
#include <time.h>

// MySQL utility includes
#include "my_dir.h"
#include "my_inttypes.h"
#include "my_io.h"
#include "map_helpers.h"
#include "my_byteorder.h"
#include "my_dbug.h"
#include "my_psi_config.h"
#include "mysql/plugin.h"
#include "mysql/psi/mysql_memory.h"
#include <mysql/plugin.h>
#include <mysql/psi/mysql_file.h>
#include "template_utils.h"

// MySQL SQL includes
#include "sql/sql_class.h"
#include "sql/sql_lex.h"
#include "sql/item.h"
#include "sql/item_cmpfunc.h"
#include "sql/handler.h"
#include "sql_string.h"
#include "sql/dd/dd.h"
#include "sql/dd/dd_table.h"
#include "sql/dd/dd_schema.h"
#include "sql/field.h"
#include "sql/sql_class.h"
#include "sql/system_variables.h"
#include "sql/table.h"
#include "sql/log.h"
#include "sql/join_optimizer/walk_access_paths.h"
#include "sql/sql_thd_internal_api.h"
#include "sql/sql_executor.h"
#include "sql/sql_optimizer.h"

// Fastbit includes
#include <atomic>
#include <memory>
#include <stdexcept>
#include "include/fastbit/ibis.h"
#include "include/fastbit/query.h"
#include "include/fastbit/bundle.h"
#include "include/fastbit/tafel.h"
#include "include/fastbit/bord.h"
#include "include/fastbit/array_t.h"
#include "include/fastbit/mensa.h"
#include "include/fastbit/resource.h"
#include "include/fastbit/util.h"
#include "include/fastbit/qExpr.h"
#include "include/fastbit/index.h"

// WARP includes
#include "sparse.hpp"

// used for debugging in development
#ifdef WARP_DEBUG_TRACE
#define dbug(x) std::cerr << __LINE__ << ": " << x << "\n"
#else
#define dbug(x) do {} while(0)
#endif

/*
  Version for file format.
  1 - Initial Version. That is, the version when the metafile was introduced.
*/
const uint16_t WARP_VERSION = 2;
const uint64_t WARP_ROWID_BATCH_SIZE = 100000;
/* Every handler gets its own run of consecutive row ids, so that the rows a
   connection writes have ids that are close together (the rows of one scan
   then touch few blocks of the delete bitmap).  64 ids are one block of the
   bitmap, and what a handler does not use is lost, so the run is short. */
const uint64_t WARP_HANDLER_ROWID_BATCH_SIZE = 4096;
/* the row ids that are reserved in the state file at a time, see
   warp_global_data::rowid_reserved */
const uint64_t WARP_ROWID_RESERVE = 16 * 1024 * 1024;

#define BLOB_MEMROOT_ALLOC_SIZE 8192

static const char *ha_warp_exts[] = {
  ".data",
  NullS
};

/* The rows of the materialized subquery of a semi are read before the join is
   made (warp_par_join.h).  The subquery can read a table of the join: the scans
   of the tables of the plan are the scans of the table then, not the scans of
   the join (a scan of the join would read the subquery again, without end).
   Only the tables of the joins that are being made are read that way
   (warp_pj_table_is_running): the subquery has joins and aggregations of its
   own, the engine makes them as it does anywhere else.  A plan of MySQL whose
   join or aggregation the engine replaced is not a plan that MySQL can run
   (the tables of a join are scans in a nested loop, the aggregates of an
   aggregation read what the engine computes). */
struct warp_pj_plan;
extern thread_local std::vector<const warp_pj_plan *> warp_pj_running;
bool warp_pj_table_is_running(const TABLE *table);

/* engine variables */
static unsigned long long my_cache_size, my_write_cache_size;//, my_lock_wait_timeout;

/* A session variable: a session that writes a table can choose the size of
   the partitions that it writes (the sessions of the materialized view
   daemon write small partitions, see apply_delta_parallel in
   warp_mview_daemon.cc).  The background work that has no session (the
   purge and the merge of partitions) uses the global value. */
static MYSQL_THDVAR_ULONGLONG(
  partition_max_rows,
  PLUGIN_VAR_RQCMDARG,
  "The maximum number of rows in a Fastbit partition.  An entire partition must fit in the cache.",
  NULL,
  NULL,
  128000,
  64000,
  1ULL<<63,
  0
);
/* the value of the session of the thread, the global value if it has none */
#define my_partition_max_rows (THDVAR(current_thd, partition_max_rows))

/* warp_init_func applies warp_cache_size to the running FastBit cache
   only when the plugin is initialized; a value that arrives later (SET
   GLOBAL, or mysqld-auto.cnf, which is read after the plugins are
   initialized) needs this update function, or the cache keeps the size
   the variable had at initialization (the 512 MB default, unless the
   value came from the command line or my.cnf). */
static void warp_cache_size_update(MYSQL_THD thd, SYS_VAR *var,
                                   void *var_ptr, const void *save);

/* the default of warp_cache_size */
static const unsigned long long WARP_DEFAULT_CACHE_SIZE = 1024ULL * 1024 * 512;

static MYSQL_SYSVAR_ULONGLONG(
  cache_size,
  my_cache_size,
  PLUGIN_VAR_RQCMDARG,
  "Fastbit file cache size.  An entire partition must fit in the cache.",
  NULL,
  warp_cache_size_update,
  WARP_DEFAULT_CACHE_SIZE,
  0ULL,
  1ULL<<63,
  0
);

/* For tests of the atomic DDL: the commit of a DDL statement on a WARP
   table waits as long as this is set.  1: before WARP is prepared.  2: when
   WARP is prepared.  3: before the commit of WARP (the binary log has the
   statement).  4: when the commit is in the DDL log, before the directories
   that were dropped are removed.  And the commit of a transaction that
   changed rows: 5: when its rows are prepared.  6: before the commit of
   its rows (the binary log has the transaction). */
static uint my_ddl_pause = 0;
static MYSQL_SYSVAR_UINT(
  ddl_pause,
  my_ddl_pause,
  PLUGIN_VAR_RQCMDARG,
  "For tests: the commit of a DDL statement on a WARP table waits before "
  "WARP is prepared (1), when it is prepared (2), before it is committed "
  "(3) or when its commit is logged (4), and the commit of a transaction "
  "waits when its rows are prepared (5) or before they are committed (6), "
  "as long as this is set",
  NULL,
  NULL,
  0,
  0,
  6,
  0
);

/* The DDL statements on WARP tables are atomic (warp_ddl.h): the change of
   the table, the data dictionary and the binary log are one transaction.
   It can only be set when the server starts. */
static bool my_atomic_ddl = true;
static MYSQL_SYSVAR_BOOL(
  atomic_ddl,
  my_atomic_ddl,
  PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_READONLY,
  "DDL statements on WARP tables are atomic: the table, the data dictionary "
  "and the binary log are changed in one transaction, which is committed or "
  "rolled back as a whole, also when the server stops in the middle of it",
  NULL,
  NULL,
  true
);

/* The server is for WARP alone: when the server starts, warp_cache_size is
   80 percent of the memory of the machine (warp_init_func), unless it is
   set itself.  As innodb_dedicated_server, it can only be set when the
   server starts. */
static bool my_dedicated_server = false;
static MYSQL_SYSVAR_BOOL(
  dedicated_server,
  my_dedicated_server,
  PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_READONLY,
  "The server is dedicated to WARP: warp_cache_size is 80 percent of the "
  "memory of the machine when the server starts, unless warp_cache_size is "
  "set",
  NULL,
  NULL,
  false
);

static MYSQL_SYSVAR_ULONGLONG(
  write_cache_size,
  my_write_cache_size,
  PLUGIN_VAR_RQCMDARG,
  "Fastbit file cache size",
  NULL,
  NULL,
  1000000,
  32000,
  1ULL<<63,
  0
);

/* zstd compression of column data files.  Only affects data files created
   after the setting is changed; existing files keep their format until
   OPTIMIZE TABLE rewrites them. */
static bool my_compression = true;
static uint my_compression_level = 3;

static void warp_apply_compression() {
  ibis::zfile::setLevel(my_compression ? (int)my_compression_level : 0);
}

static void warp_update_compression(THD *, SYS_VAR *, void *var_ptr,
                                    const void *save) {
  *static_cast<bool *>(var_ptr) = *static_cast<const bool *>(save);
  warp_apply_compression();
}

static void warp_update_compression_level(THD *, SYS_VAR *, void *var_ptr,
                                          const void *save) {
  *static_cast<uint *>(var_ptr) = *static_cast<const uint *>(save);
  warp_apply_compression();
}

/* Durability of commits.  With warp_sync_commit = ON (the default) a commit
   returns when its rows are on disk.  With OFF the rows of a transaction
   that only inserts are written without waiting for the disk, the
   transaction is committed at once, and every warp_sync_interval
   milliseconds the rows and then the commits are made durable: a crash of
   the system loses the transactions of the last interval, whole, and the
   tables stay consistent (see warp_sync_round and repair_tables). */
static bool my_sync_commit = true;
static uint my_sync_interval = 1000;
static void warp_update_sync_commit(THD *, SYS_VAR *, void *var_ptr,
                                    const void *save);
static void warp_update_sync_interval(THD *, SYS_VAR *, void *var_ptr,
                                      const void *save);

static MYSQL_SYSVAR_BOOL(
  sync_commit,
  my_sync_commit,
  PLUGIN_VAR_OPCMDARG,
  "Wait for the rows of a transaction to be on disk when it commits.  When "
  "OFF, the transactions that only insert are made durable every "
  "warp_sync_interval milliseconds: a crash of the system may lose the "
  "transactions of the last interval",
  NULL,
  warp_update_sync_commit,
  true
);

/* For the tests of ALTER TABLE in place.  1: a change of the columns of a
   table waits after the files of its new columns are written and before the
   change is committed, the table is read and written by the other
   connections meanwhile.  2: it waits in its commit, when the files have
   their new names and before its commit record is written. */
static uint my_alter_pause = 0;
static MYSQL_SYSVAR_UINT(
  alter_pause,
  my_alter_pause,
  PLUGIN_VAR_RQCMDARG,
  "For tests: an ALTER TABLE that adds or drops columns in place waits "
  "before it commits the change (1) or before it writes its commit record "
  "(2), as long as this is set",
  NULL,
  NULL,
  0,
  0,
  2,
  0
);

static MYSQL_SYSVAR_UINT(
  sync_interval,
  my_sync_interval,
  PLUGIN_VAR_RQCMDARG,
  "Milliseconds between the times the rows and the commits of "
  "warp_sync_commit = OFF are made durable",
  NULL,
  warp_update_sync_interval,
  1000,
  1,
  60000,
  0
);

static MYSQL_SYSVAR_BOOL(
  compression,
  my_compression,
  PLUGIN_VAR_OPCMDARG,
  "Compress newly written column data files with zstd",
  NULL,
  warp_update_compression,
  true
);

static MYSQL_SYSVAR_UINT(
  compression_level,
  my_compression_level,
  PLUGIN_VAR_RQCMDARG,
  "zstd compression level used for column data files",
  NULL,
  warp_update_compression_level,
  3,
  1,
  19,
  0
);

/*
static MYSQL_SYSVAR_ULONGLONG(
  lock_wait_timeout,
  my_lock_wait_timeout,
  PLUGIN_VAR_RQCMDARG,
  "Timeout in seconds a WARP transaction may wait "
  "for a lock before being rolled back.",
  NULL,
  NULL,
  1,
  50,
  ULONG_MAX,
  0
);
*/

/* background purge of the rows that nobody can see any more (see
   warp_purge.h) */
static unsigned long my_purge_interval = 60;
static unsigned int my_purge_threshold = 10;

/* wakes the thread of the purge, so that it reads the settings again */
static void warp_purge_wake();

static void warp_update_purge_interval(THD *, SYS_VAR *, void *var_ptr,
                                       const void *save) {
  *static_cast<unsigned long *>(var_ptr) = *static_cast<const unsigned long *>(save);
  warp_purge_wake();
}

static MYSQL_SYSVAR_ULONG(
  purge_interval,
  my_purge_interval,
  PLUGIN_VAR_RQCMDARG,
  "Seconds between the runs of the background purge, which removes the rows "
  "of deleted and updated rows and of rolled back transactions that no "
  "transaction can see any more.  0 turns the purge off.",
  NULL,
  warp_update_purge_interval,
  60,
  0,
  86400 * 365,
  0
);

static MYSQL_SYSVAR_UINT(
  purge_threshold,
  my_purge_threshold,
  PLUGIN_VAR_RQCMDARG,
  "The percentage of the rows of a partition that the purge can remove for "
  "the purge to rewrite the partition.  0 rewrites a partition that has any "
  "row to remove.",
  NULL,
  NULL,
  10,
  0,
  100,
  0
);

/* Rows that are written in small batches go to a partition of at most this
   many rows (a tail partition), so that the index of a partition that was
   loaded in bulk is not made again for every row that is written (see
   ha_warp::claim_writer_partition).  The purge merges the tail partitions. */
static unsigned long long my_tail_partition_rows = 16384;

static MYSQL_SYSVAR_ULONGLONG(
  tail_partition_rows,
  my_tail_partition_rows,
  PLUGIN_VAR_RQCMDARG,
  "Rows that are written in batches smaller than this are written to a partition "
  "of at most this many rows, which the background purge merges later.  The "
  "indexes of the large partitions are then not made again after every write.  "
  "0 writes to the first partition with room.",
  NULL,
  NULL,
  16384,
  0,
  1ULL<<40,
  0
);

/* A partition is read ahead by a thread of its own only if it has this many
   rows or more: making and joining a thread (and unmapping its stack on every
   core) costs more than reading a small partition. */
static unsigned long long my_prefetch_min_rows = 100000;

static MYSQL_SYSVAR_ULONGLONG(
  prefetch_min_rows,
  my_prefetch_min_rows,
  PLUGIN_VAR_RQCMDARG,
  "Smallest number of rows of a partition that is read ahead by a thread of its own "
  "while the rows of the partition before it are returned.",
  NULL,
  NULL,
  100000,
  0,
  1ULL<<40,
  0
);

/* A scan of a small partition costs less than an index that is made again
   after every write to the partition. */
static unsigned long long my_index_min_rows = 65536;

static void warp_update_index_min_rows(THD *, SYS_VAR *, void *var_ptr,
                                       const void *save) {
  *static_cast<unsigned long long *>(var_ptr) = *static_cast<const unsigned long long *>(save);
  ibis::column::setMinIndexRows(my_index_min_rows);
}

static MYSQL_SYSVAR_ULONGLONG(
  index_min_rows,
  my_index_min_rows,
  PLUGIN_VAR_RQCMDARG,
  "Partitions with fewer rows than this get no indexes (they are scanned).  "
  "Indexes of the partitions that the writes append to are not made again "
  "after every write.  0 indexes every partition.",
  NULL,
  warp_update_index_min_rows,
  65536,
  0,
  1ULL<<40,
  0
);

static MYSQL_THDVAR_ULONG(lock_wait_timeout, PLUGIN_VAR_RQCMDARG,
                          "Timeout in seconds a WARP transaction may wait "
                          "for a lock before being rolled back.",
                          nullptr, nullptr, 50, 0, ULONG_MAX, 0);

static MYSQL_THDVAR_STR(partition_filter, PLUGIN_VAR_RQCMDARG|PLUGIN_VAR_MEMALLOC,
                          "Set partition to scan in a particular table using alias.partname",
                          nullptr, nullptr, "");

static MYSQL_THDVAR_BOOL(adjust_table_stats_for_joins, PLUGIN_VAR_NOCMDARG,
                          "Gives the optimizer the number of rows of the smallest table of the query plus 2 as the "
                          "number of rows of the largest one, so that it is read first.  The estimates of the joins "
                          "are then wrong, which gives bad plans for queries with subqueries and derived tables.",
                          nullptr, nullptr, false);

static MYSQL_THDVAR_BOOL(star_aggregation, PLUGIN_VAR_NOCMDARG,
                          "Evaluate star schema queries that join one fact table to dimension tables and "
                          "aggregate (SUM ... GROUP BY) inside the engine, in parallel by partition",
                          nullptr, nullptr, true);

static MYSQL_THDVAR_BOOL(star_aggregation_blocks, PLUGIN_VAR_NOCMDARG,
                          "Star aggregation processes the rows of the fact table a block at a time (the join keys of "
                          "a block are looked up, then the sums of the rows that are left are computed); OFF: row by row",
                          nullptr, nullptr, true);

static MYSQL_THDVAR_BOOL(parallel_hash_join, PLUGIN_VAR_NOCMDARG,
                          "Join the tables of a query that joins WARP tables with equalities (inner joins) inside the "
                          "engine: hash tables are made of the smaller tables and the partitions of the largest one are "
                          "probed in parallel",
                          nullptr, nullptr, true);

static MYSQL_THDVAR_ULONG(parallel_join_min_rows, PLUGIN_VAR_RQCMDARG,
                          "The engine only joins the tables of a query (warp_parallel_hash_join) if the largest of "
                          "them has at least this many rows.",
                          nullptr, nullptr, 100000, 0, ULONG_MAX, 0);

static MYSQL_THDVAR_ULONG(scan_rows_per_cost, PLUGIN_VAR_RQCMDARG,
                          "The optimizer's cost of scanning a table is its number of rows divided by this "
                          "value (a page of a table of the size of a row of a typical table has about 100 rows).  "
                          "Reading rows through an index costs twice as much as scanning the table: an index of "
                          "WARP is a bitmap of the column that is evaluated like a scan, and a lookup for every "
                          "row of another table is much slower than a hash join.  0 gives the old costs: a scan "
                          "is nearly free (1 / rows) and an index costs what the handler default says.",
                          nullptr, nullptr, 100, 0, ULONG_MAX, 0);

static MYSQL_THDVAR_ULONG(index_cost_factor, PLUGIN_VAR_RQCMDARG,
                          "The optimizer's cost of an access through an index of WARP is this many times the cost "
                          "of scanning the table (warp_scan_rows_per_cost).  The optimizer prefers an index when "
                          "it finds the rows through it with a lookup for every row of the other tables, even if "
                          "a hash join would be faster.",
                          nullptr, nullptr, 2, 1, 1000000, 0);

static MYSQL_THDVAR_ULONGLONG(lookup_cache_size, PLUGIN_VAR_RQCMDARG,
                          "A lookup through an index of WARP is a scan with a condition made from the key.  A "
                          "statement that makes many lookups of single keys in a table (a join with a lookup "
                          "for every row of another table) reads the rows of the table once and keeps them in "
                          "memory, by key, when they fit in this many bytes.  0 disables it.",
                          nullptr, nullptr, 268435456ULL, 0, ULLONG_MAX, 0);

static MYSQL_THDVAR_BOOL(parallel_aggregation, PLUGIN_VAR_NOCMDARG,
                          "Aggregate the rows of one WARP table (SUM, AVG, COUNT, MIN, MAX, COUNT(DISTINCT) with a "
                          "GROUP BY) inside the engine, in parallel by partition",
                          nullptr, nullptr, true);

static MYSQL_THDVAR_BOOL(semi_key_pushdown, PLUGIN_VAR_NOCMDARG,
                          "Limit the scan of a subquery that is materialized and read by the key of a column of "
                          "another WARP table to the keys that the table has",
                          nullptr, nullptr, true);

static MYSQL_THDVAR_BOOL(skip_indexes, PLUGIN_VAR_NOCMDARG,
                          "Skip the partitions that can not have a row that the WHERE clause selects, by the smallest "
                          "and the largest values of the columns that the metadata of every partition has",
                          nullptr, nullptr, true);

static MYSQL_THDVAR_ULONG(parallel_min_rows, PLUGIN_VAR_RQCMDARG,
                          "Smallest number of rows of a piece of a partition that is processed by a thread of its own "
                          "(see warp_max_degree_of_parallelism).",
                          nullptr, nullptr, 262144, 1, ULONG_MAX, 0);

static MYSQL_THDVAR_ULONG(max_degree_of_parallelism, PLUGIN_VAR_RQCMDARG,
                          "Maximum number of threads which can be used for join optimization",
                          nullptr, nullptr, std::thread::hardware_concurrency(), 1, std::thread::hardware_concurrency() * 4, 0);

/* While an object of this class exists, the statement of the calling
   thread has a budget of max_degree_of_parallelism threads (the calling
   thread included) which FastBit and WARP share: the missing indexes of a
   condition are built at the same time, join workers run, and partitions
   are prepared ahead of the scan.  The budget is kept in the handler so
   that it is not created again for every row.  The setting belongs to the
   calling thread and is restored afterward.  A value of 1 does everything
   one step after another. */
/* Does the statement change data, or does a session of the server run it that
   keeps a view up to date?  Such a statement does not fail because
   warp_cache_size is small: when the files that nobody uses are removed from
   the FastBit cache and that is not enough, it uses more memory. */
static inline bool warp_may_exceed_cache(THD *thd) {
  return thd != nullptr &&
         (thd_sql_command(thd) != SQLCOM_SELECT || thd->system_thread != NON_SYSTEM_THREAD);
}

class warp_index_build_scope {
 public:
  warp_index_build_scope(THD *thd,
                         std::shared_ptr<ibis::util::ThreadBudget> &budget)
      : scope_(make_budget(thd, budget)) {}

 private:
  static const std::shared_ptr<ibis::util::ThreadBudget> &
  make_budget(THD *thd, std::shared_ptr<ibis::util::ThreadBudget> &budget) {
    const unsigned dop =
        (thd == nullptr ? 1U
                        : static_cast<unsigned>(THDVAR(thd, max_degree_of_parallelism)));
    if (!budget || budget->capacity() + 1 != dop) {
      budget = std::make_shared<ibis::util::ThreadBudget>(dop);
    }
    budget->setExceedsCache(warp_may_exceed_cache(thd));
    return budget;
  }
  ibis::util::ThreadBudgetScope scope_;
};

SYS_VAR* system_variables[] = {
  MYSQL_SYSVAR(partition_max_rows),
  MYSQL_SYSVAR(cache_size),
  MYSQL_SYSVAR(dedicated_server),
  MYSQL_SYSVAR(atomic_ddl),
  MYSQL_SYSVAR(ddl_pause),
  MYSQL_SYSVAR(write_cache_size),
  MYSQL_SYSVAR(compression),
  MYSQL_SYSVAR(sync_commit),
  MYSQL_SYSVAR(alter_pause),
  MYSQL_SYSVAR(sync_interval),
  MYSQL_SYSVAR(compression_level),
  MYSQL_SYSVAR(lock_wait_timeout),
  MYSQL_SYSVAR(purge_interval),
  MYSQL_SYSVAR(purge_threshold),
  MYSQL_SYSVAR(tail_partition_rows),
  MYSQL_SYSVAR(prefetch_min_rows),
  MYSQL_SYSVAR(index_min_rows),
  MYSQL_SYSVAR(partition_filter),
  MYSQL_SYSVAR(adjust_table_stats_for_joins),
  MYSQL_SYSVAR(star_aggregation),
  MYSQL_SYSVAR(star_aggregation_blocks),
  MYSQL_SYSVAR(parallel_hash_join),
  MYSQL_SYSVAR(parallel_aggregation),
  MYSQL_SYSVAR(semi_key_pushdown),
  MYSQL_SYSVAR(skip_indexes),
  MYSQL_SYSVAR(scan_rows_per_cost),
  MYSQL_SYSVAR(index_cost_factor),
  MYSQL_SYSVAR(lookup_cache_size),
  MYSQL_SYSVAR(parallel_join_min_rows),
  MYSQL_SYSVAR(max_degree_of_parallelism),
  MYSQL_SYSVAR(parallel_min_rows),
  NULL
};

struct warp_filter_info {
private:
  std::set<uint64_t> dim_rownums;
  bool frozen = false;
public:
  /* set if the dimension keys could not be merged completely */
  std::atomic<bool> failed{false};
  std::string fact_column = "";
  std::string dim_alias = "";
  std::string dim_column = "";
  enum_field_types fact_column_type;
  enum_field_types dim_column_type;
  std::mutex mtx;
  /* the row numbers of the dimension table that have the same key as an
     earlier row, by the number of the earlier row */
  std::unordered_map<uint64_t, std::vector<uint64_t>> same_key;

  warp_filter_info(std::string fact_column, std::string dim_alias, std::string dim_column) {
    this->fact_column = fact_column;
    this->dim_alias = dim_alias;
    this->dim_column = dim_column; 
  }

  /* in order to do batch operations, the mutex can be taken manually
      and then the second parameter should be false
  */
  
  void add_matching_rownum(uint64_t rownum) {
    if(!dim_rownums.insert(rownum).second) return;
    const auto it = same_key.find(rownum);
    if(it != same_key.end()) dim_rownums.insert(it->second.begin(), it->second.end());
  }

  std::set<uint64_t>* get_rownums() {
    return &dim_rownums;
  }
  
};  

typedef std::unordered_map<warp_filter_info*, std::unordered_map<uint64_t, uint64_t>*> fact_table_filter;

/* The values of a UNIQUE index of a table, see ha_warp::check_unique_keys:
   the key of every row (as a sort key, which compares like the collations of
   the columns), its row id and the transaction that inserted it.  The keys
   are sorted, the ones added since the last merge are in recent. */
struct warp_unique_entry {
  std::string key;
  uint64_t rowid;
  uint64_t trx_id;
  bool operator<(const warp_unique_entry &other) const { return key < other.key; }
};
struct warp_unique_cache {
  std::vector<warp_unique_entry> sorted;
  std::multimap<std::string, std::pair<uint64_t, uint64_t>> recent;
};

struct WARP_SHARE {
  std::string table_name;
  uint table_name_length, use_count;
  char data_dir_name[FN_REFLEN];
  uint64_t next_rowid = 0;
  uint64_t rowids_generated = 0;
  /* The partitions of the table (p0, p1, ...) and the number of rows in
     each, read from disk the first time rows are written so that writing
     the buffered rows does not read the metadata of every partition.
     Protected by mutex. */
  bool partitions_loaded = false;
  std::map<uint64_t, uint64_t> partition_rows;
  /* the partitions that rows are being written to right now */
  std::set<uint64_t> partitions_writing;
  uint64_t next_partition = 0;
  /* The values of the UNIQUE indexes, by the columns of the index (see
     ha_warp::unique_key_columns).  Read from disk by the first write, then
     every row that is written is added, the rows that are buffered too.
     Protected by unique_mtx. */
  std::mutex unique_mtx;
  bool unique_cache_built = false;
  std::map<std::string, warp_unique_cache> unique_caches;
  /* AUTO_INCREMENT: the next value, see ha_warp::get_auto_increment.  Read
     when it is first needed: the value of the auto_increment file of the
     data directory, or the largest value of the column plus one if that is
     larger.  Protected by mutex. */
  bool autoinc_loaded = false;
  bool autoinc_dirty = false;
  uint64_t autoinc_next = 1;
  mysql_mutex_t mutex;
  THR_LOCK lock;
};


class warp_join_info {
  public:
  /* the key of the pushdown information of the dimension table, see
     warp_pd_key */
  std::string alias;
  Field* field;
};

// This class is filled out during ::info and ::engine_pushdown 
class warp_pushdown_information {
  public:
  bool is_fact_table = false;
  
  // columns projected from this table
  // if the table is opened during pushdown operations, these
  // columns will be projected so that the opened and filtered
  // table can be re-used for the scan
  std::string column_set = "";

  // where clause set in ::cond_push
  std::string filter;
  
  // data directory of the table
  const char* datadir;
  
  // fields of the table
  Field** fields;

  // number of rows in the table (may be adjusted down for star schema optimization)
  uint64_t rowcount = 0;

  // fastbit objects for iterating the filtered table (may be opened in ::cond_push)
  ibis::table* base_table = NULL;
  ibis::table* filtered_table = NULL;
  ibis::table::cursor* cursor = NULL;
  
  // This points to a field on a specific table
  // in the join.  It is used to project the join
  // field information on this when the fact table is
  // opened, and to construct an in-memory hash
  // index if there is key on the dimension table
  std::unordered_map<Field*, warp_join_info> join_info;
  fact_table_filter* fact_table_filters = NULL;
  // if an index exists for the join in the dimension
  // table, then an in memory has index will be built
  // on the table to improve join performance because
  // point lookups on a bitmap index are much slower
  // than a tree index
  bool build_hash_index = false;
  
  std::string fact_filter = "";
  /*
  std::unordered_multimap<std::string, uint64_t> string_to_row_map;
  std::unordered_multimap<uint64_t, uint64_t> uint_to_row_map;
  std::unordered_multimap<int64_t, uint64_t> int_to_row_map;
  std::unordered_multimap<double, uint64_t> double_to_row_map;
  */
  // free up the fastbit resources once the table is finshed
  // being used
  
};


// maps the table aliases for this query to pushdown information info
std::unordered_map<THD*, std::unordered_map<std::string, warp_pushdown_information*> * > pd_info;
// held when accessing or modifying the pushdown info
std::mutex pushdown_mtx;
std::mutex fact_filter_mutex;
std::mutex parallel_join_mutex;

/* The name under which the pushdown information of a table is kept.  It is
   made from the alias of the table and the number of the query block that the
   table belongs to: a subquery that uses the same table names as the query
   around it (TPC-H Q2 reads partsupp, supplier, nation and region in both)
   must not share the conditions and joins of the other query block. */
std::string warp_pd_key(const Table_ref *ref, const char *alias);

// initializes or returns the pushdown information for a table used in a query
warp_pushdown_information* get_or_create_pushdown_info(THD* thd, const char* alias, const char* data_dir_name);
warp_pushdown_information* get_pushdown_info(THD* thd, const char* alias);
uint64_t get_pushdown_info_count(THD* thd);


// used as a type of lock to provide consistent snapshots
// to deleted rows not visible to older transactions
// when a write lock is freed it is downgraded to a 
// visibility lock.  when a transaction closes, any
// locks HISTORY locks older than that transaction are
// also freed

// history locks are for read consistent views after
// rows are deleted.  they are freed when the 
// all the transactions older then them have
// been closed.  When an EX lock is freed it is
// downgraded to a LOCK_HISTORY lock if any
// changes were made to the row under the EX lock
#define LOCK_HISTORY -1

// if a lock acquisition results in a deadlock then
// LOCK_DEADLOCK is returned from create_lock()
#define LOCK_DEADLOCK -2

// select FOR UPDATE takes READ_EX locks which can
// be converted to a LOCK_EX without checking
// for deadlocks
#define WRITE_INTENTION -3

class warp_lock {
  public:
  // trx_id that holds this lock
  uint64_t holder;

  //trx_id that this lock is waiting on
  uint64_t waiting_on;

  //lock type:LOCK_EX, LOCK_SH, LOCK_HISTORY, LOCK_DEADLOCK
  int lock_type = 0;
};

// held during commit and rollback
std::mutex commit_mtx;

// markers for the transaction logs
const char begin_marker     = 1;
const char insert_marker    = 2;
const char delete_marker    = 3;
const char commit_marker    = 4;
const char rollback_marker  = 5;
const char savepoint_marker = 6;
/* an ALTER TABLE that is done in place (see warp_alter.h): the log starts
   with alter_marker and the data directory of the table, alter_commit_marker
   follows when the change is decided */
const char alter_marker        = 7;
const char alter_commit_marker = 8;
#define ROLLBACK_STATEMENT 0

/* each trx in the commit_list has one of these states */
#define WARP_UNCOMMITTED_TRX 0
#define WARP_COMMITTED_TRX   1
#define WARP_ROLLED_BACK_TRX 2

std::mutex trx_mutex;  
//Holds the state of a WARP transaction.  Instantiated in ::external_lock
//or ::start_stmt
class warp_trx {
  public:
  // used to log inserts during an insertion.  If a statement rolls
  // back this is used to undo the insert statements
  FILE* log = NULL;
  std::string log_filename = "";
  bool registered = false;
  bool table_lock = false;
  
  // set when a statement is a DML statement
  // forces UPDATE and DELETE statements 
  // to be read-committed
  bool is_dml = false;

  // set when a SELECT has LOCK IN SHARE MODE as
  // part of the SELECT clause - takes shared locks
  // for each traversed visible row
  bool lock_in_share_mode = false;

  // when FOR UPDATE is in a SELECT clause
  // LOCK_EX is taken on traversed visible rows
  bool for_update = false;

  
  //the transaction identifier 
  ulonglong trx_id = 0;

  //number of table locks (read or write) held by the transaction
  uint64_t lock_count = 0;

  //number of background writers that are doing work.  The commit
  //function must wait for this counter to reach zero before a 
  //transaction can be committed
  //uint64_t background_writer_count = 0;

  //the transaction was not a read-only transaction and it 
  //modified rows in the database, so it must be writen into
  //the commit bitmap when it commmits
  bool dirty = false;

  //set by the leader of a group commit when the commit of the
  //transaction is durable, protected by the mutex of the group
  bool commit_done = false;

  //applies the deletes of the transaction log to the delete bitmap
  void apply_log_deletes();

  //autocommit statements commit each time the commit function
  //is called
  bool autocommit = false;

  /* rows of the transaction were written without waiting for the disk
     (warp_sync_commit = OFF), and the transaction deleted rows: a
     transaction that deletes commits durably, see warp_trx::commit */
  bool wrote_relaxed = false;
  bool has_deletes = false;
  /* the number of rows that the transaction deleted or updated */
  uint64_t deletes_written = 0;

  /* the transaction is prepared (warp_xa.h), and its prepare is on disk */
  bool xa_prepared = false;
  bool xa_durable = false;
  /* the transaction of XA START ... XA PREPARE, its XID and the flags of
     its record in the prepare log */
  bool xa_external = false;
  uint8_t xa_flags = 0;
  std::string xa_xid;

  //selected transaction isolation level.  Only SERIALIZABLE,
  //REPEATABLE-READ and READ-COMMITTED are actually supported
  enum enum_tx_isolation isolation_level;

  //called when transactions start
  int begin();
  
  //called when transcations end
  void commit();

  void rollback(bool all);
  /* SAVEPOINT: where the transaction log ends now, and the undo of what the
     log has after such a position (ROLLBACK TO SAVEPOINT) */
  long log_position();
  void rollback_to_position(long position);
  void write_insert_log_rowid(uint64_t rowid);
  void write_delete_log_rowid(uint64_t rowid);

  /* A statement of a transaction that is not autocommit starts with a
     savepoint in the transaction log: the statement is rolled back by
     undoing what the log has after it (see rollback).  query_id is the
     statement that has written the last savepoint. */
  uint64_t savepoint_query_id = 0;
  /* the query id of the statement, not of the ones of its triggers and stored
     functions */
  uint64_t statement_id = 0;
  /* the row ids of the new versions of the rows that the statement changed, if
     it may read them again (see ha_warp::rnd_pos) */
  std::unordered_map<uint64_t, uint64_t> replaced_rows;
  void write_savepoint(uint64_t query_id);
  void open_log();

  /* Closes the transaction log and removes its file.  A transaction opens
     its log when it starts, whether it changes data or not, so the log is
     removed whenever the transaction ends: commit, rollback, a read only
     transaction or a connection that goes away. */
  void close_log();
  ~warp_trx();

  /* true while the transaction is on the list of the open transactions of
     warp_state */
  bool open_registered = false;

  /* true while the transaction is on the list of all the transactions */
  bool active_registered = false;

  /* The older transactions that had not committed when this one started,
     sorted.  For REPEATABLE READ and SERIALIZABLE their inserts and their
     deletes stay invisible to this transaction, even after they commit.
     READ COMMITTED: the ones that had not committed when the statement
     started, and snapshot_limit is the first id that was not used then (for
     the others it is the id of the transaction).  The parallel scans have
     copies of both. */
  std::shared_ptr<const std::vector<uint64_t>> snapshot_uncommitted;
  uint64_t snapshot_limit = 0;
  /* are the changes of the transaction, which committed, in the snapshot? */
  bool snapshot_sees(uint64_t id) const {
    return id < snapshot_limit && !snapshot_excludes(id);
  }
  bool snapshot_excludes(uint64_t id) const {
    return snapshot_uncommitted != nullptr &&
           std::binary_search(snapshot_uncommitted->begin(),
                              snapshot_uncommitted->end(), id);
  }
};

class warp_global_data {
  private:
  // held when reading or modifying state
  std::mutex mtx;
  // used when reading/modifying the lock structures

  std::mutex lock_mtx;
  /* protects history_locks: shared to look a lock up, exclusive to add and
     to remove locks */
  std::shared_mutex history_lock_mtx;
  std::string shutdown_clean_file = "shutdown_clean.warp";
  std::string warp_state_file     = "state.warp";
  /* the committed transactions of older versions: a list of 8 byte numbers */
  std::string commit_filename     = "commits.warp";
  /* the bitmap of the committed transactions */
  std::string commit_bitmap_file  = "commit_bitmap.warp";
  /* the commits that are pending (see sync_round), written without a sync
     after the boot id of the system: after a crash of the server alone they
     are complete (the system has the writes), after a crash of the system
     they are not used */
  std::string pending_commit_file = "pending_commits.warp";
  int pending_log_fd = -1;
  std::string boot_id;
  void open_pending_log();
  void rewrite_pending_log();
  std::string delete_bitmap_file  = "deletes.warp";

  uint64_t rowid_batch_size = 10000;

  // each write to the state file increments the state counter
  // the state file has two records.  the state record with
  // the highest counter is used.
  uint64_t state_counter = 1;
  
  // Each time a transaction is handed out, this is pre-incremented
  // and the value is used for the tranaction identifier.  When the
  // transaction is committed, this idenifier is written into the
  // commit bitmap.
  ulonglong next_trx_id = 1;
  /* The highest transaction id that is covered by the state file.  Ids are
     reserved in batches so that a transaction does not wait for two fsyncs.
     After a crash the ids up to this value may be skipped. */
  ulonglong trx_id_reserved = 0;

  // Each time a write into a table starts, WARP hands out 
  // a set of 10000 rowid values, and this counter is 
  // incremented by 10000.  If a transaction runs out of
  // rowid values, it can request another batch of 10000
  // more.  Since rowid values are 64 bit, handing out 
  // in 10000 row batches is fine.  This value is persisted
  // between database restarts.
  uint64_t next_rowid = 1;

  /* The row ids up to this one are reserved in the state file: the file
     has this value, the ids below it are handed out from memory
     (get_next_rowid_batch).  The state file is written, twice and with
     fsync, under the mutex of the state: writing it for every batch of row
     ids made every connection that loads rows wait for it (two thirds of
     the time of a parallel load).  After a crash the row ids go on from the
     reserved one: at most WARP_ROWID_RESERVE of them are never used. */
  uint64_t rowid_reserved = 0;

  /* this is used to read/write on disk state */
  struct on_disk_state {
    public:
    uint64_t version;
    uint64_t next_trx_id;
    uint64_t next_rowid;
    uint64_t state_counter;
  };

  // handle to the warp state
  FILE* fp = NULL;

  //rowid, warp_lock object
  std::unordered_multimap<uint64_t, warp_lock> row_locks;
  /* trx_id, the rows it has entries for in row_locks (a row may repeat;
     an entry may be gone already).  free_locks() looks at these rows
     only, not at the locks of every transaction.  Protected by lock_mtx,
     like row_locks; every entry is added with add_row_lock(). */
  std::unordered_map<uint64_t, std::vector<uint64_t>> trx_lock_rowids;
  void add_row_lock(uint64_t rowid, const warp_lock &lock) {
    row_locks.emplace(rowid, lock);
    trx_lock_rowids[lock.holder].push_back(rowid);
  }
  
  // rowid, trx_id
  std::unordered_map<uint64_t, uint64_t> history_locks;
  /* Number of history locks created.  While it is zero no row has a history
     lock and a scan does not have to look for one for every row. */
  std::atomic<uint64_t> history_lock_count{0};
  /* how many history locks were ever created, and the state of the last
     cleanup: if neither changed there is nothing new to remove */
  uint64_t history_lock_inserts = 0;
  uint64_t history_cleaned_inserts = 0;
  uint64_t history_cleaned_oldest = 0;

  /* The transaction ids of all the transactions that exist, the read only
     ones too.  A history lock keeps the row it describes visible for the
     older transactions, so it can be removed when no transaction is older
     than the one that created it. */
  std::mutex active_trx_mtx;
  /* transaction id -> its horizon: the smallest id of the transactions whose
     changes it may not see (itself, or the oldest transaction of its
     snapshot_uncommitted).  A history lock is needed as long as a
     transaction has a horizon at or below the transaction of the lock. */
  std::map<uint64_t, uint64_t> active_trx;
  std::multiset<uint64_t> active_horizons;

  // write the current state to the state file
  void write();

  // checks the state of the on-disk state
  bool check_state();

  // reads the state from disk
  uint64_t get_state_and_return_version();

  // return false if shutdown file was not found
  bool was_shutdown_clean();

  // used to repair tables
  bool repair_tables();

  void write_clean_shutdown();

  

  public:
  /* One bit for each committed transaction (the bit number is the
     transaction id).  This replaces the list of the committed transactions
     that was kept in memory, which grew with every transaction. */
  sparsebitmap* commit_bitmap = NULL;
  sparsebitmap* delete_bitmap = NULL;

  /* The transactions that are open for writes, they may commit or roll
     back.  A transaction that is neither open nor has its bit set in the
     commit bitmap rolled back, or did not write.  The set only has the
     transactions that exist at the moment, protected by commit_mtx. */
  std::unordered_set<uint64_t> open_trx;

  /* true if the transaction committed */
  bool is_trx_committed(uint64_t trx_id) {
    /* the pending ones first: a commit is taken off that list after its bit
       was set */
    if(pending_commit_count.load(std::memory_order_acquire) != 0 &&
       is_pending_commit(trx_id)) {
      return true;
    }
    return commit_bitmap != NULL && commit_bitmap->is_set(trx_id);
  }

  /* The commits of warp_sync_commit = OFF: the transaction is committed
     (visible) at once, its bit in the commit bitmap is written when its rows
     are durable (sync_round).  pending_partitions are the partitions that
     were written without waiting for the disk. */
  std::mutex durable_mtx;
  std::set<std::string> pending_partitions;
  std::vector<uint64_t> pending_commit_order;
  std::unordered_set<uint64_t> pending_commits;
  std::atomic<uint64_t> pending_commit_count{0};
  std::mutex round_mtx;
  std::condition_variable syncer_cv;
  bool syncer_stopping = false;
  bool syncer_interval_changed = false;
  std::thread syncer;
  bool is_pending_commit(uint64_t trx_id);
  void add_pending_partition(const std::string &part_dir);
  void add_pending_commit(uint64_t trx_id);
  bool has_pending();
  /* makes the pending partitions, then the pending commits, durable */
  void sync_round();
  void start_syncer();
  void stop_syncer();
  /* the transaction ended (commit or rollback) and is not open any more */
  void unregister_open_trx(uint64_t trx_id);
  /* converts the list of the committed transactions of older versions
     (commits.warp) to the bitmap */
  bool migrate_commit_list();
  
  // opens and reads the state file.  
  // if the on-disk version of data is older than the current verion
  // the database will be upgraded.  If the on disk version is newer
  // than the current version, this will assert and the database will
  // fail to start and MySQL will be crashed on purpose!
  // if shutdown was not clean, then table repair will be executed.
  warp_global_data();

  // called at database shutdown.  
  // Calls write() to persist the state to disk
  // writes the clean shutdown file
  ~warp_global_data();
  
  uint64_t get_next_rowid_batch(uint64_t count = WARP_ROWID_BATCH_SIZE);
  /* true if any row may have a history lock */
  bool has_history_locks() const {
    return history_lock_count.load(std::memory_order_acquire) != 0;
  }
  void add_history_lock(uint64_t rowid, uint64_t trx_id);
  /* removes the history lock of a delete that is rolled back */
  void remove_history_lock(uint64_t rowid, uint64_t trx_id);
  uint64_t history_lock_total() const {
    return history_lock_count.load(std::memory_order_acquire);
  }
  /* puts the transaction on the list of those that exist and takes its
     snapshot (warp_trx::snapshot_uncommitted) */
  void register_active_trx(warp_trx *trx);
  /* the snapshot of a statement of READ COMMITTED */
  void take_statement_snapshot(warp_trx *trx);
  /* sets the deletes of the commits that a crash interrupted */
  void redo_committed_deletes();
  void unregister_active_trx(uint64_t trx_id);
  /* the smallest horizon of the transactions that exist (see active_trx),
     UINT64_MAX if none */
  uint64_t oldest_active_trx();
  uint64_t active_trx_total();
  uint64_t get_next_trx_id();
  bool is_transaction_open(uint64_t check_trx_id);
  /* the transaction exists (read only ones too), see active_trx */
  bool is_trx_active(uint64_t trx_id);
  /* nobody can see the row any more, it is removed by the purge */
  bool is_row_purgeable(uint64_t rowid, uint64_t trx_id);
  void mark_transaction_closed(uint64_t trx_id);
  void register_open_trx(uint64_t trx);

  int create_lock(uint64_t lock_id, warp_trx* trx, int lock_type);

  /* counts the commits of transactions that deleted rows, before their
     deletes are in the delete bitmap (see warp_fk.h) */
  std::atomic<uint64_t> delete_commits{0};
  int unlock(uint64_t rowid, warp_trx* trx);
  int downgrade_to_history_lock(uint64_t rowid, warp_trx* trx);
  int free_locks(warp_trx* trx);
  /* the same for a transaction that has no warp_trx: a prepared XA
     transaction that was recovered (warp_xa.h) */
  void free_locks_of(uint64_t trx_id);
  /* the exclusive lock that a prepared transaction held on a row it updated
     or deleted, made again when the server starts (warp_xa_recover) */
  void restore_row_lock(uint64_t rowid, uint64_t trx_id);
  uint64_t get_history_lock(uint64_t rowid);
  void cleanup_history_locks();

};

//Initialized in the SE init function, destroyed when engine is removed
warp_global_data* warp_state;

//The MySQL table share functions
static WARP_SHARE *get_share(const char *table_name, TABLE* table_ptr);
static int free_share(WARP_SHARE *share); 

//Called when a transaction or statement commits.  A pointer to this
//function is registered on the hanlderton
int warp_commit(handlerton*, THD *, bool);

//Called when a transaction or statement rolls back
// A pointer to this function is registered on the hanlderton                       
int warp_rollback(handlerton *, THD *, bool);

//Called by the warp_state constructor to upgrade on disk tables when
//the on-disk version is older than the current version
int warp_upgrade_tables(uint16_t version);

// determines is a transaction_id is an open transaction
// used for UNIQUE check visibility during inserts
// and for REPEATABLE READ during scans
bool warp_is_trx_open(uint64_t trx_id);

bool has_empty_table(std::unordered_map<const char*, uint64_t>* table_counts);
warp_trx* warp_get_trx(handlerton* hton, THD* thd);

//This is the handler where the majority of the work is done.  Handles
//creating and dropping tables, TRUNCATE table, reading from indexes,
//scanning tables, inserts, updates, deletes, engine condition pushdown
struct warp_star_agg;  /* warp_star_agg.h */
struct warp_pj_plan;   /* warp_par_join.h */
struct warp_pa_plan;   /* warp_par_agg.h */

struct warp_table_lock_set;

/* The flags of the WARP tables, partitioned (ha_warp_part) or not.
   HA_NO_RANGE_RECHECK_IN_JOIN: a range of an index is a scan with the
   condition of the range (warp_index_cost_factor), so a table that the
   optimizer plans to scan for a join is scanned once for a hash join and not
   with a range that is planned again for every row of the other tables. */
static inline handler::Table_flags warp_table_flags() {
  return (HA_BINLOG_ROW_CAPABLE | HA_CAN_REPAIR |
          HA_NULL_IN_KEY | HA_GENERATED_COLUMNS |
          HA_CAN_INDEX_VIRTUAL_GENERATED_COLUMN | HA_DUPLICATE_POS |
          HA_NO_RANGE_RECHECK_IN_JOIN);
}

/* The threads that read partitions ahead of a scan (ha_warp::start_prefetch).
   A thread for every partition that is read ahead cost more than the read
   of a small partition: a scan that an index lookup makes for every row of a
   join (the dependent subquery of TPC-H Q2) started thousands of threads a
   second.  The threads of the pool are started once and wait for work; a
   task that no thread has started yet when the scan needs it is run by the
   scan itself (see warp_prefetch_slot), so a busy pool never makes a scan
   wait. */
class warp_prefetch_pool {
 public:
  static warp_prefetch_pool &instance() {
    static warp_prefetch_pool pool;
    return pool;
  }
  void submit(std::function<void()> task) {
    {
      std::lock_guard<std::mutex> guard(mtx);
      if(stopping) return;     // the slot is claimed and run by the scan
      if(workers.empty()) start();
      queue.push_back(std::move(task));
    }
    cv.notify_one();
  }
  /* called when the plugin is unloaded: the code of the threads goes away */
  void stop() {
    std::vector<std::thread> joined;
    {
      std::lock_guard<std::mutex> guard(mtx);
      stopping = true;
      joined.swap(workers);
    }
    cv.notify_all();
    for(auto &t : joined) t.join();
  }

 private:
  void start() {
    unsigned n = std::thread::hardware_concurrency();
    n = std::max(4u, std::min(n == 0 ? 8u : n, 64u));
    for(unsigned i = 0; i < n; ++i) {
      workers.emplace_back([this]() { run(); });
    }
  }
  void run() {
    for(;;) {
      std::function<void()> task;
      {
        std::unique_lock<std::mutex> lock(mtx);
        cv.wait(lock, [this]() { return stopping || !queue.empty(); });
        if(queue.empty()) return;   // stopping, nothing left to run
        task = std::move(queue.front());
        queue.pop_front();
      }
      task();
    }
  }
  std::mutex mtx;
  std::condition_variable cv;
  std::deque<std::function<void()>> queue;
  std::vector<std::thread> workers;
  bool stopping = false;
};

/* What the server adds to the cost of a scan of the table: the evaluation of
   the conditions for every row, and about 2.  A scan of WARP reads only the rows
   that its conditions select, with the same bitmap indexes as a range or a
   lookup with constants, and it is the one that runs in parallel: these must
   not look cheaper because they return fewer rows. */
inline double warp_rows_of_scan_cost(const TABLE *table) {
  return table->cost_model()->row_evaluate_cost((double)table->file->stats.records) + 3.0;
}

/* is this the cost of one lookup with constants?  The number of its rows is the
   estimate of the range optimizer. */
inline bool warp_is_constant_lookup(const TABLE *table, uint index, double rows) {
  return table->quick_keys.is_set(index) && (double)table->quick_rows[index] == rows;
}

/* The cost of a lookup, which is cost without a limit.  The server limits
   it with worst_seek_times (find_worst_seeks), before it knows which lookups
   have constants: that limit has the rows of a scan in it, for them, and the
   other lookups get their own limit here, the one without the rows. */
inline double warp_lookup_cost(const TABLE *table, uint index, double rows, double cost,
                               double worst_of_table, double worst_of_two, double scan_time) {
  if(warp_is_constant_lookup(table, index, rows)) return cost + warp_rows_of_scan_cost(table);
  const double scan = scan_time * table->cost_model()->page_read_cost(1.0);
  return std::min(cost, std::max(std::min(worst_of_table, 3.0 * scan), worst_of_two));
}

class ha_warp : public handler {
  /* MySQL lock - Fastbit has its own internal mutex implementation.  This is used to protect the share.*/
  THR_LOCK_DATA lock; 

  /* Shared lock info */
  WARP_SHARE *share;  

 /* used in visibility checks */
 uint64_t last_trx_id = 0;
 bool is_trx_visible = false;
 //warp_trx* current_trx = NULL;
 public:
 WARP_SHARE* get_warp_share();

 private:
  // used in combination with THDVAR partition_filter
  // to limit the partition scanned by a query
  std::string partition_filter_alias;
  std::string partition_filter_partition_name;
  /* the files of every partition as they were when the scan listed the
     partitions: a partition that is still the same is not read again */
  std::unordered_map<std::string, std::string> scan_part_sigs;
  ibis::part *scan_liga_part = nullptr;

  ibis::partList* partitions = NULL;
  ibis::partList::iterator part_it;
  /* the scan reads the partitions one after the other, without a join.  A
     member: a global is changed by the scans of the other connections */
  bool full_partition_scan = false;

  void update_row_count();
  int reset_table();
  int encode_quote(uchar *buf);
  int set_column_set(); 
  //int set_column_set(uint32_t idxno);
  int find_current_row(uchar *buf, ibis::table::cursor* cursor);
 public:
  void register_cursor(ibis::table::cursor *cursor, ibis::table *rows);
  void read_row_ids(ibis::table::cursor *cursor, uint64_t &rowid, uint64_t &trx_id);
 private:
  ibis::table::cursor *pos_cursor = nullptr;   // the cursor that pos_c and pos_n are the positions of
  std::vector<int> pos_c, pos_n;               // by field index: position of c<i>, n<i> (-1: none)
  int pos_r = -1, pos_t = -1;                  // positions of the row id r and the transaction id t
  /* The arrays of the values of the registered cursor (the columns of an
     in-memory ibis::bord), by field index; nullptr: read through the cursor.
     Reading a string through the cursor constructs a std::ostringstream,
     looks the column up by its name and copies the value, for every value
     (a DECIMAL is stored as a string). */
  std::vector<const std::vector<std::string> *> dir_str;       // c<i> of a column of strings (ibis::TEXT)
  std::vector<const ibis::array_t<unsigned char> *> dir_null;  // n<i>
  const ibis::array_t<uint64_t> *dir_r = nullptr, *dir_t = nullptr;
  uint64_t dir_rows = 0;                       // the rows of the table of the cursor
  /* An index lookup of one integer value of the first column of the key:
     the partitions whose values of the column do not contain it are not
     opened (see warp_partition_may_contain) */
  int prune_field = -1;
  double prune_value = 0;
  /* The partitions that the index lookups of the statement opened, by
     directory, with the signature they had: the next lookup of the statement
     uses them again instead of reading their metadata again (a dependent
     subquery looks up the same partitions for every outer row).  They are
     freed when the statement ends. */
  std::unordered_map<std::string, std::pair<std::string, ibis::part *>> lookup_parts;
  std::unordered_set<ibis::part *> lookup_owned;
  bool lookup_scan = false;   // the scan is an index lookup of pruned partitions: nothing is read ahead
  void clear_lookup_parts();
  int find_current_row_impl(uchar *buf, ibis::table::cursor* cursor);
  int create_writer(TABLE *table_arg);
  void load_partition_rows();
  uint64_t claim_writer_partition();
  uint64_t table_row_count();
  int drop_buffered_rows();
  int write_buffered_rows_to_disk();
  /* write_row does its work in write_row_impl so that exceptions thrown by
     FastBit are turned into handler errors */
  int write_row_impl(uchar *buf);
  void foreground_write();
  int append_column_filter(const Item* cond, std::string& push_where_clause); 
 public:
  /* the condition as a FastBit condition, true if it was pushed */
  bool push_filter(const Item *cond, std::string &where) { return append_column_filter(cond, where) == 1; }
 private:

  /* Index lookups.  An index of a WARP table is only declared: a lookup
     restarts the scan of the table with the condition of the statement
     (push_where_clause) and a condition made from the key. */
  bool make_key_condition(const key_range *start_key, const key_range *end_key,
                          bool eq_range, std::string &condition);
  int start_index_scan(const std::string &key_condition);
  int end_scan(bool finish);
  /* the condition of the statement, saved by index_init */
  std::string index_base_where = "";
  bool index_scan_open = false;
  bool index_scan_mode = false;
  void maintain_indexes(const char* datadir);

  /* The rows of the table by key, for the lookups of a statement that makes
     many of them: every lookup is a scan of its own otherwise.  The rows are
     the ones of a scan with the condition of the statement, read once (see
     lookup_cache_build).  The cache is of one statement, one index and one
     set of columns. */
  struct warp_lookup_cache {
    bool built = false;
    bool disabled = false;        // the rows do not fit, or the scan failed
    uint index = MAX_KEY;
    std::string base_where;
    uint64_t lookups = 0;         // lookups of the statement that could have used it
    std::vector<bool> columns;    // the columns that the rows have
    size_t row_size = 0;          // the row id and the record
    std::vector<uchar> rows;
    std::unordered_map<std::string, std::vector<uint32_t>> keys;
    const std::vector<uint32_t> *hit = nullptr;   // the rows of the last lookup
    size_t hit_pos = 0;
    void clear() {
      built = false;
      disabled = false;
      index = MAX_KEY;
      base_where.clear();
      lookups = 0;
      columns.clear();
      row_size = 0;
      std::vector<uchar>().swap(rows);
      std::unordered_map<std::string, std::vector<uint32_t>>().swap(keys);
      hit = nullptr;
      hit_pos = 0;
    }
  };
  warp_lookup_cache lookup_cache;
  /* The rows of a range or of a lookup, in the order of the key.  A scan
     returns them in the order of the table.  The indexes do not claim
     HA_READ_ORDER, but the LooseScan strategy for semijoins reads any index in
     its order (index_init with sorted). */
  struct warp_sorted_rows {
    bool active = false;
    /* the columns that the statement reads, the ones of the key first */
    std::vector<Field *> fields;
    size_t key_fields = 0;
    /* a row: the row id, the NULL bits, and the values without unused bytes */
    std::vector<uchar *> rows;
    size_t pos = 0;
    std::vector<std::unique_ptr<uchar[]>> blocks;
    size_t block_left = 0;
    uchar *block_pos = nullptr;
    uchar *alloc(size_t n) {
      if(n > block_left) {
        const size_t size = std::max<size_t>(n, blocks.empty() ? 16384 : 1048576);
        blocks.emplace_back(new uchar[size]);
        block_pos = blocks.back().get();
        block_left = size;
      }
      uchar *p = block_pos;
      block_pos += n;
      block_left -= n;
      return p;
    }
    void clear() {
      active = false;
      pos = 0;
      fields.clear();
      std::vector<uchar *>().swap(rows);
      std::vector<std::unique_ptr<uchar[]>>().swap(blocks);
      block_left = 0;
      block_pos = nullptr;
    }
  };
  warp_sorted_rows sorted_rows;
  bool index_sorted = false;
  int first_index_row(uchar *buf);
  int next_sorted_row(uchar *buf);
  bool lookup_cache_usable(const uchar *key, key_part_map keypart_map,
                           enum ha_rkey_function find_flag);
  bool lookup_cache_build(uchar *buf);
  int lookup_cache_next(uchar *buf, int not_found);

  /* Look ahead: while the connection thread returns the rows of one
     partition, the next partitions are opened and selected (read and
     decompressed) by threads of the statement's thread budget.  Nothing
     is prefetched when the budget has no thread to spare. */
  struct prefetched_partition {
    ibis::table* base_table = NULL;
    ibis::table* filtered_table = NULL;
  };
  /* A partition that is read ahead: the task is run once, by a thread of
     the pool or by the scan when it needs the partition first (whichever
     claims it). */
  struct prefetch_slot {
    std::shared_ptr<std::atomic<bool>> claimed;
    std::shared_ptr<std::packaged_task<prefetched_partition()>> task;
    std::future<prefetched_partition> result;
    std::shared_ptr<ibis::util::ThreadBudget> budget;
  };
  std::map<std::string, prefetch_slot> prefetched_partitions;
  std::shared_ptr<ibis::util::ThreadBudget> thread_budget;
  bool start_prefetch(const std::string& datadir);
  void prefetch_following_partitions();
  bool take_prefetched(const std::string& datadir, ibis::table** base,
                       ibis::table** filtered);
  void discard_prefetched();
  void release_scanned_table();
  /* The scan of the table is registered while it runs, so that partitions
     are not merged under it (see warp_scan_gate) */
  std::shared_ptr<warp_table_lock_set> scan_lease;
  void acquire_scan_lease();
  void release_scan_lease();
  void open_deleted_bitmap(int lock_mode = LOCK_SH);
  void close_deleted_bitmap();
  bool is_deleted(uint64_t rowid);
  int open_trx_log();
  int close_trx_log();

  bool lock_in_share_mode = false;
  bool lock_for_update = false;
  /* the row ids this handler has not used yet are local_next_rowid,
     local_next_rowid - 1 .. , local_rowids_left of them */
  uint64_t local_next_rowid = 0;
  uint64_t local_rowids_left = 0;

  //std::string unique_check_where_clause = "";
  //bool table_checked_unique_keys = false;
  //bool table_has_unique_keys = false;
  //String key_part_tmp;
  //String key_part_esc;
  //bool has_unique_keys();
  //void make_unique_check_clause();
  //uint64_t lookup_in_hash_index(const uchar*, key_part_map, ha_rkey_function);
  bool bitmap_merge_join_executed = false;

  int bitmap_merge_join();
  void cleanup_pushdown_info();

  bool close_in_extra = false;

  /* These objects are used to access the FastBit tables for tuple reads.*/ 
  ibis::table*         base_table         = NULL; 
  ibis::table*         filtered_table     = NULL;
  ibis::table::cursor* cursor             = NULL;
  //ibis::table*         idx_filtered_table = NULL;
  //ibis::table::cursor* idx_cursor         = NULL;

  /* These objects are used by WARP to add functionality to Fastbit
     such as deletion/update of rows and transactions
  */    
  FILE*                insert_log         = NULL; 

  /* WHERE clause constructed from engine condition pushdown */
 public:
  std::string          push_where_clause  = "";

  /* A comparison of an integer column of the table with a value of the query
     block around a subquery (WHERE ps_partkey = p_partkey in a correlated
     subquery).  The value is the same for all the rows of one execution of
     the subquery, so a scan that starts for an execution only has to look for
     the rows that have it.  MySQL keeps evaluating the condition: the
     parameters only make the scan return fewer rows. */
  struct warp_outer_param {
    uint field_index;
    bool nullable;
    bool col_unsigned;
    bool bigint;
    const char *op;
    Item *value;
  };
  std::vector<warp_outer_param> outer_params;
  /* A subquery that is materialized once and read by the key of a column of
     another WARP table: the scan of this table is limited to the keys that the
     other table has (see warp_try_semi_keys) */
  struct warp_semi_in {
    TABLE *outer_table = nullptr;   // the table whose column is the key of the lookup
    uint outer_col = 0;             // its column
    TABLE *inner_table = nullptr;   // the table that is limited to the keys
    uint inner_col = 0;             // the column of this table that is materialized
    bool null_safe = false;         // compared with <=>: NULL is one of the keys
    /* the other table is a derived table that MySQL materializes once (the
       path that materializes it): its keys are read from its rows when the
       scan of this table starts (derived_keys_of) */
    AccessPath *derived_path = nullptr;
    std::shared_ptr<std::vector<int64_t>> derived_keys;   // ascending and unique, once read
    bool derived_failed = false;
  };
  /* the keys that the scan may be limited to: the one with the fewest keys is
     the one that is used (semi_in, semi_pick_keys), see semi_pick */
  std::vector<std::shared_ptr<warp_semi_in>> semi_candidates;
  /* a scan that reads the whole table: the keys of the other tables are not
     read to limit it (warp_star_build_dim) */
  bool semi_skip = false;
  bool small_table(uint64_t rows) { return table_row_count() < rows; }
  std::shared_ptr<warp_semi_in> semi_in;
  std::shared_ptr<std::vector<int64_t>> semi_pick_keys;
  void semi_pick();
  bool semi_values_of(const std::shared_ptr<warp_semi_in> &candidate, std::vector<int64_t> *keys, uint64_t max_keys);
  bool semi_keys_of(const std::shared_ptr<warp_semi_in> &candidate, std::vector<int64_t> *keys, uint64_t max_keys);
  bool derived_keys_of(const std::shared_ptr<warp_semi_in> &candidate, std::vector<int64_t> *keys, uint64_t max_keys);
  /* more keys than a condition of the scan can list: each partition lists the
     keys that are in the range of its values (see where_for_partition) */
  std::shared_ptr<std::vector<int64_t>> semi_keys;
  std::string where_for_partition(const std::string &dir);
  /* push_where_clause and the parameters for the scan that is started */
  std::string          scan_where         = "";
  void collect_outer_params(const Item *cond);
  void make_scan_where();
  std::string semi_key_condition();
  bool semi_key_values(std::vector<int64_t> *keys, uint64_t max_keys);

 private:
  int64_t pushdown_table_count = 0;
  
  
  std::unordered_map<std::string, std::vector<uint32_t>*> matching_ridset;
  std::vector<uint32_t>* current_matching_ridset=NULL;
  std::vector<uint32_t>::iterator current_matching_ridset_it;

  //FIXME?:
  // This could totally break if a dimension table has more than ~4B rows!
  // I doubt anybody is going to try to do that with WARP so I am leaving
  // this as it is until somebody complains!  Will put a note in the 
  // release notes :)
  std::set<uint64_t>::iterator current_matching_dim_ridset_it;
  std::set<uint64_t>* current_matching_dim_ridset=NULL;

  uint32_t rownum = 0;
  uint32_t running_join_threads = 0;
  /* Set by the join worker threads (or the scan) when a partition could not
     be processed, for example because the FastBit cache is too small.
     Results are incomplete in that case, so the scan must fail. */
  std::atomic<int> join_error{0};
  /* rnd_next does its work in rnd_next_impl so that exceptions thrown by
     FastBit are turned into handler errors */
  int rnd_next_impl(uchar *buf);
  void wait_for_join_threads();
  
  uint64_t fetch_count = 0;
  bool all_jobs_completed = false;
  uint32_t running_dimension_merges = 0;
  std::mutex dimension_merge_mutex;
  bool all_dimension_merges_completed = false;

  //static void warp_filter_table(ibis::mensa::table* filtered_table, std::string filter_column, std::vector<std::string>* batch, std::string push_where_clause, std::vector<uint64_t> matching_rowids, std::mutex* mtx, uint64_t* thread_count);
 
  fact_table_filter fact_table_filters;
  /* Join filters from earlier scans in this statement.  Dimension table
     scans may still refer to them, so they are freed at the end of the
     statement (cleanup_pushdown_info). */
  std::vector<std::pair<warp_filter_info*, std::unordered_map<uint64_t, uint64_t>*>>
      retired_fact_table_filters;
  /* True when the scan uses the FastBit table and cursor owned by the
     table's pushdown information, which frees them at statement end. */
  bool scan_uses_pushdown_tables = false;

  // used for index lookups
  //std::string          idx_where_clause   = "";
  //ibis::qExpr*         idx_qexpr;
  
  /* This object is used to append tuples to the table */
  ibis::tablex* writer = NULL;

  /* A list of row numbers to delete (filled in by delete_row) */
  std::vector<uint64_t> deleted_rows;

  /* this is always the rowid of the current row */
  uint64_t current_rowid = 0;  
  /* the number of rows of the table, before warp_adjust_table_stats_for_joins
     lowers stats.records for a statement (see info) */
  ha_rows unadjusted_records = 0;

  /* a SELECT lists of the columns that have been fetched for the current query */
  std::string column_set = "";
  //std::string index_column_set = "";

  /* temporary buffer populated with CSV of row for insertions*/
  String buffer;

  /* storage for BLOBS */
  MEM_ROOT blobroot; 

  /* set to true if the table has deleted rows */
  bool has_deleted_rows = false;
  
 public:
  /* A partition of a partitioned table (see ha_warp_part).  It is not a
     table of its own for the join pushdown and the statistics of joins:
     its pushdown information is kept under its own name (pd_alias, the
     alias of the table followed by pd_alias_suffix), which the conditions
     on the table (they name its alias) never find. */
  bool is_partition_child = false;
  std::string pd_alias_suffix;
  /* the key of the pushdown information of this handler, written by
     pd_alias() (it is the key that the information was stored under).
     cleanup_pushdown_info() reads it instead of making a new key: the
     table reference that the key is made from belongs to the statement
     that stored the information, and it is gone when the statement is
     over.  LOCK TABLES keeps a table open past the statements that read
     it, and the reference of its handler can be a dangling pointer then. */
  mutable std::string pd_key;
  std::string pd_alias() const {
    pd_key = warp_pd_key(table->pos_in_table_list, table->alias) + pd_alias_suffix;
    return pd_key;
  }
  friend class ha_warp_part;

  /* UNIQUE and PRIMARY KEY, see check_unique_keys */
  /* the row that an update replaces, it is not a duplicate of the new one */
  uint64_t unique_exclude_rowid = 0;
  /* the key of the last duplicate, info(HA_STATUS_ERRKEY) returns it */
  uint dup_key_nr = (uint)-1;
  /* REPLACE and INSERT ... ON DUPLICATE KEY UPDATE read the row of a
     duplicate key (HA_EXTRA_WRITE_CAN_REPLACE, HA_EXTRA_INSERT_WITH_UPDATE) */
  bool dup_row_is_read = false;
  /* the rows of this handler that are buffered, not on disk yet */
  std::unordered_set<uint64_t> buffered_rowids;
  bool has_unique_keys() const;
  std::string unique_key_columns(uint key_nr) const;
  bool unique_key_image(uint key_nr, const uchar *record, std::string *image) const;
  uint64_t unique_key_lock(uint key_nr, const uchar *record) const;
  bool unique_key_is_null(uint key_nr, const uchar *record) const;
  int lock_unique_keys(const uchar *record);
  int check_unique_keys(uchar *record);
  void remember_unique_keys(const uchar *record);
  bool unique_keys_are_generated(const uchar *record);
  bool build_unique_cache();
  bool unique_row_exists(uint64_t rowid, uint64_t trx_id);

  /* FOREIGN KEY, see warp_fk.h */
  bool fk_check_handler() const;
  bool fk_lookup_is_unique(key_part_map keypart_map) const;
  int fk_unique_lookup(uchar *buf, const uchar *key, key_part_map keypart_map);
  bool fk_looks_for_children() const;
  int fk_lock(const uchar *record, key_part_map keypart_map, int lock_type);
  int fk_lookup(uchar *buf, const uchar *key, key_part_map keypart_map);
  int fk_flush_other_handlers();
  int fk_scan_first(uchar *buf, const std::string &condition);
  int fk_scan_start();
  int fk_scan_next(uchar *buf);
  int fk_scan_row(uint64_t rowid, uint64_t trx_id, bool *exists);
  /* the keys that this statement has found and locked */
  std::unordered_set<std::string> fk_found;
  uint64_t fk_found_trx = 0;
  uint64_t fk_found_query = 0;
  uint64_t fk_found_deletes = 0;
  uint fk_found_index = 0;
  /* the open index scan looks for the rows of a foreign key */
  bool fk_scan = false;
  std::string fk_condition;
  bool fk_scan_again = false;
  bool fk_saw_deleted = false;
  uint64_t fk_scan_delete_commits = 0;
  std::unordered_set<uint64_t> fk_open_writers;
  /* the columns that find_current_row reads instead of the ones of the
     statement, when it is set */
  const MY_BITMAP *decode_only = nullptr;

  /* AUTO_INCREMENT, see get_auto_increment */
  uint64_t autoinc_reserved_end = 0;
  void load_autoinc();
  void save_autoinc();
  void autoinc_value_written(const uchar *record);
  uint64_t autoinc_next_value();
  void get_auto_increment(ulonglong offset, ulonglong increment,
                          ulonglong nb_desired_values, ulonglong *first_value,
                          ulonglong *nb_reserved_values) override;
  void release_auto_increment() override;
  void update_create_info(HA_CREATE_INFO *create_info) override;

  ha_warp(handlerton *hton, TABLE_SHARE *table_arg);
  handlerton* warp_hton;
  ~ha_warp() {
    //free_root(&blobroot, MYF(0));
    blobroot.ClearForReuse();
  }
 
  const char *table_type() const { return "WARP"; }
 
  ulonglong table_flags() const {
    // return (HA_NO_TRANSACTIONS | HA_NO_AUTO_INCREMENT | HA_BINLOG_ROW_CAPABLE | HA_CAN_REPAIR);
    /* Generated columns, stored and virtual, are stored like the other
       columns: the server computes all of them for an insert, and for an
       update the ones that change (and the indexed virtual ones), the others
       are read back with the row.  A condition or an index on a virtual
       column, such as the hidden column of a functional index, is evaluated
       on the stored values.  The server computes the virtual columns again
       after a row is read (WARP has no index-only reads). */
    return warp_table_flags();
  }
 
  uint max_record_length() const { return 0; }
  /* the indexes of a WARP table are declarations: a lookup through one
     is a scan with a condition made from the key, see ha_warp::index_read_map */
  uint max_keys() const { return 64; }
  uint max_key_parts() const { return 16; }
  uint max_key_length() const { return 3072; }
  uint max_supported_keys() const { return 64; }
  uint max_supported_key_length() const { return 3072; }
  uint max_supported_key_part_length(
      HA_CREATE_INFO *create_info MY_ATTRIBUTE((unused))) const {
    return 3072;
  }

  /*
     Called in test_quick_select to determine if indexes should be used.
   */
  /* An index is read at twice the cost of a scan of the table, whatever the
     number of rows: the engine evaluates the index like a scan, see
     warp_scan_rows_per_cost. */
  virtual double read_time(uint index, uint ranges, ha_rows rows) override {
    const ulong per_cost = table != nullptr && table->in_use != nullptr
                               ? THDVAR(table->in_use, scan_rows_per_cost) : 0;
    if(per_cost == 0) {
      return handler::read_time(index, ranges, rows);
    }
    return (double)THDVAR(table->in_use, index_cost_factor) * scan_time() +
           warp_rows_of_scan_cost(table) / table->cost_model()->page_read_cost(1.0);
  }
  /* A lookup through an index (the optimizer asks for the cost of a number of
     separate accesses, and for the most that a lookup can cost) costs two
     scans of the table, however few rows it finds: it is evaluated like a
     scan, and a join with a lookup for every row is slower than a hash join. */
  virtual double page_read_cost(uint index, double reads) override {
    const ulong per_cost = table != nullptr && table->in_use != nullptr
                               ? THDVAR(table->in_use, scan_rows_per_cost) : 0;
    if(per_cost == 0) {
      return handler::page_read_cost(index, reads);
    }
    const double factor = (double)THDVAR(table->in_use, index_cost_factor) * scan_time();
    return warp_lookup_cost(table, index, reads, std::max(reads, 1.0) * factor,
                            std::max((double)stats.records / 10, 1.0) * factor, 2.0 * factor,
                            scan_time());
  }
  virtual double worst_seek_times(double reads) override {
    const ulong per_cost = table != nullptr && table->in_use != nullptr
                               ? THDVAR(table->in_use, scan_rows_per_cost) : 0;
    if(per_cost == 0) {
      return handler::worst_seek_times(reads);
    }
    /* the server limits page_read_cost with it, see warp_lookup_cost */
    return std::max(reads, 1.0) * (double)THDVAR(table->in_use, index_cost_factor) * scan_time() +
           warp_rows_of_scan_cost(table);
  }
  virtual double index_only_read_time(uint index, double records) override {
    const ulong per_cost = table != nullptr && table->in_use != nullptr
                               ? THDVAR(table->in_use, scan_rows_per_cost) : 0;
    if(per_cost == 0) {
      return handler::index_only_read_time(index, records);
    }
    return (double)THDVAR(table->in_use, index_cost_factor) * scan_time() +
           (warp_is_constant_lookup(table, index, records)
                ? warp_rows_of_scan_cost(table) / table->cost_model()->page_read_cost(1.0) : 0.0);
  }
  virtual double scan_time() {
    //return (double)(stats.records + stats.deleted) / 20.0 + 10;
    const ulong per_cost = table != nullptr && table->in_use != nullptr
                               ? THDVAR(table->in_use, scan_rows_per_cost) : 0;
    if(per_cost > 0) {
      return (double)stats.records / (double)per_cost;
    }
    return 1.0/(stats.records > 0 ? stats.records : 1);
  }

  /* The next method will never be called */
  virtual bool fast_key_read() { return 1; }
  ha_rows estimate_rows_upper_bound() { return HA_POS_ERROR; }

  int open(const char *name, int mode, uint open_options,
           const dd::Table *table_def);
  int close(void);

  
  const char **bas_ext() const ;
  int write_row(uchar *buf);
  int update_row(const uchar *old_data, uchar *new_data);
  int delete_row(const uchar *buf);
  int rnd_init(bool scan = 1);
  int rnd_init_impl(bool scan);
  /* aggregation inside the engine, see warp_star_agg.h.  The plan is made in
     push_to_engine, the result is computed by rnd_init and returned one
     group per row by rnd_next. */
  std::shared_ptr<warp_star_agg> star_agg;
  /* An error that the engine has reported itself (my_error) is not replaced
     by the generic message of the handler. */
  void print_error(int error, myf errflag) override;
  /* a read that locks rows (FOR UPDATE, LOCK IN SHARE MODE) */
  bool locks_rows_on_read() const { return lock_in_share_mode || lock_for_update; }
  bool star_agg_run();
  int star_agg_next(uchar *buf);
  /* join of tables inside the engine, see warp_par_join.h.  The plan is made
     in push_to_engine, the result is computed by rnd_init and returned one
     joined row per call of rnd_next (the rows of the other tables are
     written to their records). */
  std::shared_ptr<warp_pj_plan> par_join;
  int pj_run();
  bool pj_collect_keys(TABLE *table, uint field, std::vector<int64_t> *keys);
  int pj_next(uchar *buf);
  int pj_next_row(uchar *buf);
  void pj_close();
  /* A table that the engine joins to the probe table is still a table of the
     plan that MySQL runs (it reads the columns of the rows that it buffers,
     for example when a hash join spills to disk, from the tables of the
     plan): it is scanned, and the scan returns the row that the join has
     chosen (one row for every row of the probe table). */
  std::shared_ptr<warp_pj_plan> pj_follower;
  int pj_follower_level = 0;
  bool pj_follower_pending = false;
  int pj_follower_next(uchar *buf);
  bool pj_following() const;
  /* the table is a table of a join that the engine is making now: its scans
     are the scans of the table (see warp_pj_running) */
  bool pj_suspended() const { return !warp_pj_running.empty() && warp_pj_table_is_running(table); }
  /* aggregation of the rows of the table inside the engine, see warp_par_agg.h */
  std::shared_ptr<warp_pa_plan> par_agg;
  int pa_run();
  int pa_next(uchar *buf);
  /* the engine join reads the table for its hash table (see rnd_init) */
  bool pj_plain_scan = false;
  /* the identity of the row that the handler returned last (position, rnd_pos) */
  uint64_t pj_rowid() const { return current_rowid; }
  /* the rows of a scan do not depend on the rows of other tables */
  bool pj_scan_is_plain() const { return semi_candidates.empty() && outer_params.empty(); }
  void pj_set_rowid(uint64_t rowid) { current_rowid = rowid; }
  int rnd_next(uchar *buf);
  int rnd_pos(uchar *buf, uchar *pos);
  bool check_and_repair(THD *thd);
  int check(THD *thd, HA_CHECK_OPT *check_opt);
  bool is_crashed() const;
  int rnd_end();

  /* count(*) without a condition: reads only the transaction id and row id
     columns instead of fetching every row, see ha_warp::records */
  int records(ha_rows *num_rows) override;
  bool count_visible_rows(ha_rows *num_rows);
  int repair(THD *thd, HA_CHECK_OPT *check_opt);
  int optimize(THD *thd, HA_CHECK_OPT *check_opt);
  /* This is required for SQL layer to know that we support autorepair */
  bool auto_repair() const { return 1; }
  void position(const uchar *record);
  int info(uint);
  int extra(enum ha_extra_function operation);
  int flush_statement_rows();
  bool table_is_open_twice() const;
  int reset() override {
    /* end of the statement: the rows it wrote that are still buffered */
    const int flush_rc = flush_statement_rows();
    dup_row_is_read = false;
    /* end of the statement: what was pushed down for it is not valid for the
       next one */
    push_where_clause = "";
    scan_where = "";
    outer_params.clear();
    semi_in.reset();
    semi_candidates.clear();
    semi_pick_keys.reset();
    par_join.reset();
    par_agg.reset();
    pj_follower.reset();
    pj_follower_pending = false;
    clear_lookup_parts();
    lookup_cache.clear();
    return flush_rc;
  }
  int delete_all_rows(void);
  bool row_replaced_while_locking(uint64_t rowid, warp_trx *trx);
  bool reads_latest(const warp_trx *trx) const;
  int recreate_table(void);
  int create(const char *name, TABLE *form, HA_CREATE_INFO *create_info,
             dd::Table *table_def);
  bool check_if_incompatible_data(HA_CREATE_INFO *info, uint table_changes);
  /* Adding, dropping and renaming indexes only changes the definition of the
     table: the indexes are declarations (see ha_warp::make_key_condition) and
     the data is not touched. */
  enum_alter_inplace_result check_if_supported_inplace_alter(
      TABLE *altered_table, Alter_inplace_info *ha_alter_info) override;
  /* Columns are added, dropped and moved in place, see warp_alter.h */
  bool prepare_inplace_alter_table(TABLE *altered_table,
                                   Alter_inplace_info *ha_alter_info,
                                   const dd::Table *old_table_def,
                                   dd::Table *new_table_def) override;
  bool inplace_alter_table(TABLE *altered_table,
                           Alter_inplace_info *ha_alter_info,
                           const dd::Table *old_table_def,
                           dd::Table *new_table_def) override;
  bool commit_inplace_alter_table(TABLE *altered_table,
                                  Alter_inplace_info *ha_alter_info,
                                  bool commit, const dd::Table *old_table_def,
                                  dd::Table *new_table_def) override;
  struct warp_alter_ctx *alter_ctx = nullptr;
  int delete_table(const char *table_name, const dd::Table *);
  warp_trx* create_trx(THD* thd);
  int external_lock(THD *thd, int lock_type);
  int start_stmt(THD *thd, thr_lock_type lock_type);
  warp_trx* begin_statement(THD* thd, bool write_lock);
  warp_trx* trx_for_write();
  int register_trx_with_mysql(THD* thd, warp_trx* trx);
  bool is_trx_visible_to_read(uint64_t row_trx_id);
  bool is_row_visible_to_read(uint64_t rowid);
  void start_bulk_insert(ha_rows rows);
  int end_bulk_insert();
  
  //int truncate(dd::Table *);
  THR_LOCK_DATA **store_lock(THD *thd, THR_LOCK_DATA **to,
                             enum thr_lock_type lock_type);

  /*
    These functions used to get/update status of the handler.
    Needed to enable concurrent inserts.
  */
  void get_status();
  void update_status();
  /* the rows of an index lookup are not in the order of the key */
  /* The rows of a key are in the order of the files, which is not the one of the
     row ids after an UPDATE or a purge: an index merge must sort the row ids */
  ulong index_flags(uint, uint, bool) const {
    return HA_READ_NEXT | HA_READ_RANGE | HA_KEY_SCAN_NOT_ROR;
  }
  
  // Functions to support indexing
  ha_rows records_in_range(uint idxno, key_range *min_key, key_range *max_key);
  int index_init(uint idxno, bool sorted);
  int index_next(uchar *buf);
  int index_next_same(uchar *buf, const uchar *key, uint keylen);
  int index_first(uchar *buf);
  int index_end();
  int index_read_map(uchar *buf, const uchar *key, key_part_map keypart_map,
                     enum ha_rkey_function find_flag);
  int index_read_idx_map(uchar *buf, uint idxno, const uchar *key,
                         key_part_map keypart_map,
                         enum ha_rkey_function find_flag);
  int read_range_first(const key_range *start_key, const key_range *end_key,
                       bool eq_range, bool sorted);
  int read_range_next();


  // Functions to support engine condition pushdown (ECP)
  //int engine_push(AQP::Table_access *table_aqp);
  const Item* cond_push(const Item *cond);
	
  int rename_table(const char * from, const char * to, const dd::Table* , dd::Table* );

  std::string explain_extra() const;

  const handlerton *hton_supporting_engine_pushdown() override { return warp_hton; }
  friend int warp_push_to_engine(THD *thd, AccessPath *, JOIN *);
};

#endif

