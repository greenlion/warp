/* ---------------------------------------------------------------------
   FOREIGN KEY

   Included by ha_warp.cc.

   The server checks the foreign keys (sql/sql_foreign_key_constraint.cc,
   HTON_SUPPORTS_SQL_FK): it looks for the parent row before a row is
   written, and for the child rows before a parent row is deleted or its key
   is changed, with index lookups through a handler that it opens for the
   check (TABLE::open_for_fk_name).  What the engine has to do is to answer
   these lookups with the latest state of the table, not with the snapshot
   of the transaction, and to keep the answer true until the transaction
   ends:

   - The parent is looked for in the cache of the values of its PRIMARY KEY
     or UNIQUE index (see check_unique_keys), nothing is read from disk.  The
     key is locked in share mode first.  A transaction that inserts, deletes
     or updates the parent holds the same lock exclusively until it ends.

   - The server looks for the children of a row before it deletes the row,
     so the row and its key are not locked yet.  Both lookups lock the value
     of the foreign key (fk_lock): the one for the parent of a new child in
     share mode, the one for the children exclusively.  Once a transaction
     looks for the children no other one can add a child, and the ones that
     did have ended.

   - The children are found by a scan with the condition of the key (an
     index of WARP is a declaration).  A child can have a new version that
     the scan does not see: the transaction that made it had not committed
     when the scan was at the new version, and has when the scan is at the
     old one.  The scan is then made again, see fk_scan_next.
   --------------------------------------------------------------------- */

/* The keys of a statement that are remembered as found.  A key is the string
   of the server for the index, 5 to 20 bytes usually. */
static constexpr size_t WARP_FK_FOUND_KEYS = 1000000;

/* The columns of a foreign key have the types of the columns that they
   reference: the same integer type and sign, the same precision and scale of
   a DECIMAL, the same character set and collation.  The length of strings
   can be different. */
static bool warp_check_fk_column_compat(const Ha_fk_column_type *child,
                                        const Ha_fk_column_type *parent,
                                        bool check_charsets) {
  const auto is_string = [](dd::enum_column_types type) {
    return type == dd::enum_column_types::STRING ||
           type == dd::enum_column_types::VARCHAR ||
           type == dd::enum_column_types::VAR_STRING;
  };
  if(is_string(child->type) && is_string(parent->type)) {
    return !check_charsets || child->field_charset == parent->field_charset;
  }
  if(child->type != parent->type || child->is_unsigned != parent->is_unsigned) {
    return false;
  }
  switch(child->type) {
    case dd::enum_column_types::NEWDECIMAL:
    case dd::enum_column_types::TIME2:
    case dd::enum_column_types::DATETIME2:
    case dd::enum_column_types::TIMESTAMP2:
      return child->char_length == parent->char_length &&
             child->numeric_scale == parent->numeric_scale;
    default:
      return true;
  }
}

/* the handler was opened to check a foreign key */
bool ha_warp::fk_check_handler() const {
  return table->open_for_fk_name != nullptr;
}

/* The lookup is for the children of a row, not for the parent of one: the
   table has the foreign key and the index is the one of its columns (a table
   that references itself is both) */
bool ha_warp::fk_looks_for_children() const {
  const TABLE_SHARE *s = table->s;
  const KEY *key_info = &table->key_info[active_index];
  for(uint i = 0; i < s->foreign_keys; ++i) {
    const TABLE_SHARE_FOREIGN_KEY_INFO &fk = s->foreign_key[i];
    if(my_strcasecmp(system_charset_info, fk.fk_name.str, table->open_for_fk_name) != 0 ||
       fk.columns > key_info->user_defined_key_parts) {
      continue;
    }
    bool same = true;
    for(uint p = 0; same && p < fk.columns; ++p) {
      same = my_strcasecmp(system_charset_info, key_info->key_part[p].field->field_name,
                           fk.referencing_column_names[p].str) == 0;
    }
    if(same) return true;
  }
  return false;
}

/* Locks the value of the foreign key that record has in the columns of the
   index.  The number of the lock is made from the name of the foreign key and
   the value, it is the same for the columns of the child and of the parent:
   they have the same types, only the length of strings can be different.  Two
   foreign keys can have the same name in two databases: the parent table is
   part of the number. */
