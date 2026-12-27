/* Copyright (c) 2026 Justin Swanhart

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

/*
  Atomic DDL of WARP.

  A table of WARP is a directory (<table>.data).  A DDL statement changes
  directories: CREATE makes one, DROP removes one, RENAME moves one, TRUNCATE
  and ALTER TABLE (a copy) are combinations of them, and an ALTER TABLE in
  place renames the files of the columns (warp_alter.h).  The data dictionary
  of the server is changed by the same statement, in a transaction of InnoDB,
  and the statement is written to the binary log.  The three must agree: all
  of them have the statement, or none.

  The DDL log.  What a statement does to the directories is written to a log
  (warp_ddl.<id>.log in the data directory) before it is done, and it is done
  in a way that can be undone until the transaction ends:

    C  a directory is created            undo: it is removed
    D  a directory is dropped: it gets   undo: it gets its name back
       another name (<dir>.<id>.<n>.dropped)
                                         commit: it is removed
    R  a directory is renamed            undo: it is renamed back
    A  the columns are altered in place  undo: the files get their names back
       (steps A and B of warp_alter.h)   commit: the old files are removed

  The transaction.  WARP takes part in the transaction of the statement
  (trans_register_ha), with two phases:

    prepare   P and the XID of the transaction are written to the log
    commit    K is written, the commit actions are done, the log is removed
    rollback  the operations are undone, the last one first (U is written
              after each of them), the log is removed

  Recovery.  The logs that are found when the server starts are the logs of
  statements that did not end:

    with K          the commit actions are done again
    without P       the operations are undone: the transaction was not
                    prepared, so the data dictionary does not have it
    with P only     the transaction is in doubt.  The server asks for the
                    XIDs of such transactions (handlerton::recover) and
                    commits the ones that its transaction coordinator (the
                    binary log, or tc.log) has, and rolls back the others
                    (commit_by_xid, rollback_by_xid).

  warp_atomic_ddl = OFF: the engine does not say that its DDL is atomic and
  takes no part in the transaction.  An operation is logged, done and
  committed by itself, which is what makes it safe when the server stops in
  the middle of it (a DROP is finished, an ALTER in place is undone), but
  the data dictionary is committed by the server on its own.

  The tables in the directory for temporary files (CREATE TEMPORARY TABLE)
  are not logged.
*/

#ifndef WARP_DDL_H
#define WARP_DDL_H

#include <signal.h>
#include <filesystem>
#include <unordered_map>
#include "sql/xa.h"
#include "sql/transaction_info.h"

/* the end of an ALTER TABLE in place, see warp_alter.h */
static bool warp_ddl_alter_finish(const std::string &data_dir, bool commit,
                                  const std::vector<int> &new_position,
                                  uint32_t new_count);

static const char warp_ddl_log_prefix[] = "warp_ddl.";
static const char warp_ddl_log_suffix[] = ".log";

static const char WARP_DDL_CREATE = 'C';
static const char WARP_DDL_DROP = 'D';
static const char WARP_DDL_RENAME = 'R';
static const char WARP_DDL_ALTER = 'A';
static const char WARP_DDL_PREPARE = 'P';
static const char WARP_DDL_COMMIT = 'K';
static const char WARP_DDL_UNDONE = 'U';

struct warp_ddl_op {
  char type = 0;
  /* the directory; the other name of a D (the name of the dropped
     directory) and of an R (the new name) */
  std::string a;
  std::string b;
  /* A: the new positions of the columns and the number of new columns */
  std::vector<int> new_position;
  uint32_t new_count = 0;
};

struct warp_ddl_log {
  std::string name;
  int fd = -1;
  uint64_t id = 0;
  uint32_t dropped = 0;
  std::vector<warp_ddl_op> ops;
  /* the number of operations, from the last one, that are undone */
  size_t undone = 0;
  bool prepared = false;
  bool committed = false;
  /* the XID of the transaction that was prepared */
  std::string xid;
};

