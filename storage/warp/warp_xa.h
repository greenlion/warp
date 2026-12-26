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
  Two-phase commit of the rows of WARP.

  A transaction that changed rows of WARP and is committed together with
  something else (the binary log, a table of InnoDB, the data dictionary: a
  CREATE TABLE ... SELECT) is prepared before it is committed.  When the
  server stops between the two, the transaction coordinator of the server
  (the binary log, or tc.log) says what becomes of it when the server starts:
  it is committed if the coordinator has it, and rolled back if not.  The
  rows of WARP, the binary log and the other engine always agree.

  What a transaction of WARP is on disk:
    - the rows it inserted are in the column files, with its transaction
      id.  They are visible when the bit of the transaction is set in the
      commit bitmap.
    - the rows it deleted are in its transaction log (<id>.txlog), they are
      set in the delete bitmap when it commits.
  So a prepared transaction is: its rows on disk, its transaction log on
  disk if it deleted rows, and a record in the prepare log (warp_xa.log)
  with its transaction id and the XID that the server knows it by.  It is
  committed by setting the bits, and rolled back by doing nothing: its rows
  are never visible and the purge removes them.

  The prepare log starts with the boot id of the system.  Its records:
    P  transaction id, flags, XID    the transaction is prepared
    D  transaction id                it is committed or rolled back
  P is on disk when the prepare returns (the transactions that are prepared
  at the same time share the sync).  D is not synced: a transaction whose D
  is lost is found committed in the commit bitmap, or is rolled back by the
  server.  The log is emptied when no transaction is prepared.

  warp_sync_commit = OFF: the rows of INSERT, UPDATE and LOAD DATA are
  written without waiting for the disk, and the commit of a transaction that
  only inserted is not durable at once.  Its prepare is not synced either:
  it is good after a crash of the server (the system has the writes), and is
  not used after a crash of the system (another boot id), where such a
  transaction is lost, as it is without two phases.

  When the server starts (warp_xa_read, warp_xa_recover): the transactions
  with P and without D, and without their bit in the commit bitmap, are in
  doubt.  They are open transactions (their rows are not purged) until the
  server commits them or rolls them back (handlerton::recover,
  commit_by_xid, rollback_by_xid, together with the DDL statements of
  warp_ddl.h that are in doubt: a CREATE TABLE ... SELECT is both).
*/

#ifndef WARP_XA_H
#define WARP_XA_H

static const char warp_xa_log_name[] = "warp_xa.log";
static const char WARP_XA_PREPARE = 'P';
static const char WARP_XA_DONE = 'D';
/* the transaction of an XA PREPARE statement is prepared in the transaction
   coordinator of the server too (the binary log has the XA PREPARE) */
static const char WARP_XA_IN_TC = 'T';
static const uint8_t WARP_XA_HAS_DELETES = 1;
static const uint8_t WARP_XA_DURABLE = 2;
static const uint8_t WARP_XA_PREPARED_IN_TC = 4;
static const size_t warp_xa_header_size = 36;
static const size_t warp_xa_record_size = 1 + sizeof(uint64_t) + 1 + sizeof(XID) + sizeof(uint32_t);

struct warp_xa_record {
  uint64_t trx_id = 0;
  uint8_t flags = 0;
  std::string xid;
  /* the transaction, if it was prepared by this server process (XA PREPARE
     detaches it from its session): it has its locks and its log.  NULL for
     a transaction that was found when the server started. */
  warp_trx *trx = nullptr;
};

/* the log: appended to under warp_xa_mtx */
static std::mutex warp_xa_mtx;
static int warp_xa_fd = -1;
/* the transactions that are prepared and not ended */
static uint64_t warp_xa_outstanding = 0;
/* bytes appended since the server started, and how many of them are on
   disk: the prepares that wait for the disk share the syncs */
static uint64_t warp_xa_written = 0;
static uint64_t warp_xa_file_size = 0;
static std::mutex warp_xa_sync_mtx;
static std::condition_variable warp_xa_sync_cv;
static uint64_t warp_xa_synced = 0;
static bool warp_xa_syncing = false;

