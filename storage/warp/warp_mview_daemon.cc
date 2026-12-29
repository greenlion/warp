/* Copyright (c) 2026, Justin Swanhart and contributors.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

/**
  @file storage/warp/warp_mview_daemon.cc

  The WARP_MVIEW daemon plugin: one background thread that reads the binary
  log of this server and keeps the SYNCHRONOUS materialized views (see
  sql/mview.h) up to date.

  Reader
  ------
  The thread reads the binary log files with Binlog_file_reader, never past
  MYSQL_BIN_LOG::get_binlog_end_pos() of the active file, and waits on the
  update condition of the binary log when it has caught up.  The end
  position is published when a commit group is flushed (or synced), which
  is BEFORE the storage engines commit.  Since the views are recomputed from
  the base tables, the thread must not look at the tables before those
  commits are done: after it has sampled the end position it acquires and
  releases the COMMIT metadata lock in shared mode (the lock FLUSH TABLES
  WITH READ LOCK uses to block commits; every committing transaction holds
  it from before the binary log write until after the engine commit).  When
  it is granted, every transaction up to the sampled position is committed
  in its engine.

  The changed rows of complete transactions are collected per base table, in
  binary log order, into a batch.  A batch is applied as soon as there is
  nothing more to read, or when it is big enough.

  Applying
  --------
  For every view, in one transaction of its own (the daemon's session does
  not write to the binary log):
    begin; apply the rows of the batch; [record the view's position];
    commit.
  Join views are recomputed by root key (see sql/mview.h); that is
  idempotent, so the batch may be replayed after a crash.  After all views
  are committed, the position of the reader is saved in the state file
  (datadir/warp_mview.state), which is the restart point.

  Aggregate views have one row per group and are changed by adding the
  deltas of the changed rows, or by computing the changed groups again; see
  "Aggregate views" below for the delta tables, the locking of the base
  tables ("pin") and the position each view records in its own transaction.

  Views the daemon has not followed continuously (new, recreated, changed
  from MANUAL, stale and refreshed by the user, or all of them when the
  saved position is lost) are "adopted" with a REFRESH MATERIALIZED VIEW,
  since rows may have changed between the snapshot of their contents and
  the position of the reader.
*/

#define MYSQL_SERVER 1
#define WARP_MVIEW_INTERNAL 1
#define LOG_COMPONENT_TAG "WARP_MVIEW"

#include "warp_mview.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <charconv>
#include <cinttypes>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <mysql/components/services/log_builtins.h>

#include "my_sys.h"
#include "my_thread.h"
#include "mysql/psi/mysql_mutex.h"
#include "mysql_com.h"
#include "mysqld_error.h"
#include "sql/binlog.h"
#include "sql/field.h"
#include "sql/binlog/decompressing_event_object_istream.h"
#include "sql/binlog_index.h"
#include "sql/binlog_reader.h"
#include "sql/log_event.h"
#include "sql/mdl.h"
#include "sql/mview.h"
#include "sql/mysqld.h"
#include "sql/mysqld_thd_manager.h"
#include "sql/protocol_classic.h"
#include "sql/sql_base.h"  // close_thread_tables
#include "sql/sql_class.h"
#include "sql/sql_lex.h"
#include "sql/sql_locale.h"  // my_locale_en_US
#include "sql/statement/ed_connection.h"
#include "sql/system_variables.h"
#include "sql/transaction.h"  // trans_commit_stmt

/* The error log service of this plugin (see log_builtins.h) */
static SERVICE_TYPE(registry) *reg_srv = nullptr;
SERVICE_TYPE(log_builtins) *log_bi = nullptr;
SERVICE_TYPE(log_builtins_string) *log_bs = nullptr;

/* sql/sql_plugin.cc: held by INSTALL PLUGIN and UNINSTALL PLUGIN from start
   to end */
extern mysql_mutex_t LOCK_plugin_install;

namespace warp_mview {

using namespace mysql::binlog::event;

/* ------------------------------------------------------------------ */
/* System variables                                                    */
/* ------------------------------------------------------------------ */

static bool sv_enabled = true;
static bool sv_adopt_refresh = true;
static unsigned long sv_batch_rows = 10000;
static unsigned long sv_batch_transactions = 1000;
static unsigned long sv_in_list_chunk_size = 1000;
static unsigned long sv_idle_wait_timeout = 1000; /* milliseconds */
static unsigned long sv_lock_wait_timeout = 60;   /* seconds */
static unsigned long sv_retry_limit = 3;
static unsigned long sv_apply_threads = 8;
static unsigned long sv_decode_threads = 8;
static unsigned long long sv_batch_memory = 1ULL << 30;
static unsigned long sv_pin_lock_wait_timeout = 1; /* seconds */
static unsigned long sv_pin_duty_percent = 10;
static unsigned long sv_pin_min_interval = 0; /* milliseconds */

static MYSQL_SYSVAR_BOOL(
    enabled, sv_enabled, PLUGIN_VAR_OPCMDARG,
    "Maintain the SYNCHRONOUS materialized views from the binary log. "
    "OFF pauses the daemon; it continues from its saved position when "
    "turned ON again.",
    nullptr, nullptr, true);

static MYSQL_SYSVAR_BOOL(
    adopt_refresh, sv_adopt_refresh, PLUGIN_VAR_OPCMDARG,
    "Run REFRESH MATERIALIZED VIEW once for every view the daemon has not "
    "followed continuously (a new or recreated view, a view changed to "
    "REFRESH SYNCHRONOUS, a stale view refreshed by the user).",
    nullptr, nullptr, true);

static MYSQL_SYSVAR_ULONG(
    batch_rows, sv_batch_rows, PLUGIN_VAR_RQCMDARG,
    "Number of changed rows of the tracked base tables after which the "
    "transactions read so far are applied. A batch is always applied when "
    "there is nothing more to read.",
    nullptr, nullptr, 10000, 1, 100000000, 0);

static MYSQL_SYSVAR_ULONG(
    batch_transactions, sv_batch_transactions, PLUGIN_VAR_RQCMDARG,
    "Number of transactions of the binary log after which the transactions "
    "read so far are applied.",
    nullptr, nullptr, 1000, 1, 100000000, 0);

static MYSQL_SYSVAR_ULONG(
    in_list_chunk_size, sv_in_list_chunk_size, PLUGIN_VAR_RQCMDARG,
    "Number of keys in the IN list of one statement of the daemon.", nullptr,
    nullptr, 1000, 1, 100000, 0);

static MYSQL_SYSVAR_ULONG(
    apply_threads, sv_apply_threads, PLUGIN_VAR_RQCMDARG,
    "Sessions that apply the changed rows of a batch to an aggregate "
    "materialized view whose base tables are all WARP tables, when the "
    "batch changed many rows of one table: every session loads batches of "
    "the changed rows and computes their part of the change of the view. "
    "1: the daemon applies the rows alone.",
    nullptr, nullptr, 8, 1, 64, 0);

static MYSQL_SYSVAR_ULONG(
    decode_threads, sv_decode_threads, PLUGIN_VAR_RQCMDARG,
    "Threads that decode the row events of a large transaction while the "
    "daemon reads the binary log; the rows of a transaction are taken in "
    "the order of its events.  1: the daemon decodes the rows alone.",
    nullptr, nullptr, 8, 1, 64, 0);

static MYSQL_SYSVAR_ULONGLONG(
    batch_memory, sv_batch_memory, PLUGIN_VAR_RQCMDARG,
    "Memory for the changed rows that the daemon has read from the binary "
    "log and not applied, about.  When they need more, the base tables of "
    "the aggregate materialized views are locked, and the changed rows are "
    "written to the delta tables of the views as they are read and freed; "
    "the views are changed when everything up to the position noted under "
    "the lock is read.  0: no limit.",
    nullptr, nullptr, 1ULL << 30, 0, ULLONG_MAX, 0);

static MYSQL_SYSVAR_ULONG(
    idle_wait_timeout, sv_idle_wait_timeout, PLUGIN_VAR_RQCMDARG,
    "Milliseconds the daemon waits for the binary log to grow before it "
    "looks at warp_mview_enabled and at the materialized views again.",
    nullptr, nullptr, 1000, 10, 3600000, 0);

static MYSQL_SYSVAR_ULONG(
    lock_wait_timeout, sv_lock_wait_timeout,
    PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
    "lock_wait_timeout, innodb_lock_wait_timeout and warp_lock_wait_timeout "
    "of the session of the daemon, in seconds. A statement that times out is "
    "retried.",
    nullptr, nullptr, 60, 1, 31536000, 0);

static MYSQL_SYSVAR_ULONG(
    retry_limit, sv_retry_limit, PLUGIN_VAR_RQCMDARG,
    "Number of times the changes of a view are applied again after an error "
    "that is not a lock wait timeout or a deadlock, before the view is "
    "rebuilt with REFRESH MATERIALIZED VIEW (and marked stale if that "
    "fails as well).",
    nullptr, nullptr, 3, 1, 1000, 0);

static MYSQL_SYSVAR_ULONG(
    pin_lock_wait_timeout, sv_pin_lock_wait_timeout, PLUGIN_VAR_RQCMDARG,
    "Seconds the daemon waits for LOCK TABLES ... READ on the base tables of "
    "aggregate materialized views that are computed from the base tables. "
    "New writers wait behind the request, so it is short; when it times out "
    "the daemon tries again later (see warp_mview_pin_duty_percent).",
    nullptr, nullptr, 1, 1, 31536000, 0);

static MYSQL_SYSVAR_ULONG(
    pin_duty_percent, sv_pin_duty_percent, PLUGIN_VAR_RQCMDARG,
    "The share of the time, in percent, that the daemon may spend waiting "
    "for and holding the read locks on the base tables of aggregate "
    "materialized views. Up to one second of this allowance is saved while "
    "the locks are not needed. The changes for the views that need the "
    "locks are collected meanwhile; other views are not delayed.",
    nullptr, nullptr, 10, 1, 100, 0);

static MYSQL_SYSVAR_ULONG(
    pin_min_interval, sv_pin_min_interval, PLUGIN_VAR_RQCMDARG,
    "Milliseconds between the end of one lock of the base tables of "
    "aggregate materialized views and the next lock request.",
    nullptr, nullptr, 0, 0, 3600000, 0);

/* ------------------------------------------------------------------ */
/* Status                                                              */
/* ------------------------------------------------------------------ */

static std::mutex status_mutex; /* protects the strings below */
static std::string st_state = "not started";
static std::string st_read_file;
static std::string st_applied_file;
static std::string st_stale_list;

static std::atomic<unsigned long long> st_read_pos{0};
static std::atomic<unsigned long long> st_applied_pos{0};
static std::atomic<unsigned long long> st_transactions{0};
static std::atomic<unsigned long long> st_batches{0};
static std::atomic<unsigned long long> st_rows{0};
static std::atomic<unsigned long long> st_keys{0};
static std::atomic<unsigned long long> st_apply_us{0};
static std::atomic<unsigned long long> st_statements{0};
static std::atomic<unsigned long long> st_pins{0};
static std::atomic<unsigned long long> st_pin_failures{0};
static std::atomic<unsigned long long> st_pin_lock_us{0};
static std::atomic<unsigned long long> st_pin_wait_us{0};
static std::atomic<unsigned long long> st_snapshots{0};
static std::atomic<unsigned long long> st_full_refreshes{0};
static std::atomic<unsigned long long> st_parallel_applies{0};
/* times rows of a batch were written to delta tables and freed, and
   batches read again because they could not be applied after that */
static std::atomic<unsigned long long> st_stages{0};
static std::atomic<unsigned long long> st_stage_rereads{0};
static std::atomic<unsigned long long> st_apply_errors{0};
static std::atomic<unsigned long long> st_stale_views{0};
static std::atomic<unsigned long long> st_views{0};
/* commit time (seconds) of the newest transaction read and of the newest
   one applied; equal when everything that was read is applied */
static std::atomic<long long> st_last_read_ts{0};
static std::atomic<long long> st_last_applied_ts{0};
static std::atomic<bool> st_caught_up{true};

static void set_state(const char *state) {
  std::lock_guard<std::mutex> guard(status_mutex);
  st_state = state;
}

static int show_string(const std::string &value, SHOW_VAR *var, char *buff) {
  std::lock_guard<std::mutex> guard(status_mutex);
  var->type = SHOW_CHAR;
  var->value = buff;
  size_t n = value.size();
  if (n > SHOW_VAR_FUNC_BUFF_SIZE - 1) n = SHOW_VAR_FUNC_BUFF_SIZE - 1;
  memcpy(buff, value.data(), n);
  buff[n] = 0;
  return 0;
}

static int show_number(unsigned long long value, SHOW_VAR *var, char *buff) {
  var->type = SHOW_LONGLONG;
  var->value = buff;
  *reinterpret_cast<long long *>(buff) = static_cast<long long>(value);
  return 0;
}

static int show_state(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_string(st_state, var, buff);
}
static int show_read_file(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_string(st_read_file, var, buff);
}
static int show_applied_file(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_string(st_applied_file, var, buff);
}
static int show_stale_list(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_string(st_stale_list, var, buff);
}
static int show_read_pos(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_read_pos.load(), var, buff);
}
static int show_applied_pos(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_applied_pos.load(), var, buff);
}
static int show_transactions(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_transactions.load(), var, buff);
}
static int show_batches(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_batches.load(), var, buff);
}
static int show_rows(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_rows.load(), var, buff);
}
static int show_keys(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_keys.load(), var, buff);
}
static int show_apply_us(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_apply_us.load(), var, buff);
}
static int show_statements(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_statements.load(), var, buff);
}
static int show_pins(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_pins.load(), var, buff);
}
static int show_pin_failures(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_pin_failures.load(), var, buff);
}
static int show_pin_lock_us(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_pin_lock_us.load(), var, buff);
}
static int show_pin_wait_us(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_pin_wait_us.load(), var, buff);
}
static int show_snapshots(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_snapshots.load(), var, buff);
}
static int show_full_refreshes(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_full_refreshes.load(), var, buff);
}
static int show_parallel_applies(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_parallel_applies.load(), var, buff);
}
static int show_stages(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_stages.load(), var, buff);
}
static int show_stage_rereads(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_stage_rereads.load(), var, buff);
}
static int show_apply_errors(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_apply_errors.load(), var, buff);
}
static int show_stale_views(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_stale_views.load(), var, buff);
}
static int show_views(MYSQL_THD, SHOW_VAR *var, char *buff) {
  return show_number(st_views.load(), var, buff);
}
static int show_lag(MYSQL_THD, SHOW_VAR *var, char *buff) {
  long long lag = 0;
  const long long read_ts = st_last_read_ts.load();
  const long long applied_ts = st_last_applied_ts.load();
  if (!st_caught_up.load() || read_ts != applied_ts) {
    /* the oldest change that is not applied is newer than the newest
       applied one */
    const long long base = applied_ts ? applied_ts : read_ts;
    if (base) lag = static_cast<long long>(time(nullptr)) - base;
    if (lag < 0) lag = 0;
  }
  return show_number(static_cast<unsigned long long>(lag), var, buff);
}

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */

static void wmv_log(enum loglevel level, const char *format, ...)
    MY_ATTRIBUTE((format(printf, 2, 3)));

static void wmv_log(enum loglevel level, const char *format, ...) {
  char buf[2048];
  va_list args;
  va_start(args, format);
  vsnprintf(buf, sizeof(buf), format, args);
  va_end(args);
  if (log_bi != nullptr) LogPluginErr(level, ER_LOG_PRINTF_MSG, buf);
}

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static std::atomic<bool> stop_requested{false};

/* The session of the thread, for warp_mview_plugin_deinit() to wake it */
static std::mutex session_mutex;
static THD *daemon_thds[2] = {nullptr, nullptr};

static bool server_going_down() {
  return connection_events_loop_aborted() ||
         get_server_state() == SERVER_SHUTTING_DOWN;
}

/* `name` */
static std::string qi(const std::string &name) {
  std::string out;
  out.reserve(name.size() + 2);
  out.push_back('`');
  for (char c : name) {
    if (c == '`') out.push_back('`');
    out.push_back(c);
  }
  out.push_back('`');
  return out;
}

static std::string qname(const std::string &db, const std::string &name) {
  return qi(db) + "." + qi(name);
}

/* The schema and the name of a qname() */
static void split_qname(const std::string &qualified, std::string *db,
                        std::string *name) {
  std::string *out = db;
  db->clear();
  name->clear();
  for (size_t i = 0; i < qualified.size(); i++) {
    if (qualified[i] != '`') {
      if (qualified[i] == '.') out = name;
      continue;
    }
    /* a quoted part: `` is one ` */
    for (i++; i < qualified.size(); i++) {
      if (qualified[i] == '`') {
        if (i + 1 < qualified.size() && qualified[i + 1] == '`') {
          out->push_back('`');
          i++;
          continue;
        }
        break;
      }
      out->push_back(qualified[i]);
    }
  }
}

/* The key of a base table in the maps: schema, 0 byte, table */
static std::string table_key(const std::string &db, const std::string &table) {
  std::string key = db;
  key.push_back('\0');
  key.append(table);
  return key;
}

static std::string printable_key(const std::string &key) {
  std::string out = key;
  for (char &c : out)
    if (c == '\0') c = '.';
  return out;
}

static std::string to_hex(const std::string &in) {
  static const char digits[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(2 * in.size());
  for (unsigned char c : in) {
    out.push_back(digits[c >> 4]);
    out.push_back(digits[c & 15]);
  }
  return out;
}

static bool from_hex(const std::string &in, std::string *out) {
  out->clear();
  if (in.size() % 2) return true;
  auto digit = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  for (size_t i = 0; i < in.size(); i += 2) {
    const int hi = digit(in[i]), lo = digit(in[i + 1]);
    if (hi < 0 || lo < 0) return true;
    out->push_back(static_cast<char>(hi * 16 + lo));
  }
  return false;
}

/* FNV-1a, stable across restarts (it is stored in the state file) */
static uint64_t fnv1a(const std::string &data, uint64_t hash) {
  for (unsigned char c : data) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  hash ^= 0xff; /* separator */
  hash *= 1099511628211ULL;
  return hash;
}

static bool is_ident_char(unsigned char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
         (c >= 'A' && c <= 'Z') || c == '_' || c == '$' || c >= 0x80;
}

/** A name or a character of a statement (not a string or a comment). */
struct Token {
  std::string text;
  bool name;
};

/**
  The names and the other characters of a statement of the binary log, in
  utf8mb4.  The statement is in the character set of its session.  A quoted
  name is without its quotes.  "..." is taken for a name: it is one with
  ANSI_QUOTES.  The text of a comment that the server executes counts.
*/
static std::vector<Token> tokens_of(const Query_log_event *ev) {
  std::string text(ev->query, ev->q_len);
  if (ev->charset_inited) {
    const CHARSET_INFO *cs = get_charset(uint2korr(ev->charset), MYF(0));
    if (cs != nullptr && strcmp(cs->csname, "utf8mb4") != 0 &&
        cs != &my_charset_bin) {
      String converted;
      uint errors = 0;
      if (!converted.copy(ev->query, ev->q_len, cs, &my_charset_utf8mb4_bin,
                          &errors))
        text.assign(converted.ptr(), converted.length());
    }
  }
  const bool backslash = (ev->sql_mode & MODE_NO_BACKSLASH_ESCAPES) == 0;
  std::vector<Token> tokens;
  const size_t length = text.size();
  for (size_t i = 0; i < length;) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c == ' ' || (c >= '\t' && c <= '\r')) {
      i++;
    } else if (c == '/' && i + 1 < length && text[i + 1] == '*') {
      if (i + 2 < length && text[i + 2] == '!') {
        i += 3; /* executed; its end is two characters that say nothing */
        continue;
      }
      i = text.find("*/", i + 2);
      i = i == std::string::npos ? length : i + 2;
    } else if (c == '#' || (c == '-' && i + 1 < length && text[i + 1] == '-' &&
                            (i + 2 == length ||
                             static_cast<unsigned char>(text[i + 2]) <= ' '))) {
      while (i < length && text[i] != '\n') i++;
    } else if (c == '\'' || c == '"' || c == '`') {
      Token token{std::string(), c != '\''};
      for (i++; i < length; i++) {
        if (text[i] == static_cast<char>(c)) {
          if (i + 1 == length || text[i + 1] != static_cast<char>(c)) break;
          i++;
        } else if (text[i] == '\\' && c != '`' && backslash &&
                   i + 1 < length) {
          i++;
        }
        token.text.push_back(text[i]);
      }
      i++;
      if (token.name) tokens.push_back(std::move(token));
    } else if (is_ident_char(c)) {
      Token token{std::string(), true};
      while (i < length && is_ident_char(static_cast<unsigned char>(text[i])))
        token.text.push_back(text[i++]);
      tokens.push_back(std::move(token));
    } else {
      tokens.push_back({std::string(1, text[i++]), false});
    }
  }
  return tokens;
}

static bool same_name(const std::string &a, const std::string &b) {
  return my_strcasecmp(system_charset_info, a.c_str(), b.c_str()) == 0;
}

static bool mentions(const std::vector<Token> &tokens,
                     const std::string &name) {
  for (const Token &token : tokens)
    if (token.name && same_name(token.text, name)) return true;
  return false;
}

/* Whether the statement names the table `db`.`table`: it has the name of
   the table with the schema before it, or without a schema when the schema
   of the session that ran the statement (default_db) is the one of the
   table.  The names are compared without case.  An alias or a column of
   the name counts too, but not a table of the same name in another schema
   (CREATE TABLE lineorder ... in a second copy of a schema). */
static bool mentions_table(const std::vector<Token> &tokens,
                           const std::string &db, const std::string &table,
                           const std::string &default_db) {
  const bool default_is_db = default_db.empty() || same_name(default_db, db);
  for (size_t i = 0; i < tokens.size(); i++) {
    if (!tokens[i].name || !same_name(tokens[i].text, table)) continue;
    if (i == 0 || tokens[i - 1].name || tokens[i - 1].text != ".") {
      if (default_is_db) return true;  // no schema: the one of the session
    } else if (i == 1 || !tokens[i - 2].name ||
               same_name(tokens[i - 2].text, db)) {
      return true;
    }
  }
  return false;
}

/* The first words of a statement, upper case, without comments. `rest` is
   set to the text after the second word. */
static void leading_words(const char *query, size_t length, size_t max_words,
                          std::vector<std::string> *words, size_t *rest) {
  size_t i = 0;
  *rest = length;
  while (i < length && words->size() < max_words) {
    const unsigned char c = static_cast<unsigned char>(query[i]);
    if (c == '/' && i + 1 < length && query[i + 1] == '*') {
      i += 2;
      while (i + 1 < length && !(query[i] == '*' && query[i + 1] == '/')) i++;
      i = i + 2 <= length ? i + 2 : length;
    } else if (c == '#' || (c == '-' && i + 1 < length && query[i + 1] == '-')) {
      while (i < length && query[i] != '\n') i++;
    } else if (is_ident_char(c)) {
      std::string word;
      while (i < length &&
             is_ident_char(static_cast<unsigned char>(query[i]))) {
        word.push_back(static_cast<char>(
            toupper(static_cast<unsigned char>(query[i]))));
        i++;
      }
      words->push_back(std::move(word));
      if (words->size() == 2) *rest = i;
    } else {
      i++;
    }
  }
}

/**
  Is this an ALTER TABLE that only adds foreign keys?

  With foreign_key_checks = OFF it changes no row and no column, only the
  definition of the table (and an index that the foreign key needs).
  Whatever is not understood is taken for another change: a comment that the
  server executes, another clause, ALGORITHM = COPY.
*/
static bool only_adds_foreign_keys(const char *query, size_t length) {
  /* the words in upper case, quoted names as "`", other characters */
  std::vector<std::string> tokens;
  for (size_t i = 0; i < length;) {
    const unsigned char c = static_cast<unsigned char>(query[i]);
    if (isspace(c)) {
      i++;
    } else if (c == '/' && i + 1 < length && query[i + 1] == '*') {
      if (i + 2 < length &&
          (query[i + 2] == '!' || query[i + 2] == '+' || query[i + 2] == 'M'))
        return false;
      i += 2;
      while (i + 1 < length && !(query[i] == '*' && query[i + 1] == '/')) i++;
      i += 2;
    } else if (c == '#' ||
               (c == '-' && i + 1 < length && query[i + 1] == '-')) {
      while (i < length && query[i] != '\n') i++;
    } else if (c == '`' || c == '"') {
      /* a quote in the name is written twice: two names, refused below */
      for (i++; i < length && static_cast<unsigned char>(query[i]) != c;) i++;
      if (i++ >= length) return false;
      tokens.emplace_back("`");
    } else if (is_ident_char(c)) {
      std::string word;
      for (; i < length && is_ident_char(static_cast<unsigned char>(query[i]));
           i++)
        word.push_back(static_cast<char>(
            toupper(static_cast<unsigned char>(query[i]))));
      tokens.push_back(std::move(word));
    } else {
      tokens.emplace_back(1, static_cast<char>(c));
      i++;
    }
  }
  while (!tokens.empty() && tokens.back() == ";") tokens.pop_back();

  size_t at = 0;
  const auto is = [&](const char *word) {
    return at < tokens.size() && tokens[at] == word;
  };
  const auto skip = [&](const char *word) {
    if (!is(word)) return false;
    at++;
    return true;
  };
  const auto name = [&]() {
    if (at >= tokens.size() ||
        !(tokens[at] == "`" ||
          is_ident_char(static_cast<unsigned char>(tokens[at][0]))))
      return false;
    at++;
    return true;
  };
  const auto table = [&]() { return name() && (!skip(".") || name()); };
  const auto columns = [&]() {
    if (!skip("(")) return false;
    do {
      if (!name()) return false;
    } while (skip(","));
    return skip(")");
  };

  if (!skip("ALTER") || !skip("TABLE") || !table()) return false;
  bool any = false;
  do {
    if (is("ALGORITHM") || is("LOCK")) {
      const bool algorithm = is("ALGORITHM");
      at++;
      skip("=");
      if (algorithm && !is("INPLACE") && !is("DEFAULT")) return false;
      if (!name()) return false;
      continue;
    }
    if (!skip("ADD")) return false;
    if (skip("CONSTRAINT") && !is("FOREIGN") && !name()) return false;
    if (!skip("FOREIGN") || !skip("KEY")) return false;
    if (!is("(") && !name()) return false;
    if (!columns() || !skip("REFERENCES") || !table()) return false;
    if (is("(") && !columns()) return false;
    if (skip("MATCH") && !name()) return false;
    while (skip("ON")) {
      if (!skip("DELETE") && !skip("UPDATE")) return false;
      if (skip("SET")) {
        if (!skip("NULL") && !skip("DEFAULT")) return false;
      } else if (skip("NO")) {
        if (!skip("ACTION")) return false;
      } else if (!skip("CASCADE") && !skip("RESTRICT")) {
        return false;
      }
    }
    any = true;
  } while (skip(","));
  return any && at == tokens.size();
}

static std::string trimmed(const char *text, size_t length) {
  size_t b = 0, e = length;
  while (b < e && isspace(static_cast<unsigned char>(text[b]))) b++;
  while (e > b && (isspace(static_cast<unsigned char>(text[e - 1])) ||
                   text[e - 1] == ';'))
    e--;
  return std::string(text + b, e - b);
}

/* ------------------------------------------------------------------ */
/* The changes read from the binary log                                */
/* ------------------------------------------------------------------ */

/* Where the transactions of a batch end, as the reader knew it when rows
   were handed to a thread of their own (see Daemon::Stage_job) */
struct Trx_ends {
  std::vector<int> ordinals;   ///< file_ordinal() of the file
  std::vector<my_off_t> ends;  ///< position in the file
  /* as Daemon::row_is_after() */
  bool row_is_after(unsigned trx, int ordinal, my_off_t pos) const {
    if (trx >= ordinals.size()) return true;
    if (ordinals[trx] != ordinal)
      return ordinals[trx] > ordinal || ordinals[trx] < 0;
    return ends[trx] > pos;
  }
};

/* The memory of a changed row, about: the row, its cells and the literals
   that are not in their cells (see warp_mview_batch_memory) */
static size_t row_bytes(const Row_change &row) {
  size_t bytes = sizeof(Row_change) +
                 (row.before.capacity() + row.after.capacity()) * sizeof(Cell);
  if (!row.before.empty()) bytes += 16; /* the allocation */
  if (!row.after.empty()) bytes += 16;
  for (const std::vector<Cell> *image : {&row.before, &row.after})
    for (const Cell &cell : *image) bytes += cell.heap_bytes();
  return bytes;
}

static size_t rows_bytes(const std::vector<Row_change> &rows, size_t from) {
  size_t bytes = 0;
  for (size_t i = from; i < rows.size(); i++) bytes += row_bytes(rows[i]);
  return bytes;
}

/**
  Changed rows per base table, in binary log order.  The cells of a row are
  the wanted columns of the table (Tracked_table::columns).
*/
struct Table_changes {
  /// Which columns of the table the cells of the rows are (positions among
  /// the columns of the table, ascending).
  std::vector<unsigned> columns;
  std::vector<Row_change> rows;
  /// Memory of rows, about (row_bytes())
  size_t bytes{0};
  /// Rows before those in rows that were written to the delta tables of
  /// the views that need them and freed (see Daemon::stage_rows()).
  size_t staged{0};

  /// The cell position of a column of the table, -1 when it is not decoded.
  int slot(unsigned ordinal) const {
    for (size_t i = 0; i < columns.size(); i++)
      if (columns[i] == ordinal) return static_cast<int>(i);
    return -1;
  }
};

struct Changes {
  std::map<std::string, Table_changes> tables;
  /// Tables with changes that could not be decoded, or that a statement
  /// (DDL, or DML logged in statement format) changed: their views must be
  /// refreshed completely.
  std::set<std::string> refresh_tables;
  /// For a table of refresh_tables that only statements changed: the end of
  /// the last one in the binary log.  A view that was filled after it does
  /// not have to be refreshed (Daemon::filled_after).
  std::map<std::string, std::pair<std::string, my_off_t>> statement_ends;
  /// Counts the calls of refresh_table(): a table that a second statement
  /// changes is a new request.
  size_t refresh_requests{0};
  /// Changes that cannot be attributed to tables: refresh every view.
  bool refresh_all{false};
  size_t rows{0};
  /// Memory of the rows of all tables, about (row_bytes())
  size_t bytes{0};

  bool empty() const {
    return tables.empty() && refresh_tables.empty() && !refresh_all;
  }
  void clear() {
    tables.clear();
    refresh_tables.clear();
    statement_ends.clear();
    refresh_requests = 0;
    refresh_all = false;
    rows = 0;
    bytes = 0;
  }
  /// The views of the table are refreshed, whenever they were filled.
  void refresh_table(const std::string &key) {
    refresh_requests++;
    refresh_tables.insert(key);
    statement_ends.erase(key);
  }
  /// A statement that ends at a position changed the table.
  void refresh_table(const std::string &key, const std::string &file,
                     my_off_t pos) {
    refresh_requests++;
    if (refresh_tables.insert(key).second || statement_ends.count(key))
      statement_ends[key] = {file, pos};
  }
  /// Append the rows of a transaction, as transaction number `trx`.
  void merge(Changes *from, unsigned trx) {
    for (auto &entry : from->tables) {
      for (Row_change &row : entry.second.rows) row.trx = trx;
      Table_changes &to = tables[entry.first];
      to.bytes += entry.second.bytes;
      if (to.rows.empty()) {
        /* the rows that were staged before stay before them */
        const size_t staged = to.staged + entry.second.staged;
        const size_t bytes = to.bytes;
        to = std::move(entry.second);
        to.staged = staged;
        to.bytes = bytes;
      } else {
        to.staged += entry.second.staged;
        /* at least doubled: a batch of many large transactions is not
           moved again for every one of them */
        const size_t need = to.rows.size() + entry.second.rows.size();
        if (need > to.rows.capacity())
          to.rows.reserve(std::max(need, 2 * to.rows.capacity()));
        for (Row_change &row : entry.second.rows)
          to.rows.push_back(std::move(row));
      }
    }
    for (const std::string &key : from->refresh_tables) {
      const auto end = from->statement_ends.find(key);
      if (end == from->statement_ends.end())
        refresh_table(key);
      else
        refresh_table(key, end->second.first, end->second.second);
    }
    refresh_all = refresh_all || from->refresh_all;
    rows += from->rows;
    bytes += from->bytes;
    from->clear();
  }
  /// The columns that are decoded for a table changed: move the cells.
  void remap(const std::string &key, const std::vector<unsigned> &columns) {
    auto entry = tables.find(key);
    if (entry == tables.end() || entry->second.columns == columns) return;
    Table_changes &t = entry->second;
    std::vector<int> from(columns.size());
    for (size_t i = 0; i < columns.size(); i++) from[i] = t.slot(columns[i]);
    for (Row_change &row : t.rows) {
      for (std::vector<Cell> *image : {&row.before, &row.after}) {
        if (image->empty()) continue;
        std::vector<Cell> cells(columns.size());
        for (size_t i = 0; i < columns.size(); i++)
          if (from[i] >= 0 && static_cast<size_t>(from[i]) < image->size())
            cells[i] = std::move((*image)[from[i]]);
        *image = std::move(cells);
      }
    }
    t.columns = columns;
  }
};

/** Complete transactions that are read and not applied. */
struct Batch {
  Changes changes;
  size_t transactions{0};
  /// The registry must be loaded again before the batch is applied (DDL).
  bool reload{false};
  /// Stop reading and apply now.
  bool close{false};
  /// Where the batch ends: a transaction boundary.
  std::string end_file;
  my_off_t end_pos{0};
  bool has_end{false};
  long long last_commit_ts{0};
  /// Where each transaction ends in the binary log (Row_change::trx).
  std::vector<std::pair<std::string, my_off_t>> trx_ends;

  bool has_work() const {
    return !changes.empty() || reload || transactions > 0;
  }
  /// Join views have the transactions before this one (Row_change::trx):
  /// the batch is applied in passes while it waits for a pin.
  unsigned join_applied_trx{0};
  /// An aggregate view of the snapshot whose delta tables have rows of the
  /// batch that were freed (see Daemon::stage_rows())
  struct Staged_view {
    /// the instance whose rows went through the helper sessions: their
    /// terms are in the gd table; -1 when every changed instance is in its
    /// delta table
    int parallel{-1};
    /// the instances with rows in their delta tables
    std::set<size_t> instances;
    size_t images{0};
    /// the helper sessions have their delta tables of parallel (staged
    /// rows are in them; the terms are computed at the end)
    bool helper_tables{false};
  };
  std::map<size_t, Staged_view> staged_views;
  /// Rows of the batch were freed: when it is not applied as it was read
  /// it is read again (Daemon::read_batch_again()).
  bool staged{false};
  /// Staging failed: the batch must be read again.
  bool stage_failed{false};
  /// The reader stopped because the rows need more memory than
  /// warp_mview_batch_memory: the base tables are locked for them.
  bool memory_full{false};
  /* identifies the batch across the attempts to apply it */
  uint64_t id{0};
  void clear() {
    static uint64_t next_id = 0;
    *this = Batch();
    id = ++next_id;
  }
};

/** A base table of at least one maintained view. */
struct Tracked_table {
  std::string db;
  std::string table;
  /// The columns that are decoded from the row images.
  std::vector<unsigned> columns;
};

/**
  The distinct old and new row keys (Mview_table::pk_columns) of the
  changed rows of one table, as SQL literals: "1" or "(1,'a')".  Keys with
  a NULL are kept apart: they are compared with <=>, not with IN.
*/
struct Key_sets {
  std::unordered_set<std::string> old_keys;
  std::unordered_set<std::string> new_keys;
  std::unordered_set<std::string> old_null_keys;
  std::unordered_set<std::string> new_null_keys;
  bool bad{false};
  std::string why;
  size_t size() const {
    return old_keys.size() + new_keys.size() + old_null_keys.size() +
           new_null_keys.size();
  }
};

/** The key sets of a table instance: views may have other row keys for
    the same table (the table changed between their CREATEs). */
static std::string key_set_id(const Mview_table &table) {
  std::string id = table.db;
  id.push_back('\0');
  id += table.table;
  id.push_back('\0');
  for (unsigned ordinal : table.pk_ordinals) id += std::to_string(ordinal) + ",";
  return id;
}