/* warp_ddl_pause, for tests */
static void warp_ddl_pause(THD *thd, uint value) {
  if(my_ddl_pause != value || thd == nullptr) return;
  const char *old_info = thd_proc_info(thd, "WARP: DDL is paused");
  for(int waited = 0; my_ddl_pause == value && waited < 600 * 20; ++waited) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  thd_proc_info(thd, old_info);
}

/* ---- the log file ---- */

static uint32_t warp_ddl_checksum(char type, const std::string &payload) {
  uint32_t hash = 2166136261U;
  hash = (hash ^ (unsigned char)type) * 16777619U;
  for(unsigned char c : payload) hash = (hash ^ c) * 16777619U;
  return hash;
}

static void warp_ddl_put(std::string &out, const std::string &value) {
  const uint32_t length = (uint32_t)value.size();
  out.append((const char *)&length, sizeof(length));
  out.append(value);
}

static bool warp_ddl_get(const std::string &in, size_t &pos, std::string &value) {
  uint32_t length = 0;
  if(pos + sizeof(length) > in.size()) return false;
  memcpy(&length, in.data() + pos, sizeof(length));
  pos += sizeof(length);
  if(pos + length > in.size()) return false;
  value.assign(in.data() + pos, length);
  pos += length;
  return true;
}

static void warp_ddl_sync_dir(const std::string &dir) {
  const int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
  if(fd >= 0) {
    fsync(fd);
    ::close(fd);
  }
}

static std::string warp_ddl_parent(const std::string &dir) {
  const size_t slash = dir.rfind('/');
  return slash == std::string::npos ? std::string(".") : dir.substr(0, slash);
}

/* A record: its type, the length of what it has, that, and a checksum.  It
   is on disk when the function returns. */
static bool warp_ddl_append(warp_ddl_log *log, char type, const std::string &payload) {
  bool created = false;
  if(log->fd < 0) {
    if(log->name.empty()) {
      log->id = warp_state->get_next_trx_id();
      log->name = std::string(warp_ddl_log_prefix) + std::to_string(log->id) +
                  warp_ddl_log_suffix;
      created = true;
    }
    log->fd = ::open(log->name.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0660);
    if(log->fd < 0) {
      sql_print_error("WARP: could not open the DDL log %s", log->name.c_str());
      return false;
    }
  }
  std::string record(1, type);
  const uint32_t length = (uint32_t)payload.size();
  record.append((const char *)&length, sizeof(length));
  record.append(payload);
  const uint32_t checksum = warp_ddl_checksum(type, payload);
  record.append((const char *)&checksum, sizeof(checksum));
  if(::write(log->fd, record.data(), record.size()) != (ssize_t)record.size() ||
     fsync(log->fd) != 0) {
    sql_print_error("WARP: could not write the DDL log %s", log->name.c_str());
    return false;
  }
  if(created) warp_ddl_sync_dir(".");
  return true;
}

static std::string warp_ddl_op_payload(const warp_ddl_op &op) {
  std::string payload;
  warp_ddl_put(payload, op.a);
  warp_ddl_put(payload, op.b);
  const uint32_t count = (uint32_t)op.new_position.size();
  payload.append((const char *)&count, sizeof(count));
  for(int to : op.new_position) {
    const int32_t value = to;
    payload.append((const char *)&value, sizeof(value));
  }
  payload.append((const char *)&op.new_count, sizeof(op.new_count));
  return payload;
}

static bool warp_ddl_op_parse(const std::string &payload, warp_ddl_op &op) {
  size_t pos = 0;
  uint32_t count = 0;
  if(!warp_ddl_get(payload, pos, op.a) || !warp_ddl_get(payload, pos, op.b)) return false;
  if(pos + sizeof(count) > payload.size()) return false;
  memcpy(&count, payload.data() + pos, sizeof(count));
  pos += sizeof(count);
  if(count > 65536 || pos + (size_t)count * sizeof(int32_t) + sizeof(uint32_t) > payload.size()) {
    return false;
  }
  for(uint32_t k = 0; k < count; ++k) {
    int32_t value = -1;
    memcpy(&value, payload.data() + pos, sizeof(value));
    pos += sizeof(value);
    op.new_position.push_back(value);
  }
  memcpy(&op.new_count, payload.data() + pos, sizeof(op.new_count));
  return true;
}