/* the transactions that the log has when the server starts */
static std::map<uint64_t, warp_xa_record> warp_xa_candidates;
static bool warp_xa_same_boot = false;
/* The transactions that are prepared and belong to no session: the ones
   that were found when the server started (in doubt), and the ones of XA
   PREPARE statements, which are committed or rolled back by their XID, by
   any session (XA COMMIT, XA ROLLBACK).  Protected by warp_xa_mtx. */
static std::vector<warp_xa_record> warp_xa_in_doubt;

static std::string warp_xa_boot_id() {
  char id[64] = {0};
  FILE *f = fopen("/proc/sys/kernel/random/boot_id", "r");
  if(f != NULL) {
    if(fgets(id, sizeof(id), f) == NULL) id[0] = 0;
    fclose(f);
  }
  std::string boot_id(id);
  while(!boot_id.empty() && (boot_id.back() == '\n' || boot_id.back() == ' ')) {
    boot_id.pop_back();
  }
  boot_id.resize(warp_xa_header_size, ' ');
  return boot_id;
}

static std::string warp_xa_make_record(char type, uint64_t trx_id, uint8_t flags,
                                       const std::string &xid) {
  std::string record(1, type);
  record.append((const char *)&trx_id, sizeof(trx_id));
  record.append((const char *)&flags, 1);
  std::string padded = xid;
  padded.resize(sizeof(XID), '\0');
  record.append(padded);
  const uint32_t checksum = warp_ddl_checksum(type, record.substr(1));
  record.append((const char *)&checksum, sizeof(checksum));
  return record;
}

/* waits until the log is on disk up to this many bytes */
static void warp_xa_sync_to(uint64_t end) {
  std::unique_lock<std::mutex> lock(warp_xa_sync_mtx);
  while(warp_xa_synced < end) {
    if(!warp_xa_syncing) {
      warp_xa_syncing = true;
      lock.unlock();
      uint64_t target;
      {
        std::lock_guard<std::mutex> guard(warp_xa_mtx);
        target = warp_xa_written;
      }
      if(warp_xa_fd >= 0 && fdatasync(warp_xa_fd) != 0) {
        sql_print_error("WARP: could not sync %s", warp_xa_log_name);
      }
      lock.lock();
      if(target > warp_xa_synced) warp_xa_synced = target;
      warp_xa_syncing = false;
      warp_xa_sync_cv.notify_all();
    } else {
      warp_xa_sync_cv.wait(lock);
    }
  }
}

/* appends a record, returns the number of bytes that the log has then (0
   if it could not be written) */
static uint64_t warp_xa_append(char type, uint64_t trx_id, uint8_t flags,
                               const std::string &xid) {
  const std::string record = warp_xa_make_record(type, trx_id, flags, xid);
  std::lock_guard<std::mutex> guard(warp_xa_mtx);
  if(warp_xa_fd < 0) return 0;
  if(type == WARP_XA_DONE) {
    if(warp_xa_outstanding > 0) --warp_xa_outstanding;
    /* nothing is prepared: the log is emptied, the records are not needed */
    if(warp_xa_outstanding == 0 && warp_xa_in_doubt.empty()) {
      if(warp_xa_file_size > warp_xa_header_size + (1U << 20)) {
        if(ftruncate(warp_xa_fd, warp_xa_header_size) == 0) {
          warp_xa_file_size = warp_xa_header_size;
        }
      }
      if(warp_xa_file_size == warp_xa_header_size) return warp_xa_written;
    }
  } else if(type == WARP_XA_PREPARE) {
    ++warp_xa_outstanding;
  }
  if(::write(warp_xa_fd, record.data(), record.size()) != (ssize_t)record.size()) {
    sql_print_error("WARP: could not write %s", warp_xa_log_name);
    return 0;
  }
  warp_xa_file_size += record.size();
  warp_xa_written += record.size();
  return warp_xa_written;
}