/** What the daemon remembers about a view between registry loads. */
struct Known_view {
  uint64_t epoch{0};
  uint64_t signature{0};
  bool stale{false};
  /// A hidden view of the view was changed and the views that read it may
  /// not have its changes: when the daemon starts with this, the view is
  /// refreshed.
  bool cascade{false};
};

/**
  Hidden views.

  A view with common table expressions or derived tables is a tree of
  views: every one of them is a hidden view (Mview_def::owner), whose table
  the view above it reads as a base table.  The binary log has no rows of
  the tables of hidden views (the daemon does not log what it writes), so:

    - the views of a tree are applied in the order in which they read each
      other, the hidden views first;
    - when the daemon changes a hidden view, it reads the rows of the
      groups (or root keys) that it changes, before and after, and puts
      them in the batch as rows that were deleted and inserted
      (Row_change::synthetic).  The views that read the table get them the
      way they get the rows of the binary log: as row keys, or as the rows
      of delta tables;
    - an aggregate view waits when a hidden view that it reads waits (for
      a pin): it applies the changes of its tables in one step, up to the
      end of the batch;
    - the tables of hidden views are not locked for a pin: only the daemon
      changes them;
    - a hidden view is not refreshed alone: REFRESH MATERIALIZED VIEW of
      the view of the user (the root of the tree) fills all of them.
*/
struct Cascade_column {
  std::string name;
  /// how the literal of a value is made, see Daemon::cascade_literal()
  enum Kind { NUMBER, ORDINAL, QUOTED, CHARSET_HEX, HEX } kind{NUMBER};
  std::string charset;
  bool exact{true};
};

/** A view of the registry and what is needed to maintain it. */
struct View_rt {
  std::string name;        ///< `db`.`name`: the table of the view
  std::string key_table;   ///< join views: the temporary table K
  std::vector<std::string> key_cols;  ///< the columns of K, quoted
  /// Join view with a WHERE: old rows that the WHERE filtered out are not
  /// in the view, so old images are mapped to root keys through the join
  /// (delta tables tmp_tables[1 + instance]).  The same for a view with an
  /// instance with null_extension_read, for its old and new images.
  bool join_where{false};
  /// Join view: some instance has null_extension_read, with a link
  bool null_links{false};
  /// Aggregate view: the changed groups are found through the root rows
  /// that the changes matter to (the last one of tmp_tables)
  bool group_roots{false};
  /// For join_where: the transactions of batch jw_batch before
  /// jw_applied_trx are in the view.
  uint64_t jw_batch{~0ULL};
  unsigned jw_applied_trx{0};
  uint64_t signature{0};
  bool valid{false};          ///< the definition can be used
  bool maintained{false};     ///< SYNCHRONOUS, valid, not stale
  bool needs_refresh{false};  ///< REFRESH before anything else
  std::string why_invalid;
  /// The temporary tables of the view in the session of the daemon.
  std::vector<std::string> tmp_tables;
  bool tmp_ready{false};
  /// The delta tables of the view are WARP tables: all the base tables of
  /// the view are (see all_tables_warp()).
  bool warp_delta{false};

  /* aggregate views */
  std::string state_table;  ///< `state_db`.`state_name`
  /// The position up to which the view is exact (its state table).
  bool pos_valid{false};
  std::string pos_file;
  my_off_t pos{0};
  /// A MIN or MAX may have lost its value: apply with the base tables
  /// locked.
  bool force_pin{false};
  /// The view and all its base tables are InnoDB, or all are WARP: its
  /// queries on the base tables read the snapshot of a transaction, so the
  /// tables are locked only while the snapshot is made.
  bool snapshot_class{false};
  /// The snapshot way failed: apply with the tables locked the next time.
  bool no_snapshot{false};

  /* hidden views (see "Hidden views") */
  /// The view above (Mview_def::owner), -1 for a view of a user; the view
  /// of the user that the tree belongs to (the view itself for one).
  int owner{-1};
  size_t root{0};
  /// The tree has hidden views.
  bool in_tree{false};
  /// Some views of the tree are SYNCHRONOUS and some are not.
  bool mixed_modes{false};
  /// The views whose tables this view reads.
  std::vector<size_t> deps;
  /// A maintained view reads the table of this view: its changes are put
  /// in the batch.  The columns that are read, as they are tracked.
  bool cascade_source{false};
  std::vector<Cascade_column> cascade_columns;
  /// A column has a type without a literal: the views that read the table
  /// are refreshed when it changes.
  bool cascade_bad{false};
  /// The rows of the attempt that is running; in the batch when it commits.
  std::vector<Row_change> cascade_pending;
  bool cascade_changed{false};
  /// Join views: how many rows of the table of a hidden view (by table
  /// key) the view has applied.
  std::map<std::string, size_t> consumed;
};

struct Sql_error {
  unsigned code{0};
  std::string message;
};

/* REPIN: apply the batch again with the base tables of aggregate views
   locked (see Daemon::acquire_pin) */
enum class Apply_result { OK, STOP, RESTART, FAILED, REPIN };

static PSI_stage_info stage_wmv_running = {0, "Maintaining materialized views",
                                           0, PSI_DOCUMENT_ME};
static PSI_stage_info stage_wmv_waiting = {
    0, "Waiting for the binary log to be updated", 0, PSI_DOCUMENT_ME};

/* ------------------------------------------------------------------ */
/* The daemon                                                          */
/* ------------------------------------------------------------------ */

class Daemon {
 public:
  void run(const void *stack_base);

 private:
  /* sessions */
  bool create_session(const void *stack_base);
  void destroy_session();
  void setup_session();
  bool exec_on(THD *session, const std::string &sql, Sql_error *error,
               std::vector<std::string> *row, std::vector<bool> *nulls);
  bool exec(const std::string &sql, Sql_error *error = nullptr,
            long long *int_result = nullptr);
  typedef std::vector<std::pair<bool, std::string>> Result_row;
  bool exec_rows(const std::string &sql, Sql_error *error,
                 std::vector<Result_row> *rows);
  bool exec_rows_on(THD *session, const std::string &sql, Sql_error *error,
                    std::vector<Result_row> *rows);
  static std::string hex_select(const std::string &select, size_t columns);
  bool insert_rows(const std::vector<Result_row> &rows,
                   const std::string &insert_head, Sql_error *error);
  bool copy_rows(const std::string &select, size_t columns,
                 const std::string &insert_head, Sql_error *error);
  void rollback();
  bool should_stop();
  void absorb_kill();
  void pause(unsigned long milliseconds);
  void log_limited(enum loglevel level, const std::string &key,
                   const std::string &message);
  bool commit_barrier();

  /* state file */
  std::string state_path() const;
  void load_state();
  bool save_state();
  void publish_stale();

  /* registry */
  bool load_registry();
  void drop_tmp_tables();
  bool view_exists(const std::string &db, const std::string &name,
                   bool *exists);
  void mark_stale(size_t view, const char *reason);
  void mark_in_sync(size_t view);

  /* reader */
  bool check_requirements();
  bool init_position();
  bool open_reader(const char *file, my_off_t pos, std::string *why);
  void close_reader();
  void lost_position(const char *why);
  enum class Read_result { BATCH, IDLE, FAILED, STOP };
  Read_result read_batch(std::string *why);
  void wait_for_binlog(my_off_t pos, unsigned long milliseconds);
  bool next_file(std::string *why);
  void process_event(Log_event *ev);
  void process_table_map(Table_map_log_event *ev);
  void process_rows(Rows_log_event *ev);
  bool may_change_others(const std::vector<Token> &tokens);
  void process_query(Query_log_event *ev);
  void add_transaction(Changes *changes, long long when);
  void commit_transaction(long long when);
  void discard_transaction();

  /* applier */
  Apply_result apply_batch(bool allow_defer);
  Apply_result apply_view(size_t view,
                          const std::map<std::string, Key_sets> &keys);
  Apply_result refresh_view(size_t view, const char *reason);
  bool apply_view_once(size_t view,
                       const std::map<std::string, Key_sets> &keys,
                       Sql_error *error, std::string *need_refresh,
                       bool commit = true);
  bool all_tables_warp(const Mview_def &def);
  bool clear_delta_table(size_t view, const Mview_table &table,
                         const std::string &name, Sql_error *error);
  bool create_delta_table(const Mview_table &table, const std::string &name,
                          bool warp,
                          Sql_error *error);
  bool ensure_key_table(size_t view, Sql_error *error);
  bool create_root_table(size_t view, const std::string &name,
                         Sql_error *error);
  bool find_roots(size_t view, size_t target,
                  const std::vector<size_t> &changed, size_t delta,
                  const std::string &roots, Sql_error *error);
  bool old_source(const Mview_table &table, const std::string &delta,
                  std::string *source, Sql_error *error);
  bool insert_keys(const std::string &head, const std::string &tail,
                   const std::unordered_set<std::string> &keys, bool as_values,
                   bool single_column, Sql_error *error);
  bool insert_null_keys(const std::string &head, const std::string &lhs,
                        const std::unordered_set<std::string> &keys,
                        Sql_error *error);
  void make_key_sets(std::map<std::string, Key_sets> *keys, unsigned from_trx,
                     int consumer = -1);
  /* hidden views */
  void build_trees();
  bool load_cascade_columns(size_t view);
  std::string cascade_select(size_t view, const std::string &alias) const;
  bool cascade_capture(size_t view, bool before, const std::string &alias,
                       const std::string &from, Sql_error *error);
  bool cascade_before_commit(size_t view);
  void cascade_publish(size_t view);
  bool is_hidden_table(const std::string &key) const {
    return view_tables.count(key) != 0;
  }
  bool waits_for(size_t view, const std::set<size_t> &waiting) const;
  /* Is the table of the view a base table of another view? */
  bool has_readers(size_t view) const {
    for (size_t i = 0; i < rt.size(); i++)
      if (std::find(rt[i].deps.begin(), rt[i].deps.end(), view) !=
          rt[i].deps.end())
        return true;
    return false;
  }
  bool has_new_synthetic(size_t view) const;
  void note_consumed(size_t view);
  /* Join views with a WHERE read their base tables to map old rows to
     root keys, so they are applied only with the base tables locked, all
     transactions of the batch since their last pinned apply at once. */
  unsigned join_where_start(size_t view) const {
    return rt[view].jw_batch == batch.id ? rt[view].jw_applied_trx : 0;
  }
  bool join_where_needs_pin(size_t view) const;
  void join_where_done(size_t view) {
    rt[view].jw_batch = batch.id;
    rt[view].jw_applied_trx = static_cast<unsigned>(batch.trx_ends.size());
  }
  /* the first transaction of the batch that apply_view_once() applies */
  unsigned join_from_trx{0};
  Apply_result after_error(const Sql_error &error, unsigned *attempt,
                           bool *give_up, const char *what,
                           const std::string &view);

  /* aggregate views */
  enum class Agg_outcome { DONE, NEED_PIN, NEED_REFRESH };
  void load_index_files();
  int file_ordinal(const std::string &file) const;
  bool row_is_after(const Row_change &row, int ordinal, my_off_t pos) const;
  bool read_view_position(size_t view, bool for_update, Sql_error *error);
  bool position_usable(size_t view) const;
  bool filled_after(size_t view, const std::string &key) const;
  size_t rows_after_position(size_t view, bool with_trx = false) const;
  bool over_memory();
  bool could_stage() const;
  /* Memory of the rows that were left after the last time they were
     staged (or the reader stopped for them): the next time is when there
     is half of warp_mview_batch_memory more. */
  size_t memory_floor{0};
  /* rows of the transaction that is being read were staged */
  bool trx_staged{false};
  bool may_stage();
  bool stage_table(const std::string &key, const std::vector<size_t> &views,
                   bool *staged);
  bool stage_rows();
  bool table_stageable(const std::string &key,
                       std::vector<size_t> *consumers) const;
  bool view_stages_rows(size_t view) const;
  void read_batch_again();
  /*
    Rows that go through the helper sessions while the reader goes on (see
    "Staging"): moved out of the batch, staged by a thread of their own,
    whose terms the daemon inserts into gd when the job is finished.  One
    job at a time.
  */
  struct Stage_job {
    struct Part {
      size_t view;
      size_t instance;
      int ordinal;
      my_off_t pos;
      size_t source;  ///< in sources
      bool create{false};  ///< the delta tables of the sessions are made
      size_t images{0};
      std::vector<std::vector<Result_row>> terms;
    };
    std::vector<Part> parts;
    std::vector<std::unique_ptr<Table_changes>> sources;
    Trx_ends ends;
    std::thread thread;
    bool running{false};
    bool failed{false};
    std::string why;
    Sql_error error;
  } stage_job;
  void run_stage_job();
  void wait_stage_job();
  bool finish_stage_job();
  /* staging is off up to here: the batch is read again after it failed */
  bool no_stage{false};
  std::string no_stage_file;
  my_off_t no_stage_pos{0};
  bool reads_base_tables(size_t view) const;
  bool view_is_pinned(size_t view) const;
  void views_needing_pin(std::set<std::string> *tables);
  bool acquire_pin(const std::set<std::string> &tables, bool no_wait = false);
  void unlock_base_tables();
  bool lock_base_tables(const std::set<std::string> &tables, bool no_wait,
                        std::string *why);
  std::vector<MDL_ticket *> pin_tickets;
  void release_pin();
  void begin_snapshot();
  Apply_result apply_snapshot_group();
  void spend_pin_time(std::chrono::steady_clock::duration spent);
  bool pin_allowed(std::chrono::steady_clock::duration *wait);
  void wait_deferred(unsigned long milliseconds);
  std::string depends_mark() const;
  bool ensure_agg_tables(size_t view, Sql_error *error);
  bool fill_delta(size_t view, size_t instance, const std::string &delta,
                  bool old_only, int ordinal, my_off_t pos, unsigned from_trx,
                  size_t *rows, std::string *why_not, Sql_error *error);
  bool fill_delta_range(THD *session, size_t view, size_t instance,
                        const std::string &delta, bool old_only, int ordinal,
                        my_off_t pos, unsigned from_trx, size_t begin,
                        size_t end, size_t *rows, std::string *why_not,
                        Sql_error *error,
                        const Table_changes *source = nullptr,
                        const Trx_ends *ends = nullptr);
  static std::string delta_table_sql(const Mview_table &table,
                                     const std::string &name, bool warp);
  int parallel_instance(size_t view, bool with_trx = false) const;
  size_t agg_term_columns(const Mview_def &def) const;
  /* What the sessions of parallel_terms() do with their delta tables */
  enum class Parallel_mode {
    WHOLE,  ///< made, filled, the terms computed, dropped
    STAGE,  ///< made the first time (create), filled, kept (no terms)
    FINAL   ///< made the first time (create), filled, terms, dropped
  };
  bool apply_delta_parallel(size_t view, size_t instance, int ordinal,
                            my_off_t pos, size_t *rows, std::string *why_not,
                            Sql_error *error,
                            Parallel_mode mode = Parallel_mode::WHOLE,
                            bool create = true);
  bool parallel_terms(size_t view, size_t instance, int ordinal, my_off_t pos,
                      const Table_changes *source, const Trx_ends *ends,
                      Parallel_mode mode, bool create, size_t *rows,
                      std::string *why_not, Sql_error *error,
                      std::vector<std::vector<Result_row>> *terms);
  bool start_helpers(size_t count, Sql_error *error);
  void run_on_helpers(size_t count,
                      const std::function<void(THD *, size_t)> &task);
  void stop_helpers();
  void helper_main(size_t me);
  std::string agg_term(size_t view, const std::string &from,
                       const std::string &weight, bool single) const;
  bool apply_delta(size_t view, const std::vector<size_t> &changed,
                   Sql_error *error, Agg_outcome *outcome,
                   bool terms_done = false);
  bool apply_recompute(size_t view, const std::vector<size_t> &changed,
                       Sql_error *error);
  bool recompute_groups(size_t view, Sql_error *error);
  bool apply_agg_once(size_t view, Sql_error *error, Agg_outcome *outcome,
                      std::string *why, bool commit, bool *advanced);
  Apply_result apply_agg_view(size_t view);

  THD *thd{nullptr};       ///< the session that reads and writes the views
  THD *lock_thd{nullptr};  ///< the session that locks base tables (pin)

  /* state file contents */
  bool have_saved_position{false};
  std::string saved_file;
  my_off_t saved_pos{0};
  std::map<std::string, Known_view> known;  ///< by `db`.`name`
  std::map<std::string, std::pair<std::string, std::string>> known_names;

  /* registry */
  bool registry_loaded{false};
  uint64_t registry_version{0};
  std::vector<Mview_def> views;
  std::vector<View_rt> rt;
  /* hidden views: the views by the key of their table, and the order in
     which the views are applied (a view after the views it reads) */
  std::map<std::string, size_t> view_tables;
  std::vector<size_t> apply_order;
  std::unordered_map<std::string, Tracked_table> tracked;
  std::set<std::string> logged_once;
  /* the views of the registry before the last load: were they SYNCHRONOUS */
  std::map<std::string, bool> previous_views;
  bool ever_loaded{false};
  bool refresh_all_pending{false};

  /* reader */
  std::unique_ptr<Binlog_file_reader> reader;
  Log_info linfo;
  bool linfo_registered{false};
  bool positioned{false};
  bool limit_set{false};
  bool reading_active{false};
  my_off_t limit{0};
  unsigned read_failures{0};
  std::string requirement_logged;
  /* read exactly up to here (the position noted under the pin) */
  bool target_set{false};
  std::string target_file;
  my_off_t target_pos{0};

  /* the transaction being read */
  bool in_trx{false};
  Changes trx;
  std::string xa_xid;
  std::map<std::string, Changes> xa_prepared;
  std::unordered_map<unsigned long long, std::shared_ptr<Table_map_info>>
      table_maps;
  /* The row events of a large transaction are decoded by decoder threads
     (warp_mview_decode_threads): the reader copies an event into a job and
     goes on; the rows of the jobs are taken in the order of the events,
     at the latest when the transaction ends (finish_jobs()). */
  struct Decode_job {
    std::shared_ptr<Table_map_info> map;
    std::string key;
    std::vector<unsigned> columns;
    Rows_event_copy event;
    std::vector<Row_change> rows;
    size_t bytes{0};  ///< of rows (row_bytes())
    std::string why;
    bool failed{false};
    bool done{false};       ///< under decoder.mutex
    bool abandoned{false};  ///< under decoder.mutex
  };
  struct Decoder {
    std::mutex mutex;
    std::condition_variable work_cv, done_cv;
    std::deque<std::shared_ptr<Decode_job>> queue;
    std::vector<std::thread> threads;
    bool quit{false};
  } decoder;
  /* the jobs of the transaction being read whose rows are not taken yet */
  std::deque<std::shared_ptr<Decode_job>> trx_jobs;
  /* the row events of tracked tables in the transaction being read */
  unsigned long trx_row_events{0};
  void start_decoders();
  void stop_decoders();
  void decoder_main();
  void take_job_rows(Decode_job *job);
  void finish_jobs(size_t keep, bool wait = true);
  void abandon_jobs();
  void undecodable(const std::string &key, const std::string &why);
  std::set<std::string> logged_undecodable;

  Batch batch;
  std::chrono::steady_clock::time_point last_state_save{};
  bool state_dirty{false};

  /* pin: base tables locked by lock_thd */
  bool pin_held{false};
  std::map<std::string,
           std::pair<std::chrono::steady_clock::time_point, unsigned long>>
      limited_logs;
  /* the statement that failed last, for the error log */
  std::string last_failed_sql;
  std::set<std::string> pinned_tables;
  /* the transaction of the working session has the snapshot in which the
     base tables of snapshot_views are read */
  bool snapshot_open{false};
  std::vector<size_t> snapshot_views;
  /* Sessions of threads of their own that opened a snapshot while the base
     tables were locked, as the working session did: they see what it sees,
     and apply the changed rows of a large batch of a view of the snapshot
     (apply_delta_parallel).  Started by begin_snapshot(), ended with the
     snapshot (stop_helpers()). */
  struct Helpers {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::thread> threads;
    size_t started{0};  ///< threads that opened their snapshot or failed
    bool failed{false};
    Sql_error error;
    bool quit{false};
    /* the task: run by the sessions 0 .. task_count - 1 */
    unsigned long long generation{0};
    size_t task_count{0};
    size_t done{0};
    const std::function<void(THD *, size_t)> *task{nullptr};
  } helpers;
  std::chrono::steady_clock::time_point pin_requested{};
  std::chrono::steady_clock::time_point pin_granted{};
  /* allowance of lock time (see warp_mview_pin_duty_percent) */
  double pin_budget_us{0};
  bool pin_budget_started{false};
  std::chrono::steady_clock::time_point pin_budget_time{};
  std::chrono::steady_clock::time_point pin_not_before{};
  /* what the last pass over the batch applied, and whether views wait
     for a pin */
  std::string partial_mark;
  bool batch_deferred{false};
  unsigned restarts{0};
  /* view -> depends_mark() of the batch during which it was refreshed */
  std::map<std::string, std::string> refreshed;
  /* join view -> what it has of the batch since it was refreshed: a REFRESH
     makes the registry load again, which forgets rt */
  struct Join_refreshed {
    uint64_t batch;
    unsigned applied_trx;
    std::map<std::string, size_t> consumed;
  };
  std::map<std::string, Join_refreshed> join_refreshed;
  /* the files of the binary log index, in order, without directories */
  std::vector<std::string> index_files;
  /* the transactions of the batch: position of their file in index_files */
  std::vector<int> trx_ordinals;
};

/* ------------------------------------------------------------------ */
/* Session                                                             */
/* ------------------------------------------------------------------ */

static THD *make_session(const void *stack_base) {
  THD *session = new (std::nothrow) THD;
  if (session == nullptr) return nullptr;
  /* As the other background threads that run SQL (see the binlog thread
     of NDB): the thread id is needed before store_globals(). */
  session->set_new_thread_id();
  session->thread_stack = reinterpret_cast<const char *>(stack_base);
  session->store_globals();
  session->set_command(COM_DAEMON);
  session->system_thread = SYSTEM_THREAD_BACKGROUND;
  session->get_protocol_classic()->set_client_capabilities(0);
  session->security_context()->skip_grants();
  /* as Format_variables in sql_mview.cc: the rows of a view do not depend
     on the session that computes them */
  session->variables.div_precincrement = 4;
  session->variables.lc_time_names = &my_locale_en_US;
  session->get_protocol_classic()->init_net(nullptr);
  session->init_query_mem_roots();
  lex_start(session);
  session->real_id = my_thread_self();
  session->set_time();
  session->enter_stage(&stage_wmv_running, nullptr, __func__, __FILE__,
                       __LINE__);
  /* In the list of sessions: it is killed (and waited for) at shutdown and
     shown by SHOW PROCESSLIST. */
  Global_THD_manager::get_instance()->add_thd(session);
  return session;
}

/* Two sessions that this thread uses in turn (the current one is switched
   by exec_on()): one for all the work, one that only holds LOCK TABLES. */
bool Daemon::create_session(const void *stack_base) {
  lock_thd = make_session(stack_base);
  thd = make_session(stack_base);
  if (thd == nullptr || lock_thd == nullptr) return true;
  std::lock_guard<std::mutex> guard(session_mutex);
  daemon_thds[0] = thd;
  daemon_thds[1] = lock_thd;
  return false;
}

void Daemon::destroy_session() {
  {
    std::lock_guard<std::mutex> guard(session_mutex);
    daemon_thds[0] = daemon_thds[1] = nullptr;
  }
  for (THD *session : {lock_thd, thd}) {
    if (session == nullptr) continue;
    session->store_globals();
    session->get_protocol_classic()->end_net();
    session->release_resources();
    Global_THD_manager::get_instance()->remove_thd(session);
    delete session;
  }
  thd = lock_thd = nullptr;
}

/* A message that may repeat: once a minute for the same key, with the
   number of times it was not written. */
void Daemon::log_limited(enum loglevel level, const std::string &key,
                         const std::string &message) {
  const auto now = std::chrono::steady_clock::now();
  auto &entry = limited_logs[key];
  if (entry.second != 0 && now - entry.first < std::chrono::seconds(60)) {
    entry.second++;
    return;
  }
  if (entry.second > 1)
    wmv_log(level, "%s (%lu more times in the last minute)", message.c_str(),
            entry.second - 1);
  else
    wmv_log(level, "%s", message.c_str());
  entry.first = now;
  entry.second = 1;
  if (limited_logs.size() > 1000) limited_logs.clear();
}

bool Daemon::should_stop() {
  if (stop_requested.load()) return true;
  if (!server_going_down()) return false;
  return (thd != nullptr && thd->killed) ||
         (lock_thd != nullptr && lock_thd->killed);
}

/* A KILL of the daemon by a user ends the statement it runs, not the
   daemon. */
void Daemon::absorb_kill() {
  if (stop_requested.load() || server_going_down()) return;
  for (THD *session : {thd, lock_thd}) {
    if (session == nullptr || !session->killed) continue;
    mysql_mutex_lock(&session->LOCK_thd_data);
    session->killed = THD::NOT_KILLED;
    mysql_mutex_unlock(&session->LOCK_thd_data);
    session->clear_error();
  }
}

void Daemon::pause(unsigned long milliseconds) {
  const auto until = std::chrono::steady_clock::now() +
                     std::chrono::milliseconds(milliseconds);
  while (!should_stop() && std::chrono::steady_clock::now() < until)
    my_sleep(20000); /* 20 ms */
}

/**
  Run one statement in one of the sessions of the daemon.

  @param[out] error  the error, if any
  @param[out] row    the columns of the first row of the result
  @param[out] nulls  which of them are NULL
  @retval false success
  @retval true  error
*/
bool Daemon::exec_on(THD *session, const std::string &sql, Sql_error *error,
                     std::vector<std::string> *row, std::vector<bool> *nulls) {
  if (current_thd != session) session->store_globals();
  st_statements.fetch_add(1);
  session->reset_for_next_command();
  session->set_query_id(next_query_id());
  session->set_time();

  Ed_connection connection(session);
  LEX_STRING text;
  text.str = const_cast<char *>(sql.c_str());
  text.length = sql.length();
  if (connection.execute_direct(text)) {
    if (session == thd) last_failed_sql = sql.substr(0, 600);
    if (error != nullptr) {
      error->code = connection.get_last_errno();
      const char *message = connection.get_last_error();
      error->message = message ? message : "";
      if (error->code == 0) error->code = ER_UNKNOWN_ERROR;
    }
    return true;
  }
  if (row != nullptr) {
    row->clear();
    if (nulls != nullptr) nulls->clear();
    Ed_result_set *result = connection.get_result_sets();
    if (result != nullptr && result->size() > 0) {
      List<Ed_row> &rows = *result;
      List_iterator_fast<Ed_row> it(rows);
      const Ed_row *first = it++;
      for (size_t i = 0; first != nullptr && i < first->size(); i++) {
        const Ed_column *column = first->get_column(i);
        const bool is_null = column->str == nullptr;
        row->push_back(is_null ? std::string()
                               : std::string(column->str, column->length));
        if (nulls != nullptr) nulls->push_back(is_null);
      }
    }
  }
  return false;
}

/* In the working session; int_result is the first column of the first row */
/* NOTE: Protocol_local returns integer and floating point columns as raw
   host-order bytes, not as text: every number that is read back must be
   selected as a string (CAST(... AS CHAR)). */
bool Daemon::exec(const std::string &sql, Sql_error *error,
                  long long *int_result) {
  if (int_result == nullptr) return exec_on(thd, sql, error, nullptr, nullptr);
  std::vector<std::string> row;
  *int_result = 0;
  if (exec_on(thd, sql, error, &row, nullptr)) return true;
  if (!row.empty()) *int_result = strtoll(row[0].c_str(), nullptr, 10);
  return false;
}

/* All rows of a result.  first: the value is NULL. */
bool Daemon::exec_rows(const std::string &sql, Sql_error *error,
                       std::vector<Result_row> *rows) {
  return exec_rows_on(thd, sql, error, rows);
}

/* In a session of the thread that calls (see exec_on()) */
bool Daemon::exec_rows_on(THD *session, const std::string &sql,
                          Sql_error *error, std::vector<Result_row> *rows) {
  if (current_thd != session) session->store_globals();
  session->reset_for_next_command();
  session->set_query_id(next_query_id());
  session->set_time();
  rows->clear();

  Ed_connection connection(session);
  LEX_STRING text;
  text.str = const_cast<char *>(sql.c_str());
  text.length = sql.length();
  if (connection.execute_direct(text)) {
    if (session == thd) last_failed_sql = sql.substr(0, 600);
    if (error != nullptr) {
      error->code = connection.get_last_errno();
      const char *message = connection.get_last_error();
      error->message = message ? message : "";
      if (error->code == 0) error->code = ER_UNKNOWN_ERROR;
    }
    return true;
  }
  Ed_result_set *result = connection.get_result_sets();
  if (result == nullptr) return false;
  List<Ed_row> &list = *result;
  List_iterator_fast<Ed_row> it(list);
  while (const Ed_row *row = it++) {
    Result_row out;
    out.reserve(row->size());
    for (size_t i = 0; i < row->size(); i++) {
      const Ed_column *column = row->get_column(i);
      if (column->str == nullptr)
        out.emplace_back(true, std::string());
      else
        out.emplace_back(false, std::string(column->str, column->length));
    }
    rows->push_back(std::move(out));
  }
  return false;
}

/**
  Run a SELECT and insert its rows with INSERT ... VALUES.

  This is how the results of queries on the base tables get into the
  temporary tables and the views: a plain SELECT is a consistent read of
  the snapshot of the transaction, the SELECT of an INSERT ... SELECT is
  not (InnoDB reads it with shared locks at REPEATABLE READ).  Every value
  travels as the hexadecimal form of its text (numbers and dates) or of its
  bytes (strings), so nothing has to be escaped and no result column is a
  number (see the note at exec()).  The first character says what the bytes
  are: 'u' for text in utf8mb4 (also strings of the character
  sets whose characters have two or four bytes: the column of a WARP view
  has another one), 'b' for bytes of the character set of the column.

  @param select       the query; it must have `columns` columns
  @param insert_head  "INSERT INTO t (c, ...) VALUES "
*/
std::string Daemon::hex_select(const std::string &select, size_t columns) {
  std::string sql = "SELECT ";
  std::string names;
  for (size_t i = 0; i < columns; i++) {
    const std::string name = "`mvc" + std::to_string(i) + "`";
    sql += std::string(i ? ", " : "") + "IF(CHARSET(" + name +
           ") IN ('utf8mb4', 'utf16', 'utf16le', 'utf32', 'ucs2'), "
           "CONCAT('u', HEX(CONVERT(" + name + " USING utf8mb4))), "
           /* JSON, unlike a binary string; its text, if that has the value (it
              has not the types of dates and times) */
           "IF(CHARSET(" + name + ") = 'binary' AND JSON_VALID(" + name +
           ") AND CAST(CONVERT(" + name + " USING utf8mb4) AS JSON) <=> " +
           name + ", CONCAT('j', HEX(CONVERT(" + name + " USING utf8mb4))), "
           "CONCAT(IF(HEX(" + name + ") = HEX(CAST(" + name +
           " AS BINARY)), 'b', 'n'), HEX(CAST(" + name + " AS BINARY)))))";
    names += std::string(i ? ", " : "") + name;
  }
  sql += " FROM (" + select + ") AS `mvx` (" + names + ")";
  return sql;
}

bool Daemon::copy_rows(const std::string &select, size_t columns,
                       const std::string &insert_head, Sql_error *error) {
  std::vector<Result_row> rows;
  if (exec_rows(hex_select(select, columns), error, &rows)) return true;
  return insert_rows(rows, insert_head, error);
}

/* A number of a result of hex_select() is written as a number: in a column
   of the type YEAR, 0 is the year 0000 and '0' is 2000.  Its HEX() is not the
   one of its digits, as it is for all other types. */
static bool append_number(const std::string &value, std::string *out) {
  if (value.size() < 3 || value[0] != 'n') return false;
  std::string text;
  for (size_t i = 1; i + 1 < value.size(); i += 2) {
    const char c = static_cast<char>(
        strtoul(value.substr(i, 2).c_str(), nullptr, 16));
    if (strchr("0123456789+-.eE", c) == nullptr || c == 0) return false;
    text.push_back(c);
  }
  *out += text;
  return true;
}

/* Insert the rows of a result of hex_select() */
bool Daemon::insert_rows(const std::vector<Result_row> &rows,
                         const std::string &insert_head, Sql_error *error) {
  const size_t chunk = sv_in_list_chunk_size ? sv_in_list_chunk_size : 1;
  std::string insert;
  size_t pending = 0;
  for (const Result_row &row : rows) {
    insert += pending ? ",(" : insert_head + "(";
    for (size_t i = 0; i < row.size(); i++) {
      if (i) insert.push_back(',');
      if (row[i].first)
        insert += "NULL";
      else if (append_number(row[i].second, &insert)) {
      } else if (row[i].second[0] == 'j')
        insert.append("CAST(_utf8mb4 X'")
            .append(row[i].second, 1, std::string::npos)
            .append("' AS JSON)");
      else
        insert.append(row[i].second[0] == 'u' ? "_utf8mb4 X'" : "_binary X'")
            .append(row[i].second, 1, std::string::npos)
            .append("'");
    }
    insert.push_back(')');
    if (++pending == chunk) {
      if (exec(insert, error)) return true;
      insert.clear();
      pending = 0;
    }
  }
  if (pending && exec(insert, error)) return true;
  return false;
}

void Daemon::rollback() {
  absorb_kill();
  Sql_error error;
  if (exec("ROLLBACK", &error) && !should_stop())
    wmv_log(WARNING_LEVEL, "ROLLBACK failed: %u %s", error.code,
            error.message.c_str());
}

void Daemon::setup_session() {
  const std::string timeout = std::to_string(sv_lock_wait_timeout);
  struct Setting {
    std::string sql;
    bool required;
  };
  const Setting settings[] = {
      {"SET NAMES utf8mb4", true},
      /* each server maintains its own views from its own binary log */
      {"SET SESSION sql_log_bin = 0", true},
      {"SET SESSION sql_mode = ''", true},
      /* The rows of the views are computed in UTC, as the statement that
         fills a view computes them (Internal_session in sql_mview.cc).  A
         TIMESTAMP of the binary log is written as FROM_UNIXTIME(seconds),
         the date and time of the time zone of the session: in a time zone
         with daylight saving time two points in time have the same one. */
      {"SET SESSION time_zone = '+00:00'", true},
      {"SET SESSION transaction_isolation = 'READ-COMMITTED'", true},
      {"SET SESSION autocommit = 0", true},
      /* The default tries nearly every order of the tables: hours for a view
         that uses a table 12 times.  The joins start with a few rows. */
      {"SET SESSION optimizer_search_depth = 4", true},
      {"SET SESSION lock_wait_timeout = " + timeout, true},
      {"SET SESSION innodb_lock_wait_timeout = " + timeout, false},
      {"SET SESSION warp_lock_wait_timeout = " + timeout, false},
      {"SET SESSION sql_require_primary_key = 0", false},
      {"SET SESSION sql_generate_invisible_primary_key = 0", false},
      {"COMMIT", true},
  };
  for (const Setting &setting : settings) {
    Sql_error error;
    if (exec(setting.sql, &error) && setting.required)
      wmv_log(ERROR_LEVEL, "'%s' failed: %u %s", setting.sql.c_str(),
              error.code, error.message.c_str());
  }
  mview_set_maintenance_mode(thd, true);
  for (const char *sql : {"SET NAMES utf8mb4", "SET SESSION sql_log_bin = 0",
                          "SET SESSION sql_mode = ''"})
    exec_on(lock_thd, sql, nullptr, nullptr, nullptr);
  thd->store_globals();
}

/**
  Wait until every transaction that is in the binary log now is committed
  in its storage engine (see the file comment).

  @retval false done
  @retval true  not acquired (timeout, killed); try again
*/
bool Daemon::commit_barrier() {
  if (current_thd != thd) thd->store_globals();
  MDL_request request;
  MDL_REQUEST_INIT(&request, MDL_key::COMMIT, "", "", MDL_SHARED,
                   MDL_EXPLICIT);
  /* A short timeout: commits wait behind this request. */
  if (thd->mdl_context.acquire_lock(&request, 2)) {
    thd->clear_error();
    return true;
  }
  thd->mdl_context.release_lock(request.ticket);
  return false;
}

/* ------------------------------------------------------------------ */
/* State file                                                          */
/* ------------------------------------------------------------------ */