int ha_warp::fk_lock(const uchar *record, key_part_map keypart_map, int lock_type) {
  auto trx = warp_get_trx(warp_hton, table->in_use);
  if(trx == NULL) return HA_ERR_INTERNAL_ERROR;
  uint64_t h = 1469598103934665603ULL;
  const auto mix = [&h](const uchar *p, size_t n) {
    for(size_t i = 0; i < n; ++i) {
      h = (h ^ p[i]) * 1099511628211ULL;
    }
  };
  for(const char *c = table->open_for_fk_name; *c != 0; ++c) {
    const uchar lower = my_tolower(system_charset_info, *c);
    mix(&lower, 1);
  }
  const uchar separator = 0;
  const char *parent_db = table->s->db.str;
  const char *parent_name = table->s->table_name.str;
  if(fk_looks_for_children()) {
    for(uint i = 0; i < table->s->foreign_keys; ++i) {
      const TABLE_SHARE_FOREIGN_KEY_INFO &fk = table->s->foreign_key[i];
      if(my_strcasecmp(system_charset_info, fk.fk_name.str, table->open_for_fk_name) == 0) {
        parent_db = fk.referenced_table_db.str;
        parent_name = fk.referenced_table_name.str;
      }
    }
  }
  for(const char *name : {parent_db, parent_name}) {
    mix(&separator, 1);
    for(const char *c = name; *c != 0; ++c) {
      /* the names have the letter case of the statements with some settings of
         lower_case_table_names */
      const uchar lower = my_tolower(system_charset_info, *c);
      mix(&lower, 1);
    }
  }
  const KEY *key_info = &table->key_info[active_index];
  const ptrdiff_t diff = record - table->record[0];
  std::vector<uchar> image;
  String buffer_str;
  for(uint p = 0; p < key_info->user_defined_key_parts && (keypart_map & (1UL << p)); ++p) {
    mix(&separator, 1);
    Field *f = key_info->key_part[p].field;
    f->move_field_offset(diff);
    if(f->real_type() == MYSQL_TYPE_STRING || f->real_type() == MYSQL_TYPE_VARCHAR) {
      /* equal strings of the collation have the same hash */
      const String *value = f->val_str(&buffer_str);
      uint64 nr1 = 1, nr2 = 4;
      f->charset()->coll->hash_sort(f->charset(), pointer_cast<const uchar *>(value->ptr()),
                                    value->length(), &nr1, &nr2);
      mix(pointer_cast<const uchar *>(&nr1), sizeof(nr1));
    } else {
      image.assign(f->pack_length(), 0);
      const size_t length = f->make_sort_key(image.data(), image.size());
      mix(image.data(), length);
    }
    f->move_field_offset(-diff);
  }
  const int lock_taken = warp_state->create_lock((1ULL << 63) | h, trx, lock_type);
  return lock_taken == lock_type ? 0 : warp_key_lock_error(lock_taken);
}

/* The lookup of the server for the check of a foreign key */
int ha_warp::fk_lookup(uchar *buf, const uchar *key, key_part_map keypart_map) {
  const KEY *key_info = &table->key_info[active_index];
  /* NULL does not reference a row, and nothing references NULL */
  uint offset = 0;
  for(uint p = 0; p < key_info->user_defined_key_parts && (keypart_map & (1UL << p)); ++p) {
    if(key_info->key_part[p].null_bit && key[offset]) {
      return HA_ERR_KEY_NOT_FOUND;
    }
    offset += key_info->key_part[p].store_length;
  }
  if(fk_lookup_is_unique(keypart_map)) {
    return fk_unique_lookup(buf, key, keypart_map);
  }
  key_restore(buf, key, key_info, offset);
  const int rc = fk_lock(buf, keypart_map, fk_looks_for_children() ? LOCK_EX : LOCK_SH);
  if(rc != 0) {
    return rc;
  }
  key_range start = {key, 0, keypart_map, HA_READ_KEY_EXACT};
  std::string condition;
  if(!make_key_condition(&start, NULL, false, condition)) {
    return HA_ERR_WRONG_COMMAND;
  }
  return fk_scan_first(buf, condition);
}

/* True for a lookup that only asks if a key of a UNIQUE index exists: the
   parent of a row, or the child if it has a UNIQUE index on its foreign key
   and is not changed by a CASCADE or SET NULL. */