/* The rows of the transaction are prepared.  with_ddl: the transaction has
   a DDL statement of WARP, which is prepared durably. */
static int warp_xa_prepare(warp_trx *trx, THD *thd, bool with_ddl) {
  const XID *xid = thd->get_transaction()->xid_state()->get_xid();
  /* the transaction of XA START ... XA PREPARE: it stays prepared when its
     session goes away, and when the server is restarted */
  const bool external = xid->get_my_xid() == 0;
  const bool relaxed = trx->wrote_relaxed && !trx->has_deletes && !with_ddl && !external;
  if(!relaxed) {
    /* the rows that were written without waiting for the disk */
    if(trx->wrote_relaxed && warp_state->has_pending()) {
      warp_state->sync_round();
    }
    /* the rows that the transaction deleted */
    if(trx->has_deletes && trx->log != NULL) {
      if(fflush(trx->log) != 0 || fsync(fileno(trx->log)) != 0) {
        sql_print_error("WARP: could not sync the transaction log %s",
                        trx->log_filename.c_str());
        return HA_ERR_INTERNAL_ERROR;
      }
      warp_ddl_sync_dir(".");
    }
  }
  const uint8_t flags = (trx->has_deletes ? WARP_XA_HAS_DELETES : 0) |
                        (relaxed ? 0 : WARP_XA_DURABLE);
  const uint64_t end = warp_xa_append(WARP_XA_PREPARE, trx->trx_id, flags,
                                      std::string((const char *)xid, sizeof(XID)));
  if(end == 0) return HA_ERR_INTERNAL_ERROR;
  if(!relaxed) warp_xa_sync_to(end);
  trx->xa_prepared = true;
  trx->xa_durable = !relaxed;
  trx->xa_external = external;
  trx->xa_flags = flags;
  trx->xa_xid.assign((const char *)xid, sizeof(XID));
  return 0;
}

/* the prepared transaction is committed or rolled back */
static void warp_xa_done(uint64_t trx_id) {
  warp_xa_append(WARP_XA_DONE, trx_id, 0, std::string());
}

/* ---- the hooks of the handlerton ---- */

static int warp_prepare(handlerton *hton, THD *thd, bool all) {
  const int rc = warp_ddl_prepare(thd, all);
  if(rc != 0) return rc;
  warp_trx *trx = warp_get_trx(hton, thd);
  if(trx == NULL || !trx->dirty || trx->xa_prepared) return 0;
  if(!all && !trx->autocommit) return 0;
  /* the rows of the statement that are still buffered (see warp_commit_rows) */
  const int flush_rc = warp_flush_statement(thd);
  if(flush_rc != 0) return flush_rc;
  const warp_ddl_session *ddl = warp_ddl_find(thd);
  const int prepared = warp_xa_prepare(trx, thd, ddl != nullptr && !ddl->log.ops.empty());
  if(prepared == 0) warp_ddl_pause(thd, 5);
  return prepared;
}

/* ---- XA PREPARE: the prepared transaction leaves its session ---- */

/* The transaction is prepared by XA PREPARE and is not the transaction of
   its session any more: it is committed or rolled back by its XID. */
static void warp_xa_detach(warp_trx *trx) {
  if(trx->log != NULL) fflush(trx->log);
  warp_xa_record rec;
  rec.trx_id = trx->trx_id;
  rec.flags = trx->xa_flags;
  rec.xid = trx->xa_xid;
  rec.trx = trx;
  std::lock_guard<std::mutex> guard(warp_xa_mtx);
  warp_xa_in_doubt.push_back(rec);
}

/* The server takes the transaction of the engine out of the session (XA
   PREPARE with xa_detach_on_prepare, which is the default), or the applier
   of a replica swaps it. */