/*
  datadir/warp_mview.state, text:

    warp_mview_state 1
    binlog <hex of the index entry of the file> <position>
    view <stale 0|1> <epoch> <signature> <hex schema> <hex name>
    ...
    end

  The position is a transaction boundary; everything before it is applied
  to every view that is listed and not stale.  Views that are not listed
  are adopted (refreshed) when they are seen.  Written to a temporary file,
  synced and renamed.
*/

std::string Daemon::state_path() const {
  std::string path = mysql_real_data_home;
  if (!path.empty() && path.back() != '/') path.push_back('/');
  path.append("warp_mview.state");
  return path;
}

void Daemon::load_state() {
  have_saved_position = false;
  known.clear();
  known_names.clear();

  FILE *file = fopen(state_path().c_str(), "r");
  if (file == nullptr) {
    if (errno != ENOENT)
      wmv_log(ERROR_LEVEL, "cannot read %s: %s", state_path().c_str(),
              strerror(errno));
    return;
  }
  char line[4 * FN_REFLEN + 256];
  bool header = false, complete = false;
  std::string file_name;
  my_off_t pos = 0;
  bool have_pos = false;
  std::map<std::string, Known_view> views_read;
  std::map<std::string, std::pair<std::string, std::string>> names_read;

  while (fgets(line, sizeof(line), file) != nullptr) {
    char a[2 * FN_REFLEN + 8], b[2 * FN_REFLEN + 8];
    unsigned long long n1 = 0, n2 = 0;
    int flag = 0;
    if (!header) {
      if (strncmp(line, "warp_mview_state 1", 18) != 0) break;
      header = true;
    } else if (sscanf(line, "binlog %2055s %llu", a, &n1) == 2) {
      if (!from_hex(a, &file_name) && !file_name.empty()) {
        pos = n1;
        have_pos = true;
      }
    } else if (sscanf(line, "view %d %llu %llu %2055s %2055s", &flag, &n1,
                      &n2, a, b) == 5) {
      std::string db, name;
      if (!from_hex(a, &db) && !from_hex(b, &name)) {
        Known_view view;
        view.stale = (flag & 1) != 0;
        view.cascade = (flag & 2) != 0;
        view.epoch = n1;
        view.signature = n2;
        const std::string key = qname(db, name);
        views_read[key] = view;
        names_read[key] = std::make_pair(db, name);
      }
    } else if (strncmp(line, "end", 3) == 0) {
      complete = true;
      break;
    }
  }
  fclose(file);

  if (!header || !complete || !have_pos) {
    wmv_log(ERROR_LEVEL, "%s is damaged and ignored", state_path().c_str());
    return;
  }
  have_saved_position = true;
  saved_file = file_name;
  saved_pos = pos;
  mview_set_applied_position(saved_file, saved_pos);
  known = std::move(views_read);
  known_names = std::move(names_read);
  publish_stale();
}

bool Daemon::save_state() {
  if (!have_saved_position) return false;
  std::string text = "warp_mview_state 1\n";
  text += "binlog " + to_hex(saved_file) + " " + std::to_string(saved_pos) +
          "\n";
  for (const auto &entry : known) {
    auto names = known_names.find(entry.first);
    if (names == known_names.end()) continue;
    text += "view " +
            std::to_string((entry.second.stale ? 1 : 0) |
                           (entry.second.cascade ? 2 : 0)) +
            " " +
            std::to_string(entry.second.epoch) + " " +
            std::to_string(entry.second.signature) + " " +
            to_hex(names->second.first) + " " + to_hex(names->second.second) +
            "\n";
  }
  text += "end\n";

  const std::string path = state_path();
  const std::string tmp = path + ".tmp";
  int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);
  bool failed = fd < 0;
  if (!failed) {
    size_t done = 0;
    while (done < text.size()) {
      const ssize_t n = write(fd, text.data() + done, text.size() - done);
      if (n < 0) {
        if (errno == EINTR) continue;
        failed = true;
        break;
      }
      done += static_cast<size_t>(n);
    }
    if (!failed && fsync(fd) != 0) failed = true;
    if (close(fd) != 0) failed = true;
  }
  if (!failed && rename(tmp.c_str(), path.c_str()) != 0) failed = true;
  if (failed) {
    wmv_log(ERROR_LEVEL, "cannot write %s: %s", path.c_str(), strerror(errno));
    return true;
  }
  /* make the rename durable */
  int dir = open(mysql_real_data_home, O_RDONLY | O_CLOEXEC);
  if (dir >= 0) {
    (void)fsync(dir);
    (void)close(dir);
  }
  {
    std::lock_guard<std::mutex> guard(status_mutex);
    st_applied_file = saved_file;
  }
  st_applied_pos.store(saved_pos);
  return false;
}

void Daemon::publish_stale() {
  std::string list;
  unsigned long long count = 0;
  for (const auto &entry : known) {
    if (!entry.second.stale) continue;
    count++;
    if (!list.empty()) list.push_back(',');
    auto names = known_names.find(entry.first);
    if (names != known_names.end())
      list += names->second.first + "." + names->second.second;
    else
      list += entry.first;
  }
  st_stale_views.store(count);
  {
    std::lock_guard<std::mutex> guard(status_mutex);
    st_stale_list = list;
  }

  /* the views that are current, for the query rewrite plugin */
  std::vector<Mview_maintained> current;
  for (size_t i = 0; i < views.size() && i < rt.size(); i++) {
    if (!rt[i].maintained || rt[i].needs_refresh) continue;
    current.push_back({views[i].db, views[i].name, views[i].epoch});
  }
  mview_set_maintained(current);
}

/* ------------------------------------------------------------------ */
/* Registry                                                            */
/* ------------------------------------------------------------------ */

static bool is_transient(unsigned code) {
  switch (code) {
    case ER_LOCK_WAIT_TIMEOUT:
    case ER_LOCK_DEADLOCK:
    case ER_QUERY_INTERRUPTED:
    case ER_QUERY_TIMEOUT:
    case ER_CANT_UPDATE_WITH_READLOCK:
    case ER_OPTION_PREVENTS_STATEMENT: /* read_only */
    case ER_LOCK_ABORTED:
    case ER_XA_RBTIMEOUT:
    case ER_XA_RBDEADLOCK:
    case ER_TABLE_DEF_CHANGED:
    case ER_NEED_REPREPARE:
    case ER_SERVER_SHUTDOWN:
      return true;
    default:
      return false;
  }
}

static uint64_t view_signature(const Mview_def &def) {
  uint64_t hash = 14695981039346656037ULL;
  hash = fnv1a(def.definition, hash);
  hash = fnv1a(def.engine, hash);
  hash = fnv1a(def.is_aggregate ? "a" : "j", hash);
  hash = fnv1a(std::to_string(def.root), hash);
  hash = fnv1a(def.from_template, hash);
  hash = fnv1a(def.where_sql, hash);
  if (!def.order_sql.empty()) hash = fnv1a(def.order_sql, hash);
  for (const Mview_table &table : def.tables) {
    hash = fnv1a(table.db, hash);
    hash = fnv1a(table.table, hash);
    hash = fnv1a(table.alias, hash);
    for (const std::string &column : table.pk_columns)
      hash = fnv1a(column, hash);
    for (const std::string &column : table.key_columns)
      hash = fnv1a(column, hash);
    for (const std::string &column : table.ref_columns)
      hash = fnv1a(column, hash);
  }
  for (const std::string &expr : def.group_exprs) hash = fnv1a(expr, hash);
  for (const Mview_agg_state &state : def.states) {
    hash = fnv1a(state.column, hash);
    hash = fnv1a(state.full_sql, hash);
  }
  return hash;
}

static bool definition_usable(const Mview_def &def, std::string *why) {
  if (def.tables.empty()) {
    *why = "it has no base tables";
    return false;
  }
  if (def.from_sql.empty()) {
    *why = "its definition is incomplete";
    return false;
  }
  for (const Mview_table &table : def.tables) {
    if (table.pk_columns.size() != table.pk_ordinals.size()) {
      *why = "the key columns of " + table.db + "." + table.table +
             " are inconsistent";
      return false;
    }
  }
  if (!def.is_aggregate) {
    if (def.root >= def.tables.size()) {
      *why = "its root table is out of range";
      return false;
    }
    for (const Mview_table &table : def.tables) {
      /* an empty row key: every change of the table refreshes the view */
      if (table.pk_columns.size() != table.key_columns.size()) {
        *why = "the key columns of " + table.db + "." + table.table +
               " are inconsistent";
        return false;
      }
    }
    if (def.detail_columns.empty() || def.detail_select.empty()) {
      *why = "its definition is incomplete";
      return false;
    }
    bool delta_tables = !def.where_sql.empty();
    for (const Mview_table &table : def.tables)
      if (def.has_links && table.null_extension_read) {
        delta_tables = true;
        if (table.link_from.empty()) {
          *why = "its definition is incomplete";
          return false;
        }
      }
    if (delta_tables) {
      for (size_t t = 0; t < def.tables.size(); t++) {
        const Mview_table &table = def.tables[t];
        if (table.ref_columns.empty() ||
            table.ref_columns.size() != table.ref_ordinals.size() ||
            def.from_template.find("`mv$source$" + std::to_string(t) + "`") ==
                std::string::npos) {
          *why = "its definition lacks the referenced columns or the FROM "
                 "template";
          return false;
        }
      }
    }
    return true;
  }
  if (def.from_template.empty() || def.count_column.empty() ||
      def.state_name.empty() ||
      def.group_exprs.size() != def.view_group_columns.size()) {
    *why = "its definition is incomplete";
    return false;
  }
  for (size_t t = 0; t < def.tables.size(); t++) {
    const Mview_table &table = def.tables[t];
    /* A view may read no column of a table (SELECT COUNT(*) FROM t): the
       rows of the table are counted, their delta table only has the sign. */
    if (table.ref_columns.size() != table.ref_ordinals.size()) {
      *why = "the referenced columns of " + table.db + "." + table.table +
             " are inconsistent";
      return false;
    }
    if (def.from_template.find("`mv$source$" + std::to_string(t) + "`") ==
        std::string::npos) {
      *why = "its FROM template does not have all tables";
      return false;
    }
  }
  for (const Mview_agg_state &state : def.states) {
    if (state.column.empty() || state.full_sql.empty() ||
        (state.kind != Mview_agg_state::RECOMPUTE &&
         state.kind != Mview_agg_state::COUNT_STAR && state.arg_sql.empty())) {
      *why = "an aggregate state is incomplete";
      return false;
    }
    if (def.delta_capable && state.kind == Mview_agg_state::RECOMPUTE) {
      *why = "an aggregate state cannot be maintained with deltas";
      return false;
    }
    if (state.kind == Mview_agg_state::SUM &&
        (state.count_state < 0 ||
         static_cast<size_t>(state.count_state) >= def.states.size() ||
         def.states[state.count_state].kind != Mview_agg_state::COUNT)) {
      *why = "a SUM state has no COUNT state";
      return false;
    }
  }
  return true;
}

void Daemon::drop_tmp_tables() {
  bool any = false;
  for (View_rt &view : rt) {
    if (!view.tmp_ready && view.tmp_tables.empty()) continue;
    for (const std::string &table : view.tmp_tables)
      exec("DROP TEMPORARY TABLE IF EXISTS " + table);
    view.tmp_ready = false;
    any = true;
  }
  if (any) exec("COMMIT");
}

/* Whether the table of a view exists (to tell a dropped view from one
   that cannot be loaded) */
bool Daemon::view_exists(const std::string &db, const std::string &name,
                         bool *exists) {
  long long count = 0;
  Sql_error error;
  const bool failed = exec(
      "SELECT CAST(COUNT(*) AS CHAR) FROM information_schema.tables WHERE table_schema = "
      "CONVERT(_utf8mb4 X'" + to_hex(db) + "' USING utf8mb3) AND table_name = "
      "CONVERT(_utf8mb4 X'" + to_hex(name) + "' USING utf8mb3)",
      &error, &count);
  exec("COMMIT");
  if (failed) {
    wmv_log(WARNING_LEVEL, "cannot look up %s.%s: %u %s", db.c_str(),
            name.c_str(), error.code, error.message.c_str());
    return true;
  }
  *exists = count > 0;
  return false;
}

void Daemon::mark_stale(size_t view, const char *reason) {
  Known_view &entry = known[rt[view].name];
  entry.epoch = views[view].epoch;
  entry.signature = rt[view].signature;
  entry.stale = true;
  known_names[rt[view].name] = std::make_pair(views[view].db, views[view].name);
  rt[view].maintained = false;
  rt[view].needs_refresh = false;
  wmv_log(ERROR_LEVEL,
          "materialized view %s is STALE and no longer maintained: %s. Run "
          "REFRESH MATERIALIZED VIEW to make it current.",
          rt[view].name.c_str(), reason);
  /* a tree of hidden views is maintained as a whole */
  if (view < rt.size() && rt[view].in_tree && view_tables.size() == rt.size()) {
    const size_t root = rt[view].root;
    for (size_t m = 0; m < rt.size(); m++) {
      if (rt[m].root != root) continue;
      rt[m].maintained = false;
      rt[m].needs_refresh = false;
    }
    if (root != view) {
      Known_view &top = known[rt[root].name];
      if (!top.stale) {
        top.epoch = views[root].epoch;
        top.signature = rt[root].signature;
        top.stale = true;
        known_names[rt[root].name] =
            std::make_pair(views[root].db, views[root].name);
        wmv_log(ERROR_LEVEL,
                "materialized view %s is STALE and no longer maintained: "
                "the table of one of its common table expressions or "
                "derived tables (%s) cannot be maintained. Run REFRESH "
                "MATERIALIZED VIEW to make it current.",
                rt[root].name.c_str(), rt[view].name.c_str());
      }
    }
  }
  publish_stale();
}

void Daemon::mark_in_sync(size_t view) {
  Known_view &entry = known[rt[view].name];
  entry.epoch = views[view].epoch;
  entry.signature = rt[view].signature;
  entry.stale = false;
  known_names[rt[view].name] = std::make_pair(views[view].db, views[view].name);
  rt[view].maintained = true;
  rt[view].needs_refresh = false;
  publish_stale();
}

/**
  Load the materialized views and decide which ones are maintained.

  @retval false done
  @retval true  the registry cannot be read now; try again
*/
bool Daemon::load_registry() {
  absorb_kill();
  if (current_thd != thd) thd->store_globals();
  /* read first: a change during the load is seen as a new version later */
  const uint64_t version = mview_registry_version.load();

  std::vector<Mview_def> loaded;
  thd->reset_for_next_command();
  thd->set_query_id(next_query_id());
  thd->set_time();
  mview_set_maintenance_mode(thd, true);
  const bool failed = mview_load_all(thd, &loaded);
  std::string message;
  unsigned code = 0;
  if (failed && thd->is_error()) {
    code = thd->get_stmt_da()->mysql_errno();
    message = thd->get_stmt_da()->message_text();
  }
  /* what the end of a statement does, in case the loader left anything */
  if (failed)
    trans_rollback_stmt(thd);
  else
    trans_commit_stmt(thd);
  close_thread_tables(thd);
  thd->clear_error();
  exec(failed ? "ROLLBACK" : "COMMIT");
  if (failed) {
    /* A deadlock or a lock wait with a statement that makes or drops a
       view (several tables, for a view with hidden views) goes away: it is
       only reported when it stays. */
    static unsigned transient_failures = 0;
    const bool transient = is_transient(code);
    transient_failures = transient ? transient_failures + 1 : 0;
    if (!should_stop() && (!transient || transient_failures >= 10))
      wmv_log(ERROR_LEVEL, "cannot load the materialized views: %u %s", code,
              message.c_str());
    return true;
  }
  

  drop_tmp_tables();
  registry_loaded = false; /* until the end of this function */
  previous_views.clear();
  for (size_t i = 0; i < views.size(); i++) {
    const Mview_def &def = views[i];
    /* A view of a tree whose views were not all SYNCHRONOUS (ALTER
       MATERIALIZED VIEW changes them one after the other) was not
       followed. */
    /* And a view that waits for its refresh is not followed yet: the
       registry may be loaded again before the refresh is done. */
    previous_views[qname(def.db, def.name)] =
        def.refresh_mode == Mview_refresh_mode::SYNCHRONOUS &&
        !(i < rt.size() && (rt[i].mixed_modes || rt[i].needs_refresh));
  }
  views = std::move(loaded);
  rt.assign(views.size(), View_rt());
  tracked.clear();
  table_maps.clear();

  /* where the reader is: views that are exact as of an earlier position
     and were not followed have a gap */
  load_index_files();
  const int reader_ordinal = reader ? file_ordinal(linfo.log_file_name) : -1;
  const my_off_t reader_pos = reader ? reader->position() : 0;
  std::unordered_map<std::string, std::set<unsigned>> columns;

  std::set<std::string> seen;
  unsigned long long maintained_count = 0;
  for (size_t i = 0; i < views.size(); i++) {
    const Mview_def &def = views[i];
    View_rt &view = rt[i];
    view.name = qname(def.db, def.name);
    view.signature = view_signature(def);
    seen.insert(view.name);
    const auto has = join_refreshed.find(view.name);
    if (has != join_refreshed.end() && has->second.batch == batch.id) {
      view.jw_batch = has->second.batch;
      view.jw_applied_trx = has->second.applied_trx;
      view.consumed = has->second.consumed;
    }

    if (def.refresh_mode != Mview_refresh_mode::SYNCHRONOUS) {
      /* not followed: adopted if it becomes SYNCHRONOUS */
      known.erase(view.name);
      known_names.erase(view.name);
      continue;
    }
    known_names[view.name] = std::make_pair(def.db, def.name);
    if (def.unfilled) {
      /* made and not filled yet (a view with hidden views): the REFRESH
         that fills it changes the registry */
      view.valid = false;
      continue;
    }
    view.valid = definition_usable(def, &view.why_invalid);
    auto entry = known.find(view.name);
    if (!view.valid) {
      if (entry == known.end() || !entry->second.stale ||
          entry->second.epoch != def.epoch)
        mark_stale(i, view.why_invalid.c_str());
      continue;
    }

    const std::string n = std::to_string(i);
    if (def.is_aggregate) {
      view.state_table = qname(def.state_db.empty() ? def.db : def.state_db,
                               def.state_name);
      for (size_t t = 0; t < def.tables.size(); t++)
        view.tmp_tables.push_back(
            qname(def.db, "warp_mview_d" + n + "_" + std::to_string(t)));
      view.group_roots = def.has_links && !def.delta_capable &&
                         !def.group_exprs.empty() &&
                         !def.tables[def.root].pk_columns.empty();
      for (size_t k = 0; k < def.tables[def.root].pk_columns.size(); k++)
        view.key_cols.push_back(qi("warp_mvk" + std::to_string(k)));
      for (const char *kind : {"gd", "gs", "nv", "rg", "rk"})
        view.tmp_tables.push_back(qname(def.db, "warp_mview_" + std::string(kind) + n));
    } else {
      view.key_table = qname(def.db, "warp_mview_k" + n);
      view.tmp_tables.push_back(view.key_table);
      for (const Mview_table &table : def.tables)
        if (def.has_links && table.null_extension_read) view.null_links = true;
      view.join_where = !def.where_sql.empty() || view.null_links;
      if (view.join_where)
        for (size_t t = 0; t < def.tables.size(); t++)
          view.tmp_tables.push_back(
              qname(def.db, "warp_mview_d" + n + "_" + std::to_string(t)));
      for (size_t k = 0; k < def.tables[def.root].pk_columns.size(); k++)
        view.key_cols.push_back(qi("warp_mvk" + std::to_string(k)));
    }

    /*
      Does the view have every change that the reader is past?

      CREATE and REFRESH MATERIALIZED VIEW hold read-only locks on the base
      tables from before they fill the view until after they have
      announced the change of the registry, and the reader looks at the
      registry after it has read the first event of every transaction
      (read_batch).  So when a view appears, or is filled again, the
      changes that were read before are in it, and the later ones are
      read with the view known: nothing is missing and no refresh is
      needed.

      A REFRESH of a WARP view of WARP tables lets writers in once it has
      its snapshot, and records that position in the definition
      (writers_file, writers_pos).  For a view that is followed, the
      changes after it are collected and applied after the REFRESH (it
      holds the view's lock).  A stale view is not followed: when the
      reader is past the position, it may have read changes the view does
      not have, and the view is refreshed again.

      A refresh is needed ("adopt") for a view that this daemon saw as
      REFRESH MANUAL (ALTER does not fill it), and for a view that is not
      in the state file when the daemon starts: what happened to it while
      the daemon did not run is not known.
    */
    bool adopt;
    bool must_refresh = false;
    auto before = previous_views.find(view.name);
    if (entry == known.end()) {
      adopt = !ever_loaded ||
              (before != previous_views.end() && !before->second);
    } else if (entry->second.stale) {
      /* stale until the user refreshes or recreates it */
      if (entry->second.epoch == def.epoch &&
          entry->second.signature == view.signature)
        continue;
      adopt = false;
      entry->second.stale = false;
      /* A REFRESH that let writers in while it filled the view from a
         snapshot: the changes after its position that the reader read
         while the view was stale were not collected for it. */
      if (!def.writers_file.empty()) {
        const int ordinal = file_ordinal(def.writers_file);
        if (ordinal < 0 || ordinal < reader_ordinal ||
            (ordinal == reader_ordinal && def.writers_pos < reader_pos))
          must_refresh = true;
      }
    } else {
      adopt = false; /* followed without a gap, or made again */
    }
    if (entry != known.end()) {
      entry->second.epoch = def.epoch;
      entry->second.signature = view.signature;
    }
    if (refresh_all_pending) adopt = true;
    if (must_refresh) {
      log_limited(INFORMATION_LEVEL, view.name + " writers",
                  "materialized view " + view.name +
                      " was refreshed while it was stale and its base "
                      "tables changed after its snapshot; it is refreshed "
                      "again");
    }

    if (def.is_aggregate) {
      /* An aggregate view says itself up to where it is exact.  It needs a
         refresh when that is unknown, or when the reader is past it and
         did not collect the rows of the view on the way. */
      Sql_error error;
      if (read_view_position(i, false, &error)) {
        exec("ROLLBACK");
        if (is_transient(error.code) || should_stop()) return true;
        if (error.code == ER_NO_SUCH_TABLE) {
          /* The view is being dropped (its state table goes first) or
             created: it is looked at again when the registry changes. */
          view.valid = false;
          log_limited(INFORMATION_LEVEL, view.name + " state",
                      "materialized view " + view.name +
                          " has no state table (yet, or any more); it is "
                          "not maintained until the views change");
          continue;
        }
        mark_stale(i, ("its state table cannot be read: " + error.message)
                          .c_str());
        continue;
      }
      exec("COMMIT");
      const bool usable = position_usable(i);
      bool behind = false;
      if (usable && adopt) {
        const int ordinal = file_ordinal(view.pos_file);
        behind = ordinal < reader_ordinal ||
                 (ordinal == reader_ordinal && view.pos < reader_pos);
      }
      if (usable && !behind && !refresh_all_pending && !must_refresh) {
        mark_in_sync(i);
        adopt = false;
      } else {
        adopt = true;
      }
    } else if (must_refresh) {
      adopt = true;
    } else if (!adopt || (!sv_adopt_refresh && !refresh_all_pending)) {
      mark_in_sync(i);
      adopt = false;
    }
    if ((def.is_aggregate &&
         (strcasecmp(def.engine.c_str(), "InnoDB") == 0 ||
          strcasecmp(def.engine.c_str(), "WARP") == 0)) ||
        (!def.is_aggregate && view.join_where &&
         strcasecmp(def.engine.c_str(), "WARP") == 0)) {
      /* Are all base tables of the engine of the view?  InnoDB and WARP
         both read a REPEATABLE READ transaction from the snapshot that START
         TRANSACTION WITH CONSISTENT SNAPSHOT makes, and the view is written
         in the same transaction, of one engine.  A join view reads its
         base tables with INSERT ... SELECT, which InnoDB does not read
         from the snapshot (locking reads): only WARP join views. */
      const std::string engine =
          strcasecmp(def.engine.c_str(), "WARP") == 0 ? "WARP" : "InnoDB";
      std::string sql =
          "SELECT CAST(COUNT(*) AS CHAR) FROM information_schema.tables "
          "WHERE engine = '" + engine + "' AND (FALSE";
      std::set<std::string> distinct;
      for (const Mview_table &table : def.tables) {
        if (!distinct.insert(table_key(table.db, table.table)).second)
          continue;
        sql += " OR (table_schema = CONVERT(_utf8mb4 X'" + to_hex(table.db) +
               "' USING utf8mb3) AND table_name = CONVERT(_utf8mb4 X'" +
               to_hex(table.table) + "' USING utf8mb3))";
      }
      sql += ")";
      long long count = 0;
      if (!exec(sql, nullptr, &count))
        view.snapshot_class = count == static_cast<long long>(distinct.size());
      exec("COMMIT");
    }
    view.maintained = !adopt;
    view.needs_refresh = adopt;
    if (adopt) {
      /* not in the state file until it is refreshed */
      known.erase(view.name);
    }
    maintained_count++;

    for (const Mview_table &table : def.tables) {
      const std::string key = table_key(table.db, table.table);
      Tracked_table &t = tracked[key];
      t.db = table.db;
      t.table = table.table;
      /* Join views need the row key, aggregate views every column they
         reference. */
      std::set<unsigned> &wanted = columns[key];
      wanted.insert(table.pk_ordinals.begin(), table.pk_ordinals.end());
      if (def.is_aggregate || view.join_where)
        wanted.insert(table.ref_ordinals.begin(), table.ref_ordinals.end());
    }
  }
  for (auto &entry : tracked) {
    std::set<unsigned> &wanted = columns[entry.first];
    /* rows that are read and not applied keep their columns */
    auto pending = batch.changes.tables.find(entry.first);
    if (pending != batch.changes.tables.end())
      wanted.insert(pending->second.columns.begin(),
                    pending->second.columns.end());
    entry.second.columns.assign(wanted.begin(), wanted.end());
    batch.changes.remap(entry.first, entry.second.columns);
    for (auto &prepared : xa_prepared)
      prepared.second.remap(entry.first, entry.second.columns);
  }
  refresh_all_pending = false;
  /* the trees of the views with hidden views */
  build_trees();
  for (size_t i = 0; i < views.size(); i++)
    if (rt[i].maintained || rt[i].needs_refresh)
      for (size_t dep : rt[i].deps) rt[dep].cascade_source = true;
  for (size_t i = 0; i < views.size(); i++)
    if (rt[i].cascade_source && load_cascade_columns(i)) return true;
  /* Views that were followed and are not in the registry any more: dropped,
     or they cannot be loaded (e.g. a base table was dropped). */
  for (auto it = known.begin(); it != known.end();) {
    if (seen.count(it->first)) {
      ++it;
      continue;
    }
    auto names = known_names.find(it->first);
    bool exists = false;
    if (names == known_names.end() ||
        (!view_exists(names->second.first, names->second.second, &exists) &&
         !exists)) {
      known_names.erase(it->first);
      it = known.erase(it);
      continue;
    }
    if (!it->second.stale) {
      it->second.stale = true;
      wmv_log(ERROR_LEVEL,
              "materialized view %s cannot be loaded any more; it is STALE "
              "and no longer maintained",
              it->first.c_str());
    }
    ++it;
  }
  /* names of views that are neither known nor in the registry */
  for (auto it = known_names.begin(); it != known_names.end();) {
    if (known.count(it->first) || seen.count(it->first))
      ++it;
    else
      it = known_names.erase(it);
  }

  publish_stale();
  st_views.store(maintained_count);
  registry_version = version;
  registry_loaded = true;
  ever_loaded = true;
  return false;
}

/* ------------------------------------------------------------------ */
/* Reader                                                              */
/* ------------------------------------------------------------------ */

/* The binary log must be enabled, in row format. */
bool Daemon::check_requirements() {
  const char *problem = nullptr;
  if (!opt_bin_log || !mysql_bin_log.is_open())
    problem = "the binary log is not enabled (log_bin)";
  else if (global_system_variables.binlog_format != BINLOG_FORMAT_ROW)
    problem = "binlog_format is not ROW";
  if (problem == nullptr) {
    if (!requirement_logged.empty()) {
      wmv_log(INFORMATION_LEVEL,
              "the binary log is usable again; maintaining materialized "
              "views");
      requirement_logged.clear();
    }
    return false;
  }
  if (requirement_logged != problem) {
    wmv_log(ERROR_LEVEL,
            "SYNCHRONOUS materialized views are not maintained: %s", problem);
    requirement_logged = problem;
  }
  set_state((std::string("disabled: ") + problem).c_str());
  return true;
}

void Daemon::close_reader() {
  reader.reset();
  limit_set = false;
  positioned = false;
}

/**
  Open a binary log file at a position.

  @param file  the name as it is in the index file; nullptr for the first
*/
bool Daemon::open_reader(const char *file, my_off_t pos, std::string *why) {
  reader.reset();
  limit_set = false;
  if (!linfo_registered) {
    /* Registered like a dump thread: the file being read is not purged. */
    linfo.thread_id = thd->thread_id();
    mysql_bin_log.register_log_info(&linfo);
    linfo_registered = true;
  }
  if (mysql_bin_log.find_log_pos(&linfo, file, true /* lock the index */)) {
    *why = std::string("binary log file ") + (file ? file : "") +
           " is not in the index (purged?)";
    return true;
  }
  reader.reset(new Binlog_file_reader(true /* verify checksums */));
  if (pos < BIN_LOG_HEADER_SIZE) pos = BIN_LOG_HEADER_SIZE;
  if (reader->open(linfo.log_file_name, pos)) {
    *why = std::string("cannot open ") + linfo.log_file_name + ": " +
           reader->get_error_str();
    reader.reset();
    return true;
  }
  if (reader->position() != pos || reader->ifile()->length() < pos) {
    *why = std::string("position ") + std::to_string(pos) + " is not in " +
           linfo.log_file_name;
    reader.reset();
    return true;
  }
  {
    std::lock_guard<std::mutex> guard(status_mutex);
    st_read_file = linfo.log_file_name;
  }
  st_read_pos.store(pos);
  return false;
}

/* The saved position cannot be used: every view is refreshed and the
   reader continues at the end of the binary log. */
void Daemon::lost_position(const char *why) {
  wmv_log(ERROR_LEVEL,
          "the saved binary log position (%s, %llu) cannot be used: %s. All "
          "SYNCHRONOUS materialized views are refreshed and the daemon "
          "continues from the end of the binary log.",
          saved_file.c_str(), static_cast<unsigned long long>(saved_pos), why);
  have_saved_position = false;
  refresh_all_pending = true;
  registry_loaded = false; /* decide again which views are refreshed */
  close_reader();
  discard_transaction();
  xa_prepared.clear();
  batch.clear();
}

/**
  Position the reader: at the saved position, or at the end of the binary
  log when there is none.
*/
bool Daemon::init_position() {
  std::string why;
  if (have_saved_position) {
    if (open_reader(saved_file.c_str(), saved_pos, &why)) {
      lost_position(why.c_str());
      return true; /* comes back without a saved position */
    }
  } else {
    Log_info current;
    if (mysql_bin_log.get_current_log(&current, true /* LOCK_log */) ||
        current.log_file_name[0] == 0) {
      wmv_log(ERROR_LEVEL, "cannot find the current binary log file");
      return true;
    }
    if (open_reader(current.log_file_name, current.pos, &why)) {
      wmv_log(ERROR_LEVEL, "cannot read the binary log: %s", why.c_str());
      return true;
    }
    saved_file = linfo.log_file_name;
    saved_pos = current.pos;
    have_saved_position = true;
    mview_set_applied_position(saved_file, saved_pos);
    wmv_log(INFORMATION_LEVEL, "starting at the end of the binary log (%s, %llu)",
            saved_file.c_str(), static_cast<unsigned long long>(saved_pos));
    save_state();
  }
  /* What is before the position is committed in the engines before any
     view is looked at. */
  while (commit_barrier()) {
    if (should_stop()) return true;
    absorb_kill();
  }
  in_trx = false;
  trx.clear();
  table_maps.clear();
  positioned = true;
  read_failures = 0;
  return false;
}

void Daemon::wait_for_binlog(my_off_t pos, unsigned long milliseconds) {
  PSI_stage_info old_stage;
  mysql_bin_log.lock_binlog_end_pos();
  thd->ENTER_COND(mysql_bin_log.get_log_cond(),
                  mysql_bin_log.get_binlog_end_pos_lock(), &stage_wmv_waiting,
                  &old_stage);
  if (mysql_bin_log.get_binlog_end_pos() <= pos &&
      mysql_bin_log.is_active(linfo.log_file_name) && !thd->killed &&
      !stop_requested.load())
    mysql_bin_log.wait_for_update(std::chrono::milliseconds(milliseconds));
  mysql_bin_log.unlock_binlog_end_pos();
  thd->EXIT_COND(&old_stage);
}

/* The file is read to its end: continue with the next one of the index. */
bool Daemon::next_file(std::string *why) {
  if (in_trx) {
    /* a transaction that the server did not finish before it stopped */
    discard_transaction();
  }
  table_maps.clear();
  mysql_bin_log.lock_index();
  const int error = mysql_bin_log.find_next_log(&linfo, false);
  mysql_bin_log.unlock_index();
  if (error) {
    *why = "there is no binary log file after the one that was read";
    return true;
  }
  reader.reset(new Binlog_file_reader(true));
  if (reader->open(linfo.log_file_name, BIN_LOG_HEADER_SIZE)) {
    *why = std::string("cannot open ") + linfo.log_file_name + ": " +
           reader->get_error_str();
    return true;
  }
  {
    std::lock_guard<std::mutex> guard(status_mutex);
    st_read_file = linfo.log_file_name;
  }
  st_read_pos.store(reader->position());
  if (!in_trx) {
    batch.end_file = linfo.log_file_name;
    batch.end_pos = reader->position();
    batch.has_end = true;
  }
  return false;
}

void Daemon::discard_transaction() {
  /* rows of it are in delta tables */
  if (trx_staged) batch.stage_failed = true;
  trx_staged = false;
  abandon_jobs();
  in_trx = false;
  trx.clear();
  xa_xid.clear();
  table_maps.clear();
}

/* A complete transaction: its rows go to the batch, with the position
   where it ends (the reader is right behind its last event). */
void Daemon::add_transaction(Changes *changes, long long when) {
  const unsigned number = static_cast<unsigned>(batch.trx_ends.size());
  batch.trx_ends.emplace_back(linfo.log_file_name,
                              reader ? reader->position() : 0);
  batch.changes.merge(changes, number);
  batch.transactions++;
  if (when > 0) {
    batch.last_commit_ts = when;
    st_last_read_ts.store(when);
  }
}

void Daemon::commit_transaction(long long when) {
  trx_staged = false;
  finish_jobs(0);
  trx_row_events = 0;
  add_transaction(&trx, when);
  in_trx = false;
  xa_xid.clear();
  table_maps.clear();
}

void Daemon::process_table_map(Table_map_log_event *ev) {
  const unsigned long long id = ev->get_table_id().id();
  const std::string key = table_key(ev->get_db_name(), ev->get_table_name());
  if (tracked.find(key) == tracked.end()) {
    table_maps.erase(id); /* the id may have been another table */
    return;
  }
  std::unique_ptr<Table_map_info> info(new Table_map_info);
  if (info->init(ev)) {
    /* kept without a table_def: its rows cannot be decoded */
    delete info->def;
    info->def = nullptr;
    info->db = ev->get_db_name();
    info->table = ev->get_table_name();
  }
  table_maps[id] = std::move(info);
}

/* The first row events of a transaction are decoded by the reader: a
   small transaction is not handed to other threads. */
static const unsigned long INLINE_ROW_EVENTS = 8;
/* Jobs of a transaction whose rows are not taken yet, at most: the reader
   waits for the oldest one beyond them. */
static const size_t MAX_PENDING_JOBS = 1024;

/* The changes of n table instances at once are up to 2^n joins.  For more
   instances the old contents of the tables are computed, see old_source(). */
static const size_t MAX_DELTA_TABLES = 10;
static const size_t MAX_FIND_TABLES = 8;