/* Reads a log.  A record that was not written whole is the end of the log,
   and is cut off: what is appended later must follow a whole record. */
static bool warp_ddl_read(const std::string &name, warp_ddl_log *log) {
  FILE *file = fopen(name.c_str(), "rb");
  if(file == NULL) return false;
  std::string content;
  char buffer[65536];
  size_t got;
  while((got = fread(buffer, 1, sizeof(buffer), file)) > 0) content.append(buffer, got);
  fclose(file);

  log->name = name;
  log->id = strtoull(name.c_str() + sizeof(warp_ddl_log_prefix) - 1, NULL, 10);
  size_t pos = 0;
  while(pos < content.size()) {
    const size_t start = pos;
    const char type = content[pos++];
    uint32_t length = 0;
    uint32_t checksum = 0;
    bool whole = pos + sizeof(length) <= content.size();
    if(whole) {
      memcpy(&length, content.data() + pos, sizeof(length));
      pos += sizeof(length);
      whole = pos + (size_t)length + sizeof(checksum) <= content.size();
    }
    std::string payload;
    if(whole) {
      payload.assign(content.data() + pos, length);
      pos += length;
      memcpy(&checksum, content.data() + pos, sizeof(checksum));
      pos += sizeof(checksum);
      whole = checksum == warp_ddl_checksum(type, payload);
    }
    warp_ddl_op op;
    op.type = type;
    if(whole && (type == WARP_DDL_CREATE || type == WARP_DDL_DROP ||
                 type == WARP_DDL_RENAME || type == WARP_DDL_ALTER)) {
      whole = warp_ddl_op_parse(payload, op);
    }
    if(!whole) {
      if(truncate(name.c_str(), (off_t)start) != 0) {
        sql_print_error("WARP: could not cut the DDL log %s", name.c_str());
        return false;
      }
      break;
    }
    switch(type) {
      case WARP_DDL_CREATE:
      case WARP_DDL_DROP:
      case WARP_DDL_RENAME:
      case WARP_DDL_ALTER:
        log->ops.push_back(op);
        if(type == WARP_DDL_DROP) ++log->dropped;
        break;
      case WARP_DDL_PREPARE:
        log->prepared = true;
        log->xid = payload;
        break;
      case WARP_DDL_COMMIT:
        log->committed = true;
        break;
      case WARP_DDL_UNDONE:
        ++log->undone;
        break;
      default:
        break;
    }
  }
  if(log->undone > log->ops.size()) log->undone = log->ops.size();
  return true;
}

/* ---- the directories ---- */

static bool warp_ddl_exists(const std::string &path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0;
}

/* a directory has another content now: the files of the FastBit cache, the
   partitions and the locks that are kept by its name are forgotten */
static void warp_ddl_forget(const std::string &dir) {
  ibis::fileManager::instance().flushDir(dir.c_str());
  static const std::string suffix(".data");
  if(dir.size() > suffix.size() &&
     dir.compare(dir.size() - suffix.size(), suffix.size(), suffix) == 0) {
    forget_partitions(dir.substr(0, dir.size() - suffix.size()).c_str());
  }
  warp_forget_table_locks(dir);
}

static bool warp_ddl_rename_dir(const std::string &from, const std::string &to) {
  bool ok;
  {
    /* no purge or scan of a partition is running while the directory moves */
    warp_table_write_lock lock(from.c_str());
    ibis::fileManager::instance().flushDir(from.c_str());
    ibis::fileManager::instance().flushDir(to.c_str());
    ok = ::rename(from.c_str(), to.c_str()) == 0;
    if(!ok) {
      sql_print_error("WARP: could not rename %s to %s (error %d)", from.c_str(),
                      to.c_str(), errno);
    }
  }
  warp_ddl_forget(from);
  warp_ddl_forget(to);
  warp_ddl_sync_dir(warp_ddl_parent(from));
  if(warp_ddl_parent(to) != warp_ddl_parent(from)) warp_ddl_sync_dir(warp_ddl_parent(to));
  return ok;
}