bool ha_warp::fk_lookup_is_unique(key_part_map keypart_map) const {
  const KEY *key_info = &table->key_info[active_index];
  return get_lock_type() != F_WRLCK && (key_info->flags & HA_NOSAME) &&
         calculate_key_len(table, active_index, keypart_map) == key_info->key_length;
}

/* Does a row with the key exist now?  buf has the key when it does, the other
   columns of the row are not read. */
int ha_warp::fk_unique_lookup(uchar *buf, const uchar *key, key_part_map keypart_map) {
  THD *thd = table->in_use;
  auto trx = warp_get_trx(warp_hton, thd);
  if(trx == NULL) return HA_ERR_INTERNAL_ERROR;
  const uint key_nr = active_index;
  const KEY *key_info = &table->key_info[key_nr];

  /* The rows of a load have the same parents again and again.  A key that was
     found is locked, only this transaction can have deleted the row since. */
  if(fk_found_trx != trx->trx_id || fk_found_query != (uint64_t)thd->query_id ||
     fk_found_deletes != trx->deletes_written || fk_found_index != key_nr ||
     fk_found.size() >= WARP_FK_FOUND_KEYS) {
    fk_found.clear();
    fk_found_trx = trx->trx_id;
    fk_found_query = (uint64_t)thd->query_id;
    fk_found_deletes = trx->deletes_written;
    fk_found_index = key_nr;
  }
  /* a VARCHAR is followed by unused bytes: they are zero, or the key is only
     looked for once more */
  std::string key_string(pointer_cast<const char *>(key), key_info->key_length);
  key_restore(buf, key, key_info, key_info->key_length);
  if(fk_found.count(key_string) != 0) {
    return 0;
  }

  const int fk_rc = fk_lock(buf, keypart_map, fk_looks_for_children() ? LOCK_EX : LOCK_SH);
  if(fk_rc != 0) {
    return fk_rc;
  }
  std::string image;
  if(!unique_key_image(key_nr, buf, &image)) {
    return HA_ERR_KEY_NOT_FOUND;   // NULL
  }
  /* the cache is built before the key is locked, see check_unique_keys */
  {
    std::lock_guard<std::mutex> build_guard(share->unique_mtx);
    if(!share->unique_cache_built && !build_unique_cache()) {
      return HA_ERR_INTERNAL_ERROR;
    }
  }
  /* create_lock returns the type that was asked for also if the transaction
     has a stronger lock */
  const int lock_taken =
      warp_state->create_lock(unique_key_lock(key_nr, buf), trx, LOCK_SH);
  if(lock_taken != LOCK_SH) {
    return warp_key_lock_error(lock_taken);
  }
  std::lock_guard<std::mutex> guard(share->unique_mtx);
  if(!share->unique_cache_built && !build_unique_cache()) {
    return HA_ERR_INTERNAL_ERROR;
  }
  const warp_unique_cache &cache = share->unique_caches[unique_key_columns(key_nr)];
  bool found = false;
  const warp_unique_entry probe{image, 0, 0};
  auto range = std::equal_range(cache.sorted.begin(), cache.sorted.end(), probe);
  for(auto it = range.first; !found && it != range.second; ++it) {
    found = unique_row_exists(it->rowid, it->trx_id);
  }
  auto recent = cache.recent.equal_range(image);
  for(auto it = recent.first; !found && it != recent.second; ++it) {
    found = unique_row_exists(it->second.first, it->second.second);
  }
  if(!found) {
    return HA_ERR_KEY_NOT_FOUND;
  }
  fk_found.insert(std::move(key_string));
  return 0;
}

/* The rows that this statement wrote to the table through other handlers are
   in their buffers, the scan must find them (the statement inserts a child
   and its trigger deletes the parent, for example). */
int ha_warp::fk_flush_other_handlers() {
  for(TABLE *t = table->in_use->open_tables; t != nullptr; t = t->next) {
    if(t != table && t->s == table->s && t->file != nullptr) {
      const int rc = down_cast<ha_warp *>(t->file)->flush_statement_rows();
      if(rc != 0) return rc;
    }
  }
  return 0;
}