void Daemon::process_rows(Rows_log_event *ev) {
  const unsigned long long id = ev->get_table_id().id();
  auto map = table_maps.find(id);
  if (map != table_maps.end()) {
    const std::string key = table_key(map->second->db, map->second->table);
    auto table = tracked.find(key);
    if (table != tracked.end() && !trx.refresh_tables.count(key)) {
      trx_row_events++;
      if (sv_decode_threads > 1 &&
          (!trx_jobs.empty() || trx_row_events > INLINE_ROW_EVENTS)) {
        start_decoders();
      }
      if (!decoder.threads.empty() && sv_decode_threads > 1 &&
          (!trx_jobs.empty() || trx_row_events > INLINE_ROW_EVENTS)) {
        auto job = std::make_shared<Decode_job>();
        job->map = map->second;
        job->key = key;
        job->columns = table->second.columns;
        copy_rows_event(ev, &job->event);
        {
          std::lock_guard<std::mutex> guard(decoder.mutex);
          decoder.queue.push_back(job);
        }
        decoder.work_cv.notify_one();
        trx_jobs.push_back(std::move(job));
        /* the rows that are decoded already; at most MAX_PENDING_JOBS
           events are kept */
        finish_jobs(trx_jobs.size(), false);
        if (trx_jobs.size() > MAX_PENDING_JOBS)
          finish_jobs(MAX_PENDING_JOBS / 2);
      } else {
        Table_changes &changes = trx.tables[key];
        changes.columns = table->second.columns;
        std::vector<Row_change> &rows = changes.rows;
        const size_t before = rows.size();
        std::string why;
        if (decode_rows(*map->second, ev, table->second.columns, &rows,
                        &why)) {
          rows.resize(before);
          undecodable(key, why);
        } else {
          trx.rows += rows.size() - before;
          const size_t bytes = rows_bytes(rows, before);
          changes.bytes += bytes;
          trx.bytes += bytes;
        }
      }
    }
  }
  if (ev->get_flags(Rows_log_event::STMT_END_F)) table_maps.clear();
}

/* The rows of a table of the transaction cannot be decoded: its views are
   refreshed completely, its rows are not needed. */
void Daemon::undecodable(const std::string &key, const std::string &why) {
  auto table = trx.tables.find(key);
  if (table != trx.tables.end()) {
    trx.rows -= table->second.rows.size() + table->second.staged;
    trx.bytes -= table->second.bytes;
    trx.tables.erase(table);
  }
  trx.refresh_table(key);
  if (logged_undecodable.insert(key).second)
    wmv_log(WARNING_LEVEL,
            "the row events of %s cannot be decoded (%s); its "
            "materialized views are refreshed completely",
            printable_key(key).c_str(), why.c_str());
}

/* The rows of a decoded job go to the transaction, after those of the
   events before it. */
void Daemon::take_job_rows(Decode_job *job) {
  if (trx.refresh_tables.count(job->key)) return;
  if (job->failed) {
    undecodable(job->key, job->why);
    return;
  }
  Table_changes &changes = trx.tables[job->key];
  changes.columns = job->columns;
  trx.rows += job->rows.size();
  changes.bytes += job->bytes;
  trx.bytes += job->bytes;
  if (changes.rows.empty()) {
    changes.rows = std::move(job->rows);
    return;
  }
  const size_t need = changes.rows.size() + job->rows.size();
  if (need > changes.rows.capacity())
    changes.rows.reserve(std::max(need, 2 * changes.rows.capacity()));
  for (Row_change &row : job->rows) changes.rows.push_back(std::move(row));
}

/* Take the rows of the oldest jobs until `keep` are left; without wait only
   those that are decoded already. */
void Daemon::finish_jobs(size_t keep, bool wait) {
  while (trx_jobs.size() > keep || (!wait && !trx_jobs.empty())) {
    std::shared_ptr<Decode_job> job = trx_jobs.front();
    {
      std::unique_lock<std::mutex> lock(decoder.mutex);
      if (!job->done) {
        if (!wait) return;
        decoder.done_cv.wait(lock, [&] { return job->done; });
      }
    }
    trx_jobs.pop_front();
    take_job_rows(job.get());
  }
}

void Daemon::abandon_jobs() {
  trx_row_events = 0;
  if (trx_jobs.empty()) return;
  {
    std::lock_guard<std::mutex> guard(decoder.mutex);
    for (const std::shared_ptr<Decode_job> &job : trx_jobs)
      job->abandoned = true;
  }
  trx_jobs.clear();
}

void Daemon::start_decoders() {
  if (!decoder.threads.empty()) {
    /* warp_mview_decode_threads changed: between transactions */
    if (decoder.threads.size() == sv_decode_threads || !trx_jobs.empty())
      return;
    stop_decoders();
  }
  decoder.quit = false;
  try {
    for (unsigned long i = 0; i < sv_decode_threads; i++)
      decoder.threads.emplace_back(&Daemon::decoder_main, this);
  } catch (const std::system_error &) {
    /* fewer; without any the reader decodes (process_rows()) */
  }
}

void Daemon::stop_decoders() {
  if (decoder.threads.empty()) return;
  abandon_jobs();
  {
    std::lock_guard<std::mutex> guard(decoder.mutex);
    decoder.quit = true;
  }
  decoder.work_cv.notify_all();
  for (std::thread &thread : decoder.threads) thread.join();
  decoder.threads.clear();
  decoder.queue.clear();
}

void Daemon::decoder_main() {
  my_thread_init();
  std::unique_lock<std::mutex> lock(decoder.mutex);
  for (;;) {
    decoder.work_cv.wait(
        lock, [&] { return decoder.quit || !decoder.queue.empty(); });
    if (decoder.queue.empty()) break; /* quit */
    std::shared_ptr<Decode_job> job = std::move(decoder.queue.front());
    decoder.queue.pop_front();
    if (!job->abandoned) {
      lock.unlock();
      job->failed = decode_rows_copy(*job->map, &job->event, job->columns,
                                     &job->rows, &job->why);
      if (!job->failed) job->bytes = rows_bytes(job->rows, 0);
      std::vector<unsigned char>().swap(job->event.images);
      lock.lock();
    }
    job->done = true;
    decoder.done_cv.notify_all();
  }
  lock.unlock();
  my_thread_end();
}

/**
  Can a statement that was logged as a statement change tables that it does
  not name: through a view, a trigger or a stored function?
*/
bool Daemon::may_change_others(const std::vector<Token> &tokens) {
  std::set<std::string> names;
  for (const Token &token : tokens) {
    if (!token.name || token.text.size() > NAME_LEN) continue;
    names.insert(token.text);
    /* names are stored so if lower_case_table_names is not 0 */
    std::string lower = token.text;
    for (char &c : lower)
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    names.insert(lower);
  }
  if (names.empty() || names.size() > 1000) return true;
  std::string list;
  for (const std::string &name : names)
    list += (list.empty() ? "_utf8mb4 X'" : ", _utf8mb4 X'") + to_hex(name) +
            "'";
  std::vector<Result_row> rows;
  Sql_error error;
  const bool failed = exec_rows_on(
      lock_thd,
      "(SELECT 'view' FROM information_schema.tables WHERE table_type = "
      "'VIEW' AND table_name IN (" + list + ") LIMIT 1) UNION ALL "
      "(SELECT 'trigger' FROM information_schema.triggers WHERE "
      "event_object_table IN (" + list + ") LIMIT 1) UNION ALL "
      "(SELECT 'routine' FROM information_schema.routines WHERE "
      "routine_name IN (" + list + ") AND routine_schema <> 'sys' LIMIT 1)",
      &error, &rows);
  thd->store_globals();
  return failed || !rows.empty();
}

/**
  Statements in the binary log: the transaction boundaries, and statements
  that change tables without row events (DDL; DML of a session that logs in
  statement format).  The views of a tracked table that such a statement
  names are refreshed completely.
*/
void Daemon::process_query(Query_log_event *ev) {
  const char *query = ev->query;
  const size_t length = ev->q_len;
  if (query == nullptr || length == 0) return;
  const long long when = static_cast<long long>(ev->common_header->when.tv_sec);

  std::vector<std::string> words;
  size_t rest = length;
  leading_words(query, length, 12, &words, &rest);
  if (words.empty()) return;
  const std::string &w0 = words[0];
  const std::string w1 = words.size() > 1 ? words[1] : std::string();

  if (w0 == "BEGIN" || (w0 == "START" && w1 == "TRANSACTION")) {
    discard_transaction();
    in_trx = true;
    return;
  }
  if (w0 == "COMMIT") {
    commit_transaction(when);
    return;
  }
  if (w0 == "ROLLBACK") {
    /* The binary log has the rows of a transaction that was rolled back,
       or of a part of it, when it changed tables of an engine without
       transactions: these keep the changes.  The views of all its tables
       are refreshed. */
    finish_jobs(0);
    std::set<std::string> changed = trx.refresh_tables;
    for (const auto &entry : trx.tables) changed.insert(entry.first);
    if (w1 == "TO") {
      for (const std::string &key : changed) trx.refresh_table(key);
      return;
    }
    discard_transaction();
    for (const std::string &key : changed) {
      if (reader == nullptr)
        batch.changes.refresh_table(key);
      else
        batch.changes.refresh_table(key, linfo.log_file_name,
                                    reader->position());
      batch.close = true;
    }
    return;
  }
  if (w0 == "SAVEPOINT" || w0 == "RELEASE") return;
  if (w0 == "XA") {
    std::string xid = trimmed(query + rest, length - rest);
    if (w1 == "START" || w1 == "BEGIN") {
      discard_transaction();
      in_trx = true;
      xa_xid = xid;
    } else if (w1 == "COMMIT" || w1 == "ROLLBACK") {
      /* XA COMMIT xid [ONE PHASE] */
      if (xid.size() > 9 &&
          strcasecmp(xid.c_str() + xid.size() - 9, "ONE PHASE") == 0)
        xid = trimmed(xid.c_str(), xid.size() - 9);
      auto prepared = xa_prepared.find(xid);
      if (in_trx && xa_xid == xid) {
        if (w1 == "COMMIT")
          commit_transaction(when);
        else
          discard_transaction();
      } else if (prepared != xa_prepared.end()) {
        if (w1 == "COMMIT") add_transaction(&prepared->second, when);
        xa_prepared.erase(prepared);
      } else if (w1 == "COMMIT") {
        /* prepared before the daemon started reading: its rows are not
           known */
        if (!tracked.empty()) {
          wmv_log(WARNING_LEVEL,
                  "XA COMMIT of a transaction whose rows were not read; all "
                  "materialized views are refreshed");
          batch.changes.refresh_all = true;
          batch.close = true;
        }
      }
    }
    return;
  }

  /* statements that do not change the rows or the layout of a table */
  if (w0 == "ANALYZE" || w0 == "GRANT" || w0 == "REVOKE" || w0 == "FLUSH" ||
      w0 == "SET" || w0 == "REFRESH" || w0 == "OPTIMIZE" || w0 == "REPAIR" ||
      w0 == "USE")
    return;
  bool drop_schema = false;
  if (w0 == "CREATE" || w0 == "ALTER" || w0 == "DROP") {
    if (w1 == "TEMPORARY") return;
    for (size_t i = 1; i < words.size(); i++) {
      const std::string &w = words[i];
      if (w == "TABLE" || w == "TABLES" || w == "INDEX") break;
      if (w == "DATABASE" || w == "SCHEMA") {
        drop_schema = w0 == "DROP";
        break;
      }
      if (w == "VIEW" || w == "MATERIALIZED" || w == "TRIGGER" ||
          w == "PROCEDURE" || w == "FUNCTION" || w == "EVENT" || w == "USER" ||
          w == "ROLE" || w == "SERVER" || w == "TABLESPACE" ||
          w == "LOGFILE" || w == "RESOURCE" || w == "INSTANCE" || w == "UNDO")
        return;
    }
  }

  /* No row changes, the views stay as they are.  With the checks the rows
     do not change either, but the table is copied. */
  if (w0 == "ALTER" && ev->flags2_inited &&
      (ev->flags2 & OPTION_NO_FOREIGN_KEY_CHECKS) &&
      only_adds_foreign_keys(query, length))
    return;

  bool any = false;
  /* the rows of the events before the statement, as they were decoded */
  if (in_trx) finish_jobs(0);
  Changes &target = in_trx ? trx : batch.changes;
  /* the schema of the session that ran the statement: a table that the
     statement names without a schema is of it */
  const std::string default_db =
      ev->db != nullptr ? std::string(ev->db, ev->db_len) : std::string();
  const std::vector<Token> tokens = tokens_of(ev);
  std::set<std::string> named;
  for (const auto &entry : tracked) {
    const Tracked_table &table = entry.second;
    if (mentions_table(tokens, table.db, table.table, default_db) ||
        (drop_schema && mentions(tokens, table.db)))
      named.insert(entry.first);
  }
  /* DML that names a view, a table with triggers or a stored function can
     change every table */
  const bool dml = w0 == "INSERT" || w0 == "UPDATE" || w0 == "DELETE" ||
                   w0 == "REPLACE" || w0 == "LOAD" || w0 == "WITH" ||
                   w0 == "SELECT" || w0 == "DO" || w0 == "CALL";
  const bool unknown = dml && !tracked.empty() && may_change_others(tokens);
  for (const auto &entry : tracked) {
    if (unknown || named.count(entry.first)) {
      if (in_trx || reader == nullptr)
        target.refresh_table(entry.first);
      else
        target.refresh_table(entry.first, linfo.log_file_name,
                             reader->position());
      any = true;
    }
  }
  if (any && !in_trx) {
    /* the definitions may have changed: load them before going on */
    batch.reload = true;
    batch.close = true;
    wmv_log(INFORMATION_LEVEL,
            "a statement on a base table of a materialized view was read "
            "from the binary log; its views are refreshed: %.200s",
            std::string(query, length).c_str());
  }
}

void Daemon::process_event(Log_event *ev) {
  switch (ev->get_type_code()) {
    case TABLE_MAP_EVENT:
      process_table_map(static_cast<Table_map_log_event *>(ev));
      break;

    case WRITE_ROWS_EVENT:
    case UPDATE_ROWS_EVENT:
    case DELETE_ROWS_EVENT:
    case PARTIAL_UPDATE_ROWS_EVENT:
      process_rows(static_cast<Rows_log_event *>(ev));
      break;

    case XID_EVENT:
      commit_transaction(
          static_cast<long long>(ev->common_header->when.tv_sec));
      break;

    case QUERY_EVENT:
      process_query(static_cast<Query_log_event *>(ev));
      break;

    case XA_PREPARE_LOG_EVENT: {
      XA_prepare_log_event *xa = static_cast<XA_prepare_log_event *>(ev);
      if (xa->is_one_phase()) {
        commit_transaction(
            static_cast<long long>(ev->common_header->when.tv_sec));
      } else {
        /* applied when XA COMMIT is read */
        finish_jobs(0);
        /* also if it changed no table of a view: XA COMMIT refreshes all of
           them for a transaction that is not known */
        Changes &prepared = xa_prepared[xa_xid];
        if (!trx.empty()) prepared.merge(&trx, 0);
        discard_transaction();
      }
      break;
    }

    case TRANSACTION_PAYLOAD_EVENT: {
      /* a compressed transaction: the events are inside */
      Transaction_payload_log_event *payload =
          static_cast<Transaction_payload_log_event *>(ev);
      binlog::Decompressing_event_object_istream stream(
          *payload, reader->format_description_event());
      std::shared_ptr<Log_event> inner;
      while (stream >> inner) process_event(inner.get());
      if (stream.has_error()) {
        wmv_log(ERROR_LEVEL,
                "cannot decompress a transaction of the binary log (%s); all "
                "materialized views are refreshed",
                stream.get_error_str().c_str());
        discard_transaction();
        batch.changes.refresh_all = true;
        batch.close = true;
      }
      break;
    }

    case INCIDENT_EVENT:
      /* the binary log may lack changes */
      if (!tracked.empty()) {
        wmv_log(WARNING_LEVEL,
                "incident event in the binary log; all materialized views "
                "are refreshed");
        batch.changes.refresh_all = true;
        batch.close = true;
      }
      break;

    default:
      /* format description, rotate, stop, GTIDs, rows query, ... */
      break;
  }
}

/**
  Read complete transactions into the batch.

  BATCH   the batch is to be applied now
  IDLE    nothing to apply (the daemon waited for the binary log)
  FAILED  the binary log cannot be read at this position
*/
Daemon::Read_result Daemon::read_batch(std::string *why) {
  for (;;) {
    if (should_stop()) return Read_result::STOP;
    const my_off_t pos = reader->position();
    const bool in_target_file =
        target_set &&
        compare_log_name(linfo.log_file_name, target_file.c_str()) == 0;
    if (target_set) {
      /* exactly up to the position noted while the tables were locked */
      if (in_target_file && pos >= target_pos) return Read_result::BATCH;
    } else {
      if (!sv_enabled)
        return batch.has_work() ? Read_result::BATCH : Read_result::IDLE;
      if (mview_registry_version.load() != registry_version && !in_trx)
        /* new views: their tables must be tracked from here on */
        return batch.has_work() ? Read_result::BATCH : Read_result::IDLE;
    }

    if (limit_set && reading_active && pos >= limit) limit_set = false;
    if (!limit_set) {
      /* As the dump thread: the end position first, then whether the file
         is the active one. */
      const my_off_t end = mysql_bin_log.get_binlog_end_pos();
      const bool active = mysql_bin_log.is_active(linfo.log_file_name);
      if (active && pos > end) {
        /* RESET BINARY LOGS AND GTIDS: another file of the same name */
        *why = std::string("the binary log ") + linfo.log_file_name +
               " ends before the position " + std::to_string(pos);
        pause(100);
        return Read_result::FAILED;
      }
      if (active && pos >= end) {
        if (target_set) {
          /* written and not yet readable: a moment */
          wait_for_binlog(pos, 10);
          continue;
        }
        if (batch.has_work()) return Read_result::BATCH;
        st_caught_up.store(true);
        set_state("waiting for the binary log");
        wait_for_binlog(pos, sv_idle_wait_timeout);
        return Read_result::IDLE;
      }
      st_caught_up.store(false);
      set_state("reading the binary log");
      if (commit_barrier()) {
        absorb_kill();
        continue;
      }
      limit = active ? end : 0;
      if (in_target_file && (limit == 0 || limit > target_pos))
        limit = target_pos;
      reading_active = active || in_target_file;
      limit_set = true;
    }

    Log_event *ev = reader->read_event_object();
    if (ev == nullptr) {
      if (reader->has_fatal_error()) {
        *why = std::string("error reading ") + linfo.log_file_name + " at " +
               std::to_string(pos) + ": " + reader->get_error_str();
        return Read_result::FAILED;
      }
      if (reading_active) {
        *why = std::string("unexpected end of ") + linfo.log_file_name +
               " at " + std::to_string(pos);
        return Read_result::FAILED;
      }
      if (in_target_file) {
        *why = "the binary log ends before the position that was noted";
        return Read_result::FAILED;
      }
      if (next_file(why)) return Read_result::FAILED;
      limit_set = false;
      continue;
    }
    if (!in_trx && mview_registry_version.load() != registry_version) {
      /* The views changed.  This event may be the first of a transaction
         that changes the tables of a new view: it is read again when the
         views are loaded (see the adoption of views in load_registry). */
      delete ev;
      limit_set = false;
      if (reader->seek(pos)) {
        *why = "cannot go back in the binary log";
        return Read_result::FAILED;
      }
      return batch.has_work() || target_set ? Read_result::BATCH
                                            : Read_result::IDLE;
    }
    process_event(ev);
    delete ev;
    read_failures = 0;

    st_read_pos.store(reader->position());
    if (!in_trx) {
      batch.end_file = linfo.log_file_name;
      batch.end_pos = reader->position();
      batch.has_end = true;
      if (!target_set &&
          (batch.close || batch.changes.rows >= sv_batch_rows ||
           batch.transactions >= sv_batch_transactions))
        return Read_result::BATCH;
    }
    /* The rows need more memory than warp_mview_batch_memory: with the
       tables locked and the snapshot open they go to the delta tables;
       without, the reader stops (also in a transaction) for the lock. */
    if (batch.stage_failed && batch.staged)
      return Read_result::BATCH; /* not at the target: read again */
    if (over_memory() && may_stage()) {
      if (target_set) {
        if (snapshot_open && stage_rows()) {
          if (batch.staged) return Read_result::BATCH;
          /* nothing was staged: the batch stays in memory */
          batch.stage_failed = false;
          no_stage = true;
          no_stage_file = target_file;
          no_stage_pos = target_pos;
        }
      } else if (could_stage()) {
        batch.memory_full = true;
        memory_floor = batch.changes.bytes + trx.bytes;
        return Read_result::BATCH;
      }
    }
  }
}

/* ------------------------------------------------------------------ */
/* Applier                                                             */
/* ------------------------------------------------------------------ */


/* The row keys of the changed rows of every table of the batch */
/* A join view with a WHERE has changes of instances other than its root
   that are not applied: it must be applied with its base tables locked. */
bool Daemon::join_where_needs_pin(size_t view) const {
  const Mview_def &def = views[view];
  const View_rt &v = rt[view];
  if (def.is_aggregate || !v.join_where || !v.maintained || v.needs_refresh)
    return false;
  const unsigned start = join_where_start(view);
  for (size_t t = 0; t < def.tables.size(); t++) {
    if (t == def.root) continue;
    auto changes = batch.changes.tables.find(
        table_key(def.tables[t].db, def.tables[t].table));
    if (changes == batch.changes.tables.end()) continue;
    size_t applied = 0;
    {
      auto done = v.consumed.find(changes->first);
      if (done != v.consumed.end()) applied = done->second;
    }
    for (size_t at = 0; at < changes->second.rows.size(); at++) {
      const Row_change &row = changes->second.rows[at];
      if (row.synthetic ? at >= applied : row.trx >= start) return true;
    }
  }
  return false;
}

void Daemon::make_key_sets(std::map<std::string, Key_sets> *keys,
                           unsigned from_trx, int consumer) {
  /* the row keys of the instances of the join views (key_set_id()) */
  std::map<std::string, const Mview_table *> instances;
  for (size_t i = 0; i < views.size(); i++) {
    if (views[i].is_aggregate || !(rt[i].maintained || rt[i].needs_refresh))
      continue;
    for (const Mview_table &table : views[i].tables)
      instances.emplace(key_set_id(table), &table);
  }
  for (const auto &instance : instances) {
    const Mview_table &table = *instance.second;
    const std::string tkey = table_key(table.db, table.table);
    auto changes = batch.changes.tables.find(tkey);
    if (changes == batch.changes.tables.end()) continue;
    const auto &entry = *changes;
    Key_sets &sets = (*keys)[instance.first];
    if (tracked.find(tkey) == tracked.end()) {
      sets.bad = true;
      sets.why = "the table is not tracked any more";
      continue;
    }
    std::vector<unsigned> slots;
    if (table.pk_ordinals.empty()) {
      sets.bad = true;
      sets.why = "it has no columns that can identify its rows";
    }
    for (unsigned ordinal : table.pk_ordinals) {
      const int slot = entry.second.slot(ordinal);
      if (slot < 0) {
        sets.bad = true;
        sets.why = "the row key was not decoded";
        break;
      }
      slots.push_back(static_cast<unsigned>(slot));
    }
    const bool single = slots.size() == 1;
    std::string old_key, new_key;

    /* The rows of the table of a hidden view: for the view that asks,
       the ones that it has not applied (see "Hidden views"). */
    size_t applied = 0;
    if (consumer >= 0) {
      auto done = rt[consumer].consumed.find(tkey);
      if (done != rt[consumer].consumed.end()) applied = done->second;
    }
    for (size_t at = 0; at < entry.second.rows.size(); at++) {
      const Row_change &row = entry.second.rows[at];
      if (sets.bad) break;
      if (row.synthetic) {
        if (consumer < 0 || at < applied) continue;
      } else if (row.trx < from_trx) {
        continue;
      }
      old_key.clear();
      new_key.clear();
      bool old_null = false, new_null = false;
      const bool has_old = row.kind != Row_change::INSERT;
      const bool has_new = row.kind != Row_change::DELETE;
      if (!single) {
        old_key.push_back('(');
        new_key.push_back('(');
      }
      for (size_t k = 0; k < slots.size() && !sets.bad; k++) {
        const Cell *before =
            has_old && slots[k] < row.before.size() ? &row.before[slots[k]]
                                                    : nullptr;
        const Cell *after =
            has_new && slots[k] < row.after.size() ? &row.after[slots[k]]
                                                   : nullptr;
        /* binlog_row_image=MINIMAL: the after image of an update has a
           key column only when it changed */
        if (has_old && after != nullptr && after->state == Cell_state::ABSENT)
          after = before;
        for (int image = 0; image < 2; image++) {
          const bool wanted = image == 0 ? has_old : has_new;
          if (!wanted) continue;
          const Cell *cell = image == 0 ? before : after;
          std::string &key = image == 0 ? old_key : new_key;
          const bool null_value = cell != nullptr &&
                                  cell->state == Cell_state::SQL_NULL &&
                                  table.key_nullable;
          if (!null_value &&
              (cell == nullptr || cell->state != Cell_state::VALUE ||
               !cell->exact)) {
            sets.bad = true;
            if (cell == nullptr || cell->state == Cell_state::ABSENT)
              sets.why = "a row key column is not in the row image";
            else if (cell->state == Cell_state::SQL_NULL)
              sets.why = "a primary key column is NULL";
            else if (cell->state == Cell_state::UNSUPPORTED)
              sets.why = cell->literal();
            else
              sets.why = "a row key column has no exact literal (FLOAT)";
            break;
          }
          if (null_value) (image == 0 ? old_null : new_null) = true;
          if (k) key.push_back(',');
          if (null_value)
            key.append("NULL");
          else
            cell->append_literal(&key);
        }
      }
      if (sets.bad) break;
      if (!single) {
        old_key.push_back(')');
        new_key.push_back(')');
      }
      if (has_old) (old_null ? sets.old_null_keys : sets.old_keys).insert(old_key);
      if (has_new) (new_null ? sets.new_null_keys : sets.new_keys).insert(new_key);
    }
    if (sets.bad) {
      sets.old_keys.clear();
      sets.new_keys.clear();
      sets.old_null_keys.clear();
      sets.new_null_keys.clear();
      if (logged_undecodable.insert(instance.first).second)
        wmv_log(WARNING_LEVEL,
                "the row keys of the changed rows of %s cannot be used "
                "(%s); its materialized views are refreshed completely",
                printable_key(tkey).c_str(), sets.why.c_str());
    }
  }
}

/* A FROM template with the sources of the table instances filled in */
static std::string substitute(const std::string &from,
                              const std::vector<std::string> &sources) {
  std::string out = from;
  for (size_t t = 0; t < sources.size(); t++) {
    const std::string token = "`mv$source$" + std::to_string(t) + "`";
    size_t at = 0;
    while ((at = out.find(token, at)) != std::string::npos) {
      out.replace(at, token.size(), sources[t]);
      at += sources[t].size();
    }
  }
  return out;
}

static std::vector<std::string> base_sources(const Mview_def &def) {
  std::vector<std::string> sources;
  for (const Mview_table &table : def.tables)
    sources.push_back(qname(table.db, table.table));
  return sources;
}

/* Make a temporary table for row keys of the root table of a view, without
   a transaction. */
bool Daemon::create_root_table(size_t view, const std::string &name,
                               Sql_error *error) {
  const Mview_def &def = views[view];
  const View_rt &v = rt[view];
  const Mview_table &root = def.tables[def.root];
  std::string select = " ENGINE=InnoDB AS SELECT ";
  std::string cols;
  for (size_t k = 0; k < root.pk_columns.size(); k++) {
    if (k) {
      select += ", ";
      cols += ", ";
    }
    select += qi(root.alias) + "." + qi(root.pk_columns[k]) + " AS " +
              v.key_cols[k];
    cols += v.key_cols[k];
  }
  select += " FROM " + qname(root.db, root.table) + " AS " + qi(root.alias) +
            " LIMIT 0";
  /* The primary key only removes duplicates; a key that cannot be
     indexed (a prefix of a TEXT column) works without it.  A nullable root
     key gets a UNIQUE key: a PRIMARY KEY would make its columns NOT NULL
     and INSERT IGNORE would turn NULLs into zeros. */
  if (exec("CREATE TEMPORARY TABLE " + name +
               (root.key_nullable ? " (UNIQUE KEY (" : " (PRIMARY KEY (") +
               cols + "))" + select,
           error)) {
    exec("ROLLBACK");
    if (is_transient(error->code)) return true;
    if (exec("CREATE TEMPORARY TABLE " + name + select, error)) {
      exec("ROLLBACK");
      return true;
    }
  }
  return false;
}

/* Make the temporary table K of a view: one row per root key that is
   recomputed, with the column types of the row key of the root. */
bool Daemon::ensure_key_table(size_t view, Sql_error *error) {
  View_rt &v = rt[view];
  if (v.tmp_ready) return false;
  const Mview_def &def = views[view];

  for (const std::string &table : v.tmp_tables)
    exec("DROP TEMPORARY TABLE IF EXISTS " + table);
  if (create_root_table(view, v.key_table, error)) return true;
  if (v.join_where) {
    v.warp_delta = all_tables_warp(def);
    for (size_t t = 0; t < def.tables.size(); t++) {
      if (create_delta_table(def.tables[t], v.tmp_tables[1 + t], v.warp_delta,
                             error)) {
        exec("ROLLBACK");
        return true;
      }
    }
  }
  if (exec("COMMIT", error)) return true;
  v.tmp_ready = true;
  return false;
}

/**
  Run head + <keys> + tail for all keys, sv_in_list_chunk_size at a time.

  @param as_values      the keys are rows of INSERT ... VALUES
  @param single_column  the key is one column (not parenthesized)
*/
bool Daemon::insert_keys(const std::string &head, const std::string &tail,
                         const std::unordered_set<std::string> &keys,
                         bool as_values, bool single_column,
                         Sql_error *error) {
  const size_t chunk = sv_in_list_chunk_size ? sv_in_list_chunk_size : 1;
  std::string sql;
  size_t n = 0;
  for (const std::string &key : keys) {
    if (n == 0) {
      sql = head;
    } else {
      sql.push_back(',');
    }
    if (as_values && single_column) {
      sql.push_back('(');
      sql.append(key);
      sql.push_back(')');
    } else {
      sql.append(key);
    }
    if (++n == chunk) {
      sql.append(tail);
      if (exec(sql, error)) return true;
      n = 0;
    }
  }
  if (n > 0) {
    sql.append(tail);
    if (exec(sql, error)) return true;
  }
  return false;
}

/**
  Run head + "lhs <=> key OR ..." + ")" for keys with a NULL,
  sv_in_list_chunk_size at a time.
*/
bool Daemon::insert_null_keys(const std::string &head, const std::string &lhs,
                              const std::unordered_set<std::string> &keys,
                              Sql_error *error) {
  const size_t chunk = sv_in_list_chunk_size ? sv_in_list_chunk_size : 1;
  std::string sql;
  size_t n = 0;
  for (const std::string &key : keys) {
    sql += (n == 0 ? head : std::string(" OR ")) + lhs + " <=> " + key;
    if (++n == chunk) {
      if (exec(sql + ")", error)) return true;
      sql.clear();
      n = 0;
    }
  }
  if (n > 0 && exec(sql + ")", error)) return true;
  return false;
}

/**
  A derived table with the rows that a table had before the batch: its rows and
  the old images of the changed rows, without the new images.  (A row that
  changed twice has a new image that is an old one, too: neither remains.)
  The columns are those of the delta table.

  Rows are the same if all these columns have the same bytes, so this needs no
  key: of n equal rows and m new images of such a row, n - m remain.  It reads
  the whole table.
*/
bool Daemon::old_source(const Mview_table &table, const std::string &delta,
                        std::string *source, Sql_error *error) {
  std::vector<Result_row> types;
  if (exec_rows("SHOW COLUMNS FROM " + qname(table.db, table.table), error,
                &types))
    return true;
  std::string columns, same;
  for (const std::string &column : table.ref_columns) {
    const std::string name = qi(column);
    bool floating = false;
    for (const Result_row &type : types)
      if (type[0].second == column)
        floating = type[1].second.compare(0, 5, "float") == 0 ||
                   type[1].second.compare(0, 6, "double") == 0;
    columns += name + ", ";
    /* the text of a FLOAT has not all of its digits; a sort uses only the
       start of a long string */
    same += (same.empty() ? "" : ", ") +
            (floating ? name : "SHA2(CAST(" + name + " AS BINARY), 256)");
  }
  *source = "(SELECT " + columns + "`mv$sign` FROM (SELECT " + columns +
            "`mv$sign`, SUM(`mv$sign` > 0) OVER (PARTITION BY " +
            (same.empty() ? "NULL" : same) +
            ") AS `mv$gone`, ROW_NUMBER() OVER (PARTITION BY " +
            (same.empty() ? "" : same + ", ") +
            "`mv$sign` > 0) AS `mv$number` FROM (SELECT " + columns +
            "0 AS `mv$sign` FROM " + qname(table.db, table.table) +
            " UNION ALL SELECT " + columns + "`mv$sign` FROM " + delta +
            ") AS `mv$all`) AS `mv$counted` WHERE `mv$sign` <= 0 AND "
            "`mv$number` > `mv$gone`)";
  return false;
}

/**
  Find the row keys of the root rows that the changed rows of an instance are
  or were joined to.

  The instance is its delta table and must be matched.  Every other changed
  instance that this depends on is tried as its base table (rows that did
  not change) and as its delta table (rows that changed in the same batch);
  the root and the other instances are their base tables.  An old row of the
  join consists of old images of changed rows and of rows that are still
  there, so one of the combinations has it.  A changed row of the root is not
  looked for: its key is known.

  @param changed   the changed instances
  @param delta     the first delta table in the temporary tables of the view
  @param roots     the table for the keys

  Many other instances would be too many combinations.  Then the old contents
  of the tables are computed (old_source()): a changed row matters to a root
  row either in the join as it was or in the join as it is now.
*/
bool Daemon::find_roots(size_t view, size_t target,
                        const std::vector<size_t> &changed, size_t delta,
                        const std::string &roots, Sql_error *error) {
  const Mview_def &def = views[view];
  const View_rt &v = rt[view];
  const Mview_table &table = def.tables[target];
  const Mview_table &root = def.tables[def.root];
  std::vector<size_t> others;
  for (size_t t : changed)
    if (t != target && t != def.root &&
        (!def.has_links ||
         std::find(table.depends.begin(), table.depends.end(), t) !=
             table.depends.end()))
      others.push_back(t);
  const bool combine = others.size() <= MAX_FIND_TABLES;
  std::string insert = "INSERT IGNORE INTO " + roots + " (", keys;
  for (size_t k = 0; k < v.key_cols.size(); k++) {
    insert += (k ? ", " : "") + v.key_cols[k];
    keys += (k ? ", " : "") + qi(root.alias) + "." + qi(root.pk_columns[k]);
  }
  const bool link = def.has_links && table.null_extension_read;
  /* a row of the delta table, not a NULL-extended row: the sign column is
     never NULL, a column of the row key may be */
  const std::string where =
      " WHERE " +
      (link && !table.link_where.empty() ? table.link_where + " AND " : "") +
      qi(table.alias) + ".`mv$sign` ";
  const unsigned joins = combine ? 1U << others.size() : 2;
  for (unsigned mask = 0; mask < joins; mask++) {
    std::vector<std::string> sources = base_sources(def);
    sources[target] = v.tmp_tables[delta + target];
    for (size_t o = 0; o < others.size(); o++) {
      const std::string &images = v.tmp_tables[delta + others[o]];
      if (combine) {
        if (mask & (1U << o)) sources[others[o]] = images;
      } else if (mask == 1 && old_source(def.tables[others[o]], images,
                                         &sources[others[o]], error)) {
        return true;
      }
    }
    const std::string select =
        "SELECT DISTINCT " + keys + " " +
        substitute(link ? table.link_from : def.from_template, sources) + where +
        (combine ? "IS NOT NULL" : mask == 0 ? "> 0" : "< 0");
    /* An aggregate view may read the snapshot of its transaction, which
       INSERT ... SELECT does not (InnoDB). */
    if (def.is_aggregate
            ? copy_rows(select, v.key_cols.size(), insert + ") VALUES ", error)
            : exec(insert + ") " + select, error))
      return true;
  }
  return false;
}