static bool warp_ddl_remove_dir(const std::string &dir) {
  if(!warp_ddl_exists(dir)) return true;
  std::error_code ec;
  {
    warp_table_write_lock lock(dir.c_str());
    ibis::fileManager::instance().flushDir(dir.c_str());
    std::filesystem::remove_all(dir, ec);
  }
  warp_ddl_forget(dir);
  if(ec) {
    sql_print_error("WARP: could not remove %s: %s", dir.c_str(), ec.message().c_str());
    return false;
  }
  return true;
}

/* ---- temporary tables that a server left ----
   The server calls this when it starts, with the names in tmpdir that begin
   with #sql.  A temporary table of WARP is a directory, which the default
   implementation cannot remove: the tables of a server that was killed stayed
   for ever.  The name is #sql<pid>_<thread>_<number>.data, all in hexadecimal
   (build_tmptable_filename()).  Servers can share a tmpdir: the tables of a
   process that is running are kept.  The process id of this server can only be
   the one of an earlier server here (in a container it is often the same). */
static bool warp_rm_tmp_tables(handlerton *, THD *, List<LEX_STRING> *files) {
  List_iterator<LEX_STRING> it(*files);
  size_t removed = 0;
  while(LEX_STRING *file = it++) {
    const std::string path(file->str, file->length);
    const std::string name = path.substr(path.rfind(FN_LIBCHAR) + 1);
    unsigned long pid = 0;
    unsigned int thread = 0, number = 0;
    int end = 0;
    if(sscanf(name.c_str(), tmp_file_prefix "%lx_%x_%x.data%n", &pid, &thread, &number, &end) != 3 ||
       end == 0 || (size_t)end != name.size()) {
      continue;
    }
    struct stat st;
    /* not a symbolic link: what it points to is not ours */
    if(lstat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
    /* the server tries to unlink the names that stay in the list */
    it.remove();
    if((pid_t)pid <= 0) continue;
    if((pid_t)pid != getpid() && (kill((pid_t)pid, 0) == 0 || errno != ESRCH)) continue;
    if(warp_ddl_remove_dir(path)) ++removed;
  }
  if(removed > 0) {
    sql_print_information("WARP: removed %zu temporary tables that an earlier server left in tmpdir", removed);
  }
  return false;
}

/* ---- the operations ----
   With a log, the operation is logged and then done.  Without one (a
   temporary table) it is only done. */

/* the directory will be created by the caller */
static bool warp_ddl_create(warp_ddl_log *log, const std::string &dir) {
  if(log == nullptr) return true;
  warp_ddl_op op;
  op.type = WARP_DDL_CREATE;
  op.a = dir;
  if(!warp_ddl_append(log, op.type, warp_ddl_op_payload(op))) return false;
  log->ops.push_back(op);
  return true;
}

static bool warp_ddl_drop(warp_ddl_log *log, const std::string &dir) {
  if(log == nullptr) return warp_ddl_remove_dir(dir);
  warp_ddl_op op;
  op.type = WARP_DDL_DROP;
  op.a = dir;
  if(log->name.empty()) {
    /* the name of the dropped directory has the number of the log */
    log->id = warp_state->get_next_trx_id();
    log->name = std::string(warp_ddl_log_prefix) + std::to_string(log->id) +
                warp_ddl_log_suffix;
  }
  op.b = dir + "." + std::to_string(log->id) + "." + std::to_string(log->dropped++) +
         ".dropped";
  const bool first = log->fd < 0;
  if(!warp_ddl_append(log, op.type, warp_ddl_op_payload(op))) return false;
  if(first) warp_ddl_sync_dir(".");
  log->ops.push_back(op);
  return warp_ddl_rename_dir(op.a, op.b);
}

static bool warp_ddl_rename(warp_ddl_log *log, const std::string &from,
                            const std::string &to) {
  if(log == nullptr) return warp_ddl_rename_dir(from, to);
  warp_ddl_op op;
  op.type = WARP_DDL_RENAME;
  op.a = from;
  op.b = to;
  if(!warp_ddl_append(log, op.type, warp_ddl_op_payload(op))) return false;
  log->ops.push_back(op);
  return warp_ddl_rename_dir(from, to);
}

/* the caller alters the columns of the table in place after this */
static bool warp_ddl_alter(warp_ddl_log *log, const std::string &dir,
                           const std::vector<int> &new_position, uint32_t new_count) {
  warp_ddl_op op;
  op.type = WARP_DDL_ALTER;
  op.a = dir;
  op.new_position = new_position;
  op.new_count = new_count;
  if(!warp_ddl_append(log, op.type, warp_ddl_op_payload(op))) return false;
  log->ops.push_back(op);
  return true;
}

/* What is left to do for an operation when its transaction commits.  It can
   be done again. */
static bool warp_ddl_commit_op(const warp_ddl_op &op) {
  switch(op.type) {
    case WARP_DDL_DROP:
      return warp_ddl_remove_dir(op.b);
    case WARP_DDL_ALTER:
      return warp_ddl_alter_finish(op.a, true, op.new_position, op.new_count);
    default:
      return true;
  }
}

/* Undoes an operation.  The operations after it are undone already.  The
   operation may not have been done (it is logged first), and it may be
   undone already (the server stopped before that was logged). */
static bool warp_ddl_undo_op(const warp_ddl_op &op) {
  switch(op.type) {
    case WARP_DDL_CREATE:
      return warp_ddl_remove_dir(op.a);
    case WARP_DDL_DROP:
    case WARP_DDL_RENAME:
      if(warp_ddl_exists(op.b) && !warp_ddl_exists(op.a)) {
        return warp_ddl_rename_dir(op.b, op.a);
      }
      return true;
    case WARP_DDL_ALTER:
      return warp_ddl_alter_finish(op.a, false, op.new_position, op.new_count);
    default:
      return true;
  }
}

/* The end of the operations of a log: they are committed or undone, and the
   log is removed.  A log that could not be finished stays, for the next
   start of the server. */
static bool warp_ddl_finish(warp_ddl_log *log, bool commit) {
  bool ok = true;
  if(log->name.empty() && log->ops.empty()) return true;
  if(commit) {
    if(!log->ops.empty() && !log->committed) {
      /* from here on the operations are not undone */
      if(!warp_ddl_append(log, WARP_DDL_COMMIT, std::string())) {
        sql_print_error("WARP: the commit of a DDL statement is not in the DDL log %s",
                        log->name.c_str());
      }
      log->committed = true;
      warp_ddl_pause(current_thd, 4);
    }
    for(const warp_ddl_op &op : log->ops) {
      if(!warp_ddl_commit_op(op)) ok = false;
    }
  } else {
    while(log->undone < log->ops.size()) {
      const warp_ddl_op &op = log->ops[log->ops.size() - log->undone - 1];
      if(!warp_ddl_undo_op(op)) {
        ok = false;
        break;
      }
      ++log->undone;
      if(log->undone < log->ops.size()) {
        warp_ddl_append(log, WARP_DDL_UNDONE, std::string());
      }
    }
  }
  if(log->fd >= 0) {
    ::close(log->fd);
    log->fd = -1;
  }
  if(!ok) {
    sql_print_error("WARP: a DDL statement could not be %s, it is %s when the server "
                    "starts (DDL log %s)", commit ? "finished" : "undone",
                    commit ? "finished" : "undone", log->name.c_str());
    return false;
  }
  if(!log->name.empty() && warp_ddl_exists(log->name)) {
    if(unlink(log->name.c_str()) != 0 && errno != ENOENT) {
      sql_print_error("WARP: could not remove the DDL log %s", log->name.c_str());
    }
    warp_ddl_sync_dir(".");
  }
  log->ops.clear();
  log->name.clear();
  log->undone = 0;
  log->prepared = log->committed = false;
  return true;
}

/* ---- the transaction of a session ---- */

struct warp_ddl_session {
  warp_ddl_log log;
  ulonglong id = 0;
  /* WARP is registered in the transaction of the session, not only in the
     one of the statement: the statement commit is not the commit */
  bool registered_all = false;
};

static std::mutex warp_ddl_mtx;
static std::unordered_map<THD *, warp_ddl_session *> warp_ddl_sessions;

static warp_ddl_session *warp_ddl_find(THD *thd) {
  std::lock_guard<std::mutex> guard(warp_ddl_mtx);
  const auto it = warp_ddl_sessions.find(thd);
  return it == warp_ddl_sessions.end() ? nullptr : it->second;
}

/* The log of the DDL statement of the session.  WARP becomes part of the
   transaction of the statement, as an engine that changes something: the
   server prepares it and commits it, or rolls it back. */
static warp_ddl_log *warp_ddl_session_log(THD *thd) {
  warp_ddl_session *session;
  {
    std::lock_guard<std::mutex> guard(warp_ddl_mtx);
    warp_ddl_session *&slot = warp_ddl_sessions[thd];
    if(slot == nullptr) slot = new warp_ddl_session;
    session = slot;
  }
  trans_register_ha(thd, false, warp_ddl_hton, &session->id);
  Ha_trx_info *info = &thd->get_ha_data(warp_ddl_hton->slot)->ha_info[0];
  if(info->is_started()) info->set_trx_read_write();
  if(thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN)) {
    trans_register_ha(thd, true, warp_ddl_hton, &session->id);
    session->registered_all = true;
    info = &thd->get_ha_data(warp_ddl_hton->slot)->ha_info[1];
    if(info->is_started()) info->set_trx_read_write();
  }
  return &session->log;
}