static void warp_replace_native_transaction_in_thd(THD *thd, void *new_trx, void **ptr_trx) {
  Ha_data *ha_data = thd->get_ha_data(warp_ddl_hton->slot);
  warp_trx *old = (warp_trx *)ha_data->ha_ptr;
  if(ptr_trx != nullptr) {
    *ptr_trx = old;
    ha_data->ha_ptr = new_trx;
  } else if(old == NULL) {
    ha_data->ha_ptr = new_trx;
  } else if(old->xa_prepared && old->xa_external) {
    warp_xa_detach(old);
    ha_data->ha_ptr = new_trx;
  } else if(!old->dirty) {
    /* A transaction that only read is not prepared, it ends here.  It is
       registered as one of several statements: the statements after XA PREPARE
       would become a part of it and never be committed. */
    ha_data->ha_ptr = new_trx;
    warp_state->free_locks(old);
    delete old;
    warp_state->cleanup_history_locks();
  }
  /* another transaction that is not prepared stays the one of the session */
}

/* a session that ends with a prepared XA transaction (xa_detach_on_prepare
   = OFF): the transaction stays prepared */
static int warp_close_connection(handlerton *hton, THD *thd) {
  warp_trx *trx = (warp_trx *)thd->get_ha_data(hton->slot)->ha_ptr;
  if(trx != NULL && trx->xa_prepared && trx->xa_external) {
    warp_xa_detach(trx);
    thd->get_ha_data(hton->slot)->ha_ptr = NULL;
  }
  return 0;
}

/* The binary log has the XA PREPARE of the transaction: after a crash the
   transaction stays prepared, until XA COMMIT or XA ROLLBACK. */
static int warp_xa_mark_in_tc(uint64_t trx_id, const std::string &xid) {
  const uint64_t end = warp_xa_append(WARP_XA_IN_TC, trx_id, 0, xid);
  if(end == 0) return HA_ERR_INTERNAL_ERROR;
  warp_xa_sync_to(end);
  return 0;
}

static int warp_set_prepared_in_tc(handlerton *hton, THD *thd) {
  warp_trx *trx = warp_get_trx(hton, thd);
  if(trx == NULL || !trx->xa_prepared || !trx->xa_external ||
     (trx->xa_flags & WARP_XA_PREPARED_IN_TC) != 0) {
    return 0;
  }
  const int rc = warp_xa_mark_in_tc(trx->trx_id, trx->xa_xid);
  if(rc == 0) trx->xa_flags |= WARP_XA_PREPARED_IN_TC;
  return rc;
}

static xa_status_code warp_set_prepared_in_tc_by_xid(handlerton *, XID *xid) {
  uint64_t trx_id = 0;
  std::string key;
  {
    std::lock_guard<std::mutex> guard(warp_xa_mtx);
    for(warp_xa_record &rec : warp_xa_in_doubt) {
      if(!warp_xid_equal(rec.xid, xid)) continue;
      if((rec.flags & WARP_XA_PREPARED_IN_TC) != 0) return XA_OK;
      rec.flags |= WARP_XA_PREPARED_IN_TC;
      if(rec.trx != nullptr) rec.trx->xa_flags |= WARP_XA_PREPARED_IN_TC;
      trx_id = rec.trx_id;
      key = rec.xid;
      break;
    }
  }
  if(trx_id == 0) return XAER_NOTA;
  return warp_xa_mark_in_tc(trx_id, key) == 0 ? XA_OK : XAER_RMERR;
}

/* the XA transactions that are prepared, and whether the transaction
   coordinator had them, for the recovery of the server */
static int warp_recover_prepared_in_tc(handlerton *, Xa_state_list &xa_list) {
  std::lock_guard<std::mutex> guard(warp_xa_mtx);
  for(const warp_xa_record &rec : warp_xa_in_doubt) {
    XID xid;
    memcpy(static_cast<void *>(&xid), rec.xid.data(), sizeof(XID));
    if(xid.get_my_xid() != 0) continue;
    xa_list.add(xid, (rec.flags & WARP_XA_PREPARED_IN_TC) != 0
                         ? enum_ha_recover_xa_state::PREPARED_IN_TC
                         : enum_ha_recover_xa_state::PREPARED_IN_SE);
  }
  return 0;
}