/**
  One attempt to apply the batch to a join view, in one transaction:

    K := root keys of the changed rows
    delete the rows of the view whose root key is in K
    insert the rows of the join whose root key is in K
    [record the position of the view - not needed while this is idempotent]
    commit

  @retval false committed
  @retval true  error; the caller rolls back
*/
bool Daemon::apply_view_once(size_t view,
                             const std::map<std::string, Key_sets> &keys,
                             Sql_error *error, std::string *need_refresh,
                             bool commit) {
  const Mview_def &def = views[view];
  View_rt &v = rt[view];
  const Mview_table &root = def.tables[def.root];
  const bool root_single = root.pk_columns.size() == 1;
  v.cascade_pending.clear();
  v.cascade_changed = false;

  for (const Mview_table &table : def.tables) {
    if (!def.has_links && table.null_extension_read && keys.count(key_set_id(table)) &&
        keys.at(key_set_id(table)).size() > 0) {
      *need_refresh = "an ON condition reads the columns of " + table.alias +
                      ", a changed table, in rows without a match in it";
      return false;
    }
  }

  mview_set_maintenance_mode(thd, true);
  /* a multi-table DELETE resolves its target alias in the current schema */
  if (exec("USE " + qi(def.db), error)) return true;
  if (ensure_key_table(view, error)) return true;

  std::string k_cols;
  for (size_t k = 0; k < v.key_cols.size(); k++) {
    if (k) k_cols += ", ";
    k_cols += v.key_cols[k];
  }
  const std::string insert_k =
      "INSERT IGNORE INTO " + v.key_table + " (" + k_cols + ") ";

  /* -- begin (autocommit is off: the first statement starts it) -- */
  if (exec("DELETE FROM " + v.key_table, error)) return true;

  /* -- 1. root keys -- */
  std::string root_pk_list; /* `r`.`pk0`, `r`.`pk1` */
  std::string detail_root_list; /* `warp_mvd`.`key0`, ... */
  for (size_t k = 0; k < root.pk_columns.size(); k++) {
    if (k) {
      root_pk_list += ", ";
      detail_root_list += ", ";
    }
    root_pk_list += qi(root.alias) + "." + qi(root.pk_columns[k]);
    detail_root_list += "`warp_mvd`." + qi(root.key_columns[k]);
  }

  for (size_t t = 0; t < def.tables.size(); t++) {
    const Mview_table &table = def.tables[t];
    auto sets = keys.find(key_set_id(table));
    if (sets == keys.end()) continue;
    const bool single = table.pk_columns.size() == 1;

    if (t == def.root) {
      /* the old and the new keys of the root are root keys */
      const std::string head = insert_k + "VALUES ";
      if (insert_keys(head, "", sets->second.old_keys, true, single, error) ||
          insert_keys(head, "", sets->second.new_keys, true, single, error) ||
          insert_keys(head, "", sets->second.old_null_keys, true, single,
                      error) ||
          insert_keys(head, "", sets->second.new_null_keys, true, single,
                      error))
        return true;
      continue;
    }

    std::string detail_t_list, alias_pk_list;
    for (size_t k = 0; k < table.pk_columns.size(); k++) {
      if (k) {
        detail_t_list += ", ";
        alias_pk_list += ", ";
      }
      detail_t_list += "`warp_mvd`." + qi(table.key_columns[k]);
      alias_pk_list += qi(table.alias) + "." + qi(table.pk_columns[k]);
    }
    if (!single) {
      detail_t_list = "(" + detail_t_list + ")";
      alias_pk_list = "(" + alias_pk_list + ")";
    }
    /* old keys: the rows of the view that were made from the row */
    const std::string old_head = insert_k + "SELECT DISTINCT " +
                                 detail_root_list + " FROM " + v.name +
                                 " AS `warp_mvd` WHERE ";
    if (insert_keys(old_head + detail_t_list + " IN (", ")",
                    sets->second.old_keys, false, single, error) ||
        insert_null_keys(old_head + "(", detail_t_list,
                         sets->second.old_null_keys, error))
      return true;
    /* new keys: the root rows the row joins with now.  The condition on
       the table makes the outer joins towards it inner joins.  The WHERE
       of the view is not applied: a root row whose only match fails it
       loses its NULL-extended row. */
    const std::string new_head = insert_k + "SELECT DISTINCT " +
                                 root_pk_list + " " + def.from_sql + " WHERE ";
    if (insert_keys(new_head + alias_pk_list + " IN (", ")",
                    sets->second.new_keys, false, single, error) ||
        insert_null_keys(new_head + "(", alias_pk_list,
                         sets->second.new_null_keys, error))
      return true;
  }

  if (v.join_where) {
    /* Old rows of the join that the WHERE filtered out are not in the
       view, but when they go away a NULL-extended row of their root row
       may appear.  They are found through the join itself, and so are the
       root rows that a row matters to without being in a row of the join
       (null_extension_read). */
    std::vector<size_t> changed;
    for (size_t t = 0; t < def.tables.size(); t++) {
      if (t == def.root) continue;
      if (clear_delta_table(view, def.tables[t], v.tmp_tables[1 + t], error))
        return true;
      size_t rows = 0;
      if (fill_delta(view, t, v.tmp_tables[1 + t], !v.null_links, -1, 0,
                     join_from_trx, &rows, need_refresh, error))
        return true;
      if (!need_refresh->empty()) return false;
      if (rows > 0) changed.push_back(t);
    }
    for (size_t target : changed) {
      /* A row of a table that no outer join NULL-extends takes the rows of
         the view it is in with it, no other row appears. */
      if (def.has_links && !def.tables[target].null_supplying) continue;
      if (find_roots(view, target, changed, 1, v.key_table, error))
        return true;
    }
  }

  long long root_keys = 0;
  if (exec("SELECT CAST(COUNT(*) AS CHAR) FROM " + v.key_table, error, &root_keys))
    return true;

  if (root_keys > 0) {
    /* -- 2. delete the rows of the root keys -- */
    std::string on;
    for (size_t k = 0; k < root.pk_columns.size(); k++) {
      if (k) on += " AND ";
      on += "`warp_mvd`." + qi(root.key_columns[k]) +
            (root.key_nullable ? " <=> `warp_mvk`." : " = `warp_mvk`.") +
            v.key_cols[k];
    }
    /* The rows that are replaced, for the views that read this one.  A key
       can be in the table more than once (UNIQUE allows that if a column is
       NULL): a changed row counts once. */
    const std::string cascade_from =
        "FROM " + v.name + " AS `warp_mvd` JOIN (SELECT DISTINCT * FROM " +
        v.key_table + ") AS `warp_mvk` ON " + on;
    if (cascade_capture(view, true, "`warp_mvd`", cascade_from, error))
      return true;
    if (exec("DELETE `warp_mvd` FROM " + v.name + " AS `warp_mvd` JOIN " +
                 v.key_table + " AS `warp_mvk` ON " + on,
             error))
      return true;

    /* -- 3. insert them again from the join -- */
    std::string k_select;
    for (size_t k = 0; k < v.key_cols.size(); k++) {
      if (k) k_select += ", ";
      k_select += "`warp_mvk`." + v.key_cols[k];
    }
    std::string sql = "INSERT INTO " + v.name + " (" + def.detail_columns +
                      ") " + def.detail_select + " " + def.from_sql + " WHERE ";
    if (!def.where_sql.empty()) sql += "(" + def.where_sql + ") AND ";
    if (root.key_nullable) {
      std::string match;
      for (size_t k = 0; k < root.pk_columns.size(); k++)
        match += std::string(k ? " AND " : "") + qi(root.alias) + "." +
                 qi(root.pk_columns[k]) + " <=> `warp_mvk`." + v.key_cols[k];
      sql += "EXISTS (SELECT 1 FROM " + v.key_table + " AS `warp_mvk` WHERE " +
             match + ")";
    } else {
      sql += (root_single ? root_pk_list : "(" + root_pk_list + ")") +
             " IN (SELECT " + k_select + " FROM " + v.key_table +
             " AS `warp_mvk`)";
    }
    if (!def.order_sql.empty()) sql += " ORDER BY " + def.order_sql;
    if (exec(sql, error)) return true;
    if (cascade_capture(view, false, "`warp_mvd`", cascade_from, error))
      return true;
  }

  /* -- [record position] --
     Not needed: recomputing by root key may be repeated.  (Aggregate views
     record theirs here, see apply_agg_once().) */

  st_keys.fetch_add(static_cast<unsigned long long>(root_keys));
  if (!commit) return false; /* the caller commits */
  /* -- commit -- */
  if (cascade_before_commit(view)) return true;
  if (exec("COMMIT", error)) return true;
  cascade_publish(view);
  return false;
}

/**
  After a failed attempt: roll back, decide what is next.

  OK       try again
  STOP     the daemon stops
  RESTART  the registry changed; the batch is applied again after a reload
  REPIN    the locks on the base tables are released; apply the batch again
  and *give_up when the error is not transient and the attempts are used up.
*/
Apply_result Daemon::after_error(const Sql_error &error, unsigned *attempt,
                                 bool *give_up, const char *what,
                                 const std::string &view) {
  *give_up = false;
  st_apply_errors.fetch_add(1);
  const bool stopping = should_stop();
  rollback();
  if (stopping || should_stop()) return Apply_result::STOP;
  absorb_kill();

  const bool transient = is_transient(error.code);
  (*attempt)++;
  if (*attempt == 1 || !transient)
    log_limited(WARNING_LEVEL,
                view + what + std::to_string(error.code),
                std::string(what) + " of materialized view " + view +
                    " failed: " + std::to_string(error.code) + " " +
                    error.message + "; statement: " + last_failed_sql);
  if (mview_registry_version.load() != registry_version && !transient)
    return Apply_result::RESTART; /* e.g. the view was dropped */
  if (!transient && *attempt >= sv_retry_limit) {
    *give_up = true;
    return Apply_result::OK;
  }
  /* Not with the base tables locked: who has the lock that we need may wait
     for them, a REFRESH of the user for example.  We would fail every time,
     and writes to the tables would wait for us. */
  const bool repin = transient && pin_held;
  if (repin) release_pin();
  /* locks are expected now and then: wait a little longer every time */
  pause(transient ? std::min<unsigned long>(100UL * *attempt, 5000UL) : 100UL);
  if (should_stop()) return Apply_result::STOP;
  if (!sv_enabled && transient) {
    /* paused while waiting for a lock: the batch is kept */
    return Apply_result::RESTART;
  }
  return repin ? Apply_result::REPIN : Apply_result::OK;
}

Apply_result Daemon::refresh_view(size_t view, const char *reason) {
  View_rt &v = rt[view];
  if (!views[view].owner.empty()) {
    /* A hidden view is filled by the REFRESH of the view of the user,
       which comes after it. */
    v.maintained = false;
    v.needs_refresh = false;
    const size_t root = v.root;
    if (root != view && views[root].owner.empty() &&
        views[root].refresh_mode == Mview_refresh_mode::SYNCHRONOUS &&
        rt[root].valid) {
      auto stale = known.find(rt[root].name);
      if (stale == known.end() || !stale->second.stale) {
        wmv_log(INFORMATION_LEVEL,
                "materialized view %s is refreshed because %s, the table "
                "of one of its common table expressions or derived tables, "
                "has to be: %s",
                rt[root].name.c_str(), v.name.c_str(), reason);
        rt[root].needs_refresh = true;
        refreshed.erase(rt[root].name);
      }
    }
    return Apply_result::OK;
  }
  wmv_log(INFORMATION_LEVEL, "refreshing materialized view %s: %s",
          v.name.c_str(), reason);
  /* REFRESH locks the base tables itself and may wait for writers that
     are queued behind the read locks of this daemon: never refresh while
     holding them.  The rest of the batch is applied again under a new
     pin; this view skips what the refresh already covers. */
  const bool was_pinned = pin_held;
  if (was_pinned) release_pin();
  unsigned attempt = 0;
  for (;;) {
    Sql_error error;
    mview_set_maintenance_mode(thd, true);
    if (!exec("REFRESH MATERIALIZED VIEW " + v.name, &error) &&
        !exec("COMMIT", &error)) {
      mview_set_maintenance_mode(thd, true);
      st_full_refreshes.fetch_add(1);
      v.tmp_ready = false;
      v.force_pin = false;
      if (views[view].is_aggregate) {
        /* REFRESH records the position the view is exact as of */
        load_index_files();
        const bool failed = read_view_position(view, false, &error);
        exec(failed ? "ROLLBACK" : "COMMIT");
        if (failed || !position_usable(view)) {
          mark_stale(view, "REFRESH MATERIALIZED VIEW did not record a "
                           "binary log position that is in the binary log");
          return Apply_result::FAILED;
        }
        trx_ordinals.clear();
        for (const auto &end : batch.trx_ends)
          trx_ordinals.push_back(file_ordinal(end.first));
      }
      mark_in_sync(view);
      refreshed[v.name] = depends_mark();
      if (!views[view].is_aggregate) {
        /* it has the rows of the batch, whatever happens to the batch */
        join_where_done(view);
        note_consumed(view);
        join_refreshed[v.name] = {v.jw_batch, v.jw_applied_trx, v.consumed};
      }
      /* its hidden views were filled too: they are looked at again when
         the registry is loaded, which the REFRESH has asked for */
      if (v.in_tree)
        for (size_t m = 0; m < rt.size(); m++)
          if (m != view && rt[m].root == view) {
            rt[m].maintained = false;
            rt[m].needs_refresh = false;
          }
      return was_pinned ? Apply_result::REPIN : Apply_result::OK;
    }
    bool give_up = false;
    const Apply_result next =
        after_error(error, &attempt, &give_up, "REFRESH", v.name);
    mview_set_maintenance_mode(thd, true);
    if (next != Apply_result::OK) return next;
    if (give_up) {
      mark_stale(view, ("REFRESH MATERIALIZED VIEW failed: " +
                        std::to_string(error.code) + " " + error.message)
                           .c_str());
      return Apply_result::FAILED;
    }
  }
}

Apply_result Daemon::apply_view(size_t view,
                                const std::map<std::string, Key_sets> &keys) {
  View_rt &v = rt[view];
  unsigned attempt = 0;
  for (;;) {
    Sql_error error;
    std::string need_refresh;
    if (!apply_view_once(view, keys, &error, &need_refresh)) {
      if (need_refresh.empty()) return Apply_result::OK;
      rollback();
      if (should_stop()) return Apply_result::STOP;
      log_limited(WARNING_LEVEL, v.name + ": " + need_refresh,
                  "materialized view " + v.name +
                      " cannot be updated from the binary "
                      "log (" + need_refresh +
                      "); it is refreshed completely instead");
      return refresh_view(view, need_refresh.c_str());
    }
    v.tmp_ready = false; /* made again by the next attempt */
    bool give_up = false;
    const Apply_result next =
        after_error(error, &attempt, &give_up, "the update", v.name);
    if (next != Apply_result::OK) return next;
    if (give_up)
      return refresh_view(view, "its changes could not be applied");
  }
}

/* ------------------------------------------------------------------ */
/* Aggregate views                                                     */
/* ------------------------------------------------------------------ */

/*
  The table of an aggregate view has one row per group: the group columns,
  the row count of the group and the aggregate states (sql/mview.h).  The
  old and new images of the changed base rows are loaded into one temporary
  "delta" table per changed table instance (the referenced columns plus
  `mv$sign`: -1 for an old image, +1 for a new one), and the FROM clause of
  the view is evaluated with delta tables in the place of base tables.

  A view that reads its base tables for this (every view but a
  delta-capable view of one table) must see them exactly as of the end of
  the batch.  The daemon "pins" them: its second session takes LOCK TABLES
  ... READ on them, which waits for the transactions that wrote them; the
  end of the binary log is noted and read up to; the views are updated and
  the tables are unlocked.  The lock is kept while the views are updated
  for all engines: the statements that read the base tables are INSERT ...
  SELECT, which InnoDB does not read from the snapshot of a REPEATABLE
  READ transaction (it uses locking reads, see ha_innobase::store_lock()),
  so a snapshot taken under the lock would not be used.  Exceptions are
  views whose tables and base tables are all of one engine that reads
  them from a consistent snapshot (begin_snapshot()): aggregate views of
  InnoDB or WARP, and WARP join views with a WHERE.

  Adding deltas is not idempotent.  The state table of the view has the
  binary log position up to which the view is exact; it is locked and read
  first in the transaction of the view, only later changes are applied,
  and it is set to the end of the batch in the same transaction.
*/

static const char *base_name(const std::string &file) {
  return file.c_str() + dirname_length(file.c_str());
}

void Daemon::load_index_files() {
  index_files.clear();
  if (!mysql_bin_log.is_open()) return;
  Log_info info;
  mysql_bin_log.lock_index();
  int error = mysql_bin_log.find_log_pos(&info, NullS, false);
  while (!error) {
    index_files.push_back(
        info.log_file_name + dirname_length(info.log_file_name));
    error = mysql_bin_log.find_next_log(&info, false);
  }
  mysql_bin_log.unlock_index();
}

/* The place of a binary log file in the index, -1 when it is not there */
int Daemon::file_ordinal(const std::string &file) const {
  const char *name = base_name(file);
  for (size_t i = 0; i < index_files.size(); i++)
    if (index_files[i] == name) return static_cast<int>(i);
  return -1;
}

/* Whether the transaction of the row ends after a position */
bool Daemon::row_is_after(const Row_change &row, int ordinal,
                          my_off_t pos) const {
  if (row.trx >= trx_ordinals.size()) return true;
  const int row_ordinal = trx_ordinals[row.trx];
  if (row_ordinal != ordinal) return row_ordinal > ordinal || row_ordinal < 0;
  return batch.trx_ends[row.trx].second > pos;
}

/* Was the view filled after the statements that changed the table?  They are
   in the view then: a view is often created before the daemon has read the
   CREATE TABLE of its tables, and to fill it again can take long. */
bool Daemon::filled_after(size_t view, const std::string &key) const {
  const Mview_def &def = views[view];
  const auto end = batch.changes.statement_ends.find(key);
  if (end == batch.changes.statement_ends.end() || def.filled_file.empty())
    return false;
  const int filled = file_ordinal(def.filled_file);
  const int changed = file_ordinal(base_name(end->second.first));
  if (filled < 0 || changed < 0) return false;
  return changed < filled ||
         (changed == filled && end->second.second <= def.filled_pos);
}

/* Read (and with for_update, lock) the position of an aggregate view */
bool Daemon::read_view_position(size_t view, bool for_update,
                                Sql_error *error) {
  View_rt &v = rt[view];
  v.pos_valid = false;
  std::vector<std::string> row;
  std::vector<bool> nulls;
  if (exec_on(thd,
              "SELECT binlog_file, CAST(binlog_pos AS CHAR) FROM " + v.state_table +
                  " LIMIT 1" + (for_update ? " FOR UPDATE" : ""),
              error, &row, &nulls))
    return true;
  if (row.size() >= 2 && !nulls[0] && !nulls[1] && !row[0].empty()) {
    v.pos_file = base_name(row[0]);
    v.pos = strtoull(row[1].c_str(), nullptr, 10);
    v.pos_valid = true;
  }
  return false;
}

bool Daemon::position_usable(size_t view) const {
  return rt[view].pos_valid && file_ordinal(rt[view].pos_file) >= 0;
}

/* The rows of the batch that the view has not applied */
size_t Daemon::rows_after_position(size_t view, bool with_trx) const {
  const View_rt &v = rt[view];
  const bool usable = position_usable(view);
  const int ordinal = usable ? file_ordinal(v.pos_file) : -1;
  std::set<std::string> seen;
  size_t count = 0;
  for (const Mview_table &table : views[view].tables) {
    const std::string key = table_key(table.db, table.table);
    if (!seen.insert(key).second) continue;
    /* with_trx: also the rows of the transaction that is being read (a
       large one: the tables are locked before it is read to its end) */
    if (with_trx) {
      auto changes = trx.tables.find(key);
      if (changes != trx.tables.end())
        count += changes->second.rows.size() + changes->second.staged;
    }
    auto changes = batch.changes.tables.find(key);
    if (changes == batch.changes.tables.end()) continue;
    /* staged: written to the delta tables of the views that had not
       applied them */
    count += changes->second.staged;
    for (const Row_change &row : changes->second.rows)
      if (!usable || row_is_after(row, ordinal, v.pos)) count++;
  }
  return count;
}

bool Daemon::reads_base_tables(size_t view) const {
  const Mview_def &def = views[view];
  return rt[view].force_pin || !def.delta_capable || def.tables.size() != 1;
}

bool Daemon::view_is_pinned(size_t view) const {
  if (snapshot_open &&
      std::find(snapshot_views.begin(), snapshot_views.end(), view) !=
          snapshot_views.end())
    return true;
  /* the tables of hidden views are as the daemon left them */
  bool base_tables = false;
  for (const Mview_table &table : views[view].tables)
    if (!is_hidden_table(table_key(table.db, table.table))) base_tables = true;
  if (!base_tables) return true;
  if (!pin_held) return false;
  for (const Mview_table &table : views[view].tables) {
    const std::string key = table_key(table.db, table.table);
    if (!is_hidden_table(key) && !pinned_tables.count(key)) return false;
  }
  return true;
}

/* The base tables that must be locked to apply the batch */
void Daemon::views_needing_pin(std::set<std::string> *tables) {
  if (!batch.has_end || !registry_loaded) return;
  load_index_files();
  trx_ordinals.clear();
  for (const auto &end : batch.trx_ends)
    trx_ordinals.push_back(file_ordinal(end.first));
  for (size_t i = 0; i < views.size(); i++) {
    /* not the tables of hidden views: only the daemon changes them */
    auto add = [&](size_t view) {
      for (const Mview_table &table : views[view].tables) {
        const std::string key = table_key(table.db, table.table);
        if (!is_hidden_table(key)) tables->insert(key);
      }
    };
    if (join_where_needs_pin(i)) {
      add(i);
      continue;
    }
    if (!views[i].is_aggregate || !rt[i].maintained || rt[i].needs_refresh)
      continue;
    if (!reads_base_tables(i) || rows_after_position(i, true) == 0) continue;
    add(i);
  }
}

/* The allowance of lock time grows with the time that passes, by
   warp_mview_pin_duty_percent of it, up to what one second gives. */
bool Daemon::pin_allowed(std::chrono::steady_clock::duration *wait) {
  const auto now = std::chrono::steady_clock::now();
  const double rate = sv_pin_duty_percent / 100.0;
  const double cap = 1000000.0 * rate;
  if (!pin_budget_started) {
    pin_budget_started = true;
    pin_budget_us = cap;
  } else {
    pin_budget_us +=
        rate * std::chrono::duration_cast<std::chrono::microseconds>(
                   now - pin_budget_time)
                   .count();
    if (pin_budget_us > cap) pin_budget_us = cap;
  }
  pin_budget_time = now;
  *wait = std::chrono::steady_clock::duration::zero();
  if (pin_budget_us < 0 && rate < 1.0)
    *wait = std::chrono::microseconds(
        static_cast<long long>(-pin_budget_us / rate) + 1);
  if (now + *wait < pin_not_before) *wait = pin_not_before - now;
  return *wait == std::chrono::steady_clock::duration::zero();
}

void Daemon::spend_pin_time(std::chrono::steady_clock::duration spent) {
  if (sv_pin_duty_percent < 100)
    pin_budget_us -=
        std::chrono::duration_cast<std::chrono::microseconds>(spent).count();
  pin_not_before = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(sv_pin_min_interval);
}

/**
  Lock the tables for reading with the second session and note the end of
  the binary log: when the lock is granted no transaction that changed one
  of the tables is open, and none can start, so the tables are exactly as
  the binary log up to that position says.

  @retval true the tables are not locked (timeout, a table is gone)
*/
/*
  Shared read-only metadata locks on the base tables, as LOCK TABLES ...
  READ takes: they are granted when no transaction that changed a table is
  open, and no change starts while they are held.

  The daemon may wait for one table while it holds another, which can close
  a lock cycle with a transaction of a user (it changed table A and now
  changes B; the daemon has B and waits for A).  The session that holds the
  locks is the preferred victim of the deadlock detector
  (MDL_context::set_prefer_deadlock_victim), so it is always the daemon that
  gets the deadlock error, never the user: it releases everything and tries
  again later.
*/
bool Daemon::lock_base_tables(const std::set<std::string> &tables,
                              bool no_wait, std::string *why) {
  lock_thd->store_globals();
  MDL_context &context = lock_thd->mdl_context;
  context.set_prefer_deadlock_victim(true);
  if (no_wait) {
    /* Only when every table is free at this moment: nobody waits behind
       a request, so this costs writers nothing but the time the locks are
       held. */
    bool busy = false;
    for (const std::string &key : tables) {
      const size_t split = key.find('\0');
      MDL_request request;
      MDL_REQUEST_INIT(&request, MDL_key::TABLE, key.substr(0, split).c_str(),
                       key.substr(split + 1).c_str(), MDL_SHARED_READ_ONLY,
                       MDL_EXPLICIT);
      if (context.try_acquire_lock(&request) || request.ticket == nullptr) {
        busy = true;
        break;
      }
      pin_tickets.push_back(request.ticket);
    }
    if (busy) {
      lock_thd->clear_error();
      lock_thd->get_stmt_da()->reset_diagnostics_area();
      for (MDL_ticket *ticket : pin_tickets) context.release_lock(ticket);
      pin_tickets.clear();
      *why = "a base table is in use";
    }
    thd->store_globals();
    return busy;
  }
  std::vector<MDL_request> requests(tables.size());
  MDL_request_list list;
  size_t n = 0;
  for (const std::string &key : tables) {
    const size_t split = key.find('\0');
    /* the names are copied into the request */
    MDL_REQUEST_INIT(&requests[n], MDL_key::TABLE,
                     key.substr(0, split).c_str(),
                     key.substr(split + 1).c_str(), MDL_SHARED_READ_ONLY,
                     MDL_EXPLICIT);
    list.push_front(&requests[n]);
    n++;
  }
  /* all of them or none */
  bool failed = context.acquire_locks(
      &list, static_cast<Timeout_type>(sv_pin_lock_wait_timeout));
  if (failed) {
    Diagnostics_area *da = lock_thd->get_stmt_da();
    *why = da->is_error() ? da->message_text() : "interrupted";
    lock_thd->clear_error();
    da->reset_diagnostics_area();
  } else {
    for (const MDL_request &request : requests)
      pin_tickets.push_back(request.ticket);
  }
  thd->store_globals();
  return failed;
}

bool Daemon::acquire_pin(const std::set<std::string> &tables, bool no_wait) {
  std::string why;
  set_state("locking base tables");
  pin_requested = std::chrono::steady_clock::now();
  const bool failed = lock_base_tables(tables, no_wait, &why);
  pin_granted = std::chrono::steady_clock::now();
  if (failed && no_wait) return true; /* nobody waited: nothing to account */
  st_pin_wait_us.fetch_add(std::chrono::duration_cast<std::chrono::microseconds>(
                               pin_granted - pin_requested)
                               .count());
  if (failed) {
    absorb_kill();
    st_pin_failures.fetch_add(1);
    /* writers waited behind the request */
    spend_pin_time(pin_granted - pin_requested);
    if (!should_stop())
      log_limited(WARNING_LEVEL, "pin",
                  "cannot lock the base tables of materialized views for "
                  "reading, trying again later: " + why);
    return true;
  }
  thd->store_globals();
  pin_held = true;
  pinned_tables = tables;
  st_pins.fetch_add(1);

  /* LOCK_log: no commit group is being written */
  Log_info current;
  if (mysql_bin_log.get_current_log(&current, true) ||
      current.log_file_name[0] == 0) {
    release_pin();
    return true;
  }
  target_file = current.log_file_name;
  target_pos = current.pos;
  target_set = true;
  limit_set = false;
  return false;
}

void Daemon::unlock_base_tables() {
  if (!pin_held) return;
  lock_thd->store_globals();
  for (MDL_ticket *ticket : pin_tickets)
    lock_thd->mdl_context.release_lock(ticket);
  pin_tickets.clear();
  thd->store_globals();
  pin_held = false;
  const auto now = std::chrono::steady_clock::now();
  st_pin_lock_us.fetch_add(
      std::chrono::duration_cast<std::chrono::microseconds>(now - pin_granted)
          .count());
  spend_pin_time(now - pin_requested);
}

void Daemon::release_pin() {
  if (stage_job.running) {
    /* its rows are not used: the batch is read again */
    wait_stage_job();
    stage_job.parts.clear();
    stage_job.sources.clear();
    batch.stage_failed = true;
  }
  target_set = false;
  limit_set = false;
  if (snapshot_open) {
    exec("ROLLBACK");
    snapshot_open = false;
  }
  stop_helpers();
  snapshot_views.clear();
  unlock_base_tables();
  pinned_tables.clear();
}

/**
  With the base tables locked: open a transaction with a consistent
  snapshot for the aggregate views that are of the engine of all their base
  tables, InnoDB or WARP.  The snapshot is
  the tables as of the position that was noted, so the lock is not needed
  any more for these views; it is released at once when no other view
  needs it.

  When the batch read so far has the changed rows of a view of the
  snapshot that are applied by several sessions (parallel_instance()), the
  sessions open their snapshots too before the lock is released
  (start_helpers()).  Rows read after the lock do not make a batch one for
  several sessions: it is applied by the working session alone.
*/
/* ------------------------------------------------------------------ */
/* Staging: the rows of a large batch go to the delta tables           */
/* ------------------------------------------------------------------ */

/*
  The changed rows of a batch are kept in memory until the views are
  changed.  When they need more than warp_mview_batch_memory, the reader
  stops, the base tables of the aggregate views are locked and the snapshot
  of the views is opened (as for every batch of these views), and the
  reader goes on up to the position noted under the lock.  While it reads,
  the rows are written to the delta tables of the views of the snapshot
  that need them, in the transaction of the snapshot, and freed: the rows
  of the instance of a view that went through the helper sessions as
  their terms of the change (in gd), the others as they are.  When
  everything is read, apply_agg_once() adds the rows that are left and
  changes the view, as for a batch that was kept whole.

  Only the rows of a table whose every view that is followed is such an
  aggregate view are staged.  When the batch cannot be applied as it was
  read (an error, the snapshot was given up, a change of a view), the
  freed rows are not there any more: the batch is read again from where
  it started, without staging (read_batch_again()).
*/

bool Daemon::over_memory() {
  if (sv_batch_memory == 0) return false;
  const size_t bytes = batch.changes.bytes + trx.bytes;
  if (bytes < memory_floor) memory_floor = bytes;
  /* half of it: the rows of the stage job are in memory too */
  return bytes > sv_batch_memory / 2 &&
         bytes >= memory_floor + sv_batch_memory / 4;
}

/* Rows in memory could be staged with the tables locked: the reader stops
   for the lock.  (Which views are in the snapshot is known under it.) */
bool Daemon::could_stage() const {
  for (const Changes *changes : {&batch.changes, &trx}) {
    if (changes == &trx && !xa_xid.empty()) continue;
    for (const auto &entry : changes->tables) {
      if (entry.second.rows.empty() || is_hidden_table(entry.first)) continue;
      bool any = false, all = true;
      for (size_t i = 0; i < views.size() && all; i++) {
        if (!rt[i].maintained || rt[i].needs_refresh) continue;
        bool uses = false;
        for (const Mview_table &table : views[i].tables)
          uses = uses || table_key(table.db, table.table) == entry.first;
        if (!uses) continue;
        any = true;
        all = views[i].is_aggregate && views[i].delta_capable &&
              rt[i].snapshot_class && !rt[i].no_snapshot &&
              reads_base_tables(i) && rt[i].deps.empty() && !has_readers(i);
      }
      if (any && all) return true;
    }
  }
  return false;
}

/* Staging is not off: not while a batch that failed is read again */
bool Daemon::may_stage() {
  if (!no_stage) return true;
  if (!reader) return false;
  const int order = compare_log_name(linfo.log_file_name,
                                     no_stage_file.c_str());
  if (order > 0 || (order == 0 && reader->position() > no_stage_pos))
    no_stage = false;
  return !no_stage;
}

/* Every followed view of the table can have the rows of the table staged:
   the aggregate views of the snapshot that are changed by deltas.
   consumers: those views. */
bool Daemon::table_stageable(const std::string &key,
                             std::vector<size_t> *consumers) const {
  consumers->clear();
  if (is_hidden_table(key)) return false;
  for (size_t i = 0; i < views.size(); i++) {
    if (!rt[i].maintained || rt[i].needs_refresh) continue;
    bool uses = false;
    for (const Mview_table &table : views[i].tables)
      uses = uses || table_key(table.db, table.table) == key;
    if (!uses) continue;
    const bool in_snapshot =
        std::find(snapshot_views.begin(), snapshot_views.end(), i) !=
        snapshot_views.end();
    if (!views[i].is_aggregate || !views[i].delta_capable || !in_snapshot ||
        !rt[i].deps.empty() || has_readers(i))
      return false;
    consumers->push_back(i);
  }
  return true;
}

/* A table of the view had rows staged (they are freed) */
bool Daemon::view_stages_rows(size_t view) const {
  for (const Mview_table &table : views[view].tables) {
    auto entry = batch.changes.tables.find(table_key(table.db, table.table));
    if (entry != batch.changes.tables.end() && entry->second.staged > 0)
      return true;
  }
  return false;
}

/* Write the rows of a table that are in memory to the delta tables of its
   views (see table_stageable()).  staged: they were (and are freed). */
bool Daemon::stage_table(const std::string &key,
                         const std::vector<size_t> &consumers, bool *staged) {
  *staged = false;
  /* The rows of an XA transaction wait for its XA COMMIT; those of
     another transaction are staged before its end is read: when it ends
     with a ROLLBACK the batch is read again (discard_transaction()). */
  Changes *const trx_source = xa_xid.empty() ? &trx : nullptr;
  Sql_error error;
  const int end_ordinal = file_ordinal(batch.end_file);
  /* the views that have no rows staged yet: their position and empty
     delta tables first */
  for (size_t view : consumers) {
    if (batch.staged_views.count(view)) continue;
    const Mview_def &def = views[view];
    View_rt &v = rt[view];
    const size_t n = def.tables.size();
    mview_set_maintenance_mode(thd, true);
    if (exec("USE " + qi(def.db), &error) ||
        read_view_position(view, true, &error))
      return true;
    /* The rows of the transaction that is being read are after the
       position of the view: it is not after the end of the batch. */
    if (!position_usable(view) || !batch.has_end) return false;
    const int ordinal = file_ordinal(v.pos_file);
    if (ordinal > end_ordinal ||
        (ordinal == end_ordinal && v.pos > batch.end_pos))
      return false;
    for (size_t t = 0; t < v.tmp_tables.size(); t++) {
      const bool exists = t < n || (t < n + 3 && def.delta_capable) ||
                          (t == n + 3 && !def.group_exprs.empty()) ||
                          (t == n + 4 && v.group_roots);
      if (!exists) continue;
      if (t < n ? clear_delta_table(view, def.tables[t], v.tmp_tables[t],
                                    &error)
                : exec("DELETE FROM " + v.tmp_tables[t], &error))
        return true;
    }
    /* The rows of one instance go through the helper sessions when the
       other instances have none (see parallel_instance()). */
    Batch::Staged_view staged_view;
    int instance = -1;
    bool others = false;
    for (size_t t = 0; t < n; t++) {
      const std::string table = table_key(def.tables[t].db, def.tables[t].table);
      if (table == key) {
        others = others || instance >= 0;
        instance = static_cast<int>(t);
        continue;
      }
      for (const Changes *changes : {&batch.changes, &trx}) {
        auto entry = changes->tables.find(table);
        if (entry != changes->tables.end() &&
            entry->second.rows.size() + entry->second.staged > 0)
          others = true;
      }
    }
    if (!others && instance >= 0 && !helpers.threads.empty() && v.warp_delta)
      staged_view.parallel = instance;
    batch.staged_views[view] = staged_view;
    /* its delta tables are not filled again: from here on the batch is
       read again when it is not applied */
    batch.staged = true;
  }

  /* the parts of the stage job: source 0 the batch, 1 the transaction */
  std::vector<Stage_job::Part> async;
  for (size_t view : consumers) {
    const Mview_def &def = views[view];
    View_rt &v = rt[view];
    Batch::Staged_view &staged_view = batch.staged_views[view];
    const int ordinal = file_ordinal(v.pos_file);
    for (size_t t = 0; t < def.tables.size(); t++) {
      if (table_key(def.tables[t].db, def.tables[t].table) != key) continue;
      /* the terms of the instance of the helper sessions are in gd: the
         change of the view is computed with no other instance changed */
      if (staged_view.parallel >= 0 &&
          static_cast<size_t>(staged_view.parallel) != t) {
        log_limited(INFORMATION_LEVEL, "stage " + v.name,
                    "materialized view " + v.name +
                        ": another table changed in a batch whose rows were "
                        "staged; the batch is read again");
        return true;
      }
      for (Changes *changes : {&batch.changes, trx_source}) {
        if (changes == nullptr) continue;
        auto entry = changes->tables.find(key);
        if (entry == changes->tables.end() || entry->second.rows.empty())
          continue;
        /* a row of the transaction that is being read is after the
           position of the view (row_is_after()) */
        if (changes == &trx)
          for (Row_change &row : entry->second.rows) row.trx = ~0U;
        if (static_cast<int>(t) == staged_view.parallel) {
          /* by the stage job, while the reader goes on */
          Stage_job::Part part;
          part.view = view;
          part.instance = t;
          part.ordinal = ordinal;
          part.pos = v.pos;
          part.source = changes == &trx ? 1 : 0;
          part.create = !staged_view.helper_tables;
          staged_view.helper_tables = true;
          async.push_back(std::move(part));
          staged_view.instances.insert(t);
          continue;
        }
        size_t rows = 0;
        std::string why;
        const bool failed = fill_delta_range(
            thd, view, t, v.tmp_tables[t], false, ordinal, v.pos, 0, 0,
            ~static_cast<size_t>(0), &rows, &why, &error, &entry->second);
        if (failed || !why.empty()) {
          if (failed)
            log_limited(WARNING_LEVEL, "stage " + v.name,
                        "materialized view " + v.name +
                            ": cannot stage the changed rows of a batch, it "
                            "is read again: " +
                            std::to_string(error.code) + " " + error.message);
          return true;
        }
        staged_view.images += rows;
        staged_view.instances.insert(t);
      }
    }
  }

  /* freed, or moved to the stage job */
  size_t moved_to[2] = {~size_t{0}, ~size_t{0}};
  for (size_t kind = 0; kind < 2; kind++) {
    Changes *changes = kind == 0 ? &batch.changes : trx_source;
    if (changes == nullptr) continue;
    auto entry = changes->tables.find(key);
    if (entry == changes->tables.end()) continue;
    Table_changes &table = entry->second;
    if (changes == &trx && !table.rows.empty()) trx_staged = true;
    table.staged += table.rows.size();
    changes->bytes -= table.bytes;
    table.bytes = 0;
    bool needed = false;
    for (const Stage_job::Part &part : async)
      needed = needed || part.source == kind;
    if (needed && !table.rows.empty()) {
      std::unique_ptr<Table_changes> moved(new Table_changes);
      moved->columns = table.columns;
      moved->rows.swap(table.rows);
      moved_to[kind] = stage_job.sources.size();
      stage_job.sources.push_back(std::move(moved));
    }
    std::vector<Row_change>().swap(table.rows);
  }
  for (Stage_job::Part &part : async) {
    if (moved_to[part.source] == ~size_t{0}) continue;
    part.source = moved_to[part.source];
    stage_job.parts.push_back(std::move(part));
  }
  batch.staged = true;
  *staged = true;
  return false;
}