/* The first row that has the key */
int ha_warp::fk_scan_first(uchar *buf, const std::string &condition) {
  /* the columns of the key; a row that is changed is read as a whole (the
     server asks for all the columns only after the first row was read) */
  if(get_lock_type() == F_WRLCK) {
    table->use_all_columns();
  } else {
    const KEY *key_info = &table->key_info[active_index];
    for(uint p = 0; p < key_info->user_defined_key_parts; ++p) {
      const uint f = key_info->key_part[p].field->field_index();
      if(!bitmap_is_set(table->read_set, f)) {
        bitmap_set_bit(table->read_set, f);
      }
    }
  }
  fk_condition = condition;
  const int rc = fk_scan_start();
  if(rc != 0) {
    return rc;
  }
  const int read_rc = fk_scan_next(buf);
  return read_rc == HA_ERR_END_OF_FILE ? HA_ERR_KEY_NOT_FOUND : read_rc;
}

int ha_warp::fk_scan_start() {
  int rc = fk_flush_other_handlers();
  if(rc != 0) {
    return rc;
  }
  fk_scan_again = false;
  fk_saw_deleted = false;
  fk_open_writers.clear();
  fk_scan_delete_commits = warp_state->delete_commits.load();
  rc = start_index_scan(fk_condition);
  fk_scan = rc == 0;
  return rc;
}

/* The next row that has the key.  At the end of the scan the rows are read
   again if one of them can have a version that the scan did not find:
   - a row was locked by a transaction that deleted or updated it,
   - a row is deleted, and deletes were committed since the scan started,
   - a row is of a transaction that had not ended.  It is waited for: the
     old version of the row was deleted while the transaction committed. */
int ha_warp::fk_scan_next(uchar *buf) {
  THD *thd = table->in_use;
  for(;;) {
    int rc = rnd_next(buf);
    if(rc != HA_ERR_END_OF_FILE && rc != HA_ERR_KEY_NOT_FOUND) {
      return rc;
    }
    if(!fk_open_writers.empty()) {
      const auto deadline = std::chrono::steady_clock::now() +
          std::chrono::seconds(std::min<ulonglong>(THDVAR(thd, lock_wait_timeout), 31536000));
      for(const uint64_t writer_trx : fk_open_writers) {
        while(warp_state->is_transaction_open(writer_trx)) {
          if(thd_killed(thd)) return HA_ERR_QUERY_INTERRUPTED;
          if(std::chrono::steady_clock::now() >= deadline) return HA_ERR_LOCK_WAIT_TIMEOUT;
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }
      fk_scan_again = true;
    }
    if(fk_saw_deleted && fk_scan_delete_commits != warp_state->delete_commits.load()) {
      fk_scan_again = true;
    }
    if(!fk_scan_again) {
      return HA_ERR_END_OF_FILE;
    }
    if(thd_killed(thd)) return HA_ERR_QUERY_INTERRUPTED;
    rc = fk_scan_start();
    if(rc != 0) {
      return rc;
    }
  }
}

/* Is the row that the scan is at a row of the latest state of the table?  It
   is locked if it is. */
int ha_warp::fk_scan_row(uint64_t rowid, uint64_t trx_id, bool *exists) {
  *exists = false;
  auto trx = warp_get_trx(warp_hton, table->in_use);
  if(trx == NULL) return HA_ERR_INTERNAL_ERROR;
  if(warp_state->get_history_lock(rowid) == trx->trx_id) {
    return 0;   // deleted by this transaction
  }
  if(warp_state->delete_bitmap->is_set(rowid)) {
    fk_saw_deleted = true;
    return 0;
  }
  if(trx_id != trx->trx_id && !warp_state->is_trx_committed(trx_id)) {
    if(trx_id != 0 && warp_state->is_transaction_open(trx_id)) {
      fk_open_writers.insert(trx_id);
      return 0;
    }
    /* it was rolled back, or it has committed between the two questions */
    if(trx_id == 0 || !warp_state->is_trx_committed(trx_id)) {
      return 0;
    }
  }
  const int lock_type = get_lock_type() == F_WRLCK ? WRITE_INTENTION : LOCK_SH;
  const int lock_taken = warp_state->create_lock(rowid, trx, lock_type);
  if(lock_taken != lock_type) {
    return warp_key_lock_error(lock_taken);
  }
  if(warp_state->delete_bitmap->is_set(rowid)) {
    fk_scan_again = true;
    return 0;
  }
  *exists = true;
  return 0;
}