/* is this the commit (or the rollback) of the transaction, and not the end
   of a statement of it? */
static bool warp_ddl_is_end(const warp_ddl_session *session, bool all) {
  return all || !session->registered_all;
}

static void warp_ddl_end_session(THD *thd, bool commit) {
  warp_ddl_session *session = nullptr;
  {
    std::lock_guard<std::mutex> guard(warp_ddl_mtx);
    const auto it = warp_ddl_sessions.find(thd);
    if(it == warp_ddl_sessions.end()) return;
    session = it->second;
    warp_ddl_sessions.erase(it);
  }
  warp_ddl_finish(&session->log, commit);
  delete session;
}

/* Are the operations on this table logged?  The tables of the schemas are
   named from the data directory (./schema/table); a temporary table is in
   the directory for temporary files. */
static bool warp_ddl_is_logged(const char *path) {
  return path != nullptr && path[0] == '.' && path[1] == '/';
}

/* The log that the operations of a handler call use: the one of the
   transaction of the session, or (warp_atomic_ddl = OFF, no session) one of
   its own, which ends with the call.  None for a temporary table. */
struct warp_ddl_scope {
  warp_ddl_log *log = nullptr;
  std::unique_ptr<warp_ddl_log> own;
  bool ok = true;

  warp_ddl_scope(THD *thd, const char *path) {
    if(!warp_ddl_is_logged(path)) return;
    if(my_atomic_ddl && thd != nullptr) {
      log = warp_ddl_session_log(thd);
    } else {
      own.reset(new warp_ddl_log);
      log = own.get();
    }
  }
  ~warp_ddl_scope() {
    if(own) warp_ddl_finish(own.get(), ok);
  }
};