/* Stage what can be staged (see above).  Returns true when it failed: the
   batch must be read again. */
bool Daemon::stage_rows() {
  /* the one before first: one job at a time */
  if (finish_stage_job()) return true;
  set_state("staging changed rows");
  if (in_trx) finish_jobs(0);
  load_index_files();
  trx_ordinals.clear();
  for (const auto &end : batch.trx_ends)
    trx_ordinals.push_back(file_ordinal(end.first));
  stage_job.ends.ordinals = trx_ordinals;
  stage_job.ends.ends.clear();
  for (const auto &end : batch.trx_ends)
    stage_job.ends.ends.push_back(end.second);
  std::set<std::string> keys;
  for (const Changes *changes : {&batch.changes, &trx}) {
    if (changes == &trx && !xa_xid.empty()) continue;
    for (const auto &entry : changes->tables)
      if (!entry.second.rows.empty()) keys.insert(entry.first);
  }
  size_t staged_tables = 0;
  for (const std::string &key : keys) {
    std::vector<size_t> consumers;
    if (!table_stageable(key, &consumers)) continue;
    bool staged = false;
    if (stage_table(key, consumers, &staged)) {
      batch.stage_failed = true;
      stage_job.parts.clear();
      stage_job.sources.clear();
      return true;
    }
    if (staged) staged_tables++;
  }
  if (!stage_job.parts.empty()) {
    try {
      stage_job.thread = std::thread(&Daemon::run_stage_job, this);
    } catch (const std::system_error &) {
      batch.stage_failed = true;
      stage_job.parts.clear();
      stage_job.sources.clear();
      return true;
    }
    stage_job.running = true;
  } else {
    stage_job.sources.clear();
  }
  if (staged_tables > 0) st_stages.fetch_add(1);
  memory_floor = batch.changes.bytes + trx.bytes;
  set_state("reading the binary log");
  return false;
}

/* The thread of the stage job: the terms of every part, in order */
void Daemon::run_stage_job() {
  my_thread_init();
  for (Stage_job::Part &part : stage_job.parts) {
    if (stop_requested.load()) {
      stage_job.failed = true;
      stage_job.error.code = ER_QUERY_INTERRUPTED;
      stage_job.error.message = "the materialized view daemon is stopping";
      break;
    }
    std::string why;
    if (parallel_terms(part.view, part.instance, part.ordinal, part.pos,
                       stage_job.sources[part.source].get(), &stage_job.ends,
                       Parallel_mode::STAGE, part.create, &part.images, &why,
                       &stage_job.error, &part.terms)) {
      stage_job.failed = true;
      break;
    }
    if (!why.empty()) {
      stage_job.why = why;
      break;
    }
  }
  my_thread_end();
}

/* The thread of the stage job has ended (its work is not used) */
void Daemon::wait_stage_job() {
  if (!stage_job.running) return;
  stage_job.thread.join();
  stage_job.running = false;
  thd->store_globals();
}

/* Wait for the stage job and insert its terms into gd.  Returns true when
   it failed: the batch must be read again. */
bool Daemon::finish_stage_job() {
  if (!stage_job.running) return false;
  set_state("staging changed rows");
  wait_stage_job();
  bool failed = stage_job.failed || !stage_job.why.empty();
  Sql_error error = stage_job.error;
  if (!failed) {
    for (Stage_job::Part &part : stage_job.parts) {
      auto staged = batch.staged_views.find(part.view);
      if (staged != batch.staged_views.end())
        staged->second.images += part.images;
      if (part.terms.empty()) continue;
      const std::string head =
          "INSERT INTO " + rt[part.view].tmp_tables[views[part.view].tables.size()] +
          " VALUES ";
      for (const std::vector<Result_row> &result : part.terms)
        if (insert_rows(result, head, &error)) {
          failed = true;
          break;
        }
      if (failed) break;
      st_parallel_applies.fetch_add(1);
    }
  }
  if (failed) {
    if (stage_job.failed || error.code != 0)
      log_limited(WARNING_LEVEL, "stage job",
                  "cannot stage the changed rows of a batch, it is read "
                  "again: " +
                      std::to_string(error.code) + " " + error.message);
    batch.stage_failed = true;
  }
  stage_job.parts.clear();
  stage_job.sources.clear();
  stage_job.failed = false;
  stage_job.why.clear();
  stage_job.error = Sql_error();
  return failed;
}

/* The batch cannot be applied as it was read, and rows of it were freed:
   it is read again from where it starts, without staging up to where the
   reader is. */
void Daemon::read_batch_again() {
  release_pin();
  no_stage = true;
  no_stage_file = linfo.log_file_name;
  no_stage_pos = reader ? reader->position() : 0;
  discard_transaction();
  batch.clear();
  batch_deferred = false;
  for (View_rt &view : rt) {
    view.consumed.clear();
    view.tmp_ready = false;
  }
  refreshed.clear();
  join_refreshed.clear();
  st_stage_rereads.fetch_add(1);
  std::string why;
  if (open_reader(saved_file.c_str(), saved_pos, &why))
    lost_position(why.c_str());
}

void Daemon::begin_snapshot() {
  snapshot_views.clear();
  bool others = false;
  for (size_t i = 0; i < views.size(); i++) {
    if (join_where_needs_pin(i)) {
      /* WARP join views read their WARP base tables from the snapshot
         with INSERT ... SELECT; others (InnoDB: locking reads) keep the
         lock.  Not a view that reads or is read by other views: their
         changes are passed on at the commit of each view. */
      if (rt[i].snapshot_class && !rt[i].no_snapshot && rt[i].deps.empty() &&
          !has_readers(i))
        snapshot_views.push_back(i);
      else
        others = true;
      continue;
    }
    if (!views[i].is_aggregate || !rt[i].maintained || rt[i].needs_refresh)
      continue;
    if (!reads_base_tables(i) || rows_after_position(i, true) == 0) continue;
    if (rt[i].snapshot_class && !rt[i].no_snapshot)
      snapshot_views.push_back(i);
    else
      others = true;
  }
  if (snapshot_views.empty()) return;
  Sql_error error;
  bool failed = false;
  for (size_t view : snapshot_views)
    failed = failed || (views[view].is_aggregate
                            ? ensure_agg_tables(view, &error)
                            : ensure_key_table(view, &error));
  failed = failed || exec("COMMIT", &error) ||
           exec("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ", &error) ||
           exec("START TRANSACTION WITH CONSISTENT SNAPSHOT", &error);
  /* The metadata locks of the views, in the transaction: a REFRESH that
     filled one of them after the snapshot was made would not be seen by
     it.  A REFRESH that is running ends first, and changes the registry
     before it releases its lock; none starts before the commit. */
  for (size_t view : snapshot_views)
    failed = failed || exec("SELECT 1 FROM " + rt[view].name + " LIMIT 0",
                            &error);
  if (!failed && mview_registry_version.load() != registry_version) {
    exec("ROLLBACK");
    snapshot_views.clear();
    return; /* the views are looked at again after the registry is loaded */
  }
  if (failed) {
    exec("ROLLBACK");
    for (size_t view : snapshot_views) {
      rt[view].tmp_ready = false;
      rt[view].no_snapshot = true;
    }
    snapshot_views.clear();
    log_limited(WARNING_LEVEL, "snapshot" + std::to_string(error.code),
                "cannot open a consistent snapshot: " +
                    std::to_string(error.code) + " " + error.message);
    return;
  }
  /* parallel_instance() before snapshot_open: the sessions are needed */
  for (size_t view : snapshot_views) {
    /* also when the rows are staged: most of them are read under the
       snapshot */
    const bool staging = batch.memory_full && views[view].is_aggregate &&
                         views[view].delta_capable && rt[view].warp_delta &&
                         sv_apply_threads > 1;
    if (!views[view].is_aggregate ||
        (parallel_instance(view, true) < 0 && !staging))
      continue;
    Sql_error helper_error;
    if (start_helpers(sv_apply_threads, &helper_error))
      log_limited(WARNING_LEVEL, "helpers" + std::to_string(helper_error.code),
                  "cannot open the snapshots of the sessions that apply a "
                  "large batch, one session applies it: " +
                      std::to_string(helper_error.code) + " " +
                      helper_error.message);
    break;
  }
  snapshot_open = true;
  st_snapshots.fetch_add(1);
  if (!others) unlock_base_tables();
}

/**
  Apply the batch to the views of the snapshot, all in the transaction that
  has the snapshot (InnoDB and WARP tables: one commit).  When anything
  goes wrong the transaction is rolled back and the views are applied the
  slow way, with the tables locked, where errors are retried.
*/
Apply_result Daemon::apply_snapshot_group() {
  bool failed = false;
  Sql_error error;
  std::vector<size_t> advanced_views;
  std::vector<size_t> join_views;
  for (size_t view : snapshot_views) {
    if (!views[view].is_aggregate) {
      /* its own part of the batch, see join_where_start() and the join
         views in apply_batch() */
      std::map<std::string, Key_sets> own_keys;
      make_key_sets(&own_keys, join_where_start(view), -1);
      bool bad_keys = false;
      size_t key_count = 0;
      for (const Mview_table &table : views[view].tables) {
        auto sets = own_keys.find(key_set_id(table));
        if (sets == own_keys.end()) continue;
        if (sets->second.bad) bad_keys = true;
        key_count += sets->second.size();
      }
      if (key_count > 0 &&
          views[view].tables[views[view].root].pk_columns.empty())
        bad_keys = true;
      /* the view is refreshed: the way with the lock does that */
      if (bad_keys) {
        failed = true;
        break;
      }
      if (key_count > 0) {
        std::string need_refresh;
        join_from_trx = join_where_start(view);
        const bool join_failed =
            apply_view_once(view, own_keys, &error, &need_refresh, false);
        join_from_trx = batch.join_applied_trx;
        if (join_failed || !need_refresh.empty()) {
          failed = true;
          break;
        }
      }
      join_views.push_back(view);
      continue;
    }
    Agg_outcome outcome = Agg_outcome::DONE;
    std::string why;
    bool advanced = false;
    if (apply_agg_once(view, &error, &outcome, &why, false, &advanced) ||
        outcome != Agg_outcome::DONE) {
      failed = true;
      break;
    }
    if (advanced) advanced_views.push_back(view);
  }
  if (!failed && exec("COMMIT", &error)) failed = true;
  snapshot_open = false;
  stop_helpers();
  if (failed) {
    rollback();
    for (size_t view : snapshot_views) {
      rt[view].no_snapshot = true;
      rt[view].tmp_ready = false;
    }
    snapshot_views.clear();
    return should_stop() ? Apply_result::STOP : Apply_result::REPIN;
  }
  for (size_t view : advanced_views) {
    rt[view].pos_file = base_name(batch.end_file);
    rt[view].pos = batch.end_pos;
    rt[view].pos_valid = true;
    rt[view].force_pin = false;
  }
  for (size_t view : join_views) {
    join_where_done(view);
    note_consumed(view);
  }
  snapshot_views.clear();
  return Apply_result::OK;
}

/* While views wait for a pin: until the binary log grows, or a while */
void Daemon::wait_deferred(unsigned long milliseconds) {
  if (milliseconds == 0) return;
  if (reader && mysql_bin_log.is_active(linfo.log_file_name) &&
      reader->position() >= mysql_bin_log.get_binlog_end_pos()) {
    set_state("waiting for the binary log");
    wait_for_binlog(reader->position(), milliseconds);
  } else {
    pause(milliseconds < 5 ? milliseconds : 5);
  }
}

/* Identifies the requests of the batch to refresh views completely */
/* ------------------------------------------------------------------ */
/* Hidden views                                                        */
/* ------------------------------------------------------------------ */

/* The trees of the views that read each other, the order in which they
   are applied, and what a tree does as a whole.  Called when the registry
   is loaded and every view has its own state. */
void Daemon::build_trees() {
  const size_t n = views.size();
  view_tables.clear();
  for (size_t i = 0; i < n; i++)
    view_tables[table_key(views[i].db, views[i].name)] = i;
  for (size_t i = 0; i < n; i++) {
    View_rt &v = rt[i];
    const Mview_def &def = views[i];
    v.owner = -1;
    v.root = i;
    v.deps.clear();
    for (const Mview_table &table : def.tables) {
      auto it = view_tables.find(table_key(table.db, table.table));
      if (it != view_tables.end() && it->second != i &&
          std::find(v.deps.begin(), v.deps.end(), it->second) == v.deps.end())
        v.deps.push_back(it->second);
    }
    if (!def.owner.empty()) {
      auto it = view_tables.find(table_key(def.db, def.owner));
      if (it != view_tables.end() && it->second != i)
        v.owner = static_cast<int>(it->second);
    }
  }
  for (size_t i = 0; i < n; i++) {
    size_t root = i;
    for (size_t steps = 0; rt[root].owner >= 0 && steps < n; steps++)
      root = static_cast<size_t>(rt[root].owner);
    rt[i].root = root;
  }
  for (size_t i = 0; i < n; i++) {
    if (rt[i].root != i || !views[i].owner.empty() ||
        !views[i].hidden_views.empty()) {
      rt[i].in_tree = true;
      rt[rt[i].root].in_tree = true;
    }
  }
  /* a view after the views whose tables it reads */
  apply_order.clear();
  std::vector<char> placed(n, 0);
  std::function<void(size_t)> place = [&](size_t i) {
    if (placed[i]) return;
    placed[i] = 1;
    for (size_t dep : rt[i].deps) place(dep);
    apply_order.push_back(i);
  };
  for (size_t i = 0; i < n; i++) place(i);

  /* A tree is maintained as a whole, or not at all. */
  for (size_t root = 0; root < n; root++) {
    if (rt[root].root != root || !rt[root].in_tree) continue;
    std::vector<size_t> members;
    for (size_t m = 0; m < n; m++)
      if (rt[m].root == root) members.push_back(m);
    for (size_t m : members) rt[m].snapshot_class = false;
    const bool has_owner = views[root].owner.empty();
    bool all_synchronous = true, usable = true, refresh = false;
    std::string broken;
    for (size_t m : members) {
      if (views[m].refresh_mode != Mview_refresh_mode::SYNCHRONOUS) {
        all_synchronous = false;
        continue;
      }
      if (!rt[m].valid) {
        usable = false;
        if (!rt[m].why_invalid.empty())
          broken = rt[m].name + ": " + rt[m].why_invalid;
      } else if (!rt[m].maintained && !rt[m].needs_refresh) {
        usable = false; /* stale */
      }
      if (rt[m].needs_refresh) refresh = true;
    }
    /* the changes of a hidden view did not reach the views that read it
       when the daemon stopped */
    if (!ever_loaded && has_owner) {
      auto entry = known.find(rt[root].name);
      if (entry != known.end() && entry->second.cascade && !entry->second.stale)
        refresh = true;
    }
    if (!all_synchronous)
      for (size_t m : members) rt[m].mixed_modes = true;
    if (!has_owner || !all_synchronous || !usable) {
      /* a hidden view without the view of the user (it is being made or
         dropped), a view that is not followed, a view that is stale */
      for (size_t m : members) {
        rt[m].maintained = false;
        rt[m].needs_refresh = false;
      }
      if (has_owner && all_synchronous && !broken.empty()) {
        auto entry = known.find(rt[root].name);
        if (entry == known.end() || !entry->second.stale)
          mark_stale(root, broken.c_str());
      }
      continue;
    }
    if (refresh) {
      for (size_t m : members) {
        rt[m].maintained = false;
        rt[m].needs_refresh = false;
      }
      rt[root].needs_refresh = true;
      known.erase(rt[root].name);
    }
  }
}

/* How the literals of the columns of the table of a view are made: the
   columns that are tracked, in their order. */
bool Daemon::load_cascade_columns(size_t view) {
  View_rt &v = rt[view];
  const Mview_def &def = views[view];
  v.cascade_columns.clear();
  v.cascade_bad = false;
  auto table = tracked.find(table_key(def.db, def.name));
  if (table == tracked.end()) return false;
  std::vector<Result_row> rows;
  Sql_error error;
  if (exec_rows("SELECT CAST(ORDINAL_POSITION AS CHAR), COLUMN_NAME, "
                "DATA_TYPE, CHARACTER_SET_NAME FROM information_schema.columns "
                "WHERE table_schema = CONVERT(_utf8mb4 X'" + to_hex(def.db) +
                    "' USING utf8mb3) AND table_name = CONVERT(_utf8mb4 X'" +
                    to_hex(def.name) + "' USING utf8mb3)",
                &error, &rows)) {
    exec("ROLLBACK");
    return true;
  }
  exec("COMMIT");
  for (unsigned ordinal : table->second.columns) {
    const Result_row *found = nullptr;
    for (const Result_row &row : rows)
      if (row.size() >= 4 && !row[0].first &&
          strtoul(row[0].second.c_str(), nullptr, 10) == ordinal + 1)
        found = &row;
    Cascade_column column;
    if (found == nullptr) {
      v.cascade_bad = true;
      v.cascade_columns.push_back(column);
      continue;
    }
    column.name = (*found)[1].second;
    std::string type = (*found)[2].second;
    for (char &c : type) c = static_cast<char>(tolower(c));
    if (type == "tinyint" || type == "smallint" || type == "mediumint" ||
        type == "int" || type == "bigint" || type == "decimal" ||
        type == "year" || type == "double") {
      column.kind = Cascade_column::NUMBER;
    } else if (type == "float") {
      column.kind = Cascade_column::NUMBER;
      column.exact = false;
    } else if (type == "bit" || type == "enum" || type == "set") {
      column.kind = Cascade_column::ORDINAL;
    } else if (type == "date" || type == "time" || type == "datetime" ||
               type == "timestamp") {
      column.kind = Cascade_column::QUOTED;
    } else if (type == "char" || type == "varchar" || type == "tinytext" ||
               type == "text" || type == "mediumtext" || type == "longtext") {
      if ((*found)[3].first || (*found)[3].second.empty()) {
        v.cascade_bad = true;
      } else {
        column.kind = Cascade_column::CHARSET_HEX;
        column.charset = (*found)[3].second;
      }
    } else if (type == "binary" || type == "varbinary" || type == "tinyblob" ||
               type == "blob" || type == "mediumblob" || type == "longblob") {
      column.kind = Cascade_column::HEX;
    } else {
      v.cascade_bad = true; /* JSON, spatial, VECTOR */
    }
    v.cascade_columns.push_back(column);
  }
  return false;
}

/* The select list of the literals of the tracked columns of a row of the
   table of a view (the literals of warp_mview_rows.cc). */
std::string Daemon::cascade_select(size_t view, const std::string &alias) const {
  const View_rt &v = rt[view];
  std::string out;
  for (const Cascade_column &column : v.cascade_columns) {
    if (!out.empty()) out += ", ";
    const std::string name = alias + "." + qi(column.name);
    switch (column.kind) {
      case Cascade_column::NUMBER:
        out += "CAST(" + name + " AS CHAR)";
        break;
      case Cascade_column::ORDINAL:
        out += "CAST(" + name + " + 0 AS CHAR)";
        break;
      case Cascade_column::QUOTED:
        out += "CONCAT('''', CAST(" + name + " AS CHAR), '''')";
        break;
      case Cascade_column::CHARSET_HEX:
        out += "CONCAT('_" + column.charset + " X''', HEX(" + name + "), '''')";
        break;
      case Cascade_column::HEX:
        out += "CONCAT('X''', HEX(" + name + "), '''')";
        break;
    }
  }
  if (out.empty()) out = "'1'";
  return out;
}

/* The rows of the table of a hidden view that an attempt replaces (before)
   or has put in their place: they are rows that were deleted and inserted,
   for the views that read the table. */
bool Daemon::cascade_capture(size_t view, bool before, const std::string &alias,
                             const std::string &from, Sql_error *error) {
  View_rt &v = rt[view];
  if (!v.cascade_source) return false;
  if (v.cascade_bad) {
    v.cascade_changed = true;
    return false;
  }
  std::vector<Result_row> rows;
  if (exec_rows("SELECT " + cascade_select(view, alias) + " " + from, error,
                &rows))
    return true;
  for (const Result_row &row : rows) {
    Row_change change;
    change.kind = before ? Row_change::DELETE : Row_change::INSERT;
    change.synthetic = true;
    std::vector<Cell> cells(v.cascade_columns.size());
    for (size_t k = 0; k < cells.size() && k < row.size(); k++) {
      if (row[k].first) {
        cells[k].state = Cell_state::SQL_NULL;
        cells[k].set_text("NULL", 4);
      } else {
        cells[k].state = Cell_state::VALUE;
        cells[k].set_text(row[k].second);
        cells[k].exact = v.cascade_columns[k].exact;
      }
    }
    (before ? change.before : change.after) = std::move(cells);
    v.cascade_pending.push_back(std::move(change));
  }
  return false;
}

/* Before the commit of an attempt that changed a hidden view: the state
   file says that the views that read it do not have the change.  When the
   daemon starts with that, the view of the user is refreshed (the rows of
   the batch are lost with the daemon). */
bool Daemon::cascade_before_commit(size_t view) {
  View_rt &v = rt[view];
  if (v.cascade_pending.empty() && !v.cascade_changed) return false;
  auto entry = known.find(rt[v.root].name);
  if (entry == known.end() || entry->second.cascade) return false;
  entry->second.cascade = true;
  return save_state();
}

/* The attempt is committed: its rows are rows of the batch. */
void Daemon::cascade_publish(size_t view) {
  View_rt &v = rt[view];
  if (v.cascade_pending.empty() && !v.cascade_changed) return;
  const std::string key = table_key(views[view].db, views[view].name);
  if (v.cascade_changed) batch.changes.refresh_table(key);
  if (!v.cascade_pending.empty()) {
    /* Every row counts, also one whose tracked columns are the same
       before and after: another column of it may have changed, and the
       views that read the table have to compute their rows again. */
    std::vector<Row_change> &kept = v.cascade_pending;
    if (!kept.empty()) {
      Table_changes &changes = batch.changes.tables[key];
      auto table = tracked.find(key);
      if (changes.rows.empty() && table != tracked.end())
        changes.columns = table->second.columns;
      const unsigned trx =
          batch.trx_ends.empty()
              ? 0
              : static_cast<unsigned>(batch.trx_ends.size() - 1);
      for (Row_change &row : kept) {
        row.trx = trx;
        changes.rows.push_back(std::move(row));
      }
    }
  }
  v.cascade_pending.clear();
  v.cascade_changed = false;
}

/* Does the view read, directly or not, a view that waits in this pass? */
bool Daemon::waits_for(size_t view, const std::set<size_t> &waiting) const {
  if (waiting.empty()) return false;
  for (size_t dep : rt[view].deps)
    if (waiting.count(dep) || waits_for(dep, waiting)) return true;
  return false;
}

/* Has the table of a hidden view rows that the join view has not applied? */
bool Daemon::has_new_synthetic(size_t view) const {
  for (size_t dep : rt[view].deps) {
    const std::string key = table_key(views[dep].db, views[dep].name);
    auto changes = batch.changes.tables.find(key);
    if (changes == batch.changes.tables.end()) continue;
    auto done = rt[view].consumed.find(key);
    if (changes->second.rows.size() >
        (done == rt[view].consumed.end() ? 0 : done->second))
      return true;
  }
  return false;
}

/* The join view has applied the rows of the tables of its hidden views. */
void Daemon::note_consumed(size_t view) {
  for (size_t dep : rt[view].deps) {
    const std::string key = table_key(views[dep].db, views[dep].name);
    auto changes = batch.changes.tables.find(key);
    rt[view].consumed[key] =
        changes == batch.changes.tables.end() ? 0 : changes->second.rows.size();
  }
}

std::string Daemon::depends_mark() const {
  return std::to_string(batch.id) + ":" +
         std::to_string(batch.changes.refresh_requests) +
         (batch.changes.refresh_all ? ":all" : "");
}

static std::string group_alias(size_t k) {
  return "`mvg" + std::to_string(k) + "`";
}

/* "(e0) AS `mvg0`, (e1) AS `mvg1`, " */
static std::string group_select(const Mview_def &def) {
  std::string out;
  for (size_t k = 0; k < def.group_exprs.size(); k++)
    out += "(" + def.group_exprs[k] + ") AS " + group_alias(k) + ", ";
  return out;
}

/* " GROUP BY `mvg0`, `mvg1`" */
static std::string group_by(const Mview_def &def) {
  std::string out;
  for (size_t k = 0; k < def.group_exprs.size(); k++)
    out += (k ? ", " : " GROUP BY ") + group_alias(k);
  return out;
}

/* "`mvg0`, `mvg1`, " */
static std::string group_aliases(const Mview_def &def,
                                 const std::string &qualifier) {
  std::string out;
  for (size_t k = 0; k < def.group_exprs.size(); k++)
    out += qualifier + group_alias(k) + ", ";
  return out;
}

/* The columns of the view that are written: groups, count, states */
static std::string view_columns(const Mview_def &def,
                                const std::string &qualifier) {
  std::string out;
  for (const std::string &column : def.view_group_columns)
    out += qualifier + qi(column) + ", ";
  out += qualifier + qi(def.count_column);
  for (const Mview_agg_state &state : def.states)
    out += ", " + qualifier + qi(state.column);
  return out;
}

/* "`mvv`.`g0` <=> `mvd`.`mvg0` AND ..." (TRUE without GROUP BY) */
static std::string group_match(const Mview_def &def) {
  if (def.group_exprs.empty()) return "TRUE";
  std::string out;
  for (size_t k = 0; k < def.group_exprs.size(); k++)
    out += std::string(k ? " AND " : "") + "`mvv`." +
           qi(def.view_group_columns[k]) + " <=> `mvd`." + group_alias(k);
  return out;
}

static std::string delta_column(size_t state) {
  return "`mvd_s" + std::to_string(state) + "`";
}
static std::string lost_column(size_t state) {
  return "`mvd_l" + std::to_string(state) + "`";
}
/* The state has a second column in the change of a group, whether it has to
   be computed again: a MIN or MAX that may be gone, a sum of FLOAT or
   DOUBLE values that loses values. */
static bool has_lost_column(const Mview_agg_state &state) {
  return state.kind == Mview_agg_state::MIN ||
         state.kind == Mview_agg_state::MAX ||
         (state.kind == Mview_agg_state::SUM && state.approximate);
}

/**
  One term of the change of the groups: per group, the weighted row count
  and the weighted states of the rows of a join.

  @param weight  SQL of the weight of a row (+1 or -1)
  @param single  one table instance is its delta table: the rows of weight
                 +1 are rows of the join as it is now, so their values are
                 candidates for MIN and MAX.  With several delta tables
                 the rows are corrections, and every value says that the
                 MIN or MAX of the group has to be computed again.
*/
std::string Daemon::agg_term(size_t view, const std::string &from,
                             const std::string &weight, bool single) const {
  const Mview_def &def = views[view];
  std::string sql = "SELECT " + group_select(def) + "COALESCE(SUM(" + weight +
                    "), 0) AS `mvd_cnt`";
  for (size_t i = 0; i < def.states.size(); i++) {
    const Mview_agg_state &state = def.states[i];
    const std::string arg = "(" + state.arg_sql + ")";
    switch (state.kind) {
      case Mview_agg_state::COUNT_STAR:
        sql += ", COALESCE(SUM(" + weight + "), 0) AS " + delta_column(i);
        break;
      case Mview_agg_state::COUNT:
        sql += ", COALESCE(SUM(" + weight + " * (" + arg +
               " IS NOT NULL)), 0) AS " + delta_column(i);
        break;
      case Mview_agg_state::SUM:
        /* the weight as DECIMAL: -1 * UNSIGNED is out of range */
        sql += ", COALESCE(SUM(CAST(" + weight + " AS DECIMAL(2,0)) * " + arg +
               "), 0) AS " + delta_column(i);
        if (has_lost_column(state))
          sql += ", COALESCE(SUM(" + weight + " < 0 AND " + arg +
                 " IS NOT NULL), 0) AS " + lost_column(i);
        break;
      case Mview_agg_state::MIN:
      case Mview_agg_state::MAX: {
        const char *func = state.kind == Mview_agg_state::MIN ? "MIN" : "MAX";
        if (single)
          sql += std::string(", ") + func + "(CASE WHEN " + weight +
                 " > 0 THEN " + arg + " END) AS " + delta_column(i) +
                 ", COALESCE(SUM(" + weight + " < 0 AND " + arg +
                 " IS NOT NULL), 0) AS " + lost_column(i);
        else
          sql += std::string(", ") + func + "(CASE WHEN FALSE THEN " + arg +
                 " END) AS " + delta_column(i) + ", COALESCE(SUM(" + arg +
                 " IS NOT NULL), 0) AS " + lost_column(i);
        break;
      }
      case Mview_agg_state::RECOMPUTE:
        break; /* not in delta capable views */
    }
  }
  sql += " " + from;
  if (!def.where_sql.empty()) sql += " WHERE (" + def.where_sql + ")";
  sql += group_by(def);
  return sql;
}

/*
  The temporary tables of an aggregate view (tmp_tables, in this order):
    delta table of every table instance
    gd  the terms of the group deltas        (delta capable)
    gs  the group deltas, one row per group  (delta capable)
    nv  the new rows of the changed groups   (delta capable)
    rg  the groups that are computed again   (with GROUP BY)
    rk  the root rows whose groups change    (View_rt::group_roots)
*/
/* True if every base table of the view is a WARP table.  The delta tables
   of such a view are WARP tables too: the statements that join the changed
   rows to the base tables then have only WARP tables, and WARP runs them
   in parallel (a delta table of another engine is scanned by one thread,
   with a lookup in every other table for each of its rows). */
bool Daemon::all_tables_warp(const Mview_def &def) {
  if (def.tables.empty()) return false;
  std::string sql = "SELECT CAST(COUNT(*) AS CHAR) FROM "
                    "information_schema.tables WHERE engine = 'WARP' AND "
                    "(FALSE";
  std::set<std::string> seen;
  for (const Mview_table &table : def.tables) {
    if (!seen.insert(table_key(table.db, table.table)).second) continue;
    sql += " OR (table_schema = CONVERT(_utf8mb4 X'" + to_hex(table.db) +
           "' USING utf8mb3) AND table_name = CONVERT(_utf8mb4 X'" +
           to_hex(table.table) + "' USING utf8mb3))";
  }
  sql += ")";
  Sql_error error;
  long long count = 0;
  if (exec(sql, &error, &count)) return false;
  return count == static_cast<long long>(seen.size());
}

/* Empty a delta table.  The rows that are deleted from a WARP table stay
   in its files until they are purged, and a delta table is filled and
   emptied for every batch: a WARP delta table is made again instead. */
bool Daemon::clear_delta_table(size_t view, const Mview_table &table,
                               const std::string &name, Sql_error *error) {
  if (!rt[view].warp_delta) return exec("DELETE FROM " + name, error);
  if (exec("DROP TEMPORARY TABLE IF EXISTS " + name, error)) return true;
  return create_delta_table(table, name, true, error);
}

/* A delta table: the referenced columns of a table instance and the sign
   of the image.  The columns come from the NULL side of an outer join:
   they keep their types and lose NOT NULL. */
bool Daemon::create_delta_table(const Mview_table &table,
                                const std::string &name, bool warp,
                                Sql_error *error) {
  return exec(delta_table_sql(table, name, warp), error);
}

std::string Daemon::delta_table_sql(const Mview_table &table,
                                    const std::string &name, bool warp) {
  std::string sql = "CREATE TEMPORARY TABLE " + name +
                    (warp ? " ENGINE=WARP" : " ENGINE=InnoDB") + " AS SELECT ";
  for (const std::string &column : table.ref_columns)
    sql += "`mvb`." + qi(column) + ", ";
  sql += "`mvo`.`mv$sign` FROM (SELECT CAST(0 AS SIGNED) AS `mv$sign`) AS "
         "`mvo` LEFT JOIN " + qname(table.db, table.table) +
         " AS `mvb` ON FALSE LIMIT 0";
  return sql;
}

bool Daemon::ensure_agg_tables(size_t view, Sql_error *error) {
  View_rt &v = rt[view];
  if (v.tmp_ready) return false;
  const Mview_def &def = views[view];
  const size_t n = def.tables.size();
  for (const std::string &table : v.tmp_tables)
    exec("DROP TEMPORARY TABLE IF EXISTS " + table);

  v.warp_delta = all_tables_warp(def);
  for (size_t t = 0; t < n; t++) {
    const Mview_table &table = def.tables[t];
    if (create_delta_table(table, v.tmp_tables[t], v.warp_delta, error))
      return true;
  }
  const std::string &gd = v.tmp_tables[n], &gs = v.tmp_tables[n + 1],
                    &nv = v.tmp_tables[n + 2], &rg = v.tmp_tables[n + 3];
  if (def.delta_capable) {
    if (exec("CREATE TEMPORARY TABLE " + gd + " ENGINE=InnoDB AS " +
                 agg_term(view, substitute(def.from_template, base_sources(def)),
                          "CAST(1 AS SIGNED)", true) +
                 " LIMIT 0",
             error) ||
        exec("CREATE TEMPORARY TABLE " + gs + " ENGINE=InnoDB AS SELECT * FROM " +
                 gd + " LIMIT 0",
             error) ||
        exec("CREATE TEMPORARY TABLE " + nv + " ENGINE=InnoDB AS SELECT " +
                 view_columns(def, "") + " FROM " + v.name + " LIMIT 0",
             error))
      return true;
  }
  if (!def.group_exprs.empty()) {
    std::string select = group_select(def);
    select.resize(select.size() - 2); /* ", " */
    if (exec("CREATE TEMPORARY TABLE " + rg + " ENGINE=InnoDB AS SELECT " +
                 select + " " + def.from_sql + " LIMIT 0",
             error))
      return true;
  }
  if (v.group_roots && create_root_table(view, v.tmp_tables[n + 4], error))
    return true;
  v.tmp_ready = true;
  return false;
}