/* ---- recovery ---- */

/* Called when the server starts, before the transaction logs are removed:
   reads the prepare log.  The transactions with P and without D may be in
   doubt, their transaction logs are kept. */
static void warp_xa_read() {
  warp_xa_candidates.clear();
  FILE *file = fopen(warp_xa_log_name, "rb");
  if(file == NULL) return;
  char header[warp_xa_header_size];
  if(fread(header, sizeof(header), 1, file) != 1) {
    fclose(file);
    return;
  }
  warp_xa_same_boot = warp_xa_boot_id().compare(0, warp_xa_header_size, header,
                                                warp_xa_header_size) == 0;
  std::string record(warp_xa_record_size, '\0');
  while(fread(&record[0], warp_xa_record_size, 1, file) == 1) {
    const char type = record[0];
    uint32_t checksum = 0;
    memcpy(&checksum, record.data() + warp_xa_record_size - sizeof(checksum), sizeof(checksum));
    if(checksum != warp_ddl_checksum(type, record.substr(1, warp_xa_record_size - 1 -
                                                              sizeof(checksum)))) {
      /* a record that was not written whole: the end of the log */
      break;
    }
    warp_xa_record rec;
    memcpy(&rec.trx_id, record.data() + 1, sizeof(rec.trx_id));
    rec.flags = (uint8_t)record[1 + sizeof(rec.trx_id)];
    rec.xid.assign(record.data() + 2 + sizeof(rec.trx_id), sizeof(XID));
    if(type == WARP_XA_PREPARE) {
      warp_xa_candidates[rec.trx_id] = rec;
    } else if(type == WARP_XA_DONE) {
      warp_xa_candidates.erase(rec.trx_id);
    } else if(type == WARP_XA_IN_TC) {
      const auto it = warp_xa_candidates.find(rec.trx_id);
      if(it != warp_xa_candidates.end()) it->second.flags |= WARP_XA_PREPARED_IN_TC;
    }
  }
  fclose(file);
}

/* is this the transaction log of a transaction that may be in doubt? */
static bool warp_xa_keeps_log(const char *log_name) {
  const uint64_t trx_id = strtoull(log_name, NULL, 10);
  return warp_xa_candidates.count(trx_id) != 0;
}

static std::string warp_xa_trx_log(uint64_t trx_id) {
  return std::to_string(trx_id) + ".txlog";
}

/* The rows that a recovered prepared transaction deleted (an UPDATE deletes
   the old version of the row), by transaction, protected by warp_xa_mtx:
   their history locks are removed if it is rolled back. */
static std::map<uint64_t, std::vector<uint64_t>> warp_xa_recovered_deletes;

/* The prepared transactions that were found when the server started and
   are still in doubt. */
static std::unordered_set<uint64_t> warp_xa_recovered_in_doubt() {
  std::unordered_set<uint64_t> ids;
  std::lock_guard<std::mutex> guard(warp_xa_mtx);
  for(const warp_xa_record &rec : warp_xa_in_doubt) {
    if(rec.trx == nullptr) ids.insert(rec.trx_id);
  }
  return ids;
}

/* The locks of the unique keys of the rows that a recovered prepared
   transaction inserted (transaction id, lock id).  They are a hash of the
   table and the key values, so they are made when the keys of the table are
   first read (ha_warp::build_unique_cache), not when the server starts.  A
   transaction that was resolved in the meantime gets none: its locks are
   freed when it is resolved, under warp_xa_mtx, after it is taken off the
   list. */
static void warp_xa_restore_key_locks(const std::vector<std::pair<uint64_t, uint64_t>> &locks) {
  if(locks.empty()) return;
  std::lock_guard<std::mutex> guard(warp_xa_mtx);
  for(const auto &lock : locks) {
    bool in_doubt = false;
    for(const warp_xa_record &rec : warp_xa_in_doubt) {
      if(rec.trx == nullptr && rec.trx_id == lock.first) {
        in_doubt = true;
        break;
      }
    }
    if(in_doubt) warp_state->restore_row_lock(lock.second, lock.first);
  }
}