/* Is this the XID that was written to a log?  Only the part of an XID that
   is used is compared: the rest of the two may differ. */
static bool warp_xid_equal(const std::string &logged, const XID *xid) {
  if(logged.size() != sizeof(XID)) return false;
  XID copy;
  memcpy(static_cast<void *>(&copy), logged.data(), sizeof(XID));
  return copy.eq(xid);
}

/* ---- two-phase commit ---- */

/* The transaction is prepared: its XID is in the log, and on disk.  From
   here on the DDL statement is undone or finished as the transaction
   coordinator of the server says. */
static int warp_ddl_prepare(THD *thd, bool all) {
  warp_ddl_session *session = warp_ddl_find(thd);
  if(session == nullptr || !warp_ddl_is_end(session, all)) return 0;
  if(session->log.ops.empty() || session->log.prepared) return 0;
  warp_ddl_pause(thd, 1);
  const XID *xid = thd->get_transaction()->xid_state()->get_xid();
  const std::string payload((const char *)xid, sizeof(XID));
  if(!warp_ddl_append(&session->log, WARP_DDL_PREPARE, payload)) return HA_ERR_INTERNAL_ERROR;
  session->log.prepared = true;
  session->log.xid = payload;
  warp_ddl_pause(thd, 2);
  return 0;
}