/**
  Load the images of the changed rows of a table instance that the view has
  not applied into the delta table of the instance.

  @param[out] rows     number of images loaded
  @param[out] why_not  set when the images cannot be used (a referenced
                       column is not in an image, or has no literal)
*/
bool Daemon::fill_delta(size_t view, size_t instance,
                        const std::string &delta, bool old_only, int ordinal,
                        my_off_t pos, unsigned from_trx, size_t *rows,
                        std::string *why_not, Sql_error *error) {
  return fill_delta_range(thd, view, instance, delta, old_only, ordinal, pos,
                          from_trx, 0, ~static_cast<size_t>(0), rows, why_not,
                          error);
}

/* The images of the changes [begin, end) of the table instance, in a
   session of the thread that calls: the sessions of apply_delta_parallel()
   load a part of the changes each.  The batch is only read. */
/* A literal of the binary log that is an integer: its value */
static bool integer_literal(const Cell &cell, longlong *value,
                            bool *is_unsigned) {
  if (cell.is_integer()) {
    *value = cell.integer();
    *is_unsigned = cell.is_unsigned();
    return true;
  }
  /* a literal of a BIT, ENUM or SET column is a number too */
  const std::string literal = cell.literal();
  const char *begin = literal.data();
  const char *end = begin + literal.size();
  if (begin == end) return false;
  std::from_chars_result r = std::from_chars(begin, end, *value);
  if (r.ec == std::errc() && r.ptr == end) {
    *is_unsigned = false;
    return true;
  }
  if (*begin == '-') return false;
  ulonglong u = 0;
  r = std::from_chars(begin, end, u);
  if (r.ec != std::errc() || r.ptr != end) return false;
  *value = static_cast<longlong>(u);
  *is_unsigned = true;
  return true;
}

bool Daemon::fill_delta_range(THD *session, size_t view, size_t instance,
                              const std::string &delta, bool old_only,
                              int ordinal, my_off_t pos, unsigned from_trx,
                              size_t begin, size_t end, size_t *rows,
                              std::string *why_not, Sql_error *error,
                              const Table_changes *source,
                              const Trx_ends *ends) {
  const Mview_table &table = views[view].tables[instance];
  *rows = 0;
  if (source == nullptr) {
    auto changes = batch.changes.tables.find(table_key(table.db, table.table));
    if (changes == batch.changes.tables.end()) return false;
    source = &changes->second;
  }
  const std::vector<Row_change> &all = source->rows;
  if (end > all.size()) end = all.size();

  std::vector<int> slots;
  std::string head = "INSERT INTO " + delta + " (";
  for (size_t k = 0; k < table.ref_columns.size(); k++) {
    const int slot = source->slot(table.ref_ordinals[k]);
    if (slot < 0) {
      *why_not = "column " + table.ref_columns[k] + " of " + table.table +
                 " was not read from the binary log";
      return false;
    }
    slots.push_back(slot);
    head += qi(table.ref_columns[k]) + ", ";
  }
  head += "`mv$sign`) VALUES ";

  size_t chunk = sv_in_list_chunk_size ? sv_in_list_chunk_size : 1;
  /* Every statement that inserts into a WARP table writes its rows to the
     column files: many rows in a statement, not a file write for a few. */
  if (rt[view].warp_delta && chunk < 100000) chunk = 100000;

  /* The rows of the next statement: an image and its sign.  When all their
     cells are integers (or NULL) they are written to the delta table, a
     temporary table of the session, by its handler: as the applier of row
     events does, without an INSERT statement whose values are parsed (that
     was more than half of the time of the sessions that apply a large
     batch).  Otherwise they are inserted as text. */
  const size_t width = slots.size() + 1;
  std::string delta_db, delta_name;
  split_qname(delta, &delta_db, &delta_name);
  struct Pending_row {
    const std::vector<Cell> *cells;
    int sign;
  };
  std::vector<Pending_row> pending;
  pending.reserve(std::min(chunk, end - begin) + 1);
  bool all_integers = true;

  auto insert_text = [&](size_t from, size_t to) {
    std::string sql = head;
    for (size_t r = from; r < to; r++) {
      if (r > from) sql.push_back(',');
      sql.push_back('(');
      for (int slot : slots) {
        (*pending[r].cells)[static_cast<size_t>(slot)].append_literal(&sql);
        sql.push_back(',');
      }
      sql += pending[r].sign < 0 ? "-1)" : "1)";
    }
    return exec_on(session, sql, error, nullptr, nullptr);
  };
  auto insert_direct = [&]() {
    if (current_thd != session) session->store_globals();
    st_statements.fetch_add(1);
    session->reset_for_next_command();
    session->set_time();
    lex_start(session);
    session->lex->sql_command = SQLCOM_INSERT;
    Table_ref tables(delta_db.c_str(), delta_db.length(), delta_name.c_str(),
                     delta_name.length(), delta_name.c_str(), TL_WRITE);
    /* the temporary table first: open_tables() only locks it */
    bool failed = open_temporary_table(session, &tables);
    if (!failed && tables.table == nullptr) {
      my_error(ER_NO_SUCH_TABLE, MYF(0), delta_db.c_str(), delta_name.c_str());
      failed = true;
    }
    failed = failed || open_and_lock_tables(session, &tables, 0);
    TABLE *t = failed ? nullptr : tables.table;
    if (!failed && t->s->fields != width) {
      my_error(ER_COL_COUNT_DOESNT_MATCH_CORRUPTED_V2, MYF(0), delta_db.c_str(),
               delta_name.c_str(), static_cast<int>(width),
               static_cast<int>(t->s->fields));
      failed = true;
    }
    if (!failed) {
      t->use_all_columns();
      t->file->ha_start_bulk_insert(pending.size());
      for (const Pending_row &row : pending) {
        restore_record(t, s->default_values);
        for (size_t k = 0; k < width; k++) {
          Field *field = t->field[k];
          longlong value = row.sign;
          bool is_unsigned = false;
          if (k < slots.size()) {
            const Cell &cell = (*row.cells)[static_cast<size_t>(slots[k])];
            if (cell.state == Cell_state::SQL_NULL) {
              field->set_null();
              continue;
            }
            integer_literal(cell, &value, &is_unsigned);
          }
          field->set_notnull();
          field->store(value, is_unsigned);
        }
        const int code = t->file->ha_write_row(t->record[0]);
        if (code != 0) {
          t->file->print_error(code, MYF(0));
          failed = true;
          break;
        }
      }
      const int code = t->file->ha_end_bulk_insert();
      if (code != 0 && !failed) {
        t->file->print_error(code, MYF(0));
        failed = true;
      }
    }
    if (failed && error != nullptr) {
      Diagnostics_area *da = session->get_stmt_da();
      error->code = da->is_error() ? da->mysql_errno() : ER_UNKNOWN_ERROR;
      error->message = da->is_error()
                           ? std::string(da->message_text())
                           : "cannot write to " + delta;
    }
    if (failed)
      trans_rollback_stmt(session);
    else
      failed = trans_commit_stmt(session);
    close_thread_tables(session);
    session->clear_error();
    return failed;
  };
  auto flush = [&]() {
    const bool failed =
        all_integers ? insert_direct() : insert_text(0, pending.size());
    pending.clear();
    all_integers = true;
    return failed;
  };

  for (size_t at = begin; at < end; at++) {
    const Row_change &row = all[at];
    if ((row.trx < from_trx && !row.synthetic) ||
        !(ends != nullptr ? ends->row_is_after(row.trx, ordinal, pos)
                          : row_is_after(row, ordinal, pos)))
      continue;
    const bool has_old = row.kind != Row_change::INSERT;
    const bool has_new = row.kind != Row_change::DELETE && !old_only;
    if (has_old && row.kind == Row_change::UPDATE) {
      /* an update that changes no referenced column changes no group */
      bool same = true;
      for (int slot : slots) {
        const size_t s = static_cast<size_t>(slot);
        if (s >= row.before.size() || s >= row.after.size() ||
            row.before[s].state != row.after[s].state ||
            (row.before[s].state != Cell_state::VALUE &&
             row.before[s].state != Cell_state::SQL_NULL) ||
            !row.before[s].same_literal(row.after[s])) {
          same = false;
          break;
        }
      }
      if (same && !slots.empty() &&
          row.before[slots[0]].state != Cell_state::ABSENT)
        continue;
    }
    for (int image = 0; image < 2; image++) {
      if (image == 0 ? !has_old : !has_new) continue;
      const std::vector<Cell> &cells = image == 0 ? row.before : row.after;
      for (size_t k = 0; k < slots.size(); k++) {
        const size_t s = static_cast<size_t>(slots[k]);
        if (s >= cells.size() || cells[s].state == Cell_state::ABSENT) {
          *why_not = "column " + table.ref_columns[k] + " of " + table.table +
                     " is not in a row image: aggregate materialized views "
                     "need binlog_row_image=FULL";
          return false;
        }
        if (cells[s].state == Cell_state::UNSUPPORTED) {
          *why_not = "column " + table.ref_columns[k] + " of " + table.table +
                     ": " + cells[s].literal();
          return false;
        }
        if (all_integers && cells[s].state != Cell_state::SQL_NULL) {
          longlong value;
          bool is_unsigned;
          if (!integer_literal(cells[s], &value, &is_unsigned))
            all_integers = false;
        }
      }
      pending.push_back({&cells, image == 0 ? -1 : 1});
      (*rows)++;
      if (pending.size() == chunk && flush()) return true;
    }
  }
  if (!pending.empty() && flush()) return true;
  return false;
}

/* Compute the groups of rg (or the one row of a view without GROUP BY)
   from the base tables and insert them into the view. */
bool Daemon::recompute_groups(size_t view, Sql_error *error) {
  const Mview_def &def = views[view];
  const View_rt &v = rt[view];
  std::string sql = "SELECT " + group_select(def) + "COUNT(*)";
  for (const Mview_agg_state &state : def.states)
    sql += ", " + state.full_sql;
  sql += " " + def.from_sql;
  std::string where;
  if (!def.where_sql.empty()) where = "(" + def.where_sql + ")";
  if (!def.group_exprs.empty()) {
    if (!where.empty()) where += " AND ";
    where += "EXISTS (SELECT 1 FROM " + v.tmp_tables[def.tables.size() + 3] +
             " AS `mvr` WHERE ";
    for (size_t k = 0; k < def.group_exprs.size(); k++)
      where += std::string(k ? " AND " : "") + "`mvr`." + group_alias(k) +
               " <=> (" + def.group_exprs[k] + ")";
    where += ")";
  }
  if (!where.empty()) sql += " WHERE " + where;
  sql += group_by(def);
  if (!def.order_sql.empty()) sql += " ORDER BY " + def.order_sql;
  return copy_rows(sql, def.group_exprs.size() + 1 + def.states.size(),
                   "INSERT INTO " + v.name + " (" + view_columns(def, "") +
                       ") VALUES ",
                   error);
}

/**
  Delta capable views: add the changes of the groups.

    gd := for every non-empty subset U of the changed instances, the join
          with the delta tables of U, weighted (-1)^(|U|+1) * signs
    gs := gd summed by group
    groups whose MIN or MAX may have lost its value go to rg
    nv := the other groups of gs with their new count and states, from the
          old row of the view (or from nothing for a new group)
    delete the groups of gs from the view, insert nv (without the groups
    whose count is 0, when there is a GROUP BY), compute the groups of rg
    from the base tables.
*/
/* The rows of a term of the change of the groups: the group expressions,
   the count and the states */
size_t Daemon::agg_term_columns(const Mview_def &def) const {
  size_t columns = def.group_exprs.size() + 1;
  for (const Mview_agg_state &state : def.states)
    columns += has_lost_column(state) ? 2 : 1;
  return columns;
}

/* The table instance whose changed rows are applied by several sessions
   (apply_delta_parallel), -1 if the daemon applies the batch alone: the
   delta tables are WARP tables, the changes of the view are sums of the
   changes of parts of the rows, one table instance has changes (the terms
   of two changed instances join the changed rows of the one to those of
   the other) and they are many.  In a snapshot only when the sessions
   opened theirs with it (see begin_snapshot()). */
static const size_t PARALLEL_BATCH_ROWS = 100000;
/* the rows of a partition of the delta table of a session that applies a
   part of a batch, see apply_delta_parallel */
static const long long DELTA_PARTITION_ROWS = 65000;

int Daemon::parallel_instance(size_t view, bool with_trx) const {
  const Mview_def &def = views[view];
  if (snapshot_open ? helpers.threads.empty() : sv_apply_threads <= 1)
    return -1;
  if (!rt[view].warp_delta || !def.delta_capable) return -1;
  int found = -1;
  for (size_t t = 0; t < def.tables.size(); t++) {
    const std::string key = table_key(def.tables[t].db, def.tables[t].table);
    size_t rows = 0;
    for (const Changes *changes : {&batch.changes, &trx}) {
      if (changes == &trx && !with_trx) continue;
      auto entry = changes->tables.find(key);
      if (entry != changes->tables.end())
        rows += entry->second.rows.size() + entry->second.staged;
    }
    if (rows == 0) continue;
    if (found >= 0) return -1;
    if (rows < 2 * PARALLEL_BATCH_ROWS) return -1;
    found = static_cast<int>(t);
  }
  return found;
}

/**
  Apply the changed rows of one table instance with several sessions.

  The changed rows are taken by the sessions a batch of PARALLEL_BATCH_ROWS
  at a time.  Every session loads its batches into a delta table of its
  own (a temporary table is the table of one session), computes the terms
  of the change of the groups from it, as apply_delta() does from the
  delta table of the daemon, and gives the rows back: the change of a group
  is the sum of its terms, they are inserted into gd by the daemon.  The
  sessions see what the daemon sees: with the base tables locked by the
  daemon (or a view that reads none) they are sessions made for the batch,
  in a snapshot they are the sessions that opened theirs with it
  (start_helpers()).

  @param[out] rows     images loaded
  @param[out] why_not  set when the images cannot be used (see fill_delta)
*/
bool Daemon::apply_delta_parallel(size_t view, size_t instance, int ordinal,
                                  my_off_t pos, size_t *rows,
                                  std::string *why_not, Sql_error *error,
                                  Parallel_mode mode, bool create) {
  std::vector<std::vector<Result_row>> terms;
  const bool failed =
      parallel_terms(view, instance, ordinal, pos, nullptr, nullptr, mode,
                     create, rows, why_not, error, &terms);
  thd->store_globals();
  if (failed || !why_not->empty() || terms.empty()) return failed;
  const std::string head =
      "INSERT INTO " + rt[view].tmp_tables[views[view].tables.size()] +
      " VALUES ";
  for (const std::vector<Result_row> &result : terms)
    if (insert_rows(result, head, error)) return true;
  st_parallel_applies.fetch_add(1);
  return false;
}

/* The terms of apply_delta_parallel(), computed by the sessions.  Uses no
   session of the daemon: the thread of a stage job calls it while the
   daemon reads the binary log.  ends: the ends of the transactions of the
   batch (nullptr: the reader's). */
bool Daemon::parallel_terms(size_t view, size_t instance, int ordinal,
                            my_off_t pos, const Table_changes *source,
                            const Trx_ends *ends, Parallel_mode mode,
                            bool create, size_t *rows, std::string *why_not,
                            Sql_error *error,
                            std::vector<std::vector<Result_row>> *terms) {
  terms->clear();
  const Mview_def &def = views[view];
  const View_rt &v = rt[view];
  const Mview_table &table = def.tables[instance];
  *rows = 0;
  if (source == nullptr) {
    auto changes = batch.changes.tables.find(table_key(table.db, table.table));
    if (changes == batch.changes.tables.end()) return false;
    source = &changes->second;
  }
  const size_t total = source->rows.size();
  /* staged: the delta tables of the sessions have rows already */
  const bool staged = mode != Parallel_mode::WHOLE;
  if (total == 0 && (!staged || (mode == Parallel_mode::STAGE && !create)))
    return false;
  const bool compute = mode != Parallel_mode::STAGE;
  const size_t batches = (total + PARALLEL_BATCH_ROWS - 1) / PARALLEL_BATCH_ROWS;
  const bool in_snapshot = snapshot_open;
  /* staged: every session has (or makes) a delta table, in the snapshot */
  const size_t sessions =
      staged ? helpers.threads.size()
             : std::min<size_t>(
                   in_snapshot ? helpers.threads.size() : sv_apply_threads,
                   batches);

  /* the statements of every session */
  const std::string &delta = v.tmp_tables[instance];
  std::vector<std::string> sources = base_sources(def);
  sources[instance] = delta;
  const std::string weight = "(1 * " + qi(table.alias) + ".`mv$sign`)";
  const std::string select =
      hex_select(agg_term(view, substitute(def.from_template, sources), weight, true),
                 agg_term_columns(def));
  const std::string timeout = std::to_string(sv_lock_wait_timeout);
  /* A session in the snapshot has the settings of start_helpers() and may
     have the delta table of another view of the snapshot. */
  const std::vector<std::string> setup =
      in_snapshot
          ? (create ? std::vector<std::string>{
                          "USE " + qi(def.db),
                          "DROP TEMPORARY TABLE IF EXISTS " + delta,
                          delta_table_sql(table, delta, true),
                      }
                    : std::vector<std::string>{"USE " + qi(def.db)})
          : std::vector<std::string>{
                "SET NAMES utf8mb4",
                "SET SESSION sql_log_bin = 0",
                "SET SESSION sql_mode = ''",
                "SET SESSION time_zone = '+00:00'",
                "SET SESSION transaction_isolation = 'READ-COMMITTED'",
                "SET SESSION autocommit = 0",
                "SET SESSION lock_wait_timeout = " + timeout,
                "SET SESSION warp_lock_wait_timeout = " + timeout,
                /* The delta table of the session is written with small
                   partitions: the engine reads the partitions of a table
                   with a thread each, so the statement that joins the delta
                   table with the other tables runs on more threads.  The
                   variable is of the session, which ends when its part of
                   the batch is applied. */
                "SET SESSION warp_partition_max_rows = " +
                    std::to_string(DELTA_PARTITION_ROWS),
                "USE " + qi(def.db),
                delta_table_sql(table, delta, true),
            };

  struct Shared {
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    std::atomic<size_t> images{0};
    std::mutex mutex;
    Sql_error error;
    std::string why;
    std::vector<std::vector<Result_row>> results;
  } shared;
  shared.results.resize(sessions);

  /* the part of session me; session is nullptr when it was not made */
  auto apply_part = [&](THD *session, size_t me) {
    Sql_error mine;
    std::string why;
    bool bad = session == nullptr;
    if (bad) {
      mine.code = ER_OUT_OF_RESOURCES;
      mine.message = "no session for the changed rows of a materialized view";
    } else {
      for (const std::string &sql : setup) {
        if (exec_on(session, sql, &mine, nullptr, nullptr)) {
          bad = true;
          break;
        }
      }
    }
    while (!bad && !shared.failed.load() && !stop_requested.load()) {
      const size_t at = shared.next.fetch_add(1);
      if (at >= batches) break;
      size_t images = 0;
      bad = fill_delta_range(session, view, instance, delta, false, ordinal,
                             pos, 0, at * PARALLEL_BATCH_ROWS,
                             std::min(total, (at + 1) * PARALLEL_BATCH_ROWS),
                             &images, &why, &mine, source, ends);
      shared.images.fetch_add(images);
      if (!why.empty()) break;
    }
    if (compute && !bad && why.empty() && !shared.failed.load() &&
        !stop_requested.load())
      bad = exec_rows_on(session, select, &mine, &shared.results[me]);
    if (bad || !why.empty()) {
      std::lock_guard<std::mutex> guard(shared.mutex);
      if (bad && !shared.failed.load()) shared.error = mine;
      if (!why.empty() && shared.why.empty()) shared.why = why;
      if (bad) shared.failed.store(true);
    }
  };

  if (in_snapshot) {
    run_on_helpers(sessions, [&](THD *session, size_t me) {
      apply_part(session, me);
      /* staged rows stay for the terms that are computed at the end */
      if (compute)
        exec_on(session, "DROP TEMPORARY TABLE IF EXISTS " + delta, nullptr,
                nullptr, nullptr);
    });
  } else {
    auto work = [&](size_t me) {
      my_thread_init();
      int stack_base;
      THD *session = make_session(&stack_base);
      if (session != nullptr) mview_set_maintenance_mode(session, true);
      apply_part(session, me);
      if (session != nullptr) {
        exec_on(session, "ROLLBACK", nullptr, nullptr, nullptr);
        session->store_globals();
        session->get_protocol_classic()->end_net();
        session->release_resources();
        Global_THD_manager::get_instance()->remove_thd(session);
        delete session;
      }
      my_thread_end();
    };
    std::vector<std::thread> threads;
    try {
      for (size_t i = 0; i < sessions; i++) threads.emplace_back(work, i);
    } catch (const std::system_error &) {
      /* the others take the rows */
      if (threads.empty()) {
        std::lock_guard<std::mutex> guard(shared.mutex);
        shared.error.code = ER_OUT_OF_RESOURCES;
        shared.error.message = "no thread for the changed rows";
        shared.failed.store(true);
      }
    }
    for (std::thread &thread : threads) thread.join();
  }

  *rows = shared.images.load();
  if (shared.failed.load()) {
    if (error != nullptr) *error = shared.error;
    return true;
  }
  if (!shared.why.empty()) {
    *why_not = shared.why;
    return false;
  }
  if (stop_requested.load()) {
    if (error != nullptr) {
      error->code = ER_QUERY_INTERRUPTED;
      error->message = "the materialized view daemon is stopping";
    }
    return true;
  }
  if (compute) *terms = std::move(shared.results);
  return false;
}

/**
  Start count sessions, each in a thread of its own, that open a
  transaction with a consistent snapshot.  Called by the working session
  with the base tables locked, after it opened its own: the snapshots are
  the same.  Returns when every session has its snapshot; on an error none
  is left.
*/
bool Daemon::start_helpers(size_t count, Sql_error *error) {
  stop_helpers();
  {
    std::lock_guard<std::mutex> guard(helpers.mutex);
    helpers.started = 0;
    helpers.failed = false;
    helpers.error = Sql_error();
    helpers.quit = false;
    helpers.task_count = helpers.done = 0;
    helpers.task = nullptr;
  }
  bool failed = false;
  try {
    for (size_t i = 0; i < count; i++)
      helpers.threads.emplace_back(&Daemon::helper_main, this, i);
  } catch (const std::system_error &) {
    std::lock_guard<std::mutex> guard(helpers.mutex);
    count = helpers.threads.size();
    helpers.failed = true;
    helpers.error.code = ER_OUT_OF_RESOURCES;
    helpers.error.message = "no thread for a snapshot of a view";
  }
  {
    std::unique_lock<std::mutex> lock(helpers.mutex);
    helpers.cv.wait(lock, [&] { return helpers.started == count; });
    failed = helpers.failed;
    if (failed && error != nullptr) *error = helpers.error;
  }
  thd->store_globals();
  if (failed) stop_helpers();
  return failed;
}

/* Run task on the sessions 0 .. count - 1 and wait for them. */
void Daemon::run_on_helpers(size_t count,
                            const std::function<void(THD *, size_t)> &task) {
  std::unique_lock<std::mutex> lock(helpers.mutex);
  helpers.task = &task;
  helpers.task_count = count;
  helpers.done = 0;
  helpers.generation++;
  helpers.cv.notify_all();
  helpers.cv.wait(lock, [&] { return helpers.done == count; });
  helpers.task = nullptr;
}

/* The sessions roll back and end. */
void Daemon::stop_helpers() {
  if (helpers.threads.empty()) return;
  {
    std::lock_guard<std::mutex> guard(helpers.mutex);
    helpers.quit = true;
  }
  helpers.cv.notify_all();
  for (std::thread &thread : helpers.threads) thread.join();
  helpers.threads.clear();
  thd->store_globals();
}

void Daemon::helper_main(size_t me) {
  my_thread_init();
  int stack_base;
  THD *session = make_session(&stack_base);
  Sql_error error;
  bool bad = session == nullptr;
  if (bad) {
    error.code = ER_OUT_OF_RESOURCES;
    error.message = "no session for a snapshot of a materialized view";
  } else {
    mview_set_maintenance_mode(session, true);
    const std::string timeout = std::to_string(sv_lock_wait_timeout);
    for (const std::string &sql : {
             std::string("SET NAMES utf8mb4"),
             std::string("SET SESSION sql_log_bin = 0"),
             std::string("SET SESSION sql_mode = ''"),
             std::string("SET SESSION time_zone = '+00:00'"),
             std::string("SET SESSION transaction_isolation = "
                         "'REPEATABLE-READ'"),
             std::string("SET SESSION autocommit = 0"),
             "SET SESSION lock_wait_timeout = " + timeout,
             "SET SESSION warp_lock_wait_timeout = " + timeout,
             /* see apply_delta_parallel */
             "SET SESSION warp_partition_max_rows = " +
                 std::to_string(DELTA_PARTITION_ROWS),
             std::string("START TRANSACTION WITH CONSISTENT SNAPSHOT"),
         }) {
      if (exec_on(session, sql, &error, nullptr, nullptr)) {
        bad = true;
        break;
      }
    }
  }
  {
    std::unique_lock<std::mutex> lock(helpers.mutex);
    if (bad && !helpers.failed) {
      helpers.failed = true;
      helpers.error = error;
    }
    helpers.started++;
    helpers.cv.notify_all();
    unsigned long long seen = helpers.generation;
    while (!bad) {
      helpers.cv.wait(lock, [&] {
        return helpers.quit || helpers.generation != seen;
      });
      if (helpers.quit) break;
      seen = helpers.generation;
      if (me >= helpers.task_count) continue;
      const std::function<void(THD *, size_t)> *task = helpers.task;
      lock.unlock();
      (*task)(session, me);
      lock.lock();
      helpers.done++;
      helpers.cv.notify_all();
    }
  }
  if (session != nullptr) {
    exec_on(session, "ROLLBACK", nullptr, nullptr, nullptr);
    session->store_globals();
    session->get_protocol_classic()->end_net();
    session->release_resources();
    Global_THD_manager::get_instance()->remove_thd(session);
    delete session;
  }
  my_thread_end();
}

bool Daemon::apply_delta(size_t view, const std::vector<size_t> &changed,
                         Sql_error *error, Agg_outcome *outcome,
                         bool terms_done) {
  const Mview_def &def = views[view];
  const View_rt &v = rt[view];
  const size_t n = def.tables.size();
  const std::string &gd = v.tmp_tables[n], &gs = v.tmp_tables[n + 1],
                    &nv = v.tmp_tables[n + 2], &rg = v.tmp_tables[n + 3];
  const bool grouped = !def.group_exprs.empty();

  /* terms_done: the terms are in gd (apply_delta_parallel) */
  const bool combine = changed.size() <= MAX_DELTA_TABLES;
  std::vector<std::string> old_sources(combine ? 0 : changed.size());
  for (size_t c = 1; c < old_sources.size(); c++)
    if (old_source(def.tables[changed[c]], v.tmp_tables[changed[c]],
                   &old_sources[c], error))
      return true;
  for (size_t c = 0; !terms_done && c < old_sources.size(); c++) {
    /* Too many subsets: the changes of one instance after the other, those
       before it have their new rows and those after it their old ones */
    std::vector<std::string> sources = base_sources(def);
    sources[changed[c]] = v.tmp_tables[changed[c]];
    for (size_t o = c + 1; o < changed.size(); o++)
      sources[changed[o]] = old_sources[o];
    size_t columns = def.group_exprs.size() + 1;
    for (const Mview_agg_state &state : def.states)
      columns += has_lost_column(state) ? 2 : 1;
    if (copy_rows(agg_term(view, substitute(def.from_template, sources),
                           "(1 * " + qi(def.tables[changed[c]].alias) +
                               ".`mv$sign`)",
                           true),
                  columns, "INSERT INTO " + gd + " VALUES ", error))
      return true;
  }
  for (unsigned mask = 1;
       combine && !terms_done && mask < (1U << changed.size()); mask++) {
    std::vector<std::string> sources = base_sources(def);
    std::string weight;
    unsigned bits = 0;
    for (size_t c = 0; c < changed.size(); c++) {
      if (!(mask & (1U << c))) continue;
      bits++;
      sources[changed[c]] = v.tmp_tables[changed[c]];
      weight += " * " + qi(def.tables[changed[c]].alias) + ".`mv$sign`";
    }
    weight = std::string("(") + (bits % 2 ? "1" : "-1") + weight + ")";
    const std::string term =
        agg_term(view, substitute(def.from_template, sources), weight, bits == 1);
    if (bits < n) {
      /* base tables are read: by a plain SELECT (see copy_rows) */
      size_t columns = def.group_exprs.size() + 1;
      for (const Mview_agg_state &state : def.states)
        columns += has_lost_column(state) ? 2 : 1;
      if (copy_rows(term, columns, "INSERT INTO " + gd + " VALUES ", error))
        return true;
    } else if (exec("INSERT INTO " + gd + " " + term, error)) {
      return true;
    }
  }

  std::string sum = "INSERT INTO " + gs + " SELECT " + group_aliases(def, "") +
                    "SUM(`mvd_cnt`)";
  std::string lost;
  for (size_t i = 0; i < def.states.size(); i++) {
    const Mview_agg_state::Kind kind = def.states[i].kind;
    if (has_lost_column(def.states[i])) {
      sum += std::string(", ") +
             (kind == Mview_agg_state::MIN   ? "MIN"
              : kind == Mview_agg_state::MAX ? "MAX"
                                             : "SUM") +
             "(" + delta_column(i) + "), SUM(" + lost_column(i) + ")";
      lost += std::string(lost.empty() ? "" : " OR ") + "`mvd`." +
              lost_column(i) + " > 0";
    } else {
      sum += ", SUM(" + delta_column(i) + ")";
    }
  }
  sum += " FROM " + gd + group_by(def);
  if (exec(sum, error)) return true;

  long long lost_groups = 0;
  if (!lost.empty() &&
      exec("SELECT CAST(COUNT(*) AS CHAR) FROM " + gs + " AS `mvd` WHERE " + lost, error,
           &lost_groups))
    return true;
  if (lost_groups > 0 && !view_is_pinned(view)) {
    /* the base tables are read: they must be locked */
    *outcome = Agg_outcome::NEED_PIN;
    return false;
  }
  const std::string kept = lost.empty() ? "TRUE" : "NOT (" + lost + ")";
  if (lost_groups > 0 && grouped) {
    std::string groups = group_aliases(def, "`mvd`.");
    groups.resize(groups.size() - 2); /* ", " */
    if (exec("INSERT INTO " + rg + " SELECT " + groups + " FROM " + gs +
                 " AS `mvd` WHERE " + lost,
             error))
      return true;
  }

  /* The new rows are computed from the old ones before anything is
     changed: no expression depends on the order of assignments. */
  std::string existing = "INSERT INTO " + nv + " SELECT ";
  std::string fresh = "INSERT INTO " + nv + " SELECT ";
  for (const std::string &column : def.view_group_columns)
    existing += "`mvv`." + qi(column) + ", ";
  fresh += group_aliases(def, "`mvd`.");
  existing += "`mvv`." + qi(def.count_column) + " + `mvd`.`mvd_cnt`";
  fresh += "`mvd`.`mvd_cnt`";
  for (size_t i = 0; i < def.states.size(); i++) {
    const Mview_agg_state &state = def.states[i];
    const std::string old = "`mvv`." + qi(state.column);
    const std::string delta = "`mvd`." + delta_column(i);
    switch (state.kind) {
      case Mview_agg_state::SUM: {
        /* NULL when no row has a value: by the COUNT state of the
           argument */
        const size_t cs = static_cast<size_t>(state.count_state);
        const std::string count_delta = "`mvd`." + delta_column(cs);
        existing += ", IF(`mvv`." + qi(def.states[cs].column) + " + " +
                    count_delta + " = 0, NULL, COALESCE(" + old + ", 0) + " +
                    delta + ")";
        fresh += ", IF(" + count_delta + " = 0, NULL, " + delta + ")";
        break;
      }
      case Mview_agg_state::MIN:
      case Mview_agg_state::MAX:
        existing += ", CASE WHEN " + old + " IS NULL THEN " + delta +
                    " WHEN " + delta + " IS NULL THEN " + old + " ELSE " +
                    (state.kind == Mview_agg_state::MIN ? "LEAST" : "GREATEST") +
                    "(" + old + ", " + delta + ") END";
        fresh += ", " + delta;
        break;
      default: /* COUNT, COUNT_STAR */
        existing += ", " + old + " + " + delta;
        fresh += ", " + delta;
        break;
    }
  }
  const std::string match = group_match(def);
  existing += " FROM " + v.name + " AS `mvv` JOIN " + gs + " AS `mvd` ON " +
              match + " WHERE " + kept;
  fresh += " FROM " + gs + " AS `mvd` WHERE " + kept +
           " AND NOT EXISTS (SELECT 1 FROM " + v.name + " AS `mvv` WHERE " +
           match + ")";
  if (exec(existing, error) || exec(fresh, error)) return true;

  /* the rows of the groups that change, for the views that read this one */
  const std::string cascade_from =
      "FROM " + v.name + " AS `mvv` JOIN " + gs + " AS `mvd` ON " + match;
  if (cascade_capture(view, true, "`mvv`", cascade_from, error)) return true;
  if (exec("DELETE `mvv` FROM " + v.name + " AS `mvv` JOIN " + gs +
               " AS `mvd` ON " + match,
           error))
    return true;
  /* A view without GROUP BY always has its one row. */
  if (exec("INSERT INTO " + v.name + " (" + view_columns(def, "") +
               ") SELECT " + view_columns(def, "") + " FROM " + nv +
               (grouped ? " WHERE " + qi(def.count_column) + " <> 0" : "") +
               (def.order_view_sql.empty() ? ""
                                           : " ORDER BY " + def.order_view_sql),
           error))
    return true;
  if (lost_groups > 0 && recompute_groups(view, error)) return true;
  if (cascade_capture(view, false, "`mvv`", cascade_from, error)) return true;
  return false;
}