/* The locks of a prepared transaction live in memory and are gone after a
   restart.  The rows it deleted or updated are locked again, exclusively,
   and get their history locks back, before any session can write: until
   the transaction is resolved no other transaction may change them, and
   the transactions that do not see it keep seeing the rows. */
static bool warp_xa_restore_locks(warp_global_data *state, const warp_xa_record &rec) {
  if((rec.flags & WARP_XA_HAS_DELETES) == 0) return true;
  const std::string log_name = warp_xa_trx_log(rec.trx_id);
  FILE *log = fopen(log_name.c_str(), "rb");
  if(log == NULL) {
    sql_print_error("WARP: the transaction log %s of a prepared transaction is "
                    "missing, its rows are not locked", log_name.c_str());
    return false;
  }
  bool ok = true;
  std::vector<uint64_t> &deleted = warp_xa_recovered_deletes[rec.trx_id];
  char marker;
  uint64_t rowid = 0;
  while(fread(&marker, sizeof(marker), 1, log) == 1) {
    if(marker != insert_marker && marker != delete_marker) continue;
    if(fread(&rowid, sizeof(rowid), 1, log) != 1) {
      ok = false;
      break;
    }
    if(marker != delete_marker) continue;
    state->restore_row_lock(rowid, rec.trx_id);
    state->add_history_lock(rowid, rec.trx_id);
    deleted.push_back(rowid);
  }
  fclose(log);
  if(!ok) {
    sql_print_error("WARP: the transaction log %s of a prepared transaction is "
                    "truncated, the rows after its end are not locked", log_name.c_str());
  }
  return ok;
}

/* Called when the server starts, when the bitmaps are open: the
   transactions that are in doubt, and a new prepare log that has them. */
static void warp_xa_recover(warp_global_data *state) {
  std::lock_guard<std::mutex> guard(warp_xa_mtx);
  warp_xa_in_doubt.clear();
  for(const auto &candidate : warp_xa_candidates) {
    const warp_xa_record &rec = candidate.second;
    const bool committed = state->commit_bitmap->is_set(rec.trx_id);
    /* a prepare that was not synced is not used after a crash of the system */
    const bool usable = (rec.flags & WARP_XA_DURABLE) != 0 || warp_xa_same_boot;
    if(committed || !usable) {
      unlink(warp_xa_trx_log(rec.trx_id).c_str());
      continue;
    }
    warp_xa_in_doubt.push_back(rec);
    /* its rows are the rows of an open transaction: not visible, and not
       removed by the purge */
    state->register_open_trx(rec.trx_id);
    warp_xa_restore_locks(state, rec);
    sql_print_information("WARP: the transaction %llu is prepared, the server decides "
                          "whether it is committed", (unsigned long long)rec.trx_id);
  }
  warp_xa_candidates.clear();

  const std::string tmp_name = std::string(warp_xa_log_name) + ".new";
  const int fd = ::open(tmp_name.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0660);
  std::string content = warp_xa_boot_id();
  for(const warp_xa_record &rec : warp_xa_in_doubt) {
    /* they were good when they were read: they are as good as synced now */
    content += warp_xa_make_record(WARP_XA_PREPARE, rec.trx_id, rec.flags | WARP_XA_DURABLE,
                                   rec.xid);
  }
  if(fd < 0 || ::write(fd, content.data(), content.size()) != (ssize_t)content.size() ||
     fsync(fd) != 0 || rename(tmp_name.c_str(), warp_xa_log_name) != 0) {
    sql_print_error("WARP: could not write %s", warp_xa_log_name);
  }
  if(fd >= 0) ::close(fd);
  warp_ddl_sync_dir(".");
  warp_xa_fd = ::open(warp_xa_log_name, O_WRONLY | O_APPEND | O_CLOEXEC);
  if(warp_xa_fd < 0) {
    sql_print_error("WARP: could not open %s", warp_xa_log_name);
  }
  warp_xa_file_size = content.size();
  /* each of them ends with a D */
  warp_xa_outstanding = warp_xa_in_doubt.size();
}