/* the transactions that were prepared and have no commit: the server says
   what becomes of them */
static std::vector<std::unique_ptr<warp_ddl_log>> warp_ddl_in_doubt;

static void warp_ddl_mark_altering(const warp_ddl_log &log, bool altering) {
  std::lock_guard<std::mutex> guard(warp_rewrite_mtx);
  for(const warp_ddl_op &op : log.ops) {
    if(op.type != WARP_DDL_ALTER) continue;
    if(altering) {
      warp_altering_tables.insert(op.a);
    } else {
      warp_altering_tables.erase(op.a);
    }
  }
}

static xa_status_code warp_ddl_end_by_xid(XID *xid, bool commit) {
  std::unique_ptr<warp_ddl_log> log;
  {
    std::lock_guard<std::mutex> guard(warp_ddl_mtx);
    for(auto it = warp_ddl_in_doubt.begin(); it != warp_ddl_in_doubt.end(); ++it) {
      if(warp_xid_equal((*it)->xid, xid)) {
        log = std::move(*it);
        warp_ddl_in_doubt.erase(it);
        break;
      }
    }
  }
  if(!log) return XAER_NOTA;
  const std::string name = log->name;
  const bool ok = warp_ddl_finish(log.get(), commit);
  sql_print_information("WARP: the DDL statement of the log %s that was prepared %s %s",
                        name.c_str(), ok ? "was" : "could not be",
                        commit ? "committed" : "rolled back");
  return ok ? XA_OK : XAER_RMERR;
}

/* ---- recovery ---- */

static bool warp_ddl_is_log_name(const char *name) {
  const size_t length = strlen(name);
  const size_t prefix = sizeof(warp_ddl_log_prefix) - 1;
  const size_t suffix = sizeof(warp_ddl_log_suffix) - 1;
  return length > prefix + suffix && strncmp(name, warp_ddl_log_prefix, prefix) == 0 &&
         strcmp(name + length - suffix, warp_ddl_log_suffix) == 0;
}

/* Called when the server starts: the DDL statements that did not end are
   finished or undone, the ones that are in doubt are kept for the server. */
static void warp_ddl_recover() {
  std::vector<std::string> names;
  DIR *dir = opendir(".");
  if(dir == NULL) {
    sql_print_error("WARP: could not open the data directory to read the DDL logs");
    return;
  }
  struct dirent *ent;
  while((ent = readdir(dir)) != NULL) {
    if(warp_ddl_is_log_name(ent->d_name)) names.push_back(ent->d_name);
  }
  closedir(dir);
  for(const std::string &name : names) {
    std::unique_ptr<warp_ddl_log> log(new warp_ddl_log);
    if(!warp_ddl_read(name, log.get())) {
      sql_print_error("WARP: could not read the DDL log %s", name.c_str());
      continue;
    }
    if(log->prepared && !log->committed && log->undone == 0) {
      sql_print_information("WARP: the DDL statement of the log %s is prepared, the "
                            "server decides whether it is committed", name.c_str());
      /* no purge or merge of a table whose files have two names */
      warp_ddl_mark_altering(*log, true);
      std::lock_guard<std::mutex> guard(warp_ddl_mtx);
      warp_ddl_in_doubt.push_back(std::move(log));
      continue;
    }
    const bool commit = log->committed;
    const bool ok = warp_ddl_finish(log.get(), commit);
    sql_print_information("WARP: the DDL statement of the log %s that did not end %s %s",
                          name.c_str(), ok ? "was" : "could not be",
                          commit ? "completed" : "undone");
  }
}

#endif /* WARP_DDL_H */