/**
  Other aggregate views: find the groups that may have changed, delete
  them and compute them from the base tables.

  A row of the join that comes or goes is made of rows that did not change,
  of old and new images, and of NULLs for the tables without a match.  So
  the groups are those of the joins in which every changed instance in turn
  is its base table, its delta table, or empty if it is NULL-supplying.
  If an ON condition accepts the missing rows of a table
  (null_extension_read), a change can take away the match of an instance that
  did not change: such instances are tried as empty, too.

  These joins would find far too many groups: every row of the root is a row
  without a match in an empty table.  They are restricted to the root rows
  that a changed row matters to (find_roots()), and then instances that
  cannot change the groups of a root row (group_neutral) stay as they are.
  If the root has no row key, or the view was made by an older version, all
  root rows are used.

  The WHERE of the view is not applied: more groups than needed do no harm.
*/
bool Daemon::apply_recompute(size_t view, const std::vector<size_t> &changed,
                             Sql_error *error) {
  const Mview_def &def = views[view];
  const View_rt &v = rt[view];
  const size_t n = def.tables.size();
  const std::string &rg = v.tmp_tables[n + 3];

  if (def.group_exprs.empty()) {
    const std::string all = "FROM " + v.name + " AS `mvv`";
    if (cascade_capture(view, true, "`mvv`", all, error)) return true;
    if (exec("DELETE FROM " + v.name, error)) return true;
    if (recompute_groups(view, error)) return true;
    return cascade_capture(view, false, "`mvv`", all, error);
  }

  std::vector<bool> is_changed(n, false);
  for (size_t c : changed) is_changed[c] = true;
  bool null_read = false;
  for (const Mview_table &table : def.tables)
    if (!def.has_links || table.null_extension_read) null_read = true;

  std::string in_roots;
  if (v.group_roots) {
    const std::string &rk = v.tmp_tables[n + 4];
    const Mview_table &root = def.tables[def.root];
    std::string columns, keys;
    for (size_t k = 0; k < v.key_cols.size(); k++) {
      columns += (k ? ", " : "") + v.key_cols[k];
      keys += (k ? ", " : "") + qi(root.alias) + "." + qi(root.pk_columns[k]);
    }
    if (is_changed[def.root] &&
        copy_rows("SELECT DISTINCT " + keys + " FROM " +
                      v.tmp_tables[def.root] + " AS " + qi(root.alias),
                  v.key_cols.size(),
                  "INSERT IGNORE INTO " + rk + " (" + columns + ") VALUES ",
                  error))
      return true;
    for (size_t target : changed) {
      if (target == def.root) continue;
      if (find_roots(view, target, changed, 0, rk, error)) return true;
    }
    in_roots = " WHERE (" + keys + ") IN (SELECT " + columns + " FROM " + rk +
               ")";
  }

  /* the choices of every instance */
  std::vector<std::vector<std::string>> options(n);
  size_t combinations = 1;
  /* without the root rows, the statements can read whole tables */
  const size_t most = v.group_roots ? 1024 : 81;
  for (size_t t = 0; t < n && combinations <= most; t++) {
    const Mview_table &table = def.tables[t];
    options[t].push_back(qname(table.db, table.table));
    if (v.group_roots && table.group_neutral) continue;
    if (is_changed[t]) options[t].push_back(v.tmp_tables[t]);
    if (table.null_supplying && (is_changed[t] || null_read))
      options[t].push_back("(SELECT * FROM " + options[t][0] +
                           " WHERE FALSE)");
    combinations *= options[t].size();
  }
  std::vector<std::string> statements;
  std::string select = group_select(def);
  select.resize(select.size() - 2);
  std::vector<size_t> choice(n, 0);
  if (combinations > most) {
    /* the groups that the root rows were in and those that they are in; all
       groups without the root rows */
    std::vector<std::string> sources = base_sources(def);
    statements.push_back("SELECT DISTINCT " + select + " " +
                         substitute(def.from_template, sources) + in_roots);
    for (size_t t : changed)
      if (old_source(def.tables[t], v.tmp_tables[t], &sources[t], error))
        return true;
    /* rk has the new root rows and the old ones: an old one that is gone has
       only an old image, which is in the old contents of its table */
    statements.push_back("SELECT DISTINCT " + select + " " +
                         substitute(def.from_template, sources) + in_roots);
    combinations = 0;
  }
  for (size_t c = 0; c < combinations; c++) {
    std::vector<std::string> sources(n);
    bool has_change = v.group_roots;
    for (size_t t = 0; t < n; t++) {
      sources[t] = options[t][choice[t]];
      if (is_changed[t] && choice[t] != 0) has_change = true;
    }
    if (has_change)
      statements.push_back("SELECT DISTINCT " + select + " " +
                           substitute(def.from_template, sources) + in_roots);
    for (size_t t = 0; t < n; t++) {
      if (++choice[t] < options[t].size()) break;
      choice[t] = 0;
    }
  }
  for (const std::string &statement : statements)
    if (copy_rows(statement, def.group_exprs.size(),
                  "INSERT INTO " + rg + " VALUES ", error))
      return true;

  std::string match;
  for (size_t k = 0; k < def.group_exprs.size(); k++)
    match += std::string(k ? " AND " : "") + "`mvv`." +
             qi(def.view_group_columns[k]) + " <=> `mvd`." + group_alias(k);
  const std::string cascade_from = "FROM " + v.name +
                                   " AS `mvv` JOIN (SELECT DISTINCT * FROM " +
                                   rg + ") AS `mvd` ON " + match;
  if (cascade_capture(view, true, "`mvv`", cascade_from, error)) return true;
  if (exec("DELETE `mvv` FROM " + v.name + " AS `mvv` JOIN (SELECT DISTINCT * "
           "FROM " + rg + ") AS `mvd` ON " + match,
           error))
    return true;
  if (recompute_groups(view, error)) return true;
  return cascade_capture(view, false, "`mvv`", cascade_from, error);
}

/**
  One attempt to apply the batch to an aggregate view, in one transaction:

    begin
    lock and read the position of the view; changes up to it are skipped
    load the delta tables
    change the groups (apply_delta or apply_recompute)
    set the position of the view to the end of the batch
    commit

  @param[out] outcome  DONE: committed.  NEED_PIN: the base tables must be
                       locked first.  NEED_REFRESH: the view cannot be
                       updated from this batch (*why).  In both cases the
                       caller rolls back.
  @retval true  SQL error; the caller rolls back
*/
bool Daemon::apply_agg_once(size_t view, Sql_error *error,
                            Agg_outcome *outcome, std::string *why,
                            bool commit, bool *advanced) {
  const Mview_def &def = views[view];
  View_rt &v = rt[view];
  const size_t n = def.tables.size();
  *outcome = Agg_outcome::DONE;
  *advanced = false;
  v.cascade_pending.clear();
  v.cascade_changed = false;

  mview_set_maintenance_mode(thd, true);
  /* a multi-table DELETE resolves its target alias in the current schema */
  if (exec("USE " + qi(def.db), error)) return true;
  /* -- begin (autocommit is off) -- */
  if (ensure_agg_tables(view, error)) return true;
  /* The metadata lock of the view first: a REFRESH that is running ends
     before the position is read, and none starts before the commit. */
  if (exec("SELECT 1 FROM " + v.name + " LIMIT 0", error)) return true;
  if (read_view_position(view, true, error)) return true;
  if (!position_usable(view)) {
    *outcome = Agg_outcome::NEED_REFRESH;
    *why = "its recorded binary log position is not in the binary log";
    return false;
  }
  const int ordinal = file_ordinal(v.pos_file);
  const int end_ordinal = file_ordinal(batch.end_file);
  if (ordinal > end_ordinal ||
      (ordinal == end_ordinal && v.pos >= batch.end_pos)) {
    /* refreshed after the batch: it has all of it */
    return commit ? exec("COMMIT", error) : false;
  }

  /* rows of the batch that were freed are in the delta tables (and the
     terms of the instance of the helper sessions in gd): see stage_rows() */
  const Batch::Staged_view *staged = nullptr;
  {
    auto entry = batch.staged_views.find(view);
    if (entry != batch.staged_views.end()) staged = &entry->second;
  }
  if (staged == nullptr && batch.staged && view_stages_rows(view)) {
    /* its rows were freed without it: cannot happen, the batch is read
       again */
    error->code = ER_INTERNAL_ERROR;
    error->message = "changed rows of the batch were staged without view " +
                     v.name;
    return true;
  }
  for (size_t t = 0; t < v.tmp_tables.size(); t++) {
    const bool exists = t < n || (t < n + 3 && def.delta_capable) ||
                        (t == n + 3 && !def.group_exprs.empty()) ||
                        (t == n + 4 && v.group_roots);
    if (!exists) continue;
    if (staged != nullptr && t <= n) continue; /* delta tables and gd */
    if (t < n ? clear_delta_table(view, def.tables[t], v.tmp_tables[t], error)
              : exec("DELETE FROM " + v.tmp_tables[t], error))
      return true;
  }
  std::vector<size_t> changed;
  size_t images = staged != nullptr ? staged->images : 0;
  /* the changed rows of this table instance are loaded by several sessions */
  const int parallel =
      staged != nullptr ? staged->parallel : parallel_instance(view);
  for (size_t t = 0; t < n; t++) {
    if (static_cast<int>(t) == parallel) {
      changed.push_back(t);
      continue;
    }
    size_t rows = 0;
    if (fill_delta(view, t, v.tmp_tables[t], false, ordinal, v.pos, 0, &rows,
                   why, error))
      return true;
    if (!why->empty()) {
      *outcome = Agg_outcome::NEED_REFRESH;
      return false;
    }
    if (rows > 0 || (staged != nullptr && staged->instances.count(t)))
      changed.push_back(t);
    images += rows;
  }
  if (staged != nullptr && parallel >= 0 && changed.size() > 1) {
    /* the terms in gd are of the change of one instance alone */
    error->code = ER_INTERNAL_ERROR;
    error->message = "materialized view " + v.name +
                     ": another table changed in a batch whose rows were "
                     "staged";
    return true;
  }

  if (!changed.empty()) {
    if (reads_base_tables(view) && !view_is_pinned(view)) {
      *outcome = Agg_outcome::NEED_PIN;
      return false;
    }
    if (parallel >= 0) {
      size_t rows = 0;
      /* staged: the sessions have rows in their delta tables, the terms
         of all of them are computed now */
      if (apply_delta_parallel(
              view, static_cast<size_t>(parallel), ordinal, v.pos, &rows, why,
              error,
              staged != nullptr ? Parallel_mode::FINAL : Parallel_mode::WHOLE,
              staged == nullptr || !staged->helper_tables))
        return true;
      if (!why->empty()) {
        *outcome = Agg_outcome::NEED_REFRESH;
        return false;
      }
      images += rows;
    }
    if (def.delta_capable
            ? apply_delta(view, changed, error, outcome, parallel >= 0)
            : apply_recompute(view, changed, error))
      return true;
    if (*outcome != Agg_outcome::DONE) {
      return false;
    }
  }

  /* -- record the position -- */
  if (exec("UPDATE " + v.state_table + " SET binlog_file = _utf8mb4 X'" +
               to_hex(base_name(batch.end_file)) + "', binlog_pos = " +
               std::to_string(batch.end_pos),
           error))
    return true;
  *advanced = true;
  st_keys.fetch_add(images);
  if (!commit) return false; /* the caller commits and notes the position */
  /* -- commit -- */
  if (cascade_before_commit(view)) return true;
  if (exec("COMMIT", error)) return true;
  cascade_publish(view);
  v.pos_file = base_name(batch.end_file);
  v.pos = batch.end_pos;
  v.pos_valid = true;
  v.force_pin = false;
  v.no_snapshot = false;
  return false;
}

Apply_result Daemon::apply_agg_view(size_t view) {
  View_rt &v = rt[view];
  unsigned attempt = 0;
  for (;;) {
    Sql_error error;
    Agg_outcome outcome = Agg_outcome::DONE;
    std::string why;
    bool advanced = false;
    if (!apply_agg_once(view, &error, &outcome, &why, true, &advanced)) {
      if (outcome == Agg_outcome::DONE) return Apply_result::OK;
      rollback();
      if (should_stop()) return Apply_result::STOP;
      if (outcome == Agg_outcome::NEED_PIN) {
        v.force_pin = true;
        return Apply_result::REPIN;
      }
      log_limited(WARNING_LEVEL, v.name + ": " + why,
                  "materialized view " + v.name +
                      " cannot be updated from the binary log (" + why +
                      "); it is refreshed completely instead");
      return refresh_view(view, why.c_str());
    }
    v.tmp_ready = false; /* made again by the next attempt */
    bool give_up = false;
    const Apply_result next =
        after_error(error, &attempt, &give_up, "the update", v.name);
    if (next != Apply_result::OK) return next;
    if (give_up)
      return refresh_view(view, "its changes could not be applied");
  }
}

/**
  Apply the batch to every maintained view and save the position.

  OK       applied, position saved, batch cleared
  STOP     the daemon stops; the batch is read again after a restart
  RESTART  apply the same batch again (the registry is loaded first)
*/
Apply_result Daemon::apply_batch(bool allow_defer) {
  /* the terms of the last stage job are in gd first */
  if (finish_stage_job() || (batch.staged && batch.stage_failed))
    return Apply_result::RESTART; /* read again */
  set_state("applying changes");
  st_caught_up.store(false);

  /* Views that depend on tables that DDL or undecodable rows changed, by
     the definitions that were current when the batch was read. */
  const std::set<std::string> &refresh_tables = batch.changes.refresh_tables;
  std::map<std::string, std::set<std::string>> refresh_views;
  for (size_t i = 0; i < views.size(); i++) {
    if (!rt[i].maintained && !rt[i].needs_refresh) continue;
    for (const Mview_table &table : views[i].tables) {
      const std::string key = table_key(table.db, table.table);
      if (refresh_tables.count(key)) refresh_views[rt[i].name].insert(key);
    }
  }

  if (batch.reload || !registry_loaded ||
      mview_registry_version.load() != registry_version) {
    if (snapshot_open || pin_held) {
      /* not with a snapshot or locks: the pin is for the views as they
         were */
      release_pin();
      return Apply_result::RESTART;
    }
    /* A view that is in the old definitions and cannot be loaded any more
       becomes stale in load_registry(). */
    if (load_registry()) {
      pause(1000);
      return should_stop() ? Apply_result::STOP : Apply_result::RESTART;
    }
    batch.reload = false;
  }

  load_index_files();
  trx_ordinals.clear();
  for (const auto &end : batch.trx_ends)
    trx_ordinals.push_back(file_ordinal(end.first));

  /* the views of the snapshot first: its transaction is open */
  if (snapshot_open) {
    const Apply_result result = apply_snapshot_group();
    if (result != Apply_result::OK) return result;
  }

  std::map<std::string, Key_sets> keys;
  make_key_sets(&keys, batch.join_applied_trx);
  join_from_trx = batch.join_applied_trx;
  const std::string mark = depends_mark();

  /* With the base tables locked: first the views that need the lock, then
     the lock is released and the others follow. */
  std::vector<size_t> order;
  size_t locked_views = 0;
  if (pin_held) {
    for (size_t i = 0; i < views.size(); i++)
      if (views[i].is_aggregate && rt[i].maintained && !rt[i].needs_refresh &&
          position_usable(i) && reads_base_tables(i) && view_is_pinned(i) &&
          rows_after_position(i) > 0)
        order.push_back(i);
    for (size_t i = 0; i < views.size(); i++)
      if (join_where_needs_pin(i) && view_is_pinned(i)) order.push_back(i);
    locked_views = order.size();
  }
  for (size_t i = 0; i < views.size(); i++)
    if (std::find(order.begin(), order.begin() + locked_views, i) ==
        order.begin() + locked_views)
      order.push_back(i);
  /* A view after the views whose tables it reads (see "Hidden views"):
     they are applied with it, under the lock if it is. */
  {
    std::vector<size_t> sorted;
    std::vector<char> placed(views.size(), 0);
    std::function<void(size_t)> place = [&](size_t i) {
      if (placed[i]) return;
      placed[i] = 1;
      for (size_t dep : rt[i].deps) place(dep);
      sorted.push_back(i);
    };
    for (size_t n = 0; n < locked_views; n++) place(order[n]);
    const size_t locked_sorted = sorted.size();
    for (size_t n = locked_views; n < order.size(); n++) place(order[n]);
    order = std::move(sorted);
    locked_views = locked_sorted;
  }
  /* the views that wait in this pass */
  std::set<size_t> waiting;

  bool view_work = false;
  bool deferred = false;
  for (size_t n = 0; n < order.size(); n++) {
    const size_t i = order[n];
    if (n == locked_views) unlock_base_tables();
    View_rt &v = rt[i];
    const Mview_def &def = views[i];
    if (!v.maintained && !v.needs_refresh) continue;
    if (should_stop()) return Apply_result::STOP;
    if (!sv_enabled) return Apply_result::RESTART;

    bool depends = batch.changes.refresh_all;
    {
      const auto before = refresh_views.find(v.name);
      if (before != refresh_views.end())
        for (const std::string &key : before->second)
          if (!filled_after(i, key)) depends = true;
    }
    bool bad_keys = false;
    size_t key_count = 0;
    for (const Mview_table &table : def.tables) {
      const std::string key = table_key(table.db, table.table);
      if (refresh_tables.count(key) && !filled_after(i, key)) depends = true;
      auto sets = keys.find(key_set_id(table));
      if (sets != keys.end()) {
        if (sets->second.bad) bad_keys = true;
        key_count += sets->second.size();
      }
    }
    /* no root keys to recompute: a root without row key columns */
    if (!def.is_aggregate && key_count > 0 &&
        def.tables[def.root].pk_columns.empty())
      bad_keys = true;
    /* already refreshed for these requests while applying this batch */
    if (depends) {
      auto done = refreshed.find(v.name);
      if (done != refreshed.end() && done->second == mark) depends = false;
    }

    Apply_result result = Apply_result::OK;
    if (v.needs_refresh) {
      result = refresh_view(i, "it was not followed by the daemon until now");
    } else if (depends) {
      result = refresh_view(
          i, "a base table was changed in a way that has no row events");
    } else if (def.is_aggregate) {
      if (!batch.has_end) continue;
      if (waits_for(i, waiting)) {
        /* a hidden view that it reads waits: its rows come later, and
           the view applies the changes of all its tables in one step */
        if (!allow_defer) return Apply_result::REPIN;
        deferred = true;
        waiting.insert(i);
        continue;
      }
      if (!position_usable(i)) {
        result = refresh_view(
            i, "its recorded binary log position is not in the binary log");
      } else {
        const size_t rows = rows_after_position(i);
        /* Also when the reader is in another file than the position of
           the view: the position follows the reader, so that the file it
           names is not purged. */
        if (rows == 0 && v.pos_file == base_name(batch.end_file)) continue;
        /* The changes are always applied to the view, however many there
           are: the view is not rebuilt because many rows changed. */
        if (allow_defer && rows > 0 && reads_base_tables(i) &&
                   !view_is_pinned(i)) {
          deferred = true; /* waits for the base tables to be locked */
          waiting.insert(i);
          continue;
        } else {
          result = apply_agg_view(i);
          if (result == Apply_result::REPIN && allow_defer) {
            deferred = true; /* a MIN or MAX has to be computed again */
            waiting.insert(i);
            continue;
          }
        }
      }
    } else if (v.join_where) {
      /* its own part of the batch, see join_where_start() */
      std::map<std::string, Key_sets> own_keys;
      make_key_sets(&own_keys, join_where_start(i),
                    v.deps.empty() ? -1 : static_cast<int>(i));
      bad_keys = false;
      key_count = 0;
      for (const Mview_table &table : def.tables) {
        auto sets = own_keys.find(key_set_id(table));
        if (sets == own_keys.end()) continue;
        if (sets->second.bad) bad_keys = true;
        key_count += sets->second.size();
      }
      if (key_count > 0 && def.tables[def.root].pk_columns.empty())
        bad_keys = true;
      if (bad_keys) {
        result = refresh_view(i, "the row keys of changed rows cannot "
                                 "be used");
      } else if (key_count == 0) {
        join_where_done(i);
        continue;
      } else if (join_where_needs_pin(i) && !view_is_pinned(i)) {
        if (!allow_defer) return Apply_result::REPIN;
        deferred = true; /* waits for the base tables to be locked */
        waiting.insert(i);
        continue;
      } else {
        join_from_trx = join_where_start(i);
        result = apply_view(i, own_keys);
        join_from_trx = batch.join_applied_trx;
      }
      if (result == Apply_result::OK) {
        join_where_done(i);
        note_consumed(i);
      }
    } else if (!v.deps.empty()) {
      /* a join view that reads hidden views: also the rows of their
         tables that it has not applied */
      std::map<std::string, Key_sets> own_keys;
      make_key_sets(&own_keys, batch.join_applied_trx, static_cast<int>(i));
      bad_keys = false;
      key_count = 0;
      for (const Mview_table &table : def.tables) {
        auto sets = own_keys.find(key_set_id(table));
        if (sets == own_keys.end()) continue;
        if (sets->second.bad) bad_keys = true;
        key_count += sets->second.size();
      }
      if (key_count > 0 && def.tables[def.root].pk_columns.empty())
        bad_keys = true;
      if (bad_keys) {
        result = refresh_view(i, "the row keys of changed rows cannot be "
                                 "used");
      } else if (key_count == 0) {
        note_consumed(i);
        continue;
      } else {
        result = apply_view(i, own_keys);
        if (result == Apply_result::OK) note_consumed(i);
      }
    } else if (bad_keys) {
      /* refreshed in a pass before this one that had to start again */
      if (join_where_start(i) == batch.trx_ends.size() && join_where_start(i))
        continue;
      result = refresh_view(i, "the row keys of changed rows cannot be "
                               "used");
    } else if (key_count == 0) {
      continue;
    } else {
      result = apply_view(i, keys);
    }
    if (result == Apply_result::STOP || result == Apply_result::RESTART ||
        result == Apply_result::REPIN)
      return result;
    view_work = true;
    /* FAILED: the view is stale now; the others go on */
  }

  /* the join views have everything that was read */
  batch.join_applied_trx = static_cast<unsigned>(batch.trx_ends.size());
  if (deferred) {
    /* The batch stays, for the views that wait; more is read into it. */
    batch_deferred = true;
    return Apply_result::OK;
  }
  batch_deferred = false;
  /* the views that read hidden views have their changes */
  for (View_rt &view : rt) view.consumed.clear();
  for (auto &entry : known) {
    if (entry.second.cascade) {
      entry.second.cascade = false;
      view_work = true;
    }
  }
  /* Everything up to the end of the batch is in the views: the reader
     restarts from here.  (Aggregate views that are ahead of it skip what
     they have, join views are recomputed again, which is harmless.) */
  if (batch.has_end) {
    saved_file = batch.end_file;
    saved_pos = batch.end_pos;
    have_saved_position = true;
    mview_set_applied_position(saved_file, saved_pos);
  }
  /* The file is synced: for batches that changed no view, at most once a
     second (and when the daemon stops). */
  const auto now = std::chrono::steady_clock::now();
  if (view_work || now - last_state_save >= std::chrono::seconds(1)) {
    save_state();
    last_state_save = now;
    state_dirty = false;
  } else {
    state_dirty = true;
  }
  st_batches.fetch_add(1);
  st_transactions.fetch_add(batch.transactions);
  st_rows.fetch_add(batch.changes.rows);
  st_last_applied_ts.store(st_last_read_ts.load());
  batch.clear();
  refreshed.clear();
  join_refreshed.clear();
  logged_undecodable.clear();
  return Apply_result::OK;
}

/* ------------------------------------------------------------------ */
/* Main loop                                                           */
/* ------------------------------------------------------------------ */

void Daemon::run(const void *stack_base) {
  /* Plugins are initialized before the data dictionary and the binary log
     are usable: wait until the server accepts connections. */
  set_state("waiting for the server to start");
  while (!stop_requested.load() && get_server_state() == SERVER_BOOTING)
    my_sleep(50000);
  if (stop_requested.load() || opt_initialize ||
      get_server_state() != SERVER_OPERATING) {
    set_state("stopped");
    return;
  }

  /* INSTALL PLUGIN starts this thread from the init function of the
     plugin and then, still holding LOCK_plugin, sets the persisted system
     variables of plugins, which takes LOCK_global_system_variables.
     Creating a THD takes the same two mutexes in the opposite order
     (plugin_thdvar_init): wait until the statement that installs the
     plugin has ended.  Only tried, never waited for: UNINSTALL PLUGIN
     holds the mutex while it waits for this thread to end. */
  set_state("waiting for INSTALL PLUGIN to end");
  for (;;) {
    if (stop_requested.load()) {
      set_state("stopped");
      return;
    }
    if (mysql_mutex_trylock(&LOCK_plugin_install) == 0) {
      mysql_mutex_unlock(&LOCK_plugin_install);
      break;
    }
    my_sleep(10000);
  }

  if (create_session(stack_base)) {
    wmv_log(ERROR_LEVEL, "cannot create the session of the daemon");
    set_state("stopped");
    return;
  }
  setup_session();
  load_state();
  wmv_log(INFORMATION_LEVEL, "materialized view daemon started");

  while (!should_stop()) {
    absorb_kill();
    if (!sv_enabled) {
      set_state("paused");
      pause(200);
      continue;
    }
    if (check_requirements()) {
      close_reader();
      pause(5000);
      continue;
    }
    if (!positioned) {
      if (init_position()) {
        pause(1000);
        continue;
      }
    }
    if (!registry_loaded ||
        (mview_registry_version.load() != registry_version &&
         !batch.has_work())) {
      if (load_registry()) {
        pause(1000);
        continue;
      }
    }

    bool refresh_pending = false;
    for (const View_rt &view : rt)
      refresh_pending = refresh_pending || view.needs_refresh;

    /* Read: waits when there is nothing to do; with a batch that waits
       for a pin it only takes what is there. */
    std::string why;
    bool read_failed = false;
    if (batch.has_work() || !refresh_pending) {
      const Read_result result = read_batch(&why);
      if (result == Read_result::STOP) break;
      read_failed = result == Read_result::FAILED;
      if (result == Read_result::IDLE) {
        /* the position moves on over transactions without tracked rows */
        if (!batch.has_work() && batch.has_end && !in_trx &&
            (batch.end_file != saved_file || batch.end_pos != saved_pos)) {
          saved_file = batch.end_file;
          saved_pos = batch.end_pos;
          state_dirty = true;
          mview_set_applied_position(saved_file, saved_pos);
          batch.clear();
        }
        if (state_dirty && std::chrono::steady_clock::now() - last_state_save >=
                               std::chrono::seconds(1)) {
          save_state();
          last_state_save = std::chrono::steady_clock::now();
          state_dirty = false;
        }
        if (!batch.has_work()) continue;
      }
    }

    /* Aggregate views that are computed from their base tables: lock the
       tables (not more often than the allowance permits), read the binary
       log up to its end under the lock, and apply everything.  Until
       then the other views get what was read. */
    bool pinned = false;
    std::chrono::steady_clock::duration pin_wait{};
    if (!read_failed) {
      std::set<std::string> pin_tables;
      if ((batch.has_work() || batch.memory_full) &&
          mview_registry_version.load() == registry_version && !batch.reload)
        views_needing_pin(&pin_tables);
      /* Over the allowance of lock time the tables are still locked when
         they are free right now (no writer waits for that): the views
         catch up as soon as the writers pause.  Not when the rows need
         more memory than they may have: they are staged under the lock. */
      const bool pin_paid =
          !pin_tables.empty() &&
          (batch.memory_full || pin_allowed(&pin_wait));
      if (!pin_tables.empty()) {
        if (acquire_pin(pin_tables, !pin_paid)) {
          if (should_stop()) break;
          if (pin_paid) pin_allowed(&pin_wait);
        } else {
          begin_snapshot();
          const Read_result result = read_batch(&why);
          const bool at_target =
              result == Read_result::BATCH && batch.has_end && !in_trx &&
              compare_log_name(batch.end_file.c_str(), target_file.c_str()) ==
                  0 &&
              batch.end_pos == target_pos;
          if (at_target) {
            pinned = true;
          } else {
            release_pin();
            if (result == Read_result::STOP) break;
            read_failed = result == Read_result::FAILED;
          }
        }
      }
    }
    if (batch.staged && !pinned) {
      /* rows were staged in the snapshot that was given up */
      read_batch_again();
      continue;
    }
    if (read_failed) {
      /* e.g. RESET BINARY LOGS AND GTIDS: try the position of the last
         complete transaction again, then give the position up */
      read_failures++;
      wmv_log(WARNING_LEVEL, "%s", why.c_str());
      discard_transaction();
      if (read_failures > 3 ||
          open_reader(batch.has_end ? batch.end_file.c_str()
                                    : saved_file.c_str(),
                      batch.has_end ? batch.end_pos : saved_pos, &why))
        lost_position(why.c_str());
      else
        pause(200);
      continue;
    }

    /* a pass without a pin has nothing to do when nothing was read since
       the last one */
    const std::string pass_mark =
        std::to_string(batch.id) + ":" + std::to_string(batch.trx_ends.size()) +
        ":" + depends_mark() + (batch.reload ? "r" : "") +
        std::to_string(mview_registry_version.load());
    Apply_result applied = Apply_result::OK;
    if (pinned || refresh_pending || !batch_deferred || pass_mark != partial_mark) {
      const auto apply_start = std::chrono::steady_clock::now();
      applied = apply_batch(!pinned);
      if (applied != Apply_result::OK && applied != Apply_result::STOP &&
          batch.staged) {
        read_batch_again();
        continue;
      }
      release_pin();
      st_apply_us.fetch_add(
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - apply_start)
              .count());
      if (applied == Apply_result::STOP) break;
      partial_mark = applied == Apply_result::OK && batch_deferred
                         ? pass_mark
                         : std::string();
    }
    if (applied == Apply_result::RESTART || applied == Apply_result::REPIN) {
      registry_loaded = registry_loaded &&
                        mview_registry_version.load() == registry_version;
      /* not in a tight loop when the same thing happens again and again */
      restarts++;
      if (applied == Apply_result::RESTART || restarts > 3)
        pause(std::min<unsigned long>(10UL * restarts, 1000UL));
      continue;
    }
    restarts = 0;
    if (batch_deferred) {
      /* until the next pin is allowed, or there is more to read */
      pin_allowed(&pin_wait);
      const unsigned long ms = static_cast<unsigned long>(
          std::chrono::duration_cast<std::chrono::milliseconds>(pin_wait)
              .count());
      wait_deferred(std::min<unsigned long>(ms + (pin_wait.count() ? 1 : 0),
                                            sv_idle_wait_timeout));
    }
  }

  set_state("stopping");
  release_pin();
  stop_decoders();
  /* an open transaction is rolled back; the batch is read again */
  for (THD *session : {thd, lock_thd}) session->killed = THD::NOT_KILLED;
  release_pin();
  exec_on(lock_thd, "UNLOCK TABLES", nullptr, nullptr, nullptr);
  exec("ROLLBACK");
  if (state_dirty) save_state();
  reader.reset();
  if (linfo_registered) {
    mysql_bin_log.unregister_log_info(&linfo);
    linfo_registered = false;
  }
  wmv_log(INFORMATION_LEVEL,
          "materialized view daemon stopped: %llu batches, %llu statements, "
          "%llu ms applying, %llu full refreshes, %llu pins (%llu failed, "
          "%llu snapshots), base tables locked %llu ms, waited for %llu ms",
          st_batches.load(), st_statements.load(), st_apply_us.load() / 1000,
          st_full_refreshes.load(), st_pins.load(), st_pin_failures.load(),
          st_snapshots.load(), st_pin_lock_us.load() / 1000,
          st_pin_wait_us.load() / 1000);
  mview_clear_maintained();
  destroy_session();
  set_state("stopped");
}

/* ------------------------------------------------------------------ */
/* Thread and plugin                                                   */
/* ------------------------------------------------------------------ */

static my_thread_handle daemon_thread;
static bool daemon_thread_started = false;

}  // namespace warp_mview

/* Not in the namespace: it is the start routine of the thread. */
extern "C" {
static void *warp_mview_thread(void *) {
  /* must be the first variable: the base of the stack of the session */
  char stack_base = 0;
  my_thread_init();
  {
    warp_mview::Daemon daemon;
    daemon.run(&stack_base);
  }
  my_thread_end();
  return nullptr;
}
}  // extern "C"

int warp_mview_plugin_init(void *) {
  if (init_logging_service_for_plugin(&reg_srv, &log_bi, &log_bs)) return 1;
  warp_mview::stop_requested.store(false);
  warp_mview::set_state("starting");

  my_thread_attr_t attr;
  my_thread_attr_init(&attr);
  my_thread_attr_setdetachstate(&attr, MY_THREAD_CREATE_JOINABLE);
  /* the stack the server checks statements against */
  if (my_thread_stack_size > 0)
    (void)my_thread_attr_setstacksize(&attr, my_thread_stack_size);
  const int error = my_thread_create(&warp_mview::daemon_thread, &attr,
                                     warp_mview_thread, nullptr);
  my_thread_attr_destroy(&attr);
  if (error != 0) {
    warp_mview::wmv_log(ERROR_LEVEL, "cannot create the daemon thread: %d",
                        error);
    deinit_logging_service_for_plugin(&reg_srv, &log_bi, &log_bs);
    return 1;
  }
  warp_mview::daemon_thread_started = true;
  return 0;
}

int warp_mview_plugin_deinit(void *) {
  if (warp_mview::daemon_thread_started) {
    warp_mview::stop_requested.store(true);
    {
      /* end the statement or the wait the thread is in */
      std::lock_guard<std::mutex> guard(warp_mview::session_mutex);
      for (THD *thd : warp_mview::daemon_thds) {
        if (thd == nullptr) continue;
        mysql_mutex_lock(&thd->LOCK_thd_data);
        thd->awake(THD::KILL_CONNECTION);
        mysql_mutex_unlock(&thd->LOCK_thd_data);
      }
    }
    void *result = nullptr;
    my_thread_join(&warp_mview::daemon_thread, &result);
    warp_mview::daemon_thread_started = false;
  }
  deinit_logging_service_for_plugin(&reg_srv, &log_bi, &log_bs);
  return 0;
}

/* MYSQL_SYSVAR() names the variables without the namespace */
using namespace warp_mview;

struct st_mysql_daemon warp_mview_daemon_descriptor = {
    MYSQL_DAEMON_INTERFACE_VERSION};

SYS_VAR *warp_mview_system_variables[] = {
    MYSQL_SYSVAR(enabled),
    MYSQL_SYSVAR(adopt_refresh),
    MYSQL_SYSVAR(batch_rows),
    MYSQL_SYSVAR(batch_transactions),
    MYSQL_SYSVAR(in_list_chunk_size),
    MYSQL_SYSVAR(apply_threads),
    MYSQL_SYSVAR(decode_threads),
    MYSQL_SYSVAR(batch_memory),
    MYSQL_SYSVAR(idle_wait_timeout),
    MYSQL_SYSVAR(lock_wait_timeout),
    MYSQL_SYSVAR(retry_limit),
    MYSQL_SYSVAR(pin_lock_wait_timeout),
    MYSQL_SYSVAR(pin_duty_percent),
    MYSQL_SYSVAR(pin_min_interval),
    nullptr};

SHOW_VAR warp_mview_status_variables[] = {
    {"Warp_mview_state", (char *)&warp_mview::show_state, SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"Warp_mview_binlog_file", (char *)&warp_mview::show_read_file, SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"Warp_mview_binlog_position", (char *)&warp_mview::show_read_pos,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_applied_binlog_file", (char *)&warp_mview::show_applied_file,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_applied_binlog_position",
     (char *)&warp_mview::show_applied_pos, SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_transactions_applied", (char *)&warp_mview::show_transactions,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_batches_applied", (char *)&warp_mview::show_batches,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_rows_applied", (char *)&warp_mview::show_rows, SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"Warp_mview_keys_applied", (char *)&warp_mview::show_keys, SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"Warp_mview_apply_microseconds", (char *)&warp_mview::show_apply_us,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_statements", (char *)&warp_mview::show_statements, SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"Warp_mview_pins", (char *)&warp_mview::show_pins, SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"Warp_mview_pin_failures", (char *)&warp_mview::show_pin_failures,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_pin_lock_microseconds", (char *)&warp_mview::show_pin_lock_us,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_pin_wait_microseconds", (char *)&warp_mview::show_pin_wait_us,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_pin_snapshots", (char *)&warp_mview::show_snapshots,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_full_refreshes", (char *)&warp_mview::show_full_refreshes,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_parallel_applies",
     (char *)&warp_mview::show_parallel_applies, SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"Warp_mview_stages", (char *)&warp_mview::show_stages, SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"Warp_mview_stage_rereads", (char *)&warp_mview::show_stage_rereads,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_apply_errors", (char *)&warp_mview::show_apply_errors,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_maintained_views", (char *)&warp_mview::show_views, SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"Warp_mview_stale_views", (char *)&warp_mview::show_stale_views,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_stale_view_list", (char *)&warp_mview::show_stale_list,
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Warp_mview_lag_seconds", (char *)&warp_mview::show_lag, SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {nullptr, nullptr, SHOW_LONG, SHOW_SCOPE_GLOBAL}};

/* The plugin is a library of its own, mview_refresh.so: it does not use the
   WARP storage engine (the views that it maintains can be tables of any
   engine), and a server can have it without ha_warp.so.  Its name, and with
   it the names of its variables (warp_mview_*, Warp_mview_*), is what it
   was when it was the second plugin of ha_warp.so. */
mysql_declare_plugin(mview_refresh){
    MYSQL_DAEMON_PLUGIN,
    &warp_mview_daemon_descriptor,
    "WARP_MVIEW",
    "Justin Swanhart",
    "Maintains table-backed materialized views from the binary log",
    PLUGIN_LICENSE_GPL,
    warp_mview_plugin_init,   /* Plugin Init */
    nullptr,                  /* Plugin check uninstall */
    warp_mview_plugin_deinit, /* Plugin Deinit */
    0x0100,
    warp_mview_status_variables, /* status variables */
    warp_mview_system_variables, /* system variables */
    nullptr,                     /* config options */
    0,                           /* flags */
} mysql_declare_plugin_end;