/* The transaction that is in doubt is committed: the rows it deleted are
   set in the delete bitmap, and its bit in the commit bitmap.  Or it is
   rolled back: its rows stay invisible.  Returns 0 if the XID is not the
   XID of a transaction that is in doubt, 1 when it is done, -1 if it
   failed, -2 if it was to be committed and was rolled back instead (its
   transaction log is damaged): it is over. */
static int warp_xa_end_by_xid(XID *xid, bool commit) {
  warp_xa_record rec;
  {
    std::lock_guard<std::mutex> guard(warp_xa_mtx);
    auto it = warp_xa_in_doubt.begin();
    for(; it != warp_xa_in_doubt.end(); ++it) {
      if(warp_xid_equal(it->xid, xid)) break;
    }
    if(it == warp_xa_in_doubt.end()) return 0;
    rec = *it;
    warp_xa_in_doubt.erase(it);
  }
  if(rec.trx != nullptr) {
    /* The transaction of an XA PREPARE of this server process: it ends as
       the transaction of a session does (warp_commit, warp_rollback). */
    warp_trx *trx = rec.trx;
    if(commit) {
      trx->commit();
    } else {
      trx->rollback(true);
    }
    warp_state->free_locks(trx);
    delete trx;
    warp_state->cleanup_history_locks();
    return 1;
  }
  const std::string log_name = warp_xa_trx_log(rec.trx_id);
  /* The rows that the transaction deleted are read whole before anything
     is changed.  A log that is missing or cut short does not say which rows
     the transaction deleted: committing it would keep some of them (both
     versions of an updated row, for example).  Nothing of it is applied: it
     ends as if rolled back, and XA COMMIT fails (XAER_RMERR, "check your
     data for consistency").  It cannot stay prepared: the server has
     written the XA COMMIT to the binary log already and commits the other
     engines, and a second XA COMMIT or an XA ROLLBACK after it would make a
     binary log that crash recovery rejects. */
  bool discarded = false;
  std::vector<uint64_t> to_delete;
  if(commit && (rec.flags & WARP_XA_HAS_DELETES) != 0) {
    bool readable = true;
    FILE *log = fopen(log_name.c_str(), "rb");
    if(log == NULL) {
      sql_print_error("WARP: the transaction log %s of a prepared transaction is "
                      "missing", log_name.c_str());
      readable = false;
    } else {
      char marker;
      uint64_t rowid = 0;
      while(fread(&marker, sizeof(marker), 1, log) == 1) {
        if(marker != insert_marker && marker != delete_marker) continue;
        if(fread(&rowid, sizeof(rowid), 1, log) != 1) {
          sql_print_error("WARP: the transaction log %s of a prepared transaction "
                          "is truncated", log_name.c_str());
          readable = false;
          break;
        }
        if(marker == delete_marker) to_delete.push_back(rowid);
      }
      if(readable && ferror(log)) {
        sql_print_error("WARP: the transaction log %s of a prepared transaction "
                        "cannot be read", log_name.c_str());
        readable = false;
      }
      fclose(log);
    }
    if(!readable) {
      sql_print_error("WARP: the prepared transaction %llu cannot be committed: "
                      "the rows it deleted are not known.  None of its changes "
                      "are applied, as if it was rolled back",
                      (unsigned long long)rec.trx_id);
      discarded = true;
      commit = false;
    }
  }
  bool ok = true;
  commit_mtx.lock();
  if(commit) {
    if(!to_delete.empty()) {
      for(const uint64_t rowid : to_delete) warp_state->delete_bitmap->set_bit(rowid);
      if(warp_state->delete_bitmap->commit() != 0) ok = false;
    }
    if(ok && (warp_state->commit_bitmap->set_bit_direct(rec.trx_id, false) != 0 ||
              warp_state->commit_bitmap->sync_direct() != 0)) {
      ok = false;
    }
  }
  warp_state->open_trx.erase(rec.trx_id);
  commit_mtx.unlock();
  /* the locks that warp_xa_restore_locks made: a commit leaves the history
     locks to cleanup_history_locks, a rollback removes them (the rows were
     not deleted) */
  std::vector<uint64_t> deleted;
  {
    std::lock_guard<std::mutex> guard(warp_xa_mtx);
    auto it = warp_xa_recovered_deletes.find(rec.trx_id);
    if(it != warp_xa_recovered_deletes.end()) {
      deleted = std::move(it->second);
      warp_xa_recovered_deletes.erase(it);
    }
  }
  if(!commit) {
    for(const uint64_t rowid : deleted) warp_state->remove_history_lock(rowid, rec.trx_id);
  }
  warp_state->free_locks_of(rec.trx_id);
  warp_state->cleanup_history_locks();
  if(ok) {
    unlink(log_name.c_str());
    warp_xa_done(rec.trx_id);
  }
  sql_print_information("WARP: the transaction %llu that was prepared %s %s",
                        (unsigned long long)rec.trx_id, ok ? "was" : "could not be",
                        commit ? "committed" : "rolled back");
  if(!ok) return -1;
  return discarded ? -2 : 1;
}

/* the XIDs of the transactions and of the DDL statements that are in doubt:
   a transaction that has both is one XID */
static int warp_recover(handlerton *, XA_recover_txn *list, uint len, MEM_ROOT *mem_root) {
  std::vector<std::string> xids;
  {
    std::lock_guard<std::mutex> guard(warp_ddl_mtx);
    for(const auto &log : warp_ddl_in_doubt) {
      if(log->xid.size() == sizeof(XID)) xids.push_back(log->xid);
    }
  }
  {
    std::lock_guard<std::mutex> guard(warp_xa_mtx);
    for(const warp_xa_record &rec : warp_xa_in_doubt) {
      bool known = false;
      for(const std::string &other : xids) {
        if(warp_xid_equal(other, (const XID *)rec.xid.data())) known = true;
      }
      if(!known) xids.push_back(rec.xid);
    }
  }
  /* The server commits or rolls back what it is given, and asks again when
     the list was full: the ones that are left are given then. */
  uint count = 0;
  for(; count < xids.size() && count < len; ++count) {
    memcpy(static_cast<void *>(&list[count].id), xids[count].data(), sizeof(XID));
    /* the tables of the transaction, which the server locks for an XA
       transaction that stays prepared: WARP does not keep them, a DDL
       statement on its tables is not blocked */
    list[count].mod_tables =
        mem_root != nullptr ? new (mem_root) List<st_handler_tablename> : nullptr;
  }
  return (int)count;
}

/* the rows first: the DDL statement removes directories.  XAER_RMERR says
   that the transaction was rolled back and is over: the server forgets it
   (trx_coordinator::commit_detached_by_xid).  One that could not be ended is
   still prepared on disk: XAER_RMFAIL. */
static xa_status_code warp_end_by_xid(XID *xid, bool commit) {
  const int rows = warp_xa_end_by_xid(xid, commit);
  const xa_status_code ddl = warp_ddl_end_by_xid(xid, commit);
  if(rows == -1 || ddl == XAER_RMERR) return XAER_RMFAIL;
  if(rows == -2) return XAER_RMERR;
  if(rows == 0 && ddl == XAER_NOTA) return XAER_NOTA;
  return XA_OK;
}

static xa_status_code warp_commit_by_xid(handlerton *, XID *xid) {
  return warp_end_by_xid(xid, true);
}

static xa_status_code warp_rollback_by_xid(handlerton *, XID *xid) {
  return warp_end_by_xid(xid, false);
}

#endif /* WARP_XA_H */
