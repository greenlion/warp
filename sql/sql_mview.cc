/* Copyright (c) 2026, Justin Swanhart.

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
  @file sql/sql_mview.cc

  CREATE / DROP / REFRESH / ALTER MATERIALIZED VIEW and SHOW CREATE VIEW of
  a materialized view.

  A materialized view is a base table.  The statements analyse the
  definition with the resolver, and then create, fill and drop the table
  with internally generated SQL statements that are executed in the session
  (Ed_connection) with the binary log turned off; the original statement is
  what is written to the binary log, so a replica builds the view from its
  own data.
*/

#include "sql/sql_mview.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "lex_string.h"
#include "m_string.h"
#include "my_sys.h"
#include "my_systime.h"
#include "mysql/strings/m_ctype.h"
#include "mysqld_error.h"
#include "sql/auth/auth_acls.h"
#include "sql/auth/auth_common.h"
#include "sql/auth/sql_security_ctx.h"
#include "sql/binlog.h"
#include "sql/tztime.h"  // my_tz_UTC
#include "sql/binlog_index.h"
#include "sql/dd/cache/dictionary_client.h"
#include "sql/dd/dd_schema.h"
#include "sql/dd/properties.h"
#include "sql/dd/types/abstract_table.h"
#include "sql/dd/types/table.h"
#include "sql/derror.h"
#include "sql/enum_query_type.h"
#include "sql/field.h"
#include "sql/handler.h"
#include "sql/item.h"
#include "sql/item_cmpfunc.h"
#include "sql/item_func.h"
#include "sql/item_sum.h"
#include "sql/mdl.h"
#include "sql/mysqld.h"
#include "sql/mysqld_thd_manager.h"
#include "sql/protocol_classic.h"
#include "sql/dd/types/column.h"
#include "sql/statement/protocol_local.h"
#include "sql/nested_join.h"
#include "sql/parse_tree_nodes.h"
#include "sql/query_options.h"
#include "sql/sql_base.h"
#include "sql/sql_class.h"
#include "sql/sql_error.h"
#include "sql/sql_lex.h"
#include "sql/sql_list.h"
#include "sql/sql_locale.h"  // my_locale_en_US
#include "sql/sql_plugin.h"
#include "sql/sql_show.h"
#include "sql/sql_table.h"
#include "sql/sql_tmp_table.h"
#include "sql/statement/ed_connection.h"
#include "sql/strfunc.h"
#include "sql/system_variables.h"
#include "sql/table.h"
#include "sql/thd_raii.h"
#include "sql/transaction.h"
#include "sql_string.h"

namespace {

const CHARSET_INFO *const sql_text_charset = &my_charset_utf8mb4_bin;

std::string quote(const std::string &name) {
  return mview_quote_identifier(name);
}

std::string qualified(const std::string &db, const std::string &name) {
  return quote(db) + "." + quote(name);
}

bool is_warp(const std::string &engine) {
  return my_strcasecmp(system_charset_info, engine.c_str(), "WARP") == 0;
}

bool has_internal_prefix(const char *name) {
  return native_strncasecmp(name, MVIEW_INTERNAL_PREFIX,
                            strlen(MVIEW_INTERNAL_PREFIX)) == 0;
}

/**
  Hidden views.

  A common table expression or a derived table of the definition of a
  materialized view is a materialized view itself, a hidden one (its name
  begins with mv$d): CREATE MATERIALIZED VIEW makes it with a statement of
  its own, and then makes the view of the user from the definition in
  which the table of the hidden view is in the place of the common table
  expression or the derived table.  So every view, hidden or not, is one
  query block of tables: a join view or an aggregate view, as before.  A
  hidden view can have hidden views in turn.  The maintenance daemon
  changes a hidden view from the binary log as any other view, and gives
  the rows that it changed to the views that read it.

  What a statement of a view tells the statements that it runs for its
  hidden views (CREATE, REFRESH, ALTER, DROP MATERIALIZED VIEW), which run
  in the same session: the statement that follows takes it.
*/
struct Mview_internal_context {
  /// The view of the statement is a hidden view of this one.
  std::string owner;
  /// The hidden views that the definition was made to read: they become
  /// Mview_def::hidden_views.
  std::vector<std::string> hidden_views;
  /// The common table expressions of the views above that are hidden
  /// views already: name (lower case) -> hidden view.  The definition may
  /// read them.
  std::map<std::string, std::string> ctes;
  /// The view is not filled: REFRESH of the view of the user fills its
  /// hidden views and then itself, while the base tables do not change.
  bool no_populate{false};
  /// The view of the user: Mview_def::query_text and query_db.
  std::string query_text;
  std::string query_db;
};

thread_local Mview_internal_context *mview_internal_context = nullptr;

/** The context of this statement, if another statement of a materialized
    view runs it. */
Mview_internal_context *take_internal_context() {
  Mview_internal_context *context = mview_internal_context;
  mview_internal_context = nullptr;
  return context;
}

std::string lower_name(const char *name, size_t length) {
  std::string out(name, length);
  for (char &c : out) c = static_cast<char>(my_tolower(system_charset_info, c));
  return out;
}

/* ------------------------------------------------------------------ */
/* Metadata locks                                                      */
/* ------------------------------------------------------------------ */

struct Lock_request {
  std::string db;
  std::string name;
  enum_mdl_type type;
};

/**
  Metadata locks held for the whole statement: exclusive locks on the
  tables of the materialized view, shared read-only locks on the base
  tables while the view is filled.  They have explicit duration: the
  internal statements commit and release the transactional locks of the
  session.
*/
void add_once(std::vector<Lock_request> *requests, const char *db,
              const char *name, enum_mdl_type type);

class Mview_locks {
 public:
  explicit Mview_locks(THD *thd) : m_thd(thd) {}
  ~Mview_locks() {
    for (MDL_ticket *ticket : m_tickets) m_thd->mdl_context.release_lock(ticket);
  }

  /// Lock all the tables at once (no deadlocks between the tables).
  bool lock(const std::vector<Lock_request> &tables) {
    MDL_request_list requests;
    std::vector<MDL_request *> all;
    std::vector<std::string> schemas;
    for (const Lock_request &table : tables) {
      if (table.type == MDL_EXCLUSIVE &&
          std::find(schemas.begin(), schemas.end(), table.db) ==
              schemas.end()) {
        schemas.push_back(table.db);
        MDL_request *r = new (m_thd->mem_root) MDL_request;
        if (r == nullptr) return true;
        MDL_REQUEST_INIT(r, MDL_key::SCHEMA, table.db.c_str(), "",
                         MDL_INTENTION_EXCLUSIVE, MDL_EXPLICIT);
        requests.push_front(r);
        all.push_back(r);
      }
      MDL_request *r = new (m_thd->mem_root) MDL_request;
      if (r == nullptr) return true;
      MDL_REQUEST_INIT(r, MDL_key::TABLE, table.db.c_str(), table.name.c_str(),
                       table.type, MDL_EXPLICIT);
      requests.push_front(r);
      all.push_back(r);
    }
    if (requests.is_empty()) return false;
    if (m_thd->mdl_context.acquire_locks(&requests,
                                         m_thd->variables.lock_wait_timeout))
      return true;
    for (MDL_request *r : all) m_tickets.push_back(r->ticket);
    return false;
  }

  /**
    Let other sessions write the tables again: their shared read-only locks
    become shared read locks, which only DDL statements wait for.  The
    caller has made a snapshot of the tables.
  */
  bool allow_writers(const std::vector<Mview_table> &tables) {
    std::vector<Lock_request> requests;
    for (const Mview_table &mt : tables)
      add_once(&requests, mt.db.c_str(), mt.table.c_str(), MDL_SHARED_READ);
    if (lock(requests)) return true;
    for (auto it = m_tickets.begin(); it != m_tickets.end();) {
      const MDL_key *key = (*it)->get_key();
      bool base = false;
      if (key->mdl_namespace() == MDL_key::TABLE &&
          (*it)->get_type() == MDL_SHARED_READ_ONLY)
        for (const Mview_table &mt : tables)
          if (mt.db == key->db_name() && mt.table == key->name()) base = true;
      if (base) {
        m_thd->mdl_context.release_lock(*it);
        it = m_tickets.erase(it);
      } else {
        ++it;
      }
    }
    return false;
  }

  /// The lock of a table taken by lock(); nullptr if there is none.
  MDL_ticket *find(const std::string &db, const std::string &name) const {
    for (MDL_ticket *ticket : m_tickets) {
      const MDL_key *key = ticket->get_key();
      if (key->mdl_namespace() == MDL_key::TABLE &&
          db == key->db_name() && name == key->name())
        return ticket;
    }
    return nullptr;
  }

 private:
  THD *m_thd;
  std::vector<MDL_ticket *> m_tickets;
};

/** The name of the binlog position table of a view; empty if the name of
    the view is too long to have one. */
std::string state_table_name(const std::string &view) {
  const std::string name = view + MVIEW_STATE_SUFFIX;
  if (system_charset_info->cset->numchars(system_charset_info, name.data(),
                                          name.data() + name.size()) >
      NAME_CHAR_LEN)
    return std::string();
  return name;
}

void add_once(std::vector<Lock_request> *requests, const char *db,
              const char *name, enum_mdl_type type) {
  for (const Lock_request &r : *requests)
    if (r.db == db && r.name == name) return;
  requests->push_back({db, name, type});
}

/* ------------------------------------------------------------------ */
/* Internal statements                                                 */
/* ------------------------------------------------------------------ */

/**
  The environment of the internal statements: the session is in
  maintenance mode, has all the privileges, does not write to the binary
  log, and parses the generated SQL the way it was printed (sql_mode='',
  utf8mb4).  The commits of the internal statements are commits in the
  middle of a statement: they do not consume the GTID of the statement.
*/
/**
  The variables that change the value of an expression and are not part of
  the definition of a view have the same values in every session that
  computes rows of views: these, and the sessions of the WARP_MVIEW daemon.
*/
class Format_variables {
 public:
  explicit Format_variables(THD *thd)
      : m_thd(thd),
        m_div_precincrement(thd->variables.div_precincrement),
        m_concat_max_len(thd->variables.group_concat_max_len),
        m_lc_time_names(thd->variables.lc_time_names) {
    thd->variables.div_precincrement = 4;
    thd->variables.group_concat_max_len =
        global_system_variables.group_concat_max_len;
    thd->variables.lc_time_names = &my_locale_en_US;
  }
  ~Format_variables() {
    m_thd->variables.div_precincrement = m_div_precincrement;
    m_thd->variables.group_concat_max_len = m_concat_max_len;
    m_thd->variables.lc_time_names = m_lc_time_names;
  }
  Format_variables(const Format_variables &) = delete;
  Format_variables &operator=(const Format_variables &) = delete;

 private:
  THD *m_thd;
  decltype(System_variables::div_precincrement) m_div_precincrement;
  decltype(System_variables::group_concat_max_len) m_concat_max_len;
  MY_LOCALE *m_lc_time_names;
};

class Internal_session {
 public:
  explicit Internal_session(THD *thd)
      : m_thd(thd),
        m_maintenance(thd->mview_maintenance_mode),
        m_sctx(thd->security_context()),
        m_sql_mode(thd->variables.sql_mode),
        m_option_bits(thd->variables.option_bits),
        m_cs_client(thd->variables.character_set_client),
        m_cl_connection(thd->variables.collation_connection),
        m_require_pk(thd->variables.sql_require_primary_key),
        m_generate_pk(thd->variables.sql_generate_invisible_primary_key),
        m_select_limit(thd->variables.select_limit),
        m_time_zone(thd->variables.time_zone),
        m_time_zone_used(thd->time_zone_used),
        m_commit_in_middle(thd->is_commit_in_middle_of_statement),
        m_owned_gtid(thd->owned_gtid),
        m_owned_tsid(thd->owned_tsid),
        m_gtid_next(thd->variables.gtid_next),
        m_formats(thd),
        m_substatement_guard(thd) {
    m_internal_sctx.skip_grants();
    /*
      The session is still the one of the user: they see it in the process
      list, and can KILL it without the privileges for other sessions.
    */
    if (m_sctx->user().length > 0) {
      m_internal_sctx.assign_user(m_sctx->user().str, m_sctx->user().length);
      m_internal_sctx.assign_host(m_sctx->host().str, m_sctx->host().length);
      m_internal_sctx.assign_ip(m_sctx->ip().str, m_sctx->ip().length);
      m_internal_sctx.set_host_or_ip_ptr(m_sctx->host_or_ip().str,
                                         m_sctx->host_or_ip().length);
    }
    show_user_query();
    thd->set_security_context(&m_internal_sctx);
    thd->mview_maintenance_mode = true;
    thd->variables.sql_mode = 0;
    thd->variables.option_bits &= ~(OPTION_BIN_LOG | OPTION_SAFE_UPDATES);
    thd->variables.option_bits |= OPTION_BIG_SELECTS;
    thd->variables.character_set_client = &my_charset_utf8mb4_0900_ai_ci;
    thd->variables.collation_connection = &my_charset_utf8mb4_0900_ai_ci;
    thd->update_charset();
    thd->variables.sql_require_primary_key = false;
    thd->variables.sql_generate_invisible_primary_key = false;
    thd->variables.select_limit = HA_POS_ERROR;
    /*
      The rows of a view are computed in UTC, by the statement that fills
      it and by the WARP_MVIEW daemon that maintains it: a TIMESTAMP is
      compared, grouped and converted as the date and time of the time zone
      of the session, and only in a time zone without daylight saving time
      is every date and time one point in time (in MET, 2023-10-29 02:30
      is two).  See Mview_def::time_zone_dependent.
    */
    thd->variables.time_zone = my_tz_UTC;
    /* TIMESTAMP'...' in the query of the view has set it; the event of an
       internal statement would have the name of the time zone, and UTC has
       none */
    thd->time_zone_used = false;
    thd->is_commit_in_middle_of_statement = true;
    /*
      The GTID of the statement (the one a replica applies it with) is not
      seen by the internal statements, whose commits would release it: it
      is for the write of the statement to the binary log, at the end.
    */
    thd->owned_gtid.clear();
    thd->owned_tsid.clear();
    thd->variables.gtid_next.set_automatic();
  }

  ~Internal_session() {
    m_thd->owned_gtid = m_owned_gtid;
    m_thd->owned_tsid = m_owned_tsid;
    m_thd->variables.gtid_next = m_gtid_next;
    m_thd->is_commit_in_middle_of_statement = m_commit_in_middle;
    m_thd->variables.select_limit = m_select_limit;
    m_thd->variables.time_zone = m_time_zone;
    m_thd->time_zone_used = m_time_zone_used;
    m_thd->variables.sql_generate_invisible_primary_key = m_generate_pk;
    m_thd->variables.sql_require_primary_key = m_require_pk;
    m_thd->variables.character_set_client = m_cs_client;
    m_thd->variables.collation_connection = m_cl_connection;
    m_thd->update_charset();
    m_thd->variables.option_bits = m_option_bits;
    m_thd->variables.sql_mode = m_sql_mode;
    m_thd->mview_maintenance_mode = m_maintenance;
    m_thd->set_security_context(m_sctx);
  }

  /**
    Execute a statement.

    @param sql     The statement.
    @param report  Report the error of the statement as the error of the
                   session.
    @retval true the statement failed
  */
  bool run(const std::string &sql, bool report = true) {
    if (m_thd->killed) {
      if (report) m_thd->send_kill_message();
      return true;
    }
    LEX_STRING text;
    if (lex_string_strmake(m_thd->mem_root, &text, sql.data(), sql.size()))
      return true;
    Ed_connection connection(m_thd);
    /*
      The statement is not a statement of the stored procedure that the
      statement of the user may be in (see Statement_runnable).
    */
    sp_rcontext *const sp_runtime_ctx = m_thd->sp_runtime_ctx;
    m_thd->sp_runtime_ctx = nullptr;
    const bool error = connection.execute_direct(text);
    m_thd->sp_runtime_ctx = sp_runtime_ctx;
    show_user_query();
    if (error) {
      if (report && !m_thd->is_error()) {
        const unsigned int error = connection.get_last_errno();
        my_message(error != 0 ? error : ER_UNKNOWN_ERROR,
                   connection.get_last_error(), MYF(0));
      }
      return true;
    }
    return false;
  }

  /**
    Execute a statement that returns one result set.

    @param[out] rows  The rows; a NULL is (true, "").
    @retval true the statement failed (reported)
  */
  bool query(const std::string &sql,
             std::vector<std::vector<std::pair<bool, std::string>>> *rows) {
    rows->clear();
    LEX_STRING text;
    if (lex_string_strmake(m_thd->mem_root, &text, sql.data(), sql.size()))
      return true;
    Ed_connection connection(m_thd);
    sp_rcontext *const sp_runtime_ctx = m_thd->sp_runtime_ctx;
    m_thd->sp_runtime_ctx = nullptr;
    const bool error = connection.execute_direct(text);
    m_thd->sp_runtime_ctx = sp_runtime_ctx;
    show_user_query();
    if (error) {
      if (!m_thd->is_error()) {
        const unsigned int code = connection.get_last_errno();
        my_message(code != 0 ? code : ER_UNKNOWN_ERROR,
                   connection.get_last_error(), MYF(0));
      }
      return true;
    }
    Ed_result_set *result = connection.get_result_sets();
    if (result == nullptr) return false;
    List<Ed_row> &list = *result;
    for (Ed_row &row : list) {
      std::vector<std::pair<bool, std::string>> values;
      for (size_t i = 0; i < row.size(); i++) {
        const Ed_column &column = row[i];
        if (column.str == nullptr)
          values.emplace_back(true, std::string());
        else
          values.emplace_back(false, std::string(column.str, column.length));
      }
      rows->push_back(std::move(values));
    }
    return false;
  }

  THD *thd() const { return m_thd; }

 private:
  /** An internal statement shows its own text, and none is shown when it
      has ended: the text of the statement of the user is shown again. */
  void show_user_query() {
    if (m_thd->query().str != nullptr && m_sctx->user().length > 0)
      m_thd->set_query_for_display(m_thd->query().str, m_thd->query().length);
  }

  THD *m_thd;
  bool m_maintenance;
  Security_context *m_sctx;
  Security_context m_internal_sctx;
  sql_mode_t m_sql_mode;
  ulonglong m_option_bits;
  const CHARSET_INFO *m_cs_client;
  const CHARSET_INFO *m_cl_connection;
  bool m_require_pk;
  bool m_generate_pk;
  ha_rows m_select_limit;
  Time_zone *m_time_zone;
  bool m_time_zone_used;
  bool m_commit_in_middle;
  Gtid m_owned_gtid;
  mysql::gtid::Tsid m_owned_tsid;
  Gtid_specification m_gtid_next;
  Format_variables m_formats;
  Implicit_substatement_state_guard m_substatement_guard;
};

/** Commit the transaction of the statement, or roll it back on failure. */
bool commit_or_rollback(THD *thd, bool failed) {
  if (!failed && !thd->is_error() && !trans_commit_stmt(thd) &&
      !trans_commit(thd))
    return false;
  trans_rollback_stmt(thd);
  trans_rollback(thd);
  return true;
}

/** Write the statement of the user to the binary log and commit. */
bool binlog_and_commit(THD *thd) {
  bool failed = false;
  if (mysql_bin_log.is_open() && thd->variables.sql_log_bin &&
      (thd->variables.option_bits & OPTION_BIN_LOG)) {
    failed = write_bin_log(thd, true, thd->query().str, thd->query().length,
                           true);
  }
  return commit_or_rollback(thd, failed);
}

uint64_t next_epoch(uint64_t previous) {
  const uint64_t now = my_micro_time();
  return now > previous ? now : previous + 1;
}

/* ------------------------------------------------------------------ */
/* The data dictionary                                                 */
/* ------------------------------------------------------------------ */

/**
  Store the metadata in the options of the view table.  The caller holds
  an exclusive metadata lock on the table and commits, with a
  Dictionary_client::Auto_releaser that lives until after the commit: the
  commit is what replaces the object in the dictionary cache.
*/
bool store_definition(THD *thd, const Mview_def &def,
                      const std::vector<std::string> &user_columns) {
  dd::Table *table = nullptr;
  if (thd->dd_client()->acquire_for_modification(def.db.c_str(),
                                                 def.name.c_str(), &table))
    return true;
  if (table == nullptr) {
    my_error(ER_NO_SUCH_TABLE, MYF(0), def.db.c_str(), def.name.c_str());
    return true;
  }
  const std::string json = mview_def_to_json(def, user_columns);
  table->options().set(MVIEW_DD_KIND_KEY,
                       static_cast<uint32>(MVIEW_VIEW_TABLE));
  table->options().set(MVIEW_DD_DEF_KEY,
                       dd::String_type(json.data(), json.size()));
  return thd->dd_client()->update(table);
}

/** Mark a table as a table of a materialized view; see store_definition().
 */
bool mark_table(THD *thd, const char *db, const char *name,
                Mview_table_kind kind) {
  dd::Table *table = nullptr;
  if (thd->dd_client()->acquire_for_modification(db, name, &table)) return true;
  if (table == nullptr) {
    my_error(ER_NO_SUCH_TABLE, MYF(0), db, name);
    return true;
  }
  table->options().set(MVIEW_DD_KIND_KEY, static_cast<uint32>(kind));
  return thd->dd_client()->update(table);
}

/**
  Read the definition of a materialized view.  The caller holds a metadata
  lock on the table.

  @param[out] exists  The table exists (as a table or a view).
  @param[out] is_mview The table is a materialized view; def is filled in.
  @retval true error (reported)
*/
bool load_definition(THD *thd, const char *db, const char *name, bool *exists,
                     bool *is_mview, Mview_def *def,
                     std::vector<std::string> *user_columns) {
  *exists = *is_mview = false;
  const dd::cache::Dictionary_client::Auto_releaser releaser(thd->dd_client());
  const dd::Abstract_table *table = nullptr;
  if (thd->dd_client()->acquire(db, name, &table)) return true;
  if (table == nullptr) return false;
  *exists = true;
  if (mview_kind_from_dd(*table) != MVIEW_VIEW_TABLE) return false;
  std::string reason;
  if (mview_def_from_dd(db, *table, def, user_columns, &reason)) {
    my_error(ER_MVIEW_BAD_METADATA, MYF(0), db, name, reason.c_str());
    return true;
  }
  *is_mview = true;
  return false;
}

/* ------------------------------------------------------------------ */
/* Checks of the definition                                            */
/* ------------------------------------------------------------------ */

bool unsupported(const char *what) {
  my_error(ER_MVIEW_UNSUPPORTED_DEFINITION, MYF(0), what);
  return true;
}

bool unsupported_table(const Table_ref *tr, const char *why) {
  my_error(ER_MVIEW_UNSUPPORTED_TABLE, MYF(0), tr->db ? tr->db : "",
           tr->table_name ? tr->table_name : tr->alias, why);
  return true;
}

/** What the checks of the query block learn about its shape. */
struct Mview_analysis {
  bool has_aggregates{false};
  bool is_aggregate{false};
  /// A TIMESTAMP column or expression: see Mview_def::time_zone_dependent.
  bool time_zone_dependent{false};
  /// The expressions the view is grouped by: GROUP BY, or the select list
  /// of SELECT DISTINCT.
  std::vector<Item *> group_items;
};

/** Checks that need only the parse tree; made before the tables are opened,
    the resolver rewrites subqueries and derived tables. */
bool check_parsed_query(LEX *lex) {
  Query_expression *const unit = lex->unit;
  Query_block *const qb = lex->query_block;

  if (!unit->is_simple() || qb->next_query_block() != nullptr)
    return unsupported("set operations (UNION, INTERSECT, EXCEPT)");
  if (unit->m_with_clause != nullptr)
    return unsupported("common table expressions");
  if (qb->get_table_list() == nullptr)
    return unsupported("the SELECT has no tables");
  for (Table_ref *tr = qb->get_table_list(); tr != nullptr;
       tr = tr->next_local) {
    if (tr->is_table_function()) return unsupported("table functions");
    if (tr->is_derived() || tr->derived_query_expression() != nullptr)
      return unsupported("derived tables");
    if (tr->lock_descriptor().type == TL_WRITE ||
        tr->lock_descriptor().type == TL_READ_WITH_SHARED_LOCKS)
      return unsupported("locking clauses (FOR UPDATE, FOR SHARE)");
    /* The maintenance puts other tables in the place of the base tables. */
    if (tr->partition_names != nullptr && tr->partition_names->elements != 0)
      return unsupported("partition selection");
    if (tr->index_hints != nullptr && tr->index_hints->elements != 0)
      return unsupported("index hints");
    if (tr->has_tablesample()) return unsupported("TABLESAMPLE");
  }
  if (qb->first_inner_query_expression() != nullptr)
    return unsupported("subqueries");
  if (qb->has_limit()) return unsupported("LIMIT");
  if (qb->olap != UNSPECIFIED_OLAP_TYPE)
    return unsupported("GROUP BY with ROLLUP, CUBE or GROUPING SETS (a table "
                       "cannot hold super-aggregate rows)");
  if (qb->has_windows()) return unsupported("window functions");
  return false;
}

/** The server also calls a UNIQUE key of NOT NULL columns primary_key. */
bool has_primary_key(const TABLE *table) {
  const uint primary = table->s->primary_key;
  return primary != MAX_KEY &&
         strcmp(table->key_info[primary].name, primary_key_name) == 0;
}

/** The tables as they were opened: only permanent user base tables. */
bool check_opened_tables(LEX *lex, const char *view_db,
                         const Mview_internal_context *context) {
  /* the hidden views that the definition was made to read */
  auto hidden_view = [&](const Table_ref *tr) {
    if (context == nullptr || tr->db == nullptr || tr->table_name == nullptr ||
        my_strcasecmp(table_alias_charset, tr->db, view_db) != 0)
      return false;
    for (const std::string &name : context->hidden_views)
      if (name == tr->table_name) return true;
    for (const auto &cte : context->ctes)
      if (cte.second == tr->table_name) return true;
    return false;
  };
  for (Table_ref *tr = lex->query_tables; tr != nullptr; tr = tr->next_global) {
    if (tr->is_view()) return unsupported_table(tr, "it is a view");
    if (tr->schema_table != nullptr || tr->table == nullptr)
      return unsupported_table(tr, "it is not a base table");
    const TABLE_SHARE *share = tr->table->s;
    if (share->tmp_table != NO_TMP_TABLE)
      return unsupported_table(tr, "it is a temporary table");
    if (share->mview_kind != MVIEW_NOT_A_MVIEW &&
        !(share->mview_kind == MVIEW_VIEW_TABLE && hidden_view(tr)))
      return unsupported_table(tr, "it is a materialized view");
    if (share->table_category != TABLE_CATEGORY_USER ||
        is_infoschema_db(tr->db) || is_perfschema_db(tr->db) ||
        my_strcasecmp(system_charset_info, tr->db, "mysql") == 0 ||
        my_strcasecmp(system_charset_info, tr->db, "sys") == 0)
      return unsupported_table(tr, "it is a system table");
    if (!has_primary_key(tr->table))
      return unsupported_table(tr, "it has no PRIMARY KEY");
  }
  return false;
}

/**
  The row key of a table instance of the definition: its PRIMARY KEY.  None if
  it has a FLOAT, for an aggregate view: that only notes the keys of rows of
  its root, as text.
*/
std::vector<const Field *> row_key(const TABLE *table, bool aggregate) {
  std::vector<const Field *> fields;
  const KEY &key = table->key_info[table->s->primary_key];
  for (uint part = 0; part < key.user_defined_key_parts; part++) {
    /* The column: the field of a key part on a prefix is another one. */
    const Field *field = table->field[key.key_part[part].fieldnr - 1];
    if (aggregate && field->real_type() == MYSQL_TYPE_FLOAT) return {};
    fields.push_back(field);
  }
  return fields;
}

/**
  Check an expression of the definition: it has to give the same value
  whenever and in whatever session it is evaluated.
*/
bool check_expression(Item *root, Mview_analysis *analysis) {
  if (root == nullptr) return false;
  std::string what;
  WalkItem(root, enum_walk::PREFIX, [&](Item *item) -> bool {
    if (item->data_type() == MYSQL_TYPE_TIMESTAMP ||
        item->data_type() == MYSQL_TYPE_TIMESTAMP2)
      analysis->time_zone_dependent = true;
    switch (item->type()) {
      case Item::SUBQUERY_ITEM:
        what = "subqueries";
        return true;
      case Item::PARAM_ITEM:
      case Item::ROUTINE_FIELD_ITEM:
      case Item::TRIGGER_FIELD_ITEM:
        what = "variables and parameters";
        return true;
      case Item::DEFAULT_VALUE_ITEM:
      case Item::INSERT_VALUE_ITEM:
        what = "DEFAULT() and VALUES()";
        return true;
      case Item::SUM_FUNC_ITEM: {
        Item_sum *sum = down_cast<Item_sum *>(item);
        if (sum->m_is_window_function) {
          what = "window functions";
          return true;
        }
        if (sum->sum_func() == Item_sum::UDF_SUM_FUNC) {
          what = "loadable functions";
          return true;
        }
        analysis->has_aggregates = true;
        return false;
      }
      case Item::FUNC_ITEM:
      case Item::COND_ITEM: {
        Item_func *func = down_cast<Item_func *>(item);
        switch (func->functype()) {
          case Item_func::FUNC_SP:
            what = "stored functions";
            return true;
          case Item_func::UDF_FUNC:
            what = "loadable functions";
            return true;
          case Item_func::SUSERVAR_FUNC:
          case Item_func::GUSERVAR_FUNC:
          case Item_func::GSYSVAR_FUNC:
            what = "user and system variables";
            return true;
          case Item_func::FT_FUNC:
            what = "full-text search";
            return true;
          default:
            break;
        }
        Check_function_as_value_generator_parameters params(
            0, VGS_GENERATED_COLUMN);
        if (item->check_function_as_value_generator(
                pointer_cast<uchar *>(&params))) {
          what = "function '";
          what += params.banned_function_name != nullptr
                      ? params.banned_function_name
                      : func->func_name();
          what += "' is not deterministic or depends on the session";
          return true;
        }
        return false;
      }
      default:
        return false;
    }
  });
  if (what.empty()) return false;
  return unsupported(what.c_str());
}

/** Call a function for every ON condition of a join tree. */
template <typename T>
bool for_each_join_condition(const mem_root_deque<Table_ref *> &tables,
                             T &&function) {
  for (Table_ref *tr : tables) {
    if (tr->join_cond() != nullptr && function(tr->join_cond())) return true;
    if (tr->nested_join != nullptr &&
        for_each_join_condition(tr->nested_join->m_tables, function))
      return true;
  }
  return false;
}

/** Is `inner` in the join nest `nest` (or the same)? */
bool in_nest(const Table_ref *inner, const Table_ref *nest) {
  for (; inner != nullptr; inner = inner->embedding)
    if (inner == nest) return true;
  return false;
}

/** Call a function for every ON condition, with the operand that has it. */
template <typename T>
void for_each_join_operand(const mem_root_deque<Table_ref *> &tables,
                           T &&function) {
  for (Table_ref *tr : tables) {
    if (tr->join_cond() != nullptr) function(tr);
    if (tr->nested_join != nullptr)
      for_each_join_operand(tr->nested_join->m_tables, function);
  }
}

/** See Mview_table::null_extension_read. */
bool null_extension_read(Query_block *qb, const Table_ref *leaf) {
  bool found = false;
  for_each_join_operand(qb->m_table_nest, [&](const Table_ref *operand) {
    Item *cond = operand->join_cond();
    if ((cond->used_tables() & leaf->map()) == 0 ||
        (cond->not_null_tables() & leaf->map()) != 0)
      return;
    /* the outer joins that NULL-extend the table before the condition is
       evaluated */
    for (const Table_ref *tr = leaf; tr != nullptr; tr = tr->embedding) {
      if (!tr->outer_join || tr == operand) continue;
      if (in_nest(tr, operand) ||
          (!operand->outer_join &&
           (operand->embedding == nullptr || in_nest(tr, operand->embedding)) &&
           tr != operand->embedding))
        found = true;
    }
  });
  return found;
}

/** Checks of the resolved query block; fills in the analysis. */
bool check_resolved_query(Query_block *qb, Mview_analysis *analysis) {
  if (qb->has_windows()) return unsupported("window functions");
  if (qb->has_ft_funcs()) return unsupported("full-text search");
  if (qb->having_cond() != nullptr)
    return unsupported("HAVING (a table cannot hide groups)");
  for (Item *item : qb->visible_fields())
    if (check_expression(item, analysis)) return true;
  if (check_expression(qb->where_cond(), analysis)) return true;
  if (for_each_join_condition(qb->m_table_nest, [&](Item *cond) {
        return check_expression(cond, analysis);
      }))
    return true;
  for (ORDER *group = qb->group_list.first; group != nullptr;
       group = group->next) {
    if (check_expression(*group->item, analysis)) return true;
    analysis->group_items.push_back(*group->item);
  }
  {
    /* the order does not change which rows the view has */
    const bool time_zone_dependent = analysis->time_zone_dependent;
    for (ORDER *order = qb->order_list.first; order != nullptr;
         order = order->next)
      if (check_expression(*order->item, analysis)) return true;
    analysis->time_zone_dependent = time_zone_dependent;
  }
  const bool grouped = qb->is_grouped() || analysis->has_aggregates;
  if (qb->is_distinct()) {
    if (grouped)
      return unsupported(
          "SELECT DISTINCT with GROUP BY or aggregate functions");
    /* DISTINCT is GROUP BY all the select expressions. */
    for (Item *item : qb->visible_fields())
      analysis->group_items.push_back(item);
  }
  analysis->is_aggregate = grouped || qb->is_distinct();
  for (Item *item : analysis->group_items) {
    /* GROUP BY <number> would be a position in the generated statements. */
    if (item->const_item())
      return unsupported("constant GROUP BY or DISTINCT expressions");
  }
  return false;
}

/* ------------------------------------------------------------------ */
/* Column definitions                                                  */
/* ------------------------------------------------------------------ */

bool is_string_type(const Field *field) {
  switch (field->real_type()) {
    case MYSQL_TYPE_VARCHAR:
    case MYSQL_TYPE_VAR_STRING:
    case MYSQL_TYPE_STRING:
    case MYSQL_TYPE_TINY_BLOB:
    case MYSQL_TYPE_MEDIUM_BLOB:
    case MYSQL_TYPE_LONG_BLOB:
    case MYSQL_TYPE_BLOB:
    case MYSQL_TYPE_ENUM:
    case MYSQL_TYPE_SET:
      return true;
    default:
      return false;
  }
}

/**
  The collation of a string column of a WARP table: WARP stores only binary
  strings, strings of utf8mb3 and utf8mb4, and strings of binary and case
  sensitive collations of the other character sets without NUL bytes (see
  warp_collation_supported in ha_warp.cc).
*/
const CHARSET_INFO *warp_collation(const CHARSET_INFO *cs) {
  if (cs == &my_charset_bin) return cs;
  if (strcmp(cs->csname, "utf8mb4") == 0 || strcmp(cs->csname, "utf8mb3") == 0)
    return cs;
  if (cs->mbminlen == 1) {
    if ((cs->state & (MY_CS_BINSORT | MY_CS_CSSORT)) != 0) return cs;
    const CHARSET_INFO *bin =
        get_charset_by_csname(cs->csname, MY_CS_BINSORT, MYF(0));
    if (bin != nullptr) return bin;
  } else {
    /* utf16_general_ci: utf8mb4_general_ci */
    const std::string name = std::string("utf8mb4") +
                             (cs->m_coll_name + strlen(cs->csname));
    const CHARSET_INFO *same = get_charset_by_name(name.c_str(), MYF(0));
    if (same != nullptr) return same;
  }
  return &my_charset_utf8mb4_bin;
}

/** Do two values that are equal in the column of the base table differ in
    the column of a WARP view? */
bool warp_collation_differs(const Field *field) {
  if (!is_string_type(field) || !field->has_charset()) return false;
  const CHARSET_INFO *cs = field->charset();
  const CHARSET_INFO *stored = warp_collation(cs);
  return stored != cs && (cs->state & MY_CS_BINSORT) == 0 &&
         (stored->state & MY_CS_BINSORT) != 0;
}

/** The maintenance finds rows by the values of the column in the view: see
    Mview_def::manual_only. */
void manual_only_collation(const Field *field, const char *what,
                           Mview_def *def) {
  def->manual_only = std::string(what) + " of the collation " +
                     field->charset()->m_coll_name +
                     " in a SYNCHRONOUS view of the WARP engine (use CONVERT("
                     "... USING utf8mb4), ENGINE=InnoDB or REFRESH MANUAL)";
}

/** The rows of a table of a join view are found by their row key, and a FLOAT
    has no exact literal. */
void manual_only_row_key(const Table_ref *tr,
                         const std::vector<const Field *> &key,
                         Mview_def *def) {
  for (const Field *field : key)
    if (field->real_type() == MYSQL_TYPE_FLOAT)
      def->manual_only =
          std::string("REFRESH SYNCHRONOUS of a view without aggregation of "
                      "the table ") +
          tr->table_name + ", which has the FLOAT column " +
          field->field_name + " in its PRIMARY KEY (use REFRESH MANUAL)";
}

/** "type [CHARACTER SET cs COLLATE cl]" of a column that holds the values
    of a field. */
std::string column_type(const Field *field, bool warp,
                        const CHARSET_INFO *collation = nullptr) {
  if (field->type() == MYSQL_TYPE_NULL) return "binary(0)";
  char buffer[MAX_FIELD_WIDTH];
  String type(buffer, sizeof(buffer), system_charset_info);
  field->sql_type(type);
  std::string def(type.ptr(), type.length());
  if (is_string_type(field) && field->has_charset()) {
    const CHARSET_INFO *cs =
        collation != nullptr ? collation : field->charset();
    if (warp) cs = warp_collation(cs);
    def += " CHARACTER SET ";
    def += cs->csname;
    def += " COLLATE ";
    def += cs->m_coll_name;
  }
  return def;
}

/**
  "`name` type NULL [INVISIBLE]".  Every column is nullable, except those of
  the PRIMARY KEY of a hidden view (group_primary_key()): a column of an outer
  joined table is NULL in a NULL-extended row, and nothing is gained from NOT
  NULL in a table nobody inserts into.
*/
std::string column_definition(const std::string &name, const std::string &type,
                              bool invisible) {
  return quote(name) + " " + type + (invisible ? " NULL INVISIBLE" : " NULL");
}

/** The field that CREATE TABLE ... SELECT would make for an expression
    (see generate_create_field()). */
Field *result_field(THD *thd, Item *item, TABLE *tmp_table) {
  if (item->type() == Item::FUNC_ITEM) {
    if (item->result_type() != STRING_RESULT || item->returns_array())
      return item->tmp_table_field(tmp_table);
    return item->tmp_table_field_from_field_type(tmp_table, false);
  }
  Field *from_field;
  Field *default_field;
  return create_tmp_field(thd, tmp_table, item, item->type(), nullptr,
                          &from_field, &default_field, false, false, false);
}

/**
  The collation of the values of an expression, if it is not the one of its
  field: DATE_FORMAT(d, '%Y-%m'), a number as a string and the like have the
  collation of the connection.  The rows of the view are computed in an
  internal session (Internal_session, the WARP_MVIEW daemon), whose collation
  may be another one than that of the user who creates the view, and the daemon
  compares the values with the internal columns of the view.  The columns of the
  user keep the collation of the expression.
*/
const CHARSET_INFO *internal_collation(THD *thd, Item *item,
                                       const Field *field) {
  if (!is_string_type(field) || !field->has_charset() ||
      field->charset() != thd->variables.collation_connection ||
      item->collation.derivation == DERIVATION_EXPLICIT)
    return nullptr;
  /* the collation of a column of a table stays the same */
  if (WalkItem(item, enum_walk::PREFIX | enum_walk::POSTFIX, [](Item *part) {
        return part->type() == Item::FIELD_ITEM &&
               part->result_type() == STRING_RESULT && !part->is_temporal();
      }))
    return nullptr;
  return &my_charset_utf8mb4_0900_ai_ci;
}

/** Can the columns make a secondary index of a table of the engine? */
bool indexable(const std::vector<const Field *> &fields, bool warp) {
  if (fields.empty() || fields.size() > 16) return false;
  size_t length = 0;
  for (const Field *field : fields) {
    switch (field->real_type()) {
      case MYSQL_TYPE_TINY:
      case MYSQL_TYPE_SHORT:
      case MYSQL_TYPE_INT24:
      case MYSQL_TYPE_LONG:
      case MYSQL_TYPE_LONGLONG:
      case MYSQL_TYPE_YEAR:
      case MYSQL_TYPE_DATE:
      case MYSQL_TYPE_NEWDATE:
      case MYSQL_TYPE_TIME:
      case MYSQL_TYPE_TIME2:
      case MYSQL_TYPE_DATETIME:
      case MYSQL_TYPE_DATETIME2:
      case MYSQL_TYPE_TIMESTAMP:
      case MYSQL_TYPE_TIMESTAMP2:
      case MYSQL_TYPE_VARCHAR:
      case MYSQL_TYPE_VAR_STRING:
      case MYSQL_TYPE_STRING:
        break;
      case MYSQL_TYPE_FLOAT:
      case MYSQL_TYPE_DOUBLE:
      case MYSQL_TYPE_DECIMAL:
      case MYSQL_TYPE_NEWDECIMAL:
      case MYSQL_TYPE_BIT:
      case MYSQL_TYPE_ENUM:
      case MYSQL_TYPE_SET:
        /* WARP indexes integers, temporals, years and whole strings. */
        if (warp) return false;
        break;
      default:
        /* BLOB, JSON, GEOMETRY...: no index without a prefix. */
        return false;
    }
    length += field->pack_length() + 3;
  }
  return length <= 3000;
}

/**
  Is the expression a NOT NULL column that is never NULL-extended?
  @param tables  the instances of the view
*/
bool never_null(Item *item, const std::vector<Mview_table> &tables) {
  item = item->real_item();
  if (item->type() != Item::FIELD_ITEM) return false;
  const Field *field = down_cast<Item_field *>(item)->field;
  if (field == nullptr || field->is_nullable()) return false;
  for (const Mview_table &mt : tables)
    if (my_strcasecmp(table_alias_charset, mt.alias.c_str(),
                      field->table->alias) == 0)
      return !mt.null_supplying;
  return false;
}

/** The value of a group column as text without a comma that no other value
    has.  A TIMESTAMP is written as its date and time in UTC: every statement
    that fills or maintains a view runs in that time zone. */
std::string digest_part(const Field *field, const std::string &column) {
  switch (field->real_type()) {
    case MYSQL_TYPE_FLOAT:  // a FLOAT is printed with too few digits
      return "cast(" + column + " + 0e0 as char)";
    case MYSQL_TYPE_BIT:
      return "cast(" + column + " + 0 as char)";
    default:
      break;
  }
  if (field->result_type() == STRING_RESULT && !is_temporal_type(field->type()))
    return "hex(" + column + ")";
  return "cast(" + column + " as char)";
}

/* ------------------------------------------------------------------ */
/* Building the definition                                             */
/* ------------------------------------------------------------------ */

/** What CREATE needs besides the Mview_def. */
struct Mview_build {
  std::vector<std::string> user_columns;
  std::vector<std::string> column_definitions;
  std::vector<std::string> index_definitions;
};

std::string print_item(THD *thd, const Item *item,
                       enum_query_type type = QT_TO_ARGUMENT_CHARSET) {
  StringBuffer<512> buffer(sql_text_charset);
  item->print(thd, &buffer, type);
  return std::string(buffer.ptr(), buffer.length());
}

/** The text of a FLOAT has 6 digits, fewer than the value: the maintenance,
    which moves values as text, reads them as DOUBLE. */
std::string exact_sql(const Field *field, const std::string &sql) {
  if (field->type() != MYSQL_TYPE_FLOAT) return sql;
  return "cast(" + sql + " as double)";
}

/** The names of the user columns: the column list of the statement, or the
    names of the select expressions. */
bool user_column_names(Table_ref *view, Query_block *qb,
                       std::vector<std::string> *names) {
  const Create_col_name_list *list = view->derived_column_names();
  const size_t count = qb->num_visible_fields();
  if (list != nullptr && list->size() != count) {
    my_error(ER_VIEW_WRONG_LIST, MYF(0));
    return true;
  }
  size_t pos = 0;
  for (Item *item : qb->visible_fields()) {
    std::string name;
    if (list != nullptr) {
      name.assign((*list)[pos].str, (*list)[pos].length);
    } else {
      if (item->item_name.is_set())
        name.assign(item->item_name.ptr(), item->item_name.length());
      /* An expression without a usable name gets one, as in a view. */
      Name_string checked;
      checked.copy(name.c_str(), name.length(), system_charset_info);
      if (name.empty() || name.length() > NAME_LEN ||
          check_column_name(checked))
        name = "Name_exp_" + std::to_string(pos + 1);
    }
    if (has_internal_prefix(name.c_str())) {
      my_error(ER_WRONG_COLUMN_NAME, MYF(0), name.c_str());
      return true;
    }
    auto taken = [&](const std::string &candidate) {
      for (const std::string &other : *names)
        if (my_strcasecmp(system_charset_info, other.c_str(),
                          candidate.c_str()) == 0)
          return true;
      return false;
    };
    if (taken(name)) {
      /* A name that the user gave twice (a list of columns), or a column
         of a common table expression or a derived table, which the
         definition reads by its name: an error, as in a view. */
      if (list != nullptr || has_internal_prefix(view->table_name)) {
        my_error(ER_DUP_FIELDNAME, MYF(0), name.c_str());
        return true;
      }
      /* The select list of a query may have a name twice (two instances
         of a table, for example): the later columns get a number, a.k,
         b.k is k, k_2. */
      const std::string base = name.substr(0, NAME_CHAR_LEN - 12);
      /* not a name that a later column has */
      auto later = [&](const std::string &candidate) {
        for (Item *other : qb->visible_fields())
          if (other->item_name.is_set() &&
              my_strcasecmp(system_charset_info, other->item_name.ptr(),
                            candidate.c_str()) == 0)
            return true;
        return false;
      };
      for (unsigned n = 2;; n++) {
        name = base + "_" + std::to_string(n);
        if (!taken(name) && !later(name)) break;
      }
      push_warning_printf(current_thd, Sql_condition::SL_NOTE,
                          ER_DUP_FIELDNAME,
                          "Column %u of the materialized view is named '%s': "
                          "its name is the name of an earlier column.",
                          static_cast<unsigned>(pos + 1), name.c_str());
    }
    names->push_back(std::move(name));
    pos++;
  }
  return false;
}

/* ------------------------------------------------------------------ */
/* The links of the tables to the root                                 */
/* ------------------------------------------------------------------ */

/*
  When a row of a table changes, the maintenance looks for the rows of the
  root that it matters to: it joins the changed rows with the other tables
  as they are now and, for those that changed too, with their old rows.
  That would be 2^n joins for n other tables that changed (a table that is
  joined to itself many times), so it has to know which of them matter:

  depends       The instances that decide whether, and to which rows of the
                root, a row of the instance is joined.  A LEFT JOIN that
                nothing else refers to is not one of them.

  link_from,    For an instance with null_extension_read.  A row of c in
  link_where      a LEFT JOIN c ON c.a = a.id JOIN d ON d.k = COALESCE(c.k, 0)
                matters to a row of a that is not in the join: without a d
                of its k, the row of a has no row in the view at all, and
                without c it has one.  The join of a and c alone has it.
                So this is a join of only the instance and the tables that
                its own conditions need.  A condition of a join around it
                that accepts its missing rows is left out.  The result can
                have more rows of the root than needed, never fewer.
*/
class Link_builder {
 public:
  Link_builder(THD *thd, Query_block *qb,
               const std::vector<Table_ref *> &leaves)
      : m_thd(thd), m_qb(qb), m_leaves(leaves) {
    for (const Table_ref *leaf : leaves) {
      m_all |= leaf->map();
      if (!leaf->is_inner_table_of_outer_join()) m_kept |= leaf->map();
    }
    and_parts(qb->where_cond(), &m_where);
  }

  void build(const std::vector<Item *> &group_items, bool aggregate,
             Mview_def *def) {
    table_map grouped = m_kept;
    for (const Item *item : group_items) grouped |= item->used_tables() & m_all;
    grouped = closure(grouped);
    for (size_t i = 0; i < m_leaves.size(); i++) {
      Mview_table &mt = def->tables[i];
      const table_map own = m_leaves[i]->map();
      mt.group_neutral = aggregate && (grouped & own) == 0;
      table_map depends = closure(m_kept | own);
      if (mt.null_extension_read) depends = link(i, def->root, &mt);
      for (size_t t = 0; t < m_leaves.size(); t++)
        if (t != i && (depends & m_leaves[t]->map()) != 0)
          mt.depends.push_back(static_cast<unsigned>(t));
    }
    def->has_links = true;
  }

 private:
  THD *m_thd;
  Query_block *m_qb;
  const std::vector<Table_ref *> &m_leaves;
  table_map m_all{0};
  /// The tables that no outer join NULL-extends
  table_map m_kept{0};
  std::vector<Item *> m_where;

  static void and_parts(Item *cond, std::vector<Item *> *parts) {
    if (cond == nullptr) return;
    if (cond->type() == Item::COND_ITEM &&
        down_cast<Item_cond *>(cond)->functype() == Item_func::COND_AND_FUNC) {
      List_iterator<Item> it(*down_cast<Item_cond *>(cond)->argument_list());
      while (Item *part = it++) and_parts(part, parts);
      return;
    }
    parts->push_back(cond);
  }

  /** The tables that a match of an operand of an outer join needs: its
      tables that no outer join in it NULL-extends. */
  table_map needed_by(const Table_ref *operand) const {
    table_map res = 0;
    for (const Table_ref *leaf : m_leaves) {
      const Table_ref *tr = leaf;
      while (tr != nullptr && tr != operand && !tr->outer_join)
        tr = tr->embedding;
      if (tr == operand) res |= leaf->map();
    }
    return res;
  }

  /** The tables that decide which rows of the given ones are joined to each
      other: without the others, the join has the same rows of these. */
  table_map closure(table_map tables) const {
    for (;;) {
      const table_map before = tables;
      for (const Table_ref *leaf : m_leaves) {
        if ((tables & leaf->map()) == 0) continue;
        for (const Table_ref *tr = leaf; tr != nullptr; tr = tr->embedding) {
          if (tr->join_cond() != nullptr)
            tables |= tr->join_cond()->used_tables() & m_all;
          if (tr->outer_join) tables |= needed_by(tr);
        }
      }
      if (tables == before) return tables;
    }
  }

  /** The parts of the ON condition of an operand that a row of the target
      has to satisfy to matter. */
  std::vector<Item *> conditions(const Table_ref *operand,
                                 const Table_ref *target) const {
    std::vector<Item *> all, res;
    and_parts(operand->join_cond(), &all);
    const table_map own = target->map();
    for (Item *part : all)
      if (operand == target || !in_nest(target, operand) ||
          (part->used_tables() & own) == 0 ||
          (part->not_null_tables() & own) != 0)
        res.push_back(part);
    return res;
  }

  /** Make link_from and link_where.  @return the tables in them */
  table_map link(size_t instance, size_t root, Mview_table *mt) {
    const Table_ref *target = m_leaves[instance];
    table_map tables = target->map();
    std::vector<Item *> where;
    for (table_map before = 0; tables != before;) {
      before = tables;
      for (const Table_ref *leaf : m_leaves) {
        if ((tables & leaf->map()) == 0) continue;
        for (const Table_ref *tr = leaf; tr != nullptr; tr = tr->embedding)
          for (const Item *part : conditions(tr, target))
            tables |= part->used_tables() & m_all;
      }
      /* the ON conditions of inner joins were moved to the WHERE */
      for (Item *part : m_where) {
        const table_map used = part->used_tables() & m_all;
        if ((used & tables) == 0 || (used & ~m_kept) != 0 ||
            std::find(where.begin(), where.end(), part) != where.end())
          continue;
        where.push_back(part);
        tables |= used;
      }
    }
    tables |= m_leaves[root]->map();
    mt->link_from = "FROM " + print(m_qb->m_table_nest, tables, target);
    mt->link_where = print(where);
    return tables;
  }

  std::string print(const std::vector<Item *> &parts) const {
    std::string res;
    for (const Item *part : parts)
      res += (res.empty() ? "(" : " AND (") + print_item(m_thd, part) + ")";
    return res;
  }

  /** The operands of a join (they are in reverse order) that have some of
      the tables. */
  std::string print(const mem_root_deque<Table_ref *> &operands,
                    table_map tables, const Table_ref *target) const {
    std::string res;
    for (auto it = operands.rbegin(); it != operands.rend(); ++it) {
      const Table_ref *tr = *it;
      std::string text;
      for (size_t i = 0; i < m_leaves.size(); i++)
        if (m_leaves[i] == tr && (tables & tr->map()) != 0)
          text = std::string("`") + MVIEW_INTERNAL_PREFIX + "source$" + std::to_string(i) +
                 "` AS " + quote(tr->alias);
      if (tr->nested_join != nullptr) {
        text = print(tr->nested_join->m_tables, tables, target);
        if (!text.empty()) text = "(" + text + ")";
      }
      if (text.empty()) continue;
      const std::string on = print(conditions(tr, target));
      if (res.empty() && !tr->outer_join && on.empty()) {
        res = text;
        continue;
      }
      if (res.empty()) res = "(SELECT 1 AS `mv$one`) AS `mv$one`";
      res += (tr->outer_join ? " LEFT JOIN " : " JOIN ") + text + " ON " +
             (on.empty() ? "TRUE" : on);
    }
    return res;
  }
};

void build_links(THD *thd, Query_block *qb,
                 const std::vector<Table_ref *> &leaves,
                 const std::vector<Item *> &group_items, bool aggregate,
                 Mview_def *def) {
  Link_builder(thd, qb, leaves).build(group_items, aggregate, def);
}

/**
  The parts that join views and aggregate views share: the table
  instances, the columns they are referenced by, FROM and WHERE.

  Every column reference of the definition is made to print as
  `alias`.`column`, so that the maintenance can put another table with the
  same columns under the alias (see Mview_def::from_template).
*/
bool build_tables(THD *thd, Query_block *qb,
                  const std::vector<Item *> &group_items, bool aggregate,
                  Mview_def *def) {
  /* The definition, for SHOW CREATE VIEW, as a view prints it. */
  {
    StringBuffer<1024> buffer(sql_text_charset);
    thd->lex->unit->print(thd, &buffer, QT_TO_ARGUMENT_CHARSET);
    def->definition.assign(buffer.ptr(), buffer.length());
  }

  /* The table instances, in the order of the leaves of the join. */
  std::vector<Table_ref *> leaves;
  std::vector<std::vector<const Field *>> row_keys;
  bool root_found = false;
  for (Table_ref *tr = qb->leaf_tables; tr != nullptr; tr = tr->next_leaf) {
    Mview_table mt;
    mt.db = tr->db;
    mt.table = tr->table_name;
    mt.alias = tr->alias;
    mt.null_supplying = tr->is_inner_table_of_outer_join();
    mt.null_extension_read =
        mt.null_supplying && null_extension_read(qb, tr);
    for (const Mview_table &other : def->tables) {
      if (my_strcasecmp(table_alias_charset, other.alias.c_str(),
                        mt.alias.c_str()) == 0) {
        my_error(ER_NONUNIQ_TABLE, MYF(0), mt.alias.c_str());
        return true;
      }
    }
    if (!root_found && !mt.null_supplying) {
      def->root = def->tables.size();
      root_found = true;
    }
    std::vector<const Field *> key_fields = row_key(tr->table, aggregate);
    for (const Field *field : key_fields) {
      mt.pk_columns.emplace_back(field->field_name);
      mt.pk_ordinals.push_back(0);  // see mview_fill_pk_ordinals()
    }
    if (!aggregate) manual_only_row_key(tr, key_fields, def);
    def->tables.push_back(std::move(mt));
    leaves.push_back(tr);
    row_keys.push_back(std::move(key_fields));
  }
  if (!root_found)
    return unsupported("every table is on the inner side of an outer join");

  /* The referenced columns; they print as `alias`.`column` from now on. */
  std::vector<std::vector<bool>> referenced(leaves.size());
  for (size_t i = 0; i < leaves.size(); i++) {
    const TABLE *table = leaves[i]->table;
    referenced[i].assign(table->s->fields, false);
    for (const Field *field : row_keys[i])
      referenced[i][field->field_index()] = true;
  }
  bool foreign_column = false;
  auto collect = [&](Item *root) -> bool {
    if (root == nullptr) return false;
    WalkItem(root, enum_walk::PREFIX, [&](Item *item) -> bool {
      if (item->type() != Item::FIELD_ITEM) return false;
      Item_field *field = down_cast<Item_field *>(item);
      size_t i = 0;
      while (i < leaves.size() && leaves[i]->table != field->field->table) i++;
      if (i == leaves.size()) {
        foreign_column = true;
        return true;
      }
      referenced[i][field->field->field_index()] = true;
      field->db_name = nullptr;
      return false;
    });
    return foreign_column;
  };
  for (Item *item : qb->visible_fields()) collect(item);
  for (Item *item : group_items) collect(item);
  for (ORDER *order = qb->order_list.first; order != nullptr;
       order = order->next)
    collect(*order->item);
  collect(qb->where_cond());
  for_each_join_condition(qb->m_table_nest, collect);
  if (foreign_column) return unsupported("a column of an unknown table");
  for (size_t i = 0; i < leaves.size(); i++) {
    const TABLE *table = leaves[i]->table;
    for (uint f = 0; f < table->s->fields; f++) {
      if (referenced[i][f])
        def->tables[i].ref_columns.emplace_back(table->field[f]->field_name);
    }
    def->tables[i].ref_ordinals.assign(def->tables[i].ref_columns.size(), 0);
  }

  /* FROM, and FROM with placeholders for the tables. */
  for (int pass = 0; pass < 2; pass++) {
    struct Saved {
      const char *db, *table_name;
      size_t db_length, table_name_length;
    };
    std::vector<Saved> saved;
    std::vector<std::string> sources;
    if (pass == 1) {
      sources.reserve(leaves.size());
      for (size_t i = 0; i < leaves.size(); i++) {
        Table_ref *tr = leaves[i];
        saved.push_back(
            {tr->db, tr->table_name, tr->db_length, tr->table_name_length});
        sources.push_back(std::string(MVIEW_INTERNAL_PREFIX) + "source$" +
                          std::to_string(i));
        tr->db = "";
        tr->db_length = 0;
        tr->table_name = sources.back().c_str();
        tr->table_name_length = sources.back().length();
      }
    }
    StringBuffer<1024> buffer(sql_text_charset);
    qb->print_from_clause(thd, &buffer, QT_TO_ARGUMENT_CHARSET);
    for (size_t i = 0; i < saved.size(); i++) {
      Table_ref *tr = leaves[i];
      tr->db = saved[i].db;
      tr->db_length = saved[i].db_length;
      tr->table_name = saved[i].table_name;
      tr->table_name_length = saved[i].table_name_length;
    }
    const std::string from(buffer.ptr(), buffer.length());
    const size_t start = from.find("from ");
    if (start == std::string::npos) return unsupported("no FROM clause");
    (pass == 0 ? def->from_sql : def->from_template) =
        "FROM " + from.substr(start + 5);
  }
  if (qb->where_cond() != nullptr)
    def->where_sql = print_item(thd, qb->where_cond());

  build_links(thd, qb, leaves, group_items, aggregate, def);

  /* ORDER BY.  A constant orders nothing, and a number would be a position
     in the generated statements. */
  bool first = true;
  for (ORDER *order = qb->order_list.first; order != nullptr;
       order = order->next) {
    Item *item = *order->item;
    if (item->const_item()) continue;
    const bool descending = order->direction == ORDER_DESC;
    def->order_sql += (first ? "" : ", ") + print_item(thd, item) +
                      (descending ? " DESC" : "");
    if (first && item->real_item()->type() == Item::FIELD_ITEM) {
      const Field *field = down_cast<Item_field *>(item->real_item())->field;
      if (field->table == leaves[def->root]->table) {
        def->order_column = field->field_name;
        def->order_descending = descending;
      }
    }
    first = false;
  }
  return false;
}

/** The layout and the metadata of a join view. */
bool build_join_view(THD *thd, Table_ref *view, Query_block *qb, bool warp,
                     Mview_def *def, Mview_build *build) {
  if (user_column_names(view, qb, &build->user_columns)) return true;

  TABLE_SHARE share;
  init_tmp_table_share(thd, &share, "", 0, "", "", nullptr);
  TABLE tmp_table;
  tmp_table.s = &share;
  tmp_table.set_not_started();

  /* The user columns. */
  def->detail_select = "SELECT ";
  /* The user columns that are a column of a table instance, as they are */
  struct Plain_column {
    const Field *base;
    const std::string *name;
    std::string type;
  };
  std::vector<Plain_column> plain_columns;
  size_t pos = 0;
  for (Item *item : qb->visible_fields()) {
    const std::string &name = build->user_columns[pos];
    Field *field = result_field(thd, item, &tmp_table);
    if (field == nullptr) return true;
    const std::string type = column_type(field, warp);
    build->column_definitions.push_back(column_definition(name, type, false));
    if (item->real_item()->type() == Item::FIELD_ITEM) {
      const Field *base = down_cast<Item_field *>(item->real_item())->field;
      if (base != nullptr) plain_columns.push_back({base, &name, type});
    }
    if (pos != 0) {
      def->detail_select += ", ";
      def->detail_columns += ", ";
    }
    def->detail_select += print_item(thd, item) + " AS " + quote(name);
    def->detail_columns += quote(name);
    pos++;
  }

  /* The key columns: the row key of every table instance, in a column of the user that is exactly the column
     of the instance, else in an INVISIBLE column. */
  size_t instance = 0;
  for (Table_ref *tr = qb->leaf_tables; tr != nullptr;
       tr = tr->next_leaf, instance++) {
    Mview_table &mt = def->tables[instance];
    const TABLE *table = tr->table;
    const std::vector<const Field *> key_fields = row_key(table, false);
    assert(key_fields.size() == mt.pk_columns.size());
    std::vector<std::string> index_columns;
    for (size_t part = 0; part < key_fields.size(); part++) {
      const Field *field = key_fields[part];
      const std::string type = column_type(field, warp);
      std::string key_column;
      for (const Plain_column &plain : plain_columns) {
        if (plain.base->table == table &&
            plain.base->field_index() == field->field_index() &&
            plain.type == type) {
          key_column = *plain.name;
          break;
        }
      }
      if (key_column.empty()) {
        key_column = std::string(MVIEW_INTERNAL_PREFIX) + "pk" +
                     std::to_string(instance) + "_" + std::to_string(part);
        build->column_definitions.push_back(
            column_definition(key_column, type, true));
        def->detail_select += ", " + quote(mt.alias) + "." +
                              quote(field->field_name) + " AS " +
                              quote(key_column);
        def->detail_columns += ", " + quote(key_column);
      }
      mt.key_columns.push_back(key_column);
      index_columns.push_back(quote(key_column));
    }
    /* The first columns of the key that can be indexed narrow the rows down
       just as well. */
    size_t indexed = key_fields.size();
    while (indexed > 0 &&
           !indexable(std::vector<const Field *>(key_fields.begin(),
                                                 key_fields.begin() + indexed),
                      warp))
      indexed--;
    if (indexed > 0) {
      std::string columns;
      for (size_t k = 0; k < indexed; k++)
        columns += (k ? ", " : "") + index_columns[k];
      build->index_definitions.push_back(
          "KEY " +
          quote(std::string(MVIEW_INTERNAL_PREFIX) + "ix_pk" +
                std::to_string(instance)) +
          " (" + columns + ")");
    }
  }

  /* An INVISIBLE AUTO_INCREMENT PRIMARY KEY: the statements that fill the
     view never name it (detail_columns), the engine numbers the rows. */
  build->column_definitions.push_back(
      quote(std::string(MVIEW_INTERNAL_PREFIX) + "row_id") +
      " bigint unsigned NOT NULL AUTO_INCREMENT INVISIBLE PRIMARY KEY");
  return false;
}

/* ------------------------------------------------------------------ */
/* Aggregate views                                                     */
/* ------------------------------------------------------------------ */

/** An item that prints as a piece of SQL: a column of the view table, or
    the value of an aggregate function computed from such columns. */
class Item_mview_sql final : public Item_null {
 public:
  explicit Item_mview_sql(LEX_CSTRING sql) : m_sql(sql) {}
  void print(const THD *, String *str, enum_query_type) const override {
    str->append(m_sql.str, m_sql.length);
  }

 private:
  LEX_CSTRING m_sql;  ///< In the memory of the statement.
};

/**
  Builds the layout of an aggregate view: the group columns, the row count,
  the aggregate states, and the user columns as generated columns over
  those.
*/
class Aggregate_builder {
 public:
  Aggregate_builder(THD *thd, bool warp, const std::vector<Item *> &group_items,
                    Mview_def *def, TABLE *tmp_table)
      : m_thd(thd),
        m_warp(warp),
        m_group_items(group_items),
        m_def(def),
        m_tmp_table(tmp_table) {}

  /**
    The expression of the generated column of a select expression: the
    expression, with the GROUP BY expressions and the aggregate functions
    in it replaced by columns of the view table.  The arguments of the
    functions of the expression are replaced in place.

    @returns the new expression, nullptr on error (reported)
  */
  Item *rewrite(Item *item) {
    for (size_t i = 0; i < m_group_items.size(); i++) {
      if (item == m_group_items[i] || item->eq(m_group_items[i]) ||
          item->real_item() == m_group_items[i]->real_item())
        return sql_item(quote(m_def->view_group_columns[i]));
    }
    switch (item->type()) {
      case Item::SUM_FUNC_ITEM:
        return finalise(down_cast<Item_sum *>(item));
      case Item::REF_ITEM:
        return rewrite(down_cast<Item_ref *>(item)->ref_item());
      case Item::FIELD_ITEM: {
        const std::string what =
            "column " + print_item(m_thd, item) +
            " must be a GROUP BY expression or inside an aggregate function";
        unsupported(what.c_str());
        return nullptr;
      }
      case Item::COND_ITEM: {
        List_iterator<Item> it(*down_cast<Item_cond *>(item)->argument_list());
        while (Item *arg = it++) {
          Item *replacement = rewrite(arg);
          if (replacement == nullptr) return nullptr;
          if (replacement != arg) it.replace(replacement);
        }
        return item;
      }
      case Item::FUNC_ITEM: {
        Item_func *func = down_cast<Item_func *>(item);
        Item **args = func->arguments();
        for (uint i = 0; i < func->argument_count(); i++) {
          Item *replacement = rewrite(args[i]);
          if (replacement == nullptr) return nullptr;
          args[i] = replacement;
        }
        return item;
      }
      default:
        break;
    }
    /* A constant stays; anything else that has columns is not known. */
    const bool has_columns =
        WalkItem(item, enum_walk::PREFIX, [](Item *sub) -> bool {
          return sub->type() == Item::FIELD_ITEM ||
                 sub->type() == Item::SUM_FUNC_ITEM;
        });
    if (has_columns) {
      unsupported("this kind of expression over GROUP BY expressions and "
                  "aggregate functions");
      return nullptr;
    }
    return item;
  }

  const std::vector<std::string> &state_definitions() const {
    return m_state_definitions;
  }

 private:
  Item *sql_item(const std::string &sql) {
    const char *text = m_thd->strmake(sql.data(), sql.size());
    if (text == nullptr) return nullptr;
    return new (m_thd->mem_root) Item_mview_sql({text, sql.size()});
  }

  /** The state of a kind and an argument; made if there is none yet. */
  int state(Mview_agg_state::Kind kind, const std::string &arg_sql,
            const std::string &full_sql, const std::string &type,
            int count_state) {
    for (size_t i = 0; i < m_def->states.size(); i++) {
      if (m_def->states[i].kind == kind && m_def->states[i].full_sql == full_sql)
        return static_cast<int>(i);
    }
    Mview_agg_state s;
    s.kind = kind;
    s.column = std::string(MVIEW_INTERNAL_PREFIX) + "s" +
               std::to_string(m_def->states.size());
    s.arg_sql = arg_sql;
    s.full_sql = full_sql;
    s.count_state = count_state;
    m_state_definitions.push_back(column_definition(s.column, type, true));
    m_def->states.push_back(std::move(s));
    return static_cast<int>(m_def->states.size() - 1);
  }

  const std::string &column(int state_index) const {
    return m_def->states[state_index].column;
  }

  int count_state(const std::string &arg_sql) {
    return state(Mview_agg_state::COUNT, arg_sql, "count(" + arg_sql + ")",
                 "bigint", -1);
  }

  /** SUM(arg), of the type that SUM() gives, paired with COUNT(arg). */
  int sum_state(Item *arg, const std::string &arg_sql) {
    const int count = count_state(arg_sql);
    std::string type = "double";
    if (arg->result_type() == INT_RESULT ||
        arg->result_type() == DECIMAL_RESULT) {
      const uint precision = std::min<uint>(
          arg->decimal_precision() + DECIMAL_LONGLONG_DIGITS,
          DECIMAL_MAX_PRECISION);
      const uint scale = std::min<uint>(arg->decimals, DECIMAL_MAX_SCALE);
      type = "decimal(" + std::to_string(precision) + "," +
             std::to_string(scale) + ")";
    }
    const int sum = state(Mview_agg_state::SUM, arg_sql,
                          "sum(" + arg_sql + ")", type, count);
    m_def->states[sum].approximate = type == "double";
    return sum;
  }

  /** The value of an aggregate function from the columns of the view. */
  Item *finalise(Item_sum *sum) {
    const std::string full_sql = print_item(m_thd, sum);
    const bool one_arg = sum->argument_count() == 1;
    Item *arg = one_arg ? sum->get_arg(0) : nullptr;
    const std::string arg_sql = one_arg ? print_item(m_thd, arg) : "";
    switch (sum->sum_func()) {
      case Item_sum::COUNT_FUNC:
        if (!one_arg || sum->has_with_distinct()) break;
        /* COUNT(*), COUNT(1): the number of rows. */
        if (arg->const_item() && !arg->is_nullable())
          return sql_item(quote(m_def->count_column));
        return sql_item(quote(column(count_state(arg_sql))));
      case Item_sum::SUM_FUNC:
        if (!one_arg || sum->has_with_distinct()) break;
        return sql_item(quote(column(sum_state(arg, arg_sql))));
      case Item_sum::AVG_FUNC: {
        if (!one_arg || sum->has_with_distinct()) break;
        const int s = sum_state(arg, arg_sql);
        const int c = m_def->states[s].count_state;
        return sql_item("(" + quote(column(s)) + " / nullif(" +
                        quote(column(c)) + ",0))");
      }
      case Item_sum::MIN_FUNC:
      case Item_sum::MAX_FUNC: {
        if (!one_arg) break;
        Field *field = result_field(m_thd, sum, m_tmp_table);
        if (field == nullptr) return nullptr;
        const bool is_min = sum->sum_func() == Item_sum::MIN_FUNC;
        /* the column would compare the values in another way */
        if (m_warp && warp_collation_differs(field)) break;
        /* the text of a JSON value compares in another way */
        if (field->type() == MYSQL_TYPE_JSON) break;
        const std::string value_sql = exact_sql(field, arg_sql);
        return sql_item(quote(column(state(
            is_min ? Mview_agg_state::MIN : Mview_agg_state::MAX, value_sql,
            std::string(is_min ? "min(" : "max(") + value_sql + ")",
            column_type(field, m_warp,
                        internal_collation(m_thd, sum->get_arg(0), field)),
            -1))));
      }
      case Item_sum::STD_FUNC:
      case Item_sum::VARIANCE_FUNC: {
        /* The variance and the standard deviation of exact numbers, from
           the number of the values, their sum and the sum of their
           squares: n * SUM(x * x) - SUM(x) * SUM(x) is exact, and it is
           divided by n * n (of the population) or n * (n - 1) (of a
           sample).  The three states are changed by adding the changes of
           the rows, the base tables are not read.  Not for FLOAT and
           DOUBLE values (the difference of two large sums loses the
           digits of a small variance), and not for numbers so long that
           the sums do not fit a DECIMAL: these are computed again. */
        if (!one_arg || sum->has_with_distinct()) break;
        if (arg->result_type() != INT_RESULT &&
            arg->result_type() != DECIMAL_RESULT)
          break;
        const uint digits = arg->decimal_precision();
        if (digits > 13) break;
        const uint scale = std::min<uint>(arg->decimals, DECIMAL_MAX_SCALE);
        const int s = sum_state(arg, arg_sql);
        const int c = m_def->states[s].count_state;
        const std::string square = "((" + arg_sql + ") * (" + arg_sql + "))";
        const int q = state(
            Mview_agg_state::SUM, square, "sum(" + square + ")",
            "decimal(" + std::to_string(2 * digits + DECIMAL_LONGLONG_DIGITS) +
                "," + std::to_string(std::min<uint>(2 * scale, DECIMAL_MAX_SCALE)) +
                ")",
            c);
        const bool sample = down_cast<Item_sum_variance *>(sum)->sample != 0;
        const std::string n = quote(column(c));
        const std::string variance =
            "(case when " + n + (sample ? " > 1" : " > 0") + " then cast((" +
            n + " * " + quote(column(q)) + ") - (" + quote(column(s)) + " * " +
            quote(column(s)) + ") as double) / (cast(" + n + " as double) * " +
            (sample ? "(" + n + " - 1)" : n) + ") end)";
        return sql_item(sum->sum_func() == Item_sum::STD_FUNC
                            ? "sqrt" + variance
                            : variance);
      }
      default:
        break;
    }
    /* Any other aggregate function: its value is stored and recomputed. */
    Field *field = result_field(m_thd, sum, m_tmp_table);
    if (field == nullptr) return nullptr;
    return sql_item(quote(column(state(Mview_agg_state::RECOMPUTE, arg_sql,
                                       field->type() == MYSQL_TYPE_JSON
                                           ? "cast(" + full_sql + " as char)"
                                           : exact_sql(field, full_sql),
                                       column_type(field, m_warp),
                                       -1))));
  }

  THD *m_thd;
  bool m_warp;
  const std::vector<Item *> &m_group_items;
  Mview_def *m_def;
  TABLE *m_tmp_table;
  std::vector<std::string> m_state_definitions;
};

/**
  The PRIMARY KEY of the table of a hidden view with one row per group: a view
  that reads the table finds its rows by it.  It is the group columns if they
  are NOT NULL and the engine can index them, else an INVISIBLE column with a
  digest of their values.  The statements that fill and maintain the view do
  not name that column, they only insert and delete rows.
  @param first  the definition of the first group column
  @retval true  the group columns are the key
*/
bool group_primary_key(const std::vector<const Field *> &fields, bool not_null,
                       bool warp, size_t first, const Mview_def &def,
                       Mview_build *build) {
  size_t length = 0;
  for (const Field *field : fields) {
    length += field->pack_length() + 3;
    if (field->result_type() == REAL_RESULT) not_null = false;
  }
  /* every engine has keys of this length */
  if (not_null && length <= 750 && indexable(fields, warp)) {
    std::string columns;
    for (size_t i = 0; i < fields.size(); i++) {
      const std::string &name = def.view_group_columns[i];
      columns += (i == 0 ? "" : ", ") + quote(name);
      std::string &definition = build->column_definitions[first + i];
      definition.replace(definition.rfind(" NULL"), 5, " NOT NULL");
    }
    build->index_definitions.push_back("PRIMARY KEY (" + columns + ")");
    return true;
  }
  std::string values;
  for (size_t i = 0; i < fields.size(); i++)
    values += ", ifnull(" +
              digest_part(fields[i], quote(def.view_group_columns[i])) +
              ", '-')";
  build->column_definitions.push_back(
      quote(std::string(MVIEW_INTERNAL_PREFIX) + "key") +
      " varchar(64) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin GENERATED "
      "ALWAYS AS (" +
      (values.empty() ? "''" : "sha2(concat_ws(','" + values + "), 256)") +
      ") STORED NOT NULL INVISIBLE PRIMARY KEY");
  return false;
}

/** The layout and the metadata of an aggregate view. */
bool build_aggregate_view(THD *thd, Table_ref *view, Query_block *qb, bool warp,
                          const std::vector<Item *> &group_items,
                          Mview_def *def, Mview_build *build) {
  if (user_column_names(view, qb, &build->user_columns)) return true;

  def->is_aggregate = true;
  def->state_db = def->db;
  def->state_name = state_table_name(def->name);
  if (def->state_name.empty()) {
    my_error(ER_TOO_LONG_IDENT, MYF(0), def->name.c_str());
    return true;
  }
  def->count_column = std::string(MVIEW_INTERNAL_PREFIX) + "count";

  TABLE_SHARE share;
  init_tmp_table_share(thd, &share, "", 0, "", "", nullptr);
  TABLE tmp_table;
  tmp_table.s = &share;
  tmp_table.set_not_started();

  /* The group columns and their index. */
  std::vector<const Field *> group_fields;
  std::string index_columns;
  const size_t first = build->column_definitions.size();
  bool not_null = !group_items.empty();
  for (size_t i = 0; i < group_items.size(); i++) {
    const std::string name =
        std::string(MVIEW_INTERNAL_PREFIX) + "g" + std::to_string(i);
    Field *field = result_field(thd, group_items[i], &tmp_table);
    if (field == nullptr) return true;
    if (warp && warp_collation_differs(field))
      manual_only_collation(field, "GROUP BY or DISTINCT of a string", def);
    def->group_exprs.push_back(
        exact_sql(field, print_item(thd, group_items[i])));
    def->view_group_columns.push_back(name);
    build->column_definitions.push_back(
        column_definition(name,
                          column_type(field, warp,
                                      internal_collation(thd, group_items[i],
                                                         field)),
                          true));
    not_null = not_null && never_null(group_items[i], def->tables);
    group_fields.push_back(field);
    if (i != 0) index_columns += ", ";
    index_columns += quote(name);
  }
  const bool is_key =
      !def->owner.empty() &&
      group_primary_key(group_fields, not_null, warp, first, *def, build);
  if (!is_key && indexable(group_fields, warp))
    build->index_definitions.push_back(
        "KEY " + quote(std::string(MVIEW_INTERNAL_PREFIX) + "ix_group") +
        " (" + index_columns + ")");
  build->column_definitions.push_back(
      column_definition(def->count_column, "bigint", true));

  /*
    The user columns: their types first, from the expressions as they are;
    then the expressions over the columns of the view.
  */
  std::vector<std::string> types;
  for (Item *item : qb->visible_fields()) {
    Field *field = result_field(thd, item, &tmp_table);
    if (field == nullptr) return true;
    types.push_back(column_type(field, warp));
  }
  Aggregate_builder builder(thd, warp, group_items, def, &tmp_table);
  std::vector<std::string> user_definitions;
  size_t pos = 0;
  for (Item *item : qb->visible_fields()) {
    Item *expr = builder.rewrite(item);
    if (expr == nullptr) return true;
    user_definitions.push_back(
        quote(build->user_columns[pos]) + " " + types[pos] +
        " GENERATED ALWAYS AS (" +
        print_item(thd, expr,
                   enum_query_type(QT_TO_ARGUMENT_CHARSET | QT_NO_DB |
                                   QT_NO_TABLE)) +
        ") STORED NULL");
    pos++;
  }
  /* The order over the columns of the view; an aggregate function that is
     only in ORDER BY gets a state of its own. */
  for (ORDER *order = qb->order_list.first; order != nullptr;
       order = order->next) {
    if ((*order->item)->const_item()) continue;
    Item *expr = builder.rewrite(*order->item);
    if (expr == nullptr) return true;
    def->order_view_sql +=
        (def->order_view_sql.empty() ? "" : ", ") +
        print_item(thd, expr,
                   enum_query_type(QT_TO_ARGUMENT_CHARSET | QT_NO_DB |
                                   QT_NO_TABLE)) +
        (order->direction == ORDER_DESC ? " DESC" : "");
  }
  for (const std::string &state : builder.state_definitions())
    build->column_definitions.push_back(state);
  for (const std::string &user : user_definitions)
    build->column_definitions.push_back(user);

  /* Deltas can be added if no row is NULL-extended and every state is one
     that can be added to. */
  def->delta_capable = true;
  for (const Mview_table &mt : def->tables)
    if (mt.null_supplying) def->delta_capable = false;
  for (const Mview_agg_state &state : def->states)
    if (state.kind == Mview_agg_state::RECOMPUTE) def->delta_capable = false;
  return false;
}

/* ------------------------------------------------------------------ */
/* Filling the view                                                    */
/* ------------------------------------------------------------------ */

/** The statement that computes all the rows of the view. */
std::string insert_statement(const Mview_def &def) {
  std::string sql = "INSERT INTO " + qualified(def.db, def.name) + " (";
  if (!def.is_aggregate) {
    sql += def.detail_columns + ") " + def.detail_select;
  } else {
    std::string select;
    for (size_t i = 0; i < def.group_exprs.size(); i++) {
      sql += quote(def.view_group_columns[i]) + ", ";
      select += def.group_exprs[i] + ", ";
    }
    sql += quote(def.count_column);
    select += "count(0)";
    for (const Mview_agg_state &state : def.states) {
      sql += ", " + quote(state.column);
      select += ", " + state.full_sql;
    }
    sql += ") SELECT " + select;
  }
  sql += " " + def.from_sql;
  if (!def.where_sql.empty()) sql += " WHERE " + def.where_sql;
  for (size_t i = 0; i < def.group_exprs.size(); i++)
    sql += (i == 0 ? " GROUP BY " : ", ") + def.group_exprs[i];
  if (!def.order_sql.empty()) sql += " ORDER BY " + def.order_sql;
  return sql;
}

std::string string_literal(const std::string &text) {
  std::string res = "'";
  for (const char c : text) {
    if (c == '\'' || c == '\\') res.push_back('\\');
    res.push_back(c);
  }
  res.push_back('\'');
  return res;
}

/* ------------------------------------------------------------------ */
/* Filling a join view in parallel                                     */
/* ------------------------------------------------------------------ */

/*
  The rows of a join view are divided by ranges of an integer column of its
  root table: every row of the view has exactly one row of the root (it is
  never NULL-extended), so the ranges divide the rows of the view.  Sessions
  of their own fill the ranges, each in one transaction; when all of them
  are done they all commit, or all roll back.  While they run the statement
  holds the view with MDL_SHARED_UPGRADABLE instead of MDL_EXCLUSIVE (no
  other DDL; the sessions can write to it) and the base tables with
  MDL_SHARED_READ_ONLY as before (the sessions can read them, nobody can
  change them).  Readers of the view see no rows of the sessions before
  they commit.
*/

using Wide = __int128;

}  // namespace

ulonglong mview_populate_parallel = 0;
ulonglong mview_populate_sessions = 0;

namespace {

bool parse_wide(const std::string &text, Wide *value) {
  size_t i = 0;
  const bool negative = !text.empty() && text[0] == '-';
  if (negative) i = 1;
  if (i >= text.size()) return true;
  Wide v = 0;
  for (; i < text.size(); i++) {
    if (text[i] < '0' || text[i] > '9') return true;
    v = v * 10 + (text[i] - '0');
  }
  *value = negative ? -v : v;
  return false;
}

std::string wide_string(Wide value) {
  if (value == 0) return "0";
  const bool negative = value < 0;
  unsigned __int128 u = negative ? -static_cast<unsigned __int128>(value)
                                 : static_cast<unsigned __int128>(value);
  std::string text;
  while (u != 0) {
    text.push_back(static_cast<char>('0' + static_cast<int>(u % 10)));
    u /= 10;
  }
  if (negative) text.push_back('-');
  std::reverse(text.begin(), text.end());
  return text;
}

/**
  Conditions that divide the rows of a join view into at most `parts`
  ranges of an integer column of its root table (the first of its row key,
  else of the columns the view references), plus the rows where the column
  is NULL.  Empty if there is no such column or it has too few values.

  A view with ORDER BY is divided by its first ORDER BY column, in that
  order: every session sorts the rows of its ranges.
*/
bool split_rows(Internal_session *session, const Mview_def &def, size_t parts,
                std::vector<std::string> *conditions) {
  conditions->clear();
  const Mview_table &root = def.tables[def.root];
  THD *thd = session->thd();
  const dd::Table *table = nullptr;
  if (thd->dd_client()->acquire(root.db.c_str(), root.table.c_str(), &table))
    return true;
  if (table == nullptr) return false;
  auto is_integer = [&](const std::string &name) {
    for (const dd::Column *column : table->columns()) {
      if (my_strcasecmp(system_charset_info, column->name().c_str(),
                        name.c_str()) != 0)
        continue;
      if (column->is_virtual()) return false;
      switch (column->type()) {
        case dd::enum_column_types::TINY:
        case dd::enum_column_types::SHORT:
        case dd::enum_column_types::INT24:
        case dd::enum_column_types::LONG:
        case dd::enum_column_types::LONGLONG:
          return true;
        default:
          return false;
      }
    }
    return false;
  };
  std::string column;
  const std::vector<std::string> order_columns{def.order_column};
  const bool ordered = !def.order_sql.empty();
  for (const std::vector<std::string> *names :
       {ordered ? &order_columns : &root.pk_columns,
        ordered ? &order_columns : &root.ref_columns}) {
    for (const std::string &name : *names) {
      if (is_integer(name)) {
        column = name;
        break;
      }
    }
    if (!column.empty()) break;
  }
  if (column.empty()) return false;

  std::vector<std::vector<std::pair<bool, std::string>>> rows;
  /* as text: the internal protocol stores numbers in binary */
  if (session->query("SELECT CAST(MIN(" + quote(column) +
                         ") AS CHAR), CAST(MAX(" + quote(column) +
                         ") AS CHAR) FROM " + qualified(root.db, root.table),
                     &rows))
    return true;
  Wide low, high;
  if (rows.size() != 1 || rows[0].size() != 2 || rows[0][0].first ||
      rows[0][1].first || parse_wide(rows[0][0].second, &low) ||
      parse_wide(rows[0][1].second, &high) || high < low)
    return false;
  const Wide span = high - low + 1;
  const Wide n = std::min<Wide>(span, static_cast<Wide>(parts));
  if (n < 2) return false;
  /* where the ranges start */
  std::vector<Wide> starts;
  if (ordered && span <= 1000000) {
    /* The values of a column that rows are sorted by (dates as numbers, for
       example) have gaps: ranges of about as many rows. */
    if (session->query("SELECT CAST(" + quote(column) +
                           " AS CHAR), CAST(COUNT(*) AS CHAR) FROM " +
                           qualified(root.db, root.table) + " GROUP BY " +
                           quote(column),
                       &rows))
      return true;
    std::map<Wide, Wide> counts;
    Wide total = 0;
    for (const auto &row : rows) {
      Wide value, count;
      if (row.size() != 2 || row[0].first) continue;
      if (parse_wide(row[0].second, &value) ||
          parse_wide(row[1].second, &count))
        return false;
      counts[value] += count;
      total += count;
    }
    Wide before = 0;
    for (const auto &value : counts) {
      if (starts.empty())
        starts.push_back(low);
      else if (before * n >= total * static_cast<Wide>(starts.size()))
        starts.push_back(value.first);
      before += value.second;
    }
    if (starts.size() < 2) return false;
  } else {
    for (Wide i = 0; i < n; i++) starts.push_back(low + span * i / n);
  }
  const std::string ref = quote(root.alias) + "." + quote(column);
  if (ordered) conditions->push_back(ref + " IS NULL");
  for (size_t i = 0; i < starts.size(); i++) {
    if (i + 1 < starts.size())
      conditions->push_back(ref + " >= " + wide_string(starts[i]) + " AND " +
                            ref + " < " + wide_string(starts[i + 1]));
    else
      conditions->push_back(ref + " >= " + wide_string(starts[i]) + " AND " +
                            ref + " <= " + wide_string(high));
  }
  if (!ordered)
    conditions->push_back(ref + " IS NULL");
  else if (def.order_descending)
    std::reverse(conditions->begin(), conditions->end());
  return false;
}

/** What the sessions that fill a view share. */
bool start_warp_snapshot(THD *thd);

/** Identifies the fills of views. */
std::atomic<ulonglong> next_fill{1};
/** The fill that this thread is a session of. */
thread_local ulonglong current_fill = 0;

struct Populate_work {
  const ulonglong fill{next_fill++};
  /// INSERT ... SELECT ... WHERE [(<where>) AND ]: a condition follows.
  std::string statement;
  std::vector<std::string> conditions;
  /// after the condition: ORDER BY
  std::string order;
  ulong lock_wait_timeout{0};
  ulong sort_buffer_size{0};
  /// Every session reads a WARP snapshot that it starts before it fills
  /// anything; the caller lets writers in when no session is pending.
  bool snapshot{false};
  size_t snapshots_pending{0};
  /**
    The metadata locks of the statement on the view and its tables.  Each
    session gets its own from them (MDL_context::clone_ticket) before it
    fills anything: a lock that it had to ask for would wait behind a DROP or
    an ALTER of another session, which waits for the statement, which waits
    for the sessions.
  */
  std::vector<std::pair<MDL_ticket *, enum_mdl_type>> locks;
  size_t locks_pending{0};
  std::atomic<size_t> next{0};
  std::atomic<bool> stop{false};

  std::mutex mutex;
  std::condition_variable changed;
  std::vector<THD *> sessions;  ///< to kill them
  size_t running{0};  ///< sessions that have not filled their ranges yet
  int decision{0};    ///< 1: commit, -1: roll back
  uint error{0};
  std::string message;

  void fail(uint code, const char *text) {
    std::lock_guard<std::mutex> guard(mutex);
    if (error == 0) {
      error = code != 0 ? code : ER_UNKNOWN_ERROR;
      message = text;
    }
    stop = true;
  }
  void fail(THD *thd) {
    if (thd->is_error())
      fail(thd->get_stmt_da()->mysql_errno(),
           thd->get_stmt_da()->message_text());
    else
      fail(ER_QUERY_INTERRUPTED, ER_THD(thd, ER_QUERY_INTERRUPTED));
  }
};

/** A session for a thread that fills a view, as the sessions of the
    maintenance daemon (storage/warp/warp_mview_daemon.cc). */
THD *make_populate_session(const void *stack_base, ulong lock_wait_timeout) {
  THD *thd = new (std::nothrow) THD;
  if (thd == nullptr) return nullptr;
  thd->set_new_thread_id();
  thd->thread_stack = static_cast<const char *>(stack_base);
  thd->store_globals();
  thd->set_command(COM_DAEMON);
  thd->system_thread = SYSTEM_THREAD_BACKGROUND;
  thd->get_protocol_classic()->set_client_capabilities(0);
  thd->security_context()->skip_grants();
  thd->get_protocol_classic()->init_net(nullptr);
  thd->init_query_mem_roots();
  lex_start(thd);
  thd->real_id = my_thread_self();
  thd->set_time();
  thd->variables.lock_wait_timeout = lock_wait_timeout;
  /* The view was empty and nobody else writes to it: the values that the
     engine generates for mv$row_id are unique, it does not have to lock and
     remember each of them until the end (ha_warp::unique_keys_are_generated). */
  thd->variables.option_bits |= OPTION_RELAXED_UNIQUE_CHECKS;
  /* as the session of the statement, see Internal_session */
  thd->variables.time_zone = my_tz_UTC;
  Global_THD_manager::get_instance()->add_thd(thd);
  return thd;
}

void destroy_populate_session(THD *thd) {
  thd->get_protocol_classic()->end_net();
  thd->release_resources();
  Global_THD_manager::get_instance()->remove_thd(thd);
  delete thd;
}

/** The locks of the statement for a session that fills the view. */
bool clone_locks(THD *thd, const Populate_work &work,
                 std::vector<MDL_ticket *> *tickets) {
  for (const auto &lock : work.locks) {
    MDL_request request;
    MDL_REQUEST_INIT_BY_KEY(&request, lock.first->get_key(), lock.second,
                            MDL_EXPLICIT);
    request.ticket = lock.first;
    if (thd->mdl_context.clone_ticket(&request)) return true;
    tickets->push_back(request.ticket);
  }
  return false;
}

/** A thread that fills ranges until there are none left, then waits for
    the decision to commit or roll back. */
void populate_worker(Populate_work *work) {
  my_thread_init();
  current_fill = work->fill;
  int stack_base;
  THD *thd = make_populate_session(&stack_base, work->lock_wait_timeout);
  if (thd == nullptr) {
    work->fail(ER_OUT_OF_RESOURCES, ER_DEFAULT(ER_OUT_OF_RESOURCES));
  } else {
    std::lock_guard<std::mutex> guard(work->mutex);
    work->sessions.push_back(thd);
  }
  bool failed = thd == nullptr;
  std::vector<MDL_ticket *> tickets;
  if (thd != nullptr && clone_locks(thd, *work, &tickets)) {
    failed = true;
    work->fail(thd);
  }
  {
    std::lock_guard<std::mutex> guard(work->mutex);
    work->locks_pending--;
    work->changed.notify_all();
  }
  if (thd != nullptr) {
    Internal_session session(thd);
    thd->variables.sortbuff_size = work->sort_buffer_size;
    /* one transaction for all the ranges */
    thd->variables.option_bits &= ~OPTION_AUTOCOMMIT;
    thd->variables.option_bits |= OPTION_NOT_AUTOCOMMIT;
    if (work->snapshot) {
      if (start_warp_snapshot(thd)) {
        failed = true;
        work->fail(thd);
      }
      std::lock_guard<std::mutex> guard(work->mutex);
      work->snapshots_pending--;
      work->changed.notify_all();
    }
    while (!work->stop && !failed) {
      const size_t i = work->next++;
      if (i >= work->conditions.size()) break;
      if (session.run(work->statement + "(" + work->conditions[i] + ")" +
                      work->order)) {
        failed = true;
        work->fail(thd);
        break;
      }
    }
    {
      std::unique_lock<std::mutex> guard(work->mutex);
      work->running--;
      work->changed.notify_all();
      work->changed.wait(guard, [work] { return work->decision != 0; });
    }
    const bool commit = work->decision > 0 && !failed;
    if (commit_or_rollback(thd, !commit) && commit) work->fail(thd);
    for (MDL_ticket *ticket : tickets) thd->mdl_context.release_lock(ticket);
  } else {
    std::lock_guard<std::mutex> guard(work->mutex);
    work->running--;
    if (work->snapshot) work->snapshots_pending--;
    work->changed.notify_all();
  }
  if (thd != nullptr) {
    {
      std::lock_guard<std::mutex> guard(work->mutex);
      work->sessions.erase(
          std::find(work->sessions.begin(), work->sessions.end(), thd));
    }
    destroy_populate_session(thd);
  }
  my_thread_end();
}

/**
  Fill an empty join view with mview_populate_threads sessions.

  @param[out] done  the view was filled (or the sessions failed); false
                    if it is for the caller to fill it alone
  @retval true error (reported); the rows are not committed, or only some
               of them if a commit failed
*/
bool populate_parallel(Internal_session *session, const Mview_def &def,
                       Mview_locks *locks, bool *done, bool snapshot) {
  *done = false;
  THD *thd = session->thd();
  size_t threads = thd->variables.mview_populate_threads;
  if (threads == 0)
    threads = std::min<size_t>(
        32, std::max<size_t>(1, std::thread::hardware_concurrency()));
  if (threads < 2 || def.is_aggregate || locks == nullptr) return false;
  MDL_ticket *ticket = locks->find(def.db, def.name);
  if (ticket == nullptr || ticket->get_type() != MDL_EXCLUSIVE) return false;

  Populate_work work;
  if (split_rows(session, def, threads * 8, &work.conditions)) return true;
  if (work.conditions.empty()) return false;
  *done = true;
  work.statement = "INSERT INTO " + qualified(def.db, def.name) + " (" +
                   def.detail_columns + ") " + def.detail_select + " " +
                   def.from_sql + " WHERE ";
  if (!def.where_sql.empty()) work.statement += "(" + def.where_sql + ") AND ";
  if (!def.order_sql.empty()) work.order = " ORDER BY " + def.order_sql;
  work.lock_wait_timeout = thd->variables.lock_wait_timeout;
  work.sort_buffer_size = thd->variables.sortbuff_size;
  const size_t workers = std::min(threads, work.conditions.size());
  work.snapshot = snapshot;
  work.snapshots_pending = snapshot ? workers : 0;

  work.locks.emplace_back(ticket, MDL_SHARED_WRITE);
  for (const Mview_table &t : def.tables)
    if (MDL_ticket *base = locks->find(t.db, t.table))
      work.locks.emplace_back(base, MDL_SHARED_READ);
  work.locks_pending = workers;
  static PSI_stage_info stage_filling = {0, "filling materialized view", 0,
                                         PSI_DOCUMENT_ME};
  THD_STAGE_INFO(thd, stage_filling);
  __atomic_fetch_add(&mview_populate_parallel, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add(&mview_populate_sessions, workers, __ATOMIC_RELAXED);
  std::vector<std::thread> pool;
  work.running = workers;
  try {
    for (size_t i = 0; i < workers; i++) pool.emplace_back(populate_worker, &work);
  } catch (...) {
    work.fail(ER_CANT_CREATE_THREAD, "cannot start a thread to fill the view");
    std::lock_guard<std::mutex> guard(work.mutex);
    work.running -= workers - pool.size();
    if (snapshot) work.snapshots_pending -= workers - pool.size();
    work.locks_pending -= workers - pool.size();
  }
  {
    std::unique_lock<std::mutex> guard(work.mutex);
    work.changed.wait(guard, [&work] { return work.locks_pending == 0; });
  }
  ticket->downgrade_lock(MDL_SHARED_UPGRADABLE);
  if (snapshot) {
    /* every session has its snapshot, as of the same moment: the base
       tables are still locked.  Writers may go on now. */
    {
      std::unique_lock<std::mutex> guard(work.mutex);
      work.changed.wait(guard, [&work] { return work.snapshots_pending == 0; });
    }
    if (locks->allow_writers(def.tables)) work.fail(thd);
  }
  {
    std::unique_lock<std::mutex> guard(work.mutex);
    while (work.running > 0) {
      work.changed.wait_for(guard, std::chrono::milliseconds(100));
      if (thd->killed && !work.stop) {
        work.stop = true;
        for (THD *worker : work.sessions) {
          mysql_mutex_lock(&worker->LOCK_thd_data);
          worker->awake(THD::KILL_QUERY);
          mysql_mutex_unlock(&worker->LOCK_thd_data);
        }
      }
    }
    work.decision = work.error == 0 && !thd->killed ? 1 : -1;
    work.changed.notify_all();
  }
  for (std::thread &worker : pool) worker.join();

  /* The statement has the view to itself again (REFRESH stores the
     definition, a failed CREATE drops the table). */
  const bool upgrade_failed = thd->mdl_context.upgrade_shared_lock(
      ticket, MDL_EXCLUSIVE, thd->variables.lock_wait_timeout);
  if (thd->killed) {
    thd->send_kill_message();
    return true;
  }
  if (work.error != 0) {
    my_message(work.error, work.message.c_str(), MYF(0));
    return true;
  }
  return upgrade_failed;
}

/**
  Empty the tables of the view and fill them from the base tables, on
  which the caller holds shared read-only metadata locks: the rows are
  exact as of the end of the binary log, which is recorded in the state
  table of an aggregate view.

  The rows are changed in the transaction of the statement, which the
  caller commits or rolls back (WARP empties with TRUNCATE, which commits:
  it does not reclaim the space of deleted rows otherwise).
*/
/**
  Start the WARP transaction of the session with a REPEATABLE READ snapshot
  of the WARP tables as they are now, which lasts until the transaction
  commits (see warp_start_consistent_snapshot).  Only WARP's: the other
  engines of the transaction (the data dictionary) are not affected.
*/
bool start_warp_snapshot(THD *thd) {
  const LEX_CSTRING name = {STRING_WITH_LEN("WARP")};
  plugin_ref plugin = ha_resolve_by_name_raw(thd, name);
  if (plugin == nullptr) return true;
  handlerton *hton = plugin_data<handlerton *>(plugin);
  bool failed = true;
  if (hton != nullptr && hton->start_consistent_snapshot != nullptr) {
    const enum_tx_isolation isolation = thd->tx_isolation;
    thd->tx_isolation = ISO_REPEATABLE_READ;
    failed = hton->start_consistent_snapshot(hton, thd) != 0;
    thd->tx_isolation = isolation;
  }
  plugin_unlock(thd, plugin);
  if (failed && !thd->is_error())
    my_error(ER_UNKNOWN_ERROR, MYF(0));
  return failed;
}

/** All the base tables of the view are WARP tables. */
bool all_base_tables_warp(THD *thd, const Mview_def &def, bool *all) {
  *all = !def.tables.empty();
  for (const Mview_table &mt : def.tables) {
    const dd::Table *table = nullptr;
    if (thd->dd_client()->acquire(mt.db.c_str(), mt.table.c_str(), &table))
      return true;
    /* The table of another materialized view changes by the daemon, not
       by statements in the binary log: it stays locked. */
    if (table == nullptr || !is_warp(std::string(table->engine().c_str())) ||
        mview_kind_from_dd(*table) != MVIEW_NOT_A_MVIEW) {
      *all = false;
      return false;
    }
  }
  return false;
}

/* The end of the binary log: file name without directories, offset */
void binlog_end(std::string *file, uint64_t *position) {
  file->clear();
  *position = 0;
  if (!mysql_bin_log.is_open()) return;
  Log_info log_info;
  mysql_bin_log.get_current_log(&log_info);
  *file = log_info.log_file_name + dirname_length(log_info.log_file_name);
  *position = log_info.pos;
}

/**
  @param snapshot  a WARP view of WARP tables: the base tables are locked
                   only while the snapshot is made and the binary log
                   position is noted, which is returned in writers_file
                   and writers_pos.  The rows of the view are those of the
                   snapshot, exact as of that position; the WARP_MVIEW
                   daemon applies the changes after it.
*/
bool populate(Internal_session *session, const Mview_def &def, bool empty,
              Mview_locks *locks, bool snapshot = false,
              std::string *writers_file = nullptr,
              ulonglong *writers_pos = nullptr) {
  const bool truncate = is_warp(def.engine);
  if (snapshot) {
    /* The tables are emptied first: TRUNCATE commits, it would end the
       snapshot. */
    const std::string table = qualified(def.db, def.name);
    if (!empty && session->run("TRUNCATE TABLE " + table)) return true;
    if (def.is_aggregate && !empty &&
        session->run("TRUNCATE TABLE " +
                     qualified(def.state_db, def.state_name)))
      return true;
    std::string file;
    uint64_t position = 0;
    binlog_end(&file, &position);
    *writers_file = file;
    *writers_pos = position;
    if (def.is_aggregate) {
      if (start_warp_snapshot(session->thd())) return true;
      if (session->run("INSERT INTO " +
                       qualified(def.state_db, def.state_name) +
                       " (binlog_file, binlog_pos) VALUES (" +
                       string_literal(file) + ", " + std::to_string(position) +
                       ")"))
        return true;
    } else {
      /* the sessions that fill a join view take their own snapshots */
      bool done = false;
      if (populate_parallel(session, def, locks, &done, true)) return true;
      if (done) return false;
      if (start_warp_snapshot(session->thd())) return true;
    }
    if (locks->allow_writers(def.tables)) return true;
    return session->run(insert_statement(def));
  }
  if (!empty) {
    const std::string table = qualified(def.db, def.name);
    if (session->run(truncate ? "TRUNCATE TABLE " + table
                              : "DELETE FROM " + table))
      return true;
  }
  if (def.is_aggregate) {
    std::string file;
    ulonglong position = 0;
    if (mysql_bin_log.is_open()) {
      Log_info log_info;
      mysql_bin_log.get_current_log(&log_info);
      file = log_info.log_file_name + dirname_length(log_info.log_file_name);
      position = log_info.pos;
    }
    const std::string table = qualified(def.state_db, def.state_name);
    if (!empty && session->run(truncate ? "TRUNCATE TABLE " + table
                                        : "DELETE FROM " + table))
      return true;
    if (session->run("INSERT INTO " + table + " (binlog_file, binlog_pos) "
                     "VALUES (" + string_literal(file) + ", " +
                     std::to_string(position) + ")"))
      return true;
  }
  /* A join view that is empty (also after TRUNCATE, which committed) can
     be filled by several sessions; DELETE keeps its rows locked. */
  if (!def.is_aggregate && (empty || truncate)) {
    bool done = false;
    if (populate_parallel(session, def, locks, &done, false)) return true;
    if (done) return false;
  }
  return session->run(insert_statement(def));
}

/** The checks all the statements share. */
bool check_statement(THD *thd) {
  if (thd->locked_tables_mode) {
    my_error(ER_LOCK_OR_ACTIVE_TRANSACTION, MYF(0));
    return true;
  }
  return false;
}

bool not_a_mview(const char *db, const char *name) {
  my_error(ER_MVIEW_NOT_A_MVIEW, MYF(0), db, name);
  return true;
}

/** Shared read-only locks on the base tables of a view. */
void add_base_tables(const Mview_def &def, std::vector<Lock_request> *locks) {
  for (const Mview_table &mt : def.tables)
    add_once(locks, mt.db.c_str(), mt.table.c_str(), MDL_SHARED_READ_ONLY);
}

}  // namespace

/* ------------------------------------------------------------------ */
/* CREATE MATERIALIZED VIEW                                            */
/* ------------------------------------------------------------------ */

namespace {

/**
  Open the tables of the definition, resolve and check it, and build the
  metadata.  The tables are closed again when this returns.
*/
bool analyse_definition(THD *thd, Table_ref *view, bool warp, Mview_def *def,
                        Mview_build *build,
                        const Mview_internal_context *context) {
  LEX *const lex = thd->lex;
  Query_block *const qb = lex->query_block;
  const Format_variables formats(thd);

  bool res = true;
  /*
    The resolver keeps the expressions printable for CREATE VIEW (see the
    uses of SQLCOM_CREATE_VIEW in the items), and so does it here.
  */
  const enum_sql_command saved_command = lex->sql_command;
  const uint8 saved_context = lex->context_analysis_only;
  lex->sql_command = SQLCOM_CREATE_VIEW;
  lex->context_analysis_only |= CONTEXT_ANALYSIS_ONLY_VIEW;

  if (open_temporary_tables(thd, lex->query_tables) ||
      open_tables_for_query(thd, lex->query_tables, 0))
    goto end;
  if (check_opened_tables(lex, view->db, context)) goto end;
  for (Table_ref *tr = lex->query_tables; tr != nullptr; tr = tr->next_global) {
    if (check_single_table_access(thd, SELECT_ACL, tr, false)) goto end;
  }

  if (lex->unit->prepare(thd, nullptr, nullptr, 0, 0)) goto end;

  {
    Mview_analysis analysis;
    if (check_resolved_query(qb, &analysis)) goto end;
    def->time_zone_dependent = analysis.time_zone_dependent;
    /* Print the way the internal statements are parsed: sql_mode=''. */
    const sql_mode_t saved_sql_mode = thd->variables.sql_mode;
    thd->variables.sql_mode = 0;
    res = build_tables(thd, qb, analysis.group_items, analysis.is_aggregate,
                       def) ||
          (analysis.is_aggregate
               ? build_aggregate_view(thd, view, qb, warp,
                                      analysis.group_items, def, build)
               : build_join_view(thd, view, qb, warp, def, build));
    thd->variables.sql_mode = saved_sql_mode;
    if (!res && build->column_definitions.size() > MAX_FIELDS) {
      my_error(ER_TOO_MANY_FIELDS, MYF(0));
      res = true;
    }
  }

end:
  lex->unit->cleanup(true);
  close_thread_tables(thd);
  lex->sql_command = saved_command;
  lex->context_analysis_only = saved_context;
  return res || thd->is_error();
}

/* ------------------------------------------------------------------ */
/* Hidden views: common table expressions and derived tables           */
/* ------------------------------------------------------------------ */

/** A common table expression or a derived table of the definition, and
    the hidden view that it becomes. */
struct Hidden_source {
  /// The SELECT, as a statement can have it after AS.
  std::string text;
  /// Parsed with the SQL mode of the user (the text of a common table
  /// expression as it was written), not with the one of printed SQL.
  bool raw{false};
  /// The name of the common table expression, lower case; empty for a
  /// derived table.
  std::string cte;
  /// The hidden view; made by this statement unless `inherited`.
  std::string view;
  bool inherited{false};
};

/** The statements of the hidden views: they run in the session of the
    statement of the user, with a context (see Mview_internal_context). */
bool run_internal(Internal_session *session, Mview_internal_context *context,
                  const std::string &sql, sql_mode_t sql_mode = 0) {
  THD *thd = session->thd();
  const sql_mode_t saved = thd->variables.sql_mode;
  thd->variables.sql_mode = sql_mode;
  mview_internal_context = context;
  const bool failed = session->run(sql);
  mview_internal_context = nullptr;
  thd->variables.sql_mode = saved;
  return failed;
}

void drop_hidden_views(THD *thd, const std::string &db,
                       const std::vector<std::string> &views) {
  if (views.empty()) return;
  /* Keep the error of the statement while the views are dropped. */
  Diagnostics_area cleanup_da(false);
  thd->push_diagnostics_area(&cleanup_da);
  const THD::killed_state killed = thd->killed.load();
  thd->killed = THD::NOT_KILLED;
  {
    Internal_session session(thd);
    for (auto it = views.rbegin(); it != views.rend(); ++it) {
      Mview_internal_context context;
      run_internal(&session, &context,
                   "DROP MATERIALIZED VIEW IF EXISTS " + qualified(db, *it));
    }
  }
  if (killed != THD::NOT_KILLED) thd->killed = killed;
  thd->pop_diagnostics_area();
}

/** A name for a hidden view that no table of the schema has. */
bool hidden_view_name(THD *thd, const char *db, std::string *name) {
  static std::atomic<uint64_t> counter{0};
  for (int attempt = 0; attempt < 100; attempt++) {
    char buffer[64];
    const uint64_t value =
        (my_micro_time() + (counter.fetch_add(1) << 20)) & 0xffffffffffffULL;
    snprintf(buffer, sizeof(buffer), "%sd%012llx", MVIEW_INTERNAL_PREFIX,
             static_cast<unsigned long long>(value));
    const dd::cache::Dictionary_client::Auto_releaser releaser(
        thd->dd_client());
    MDL_request request;
    MDL_REQUEST_INIT(&request, MDL_key::TABLE, db, buffer, MDL_SHARED,
                     MDL_TRANSACTION);
    if (thd->mdl_context.acquire_lock(&request,
                                      thd->variables.lock_wait_timeout))
      return true;
    const dd::Abstract_table *existing = nullptr;
    if (thd->dd_client()->acquire(db, buffer, &existing)) return true;
    if (existing == nullptr) {
      *name = buffer;
      return false;
    }
  }
  return unsupported("no name for the table of a common table expression");
}

/** The user may read the tables of the hidden views of a view (the
    statements that make them do not check: they are internal). */
bool check_hidden_access(THD *thd, const std::string &db,
                         const std::vector<std::string> &views) {
  for (const std::string &view : views) {
    Mview_def def;
    std::vector<std::string> columns;
    bool exists = false, is_mview = false;
    {
      MDL_request request;
      MDL_REQUEST_INIT(&request, MDL_key::TABLE, db.c_str(), view.c_str(),
                       MDL_SHARED, MDL_TRANSACTION);
      if (thd->mdl_context.acquire_lock(&request,
                                        thd->variables.lock_wait_timeout))
        return true;
    }
    if (load_definition(thd, db.c_str(), view.c_str(), &exists, &is_mview,
                        &def, &columns))
      return true;
    if (!is_mview) continue;
    for (const Mview_table &mt : def.tables) {
      /* a hidden view: its own tables are checked */
      if (has_internal_prefix(mt.table.c_str()) &&
          my_strcasecmp(table_alias_charset, mt.db.c_str(), db.c_str()) == 0)
        continue;
      Table_ref tr(mt.db.c_str(), mt.table.c_str(), TL_READ);
      if (check_single_table_access(thd, SELECT_ACL, &tr, false)) return true;
    }
    if (check_hidden_access(thd, db, def.hidden_views)) return true;
  }
  return false;
}

/**
  The common table expressions and the derived tables of the definition
  that become hidden views, and the table references that read them.

  @param[out] sources     what has to be made (or is inherited)
  @param[out] references  (table reference, index in sources)
  @retval true error (reported)
*/
bool find_hidden_sources(THD *thd, const Mview_internal_context *context,
                         std::vector<Hidden_source> *sources,
                         std::vector<std::pair<Table_ref *, size_t>> *references) {
  LEX *const lex = thd->lex;
  Query_expression *const unit = lex->unit;
  Query_block *const qb = lex->query_block;
  if (!unit->is_simple() || qb->next_query_block() != nullptr)
    return unsupported("set operations (UNION, INTERSECT, EXCEPT)");

  /* every common table expression of the statement, in its order: a later
     one may read an earlier one */
  if (unit->m_with_clause != nullptr) {
    if (unit->m_with_clause->recursive())
      return unsupported("recursive common table expressions");
    for (PT_common_table_expr *cte : unit->m_with_clause->elements()) {
      if (cte->has_column_names())
        return unsupported("column lists of common table expressions");
      const POS &pos = cte->subquery_pos();
      std::string text(pos.raw.start, pos.raw.end);
      /* without the parentheses */
      size_t begin = 0, end = text.size();
      while (begin < end && my_isspace(&my_charset_latin1, text[begin])) begin++;
      while (end > begin && my_isspace(&my_charset_latin1, text[end - 1])) end--;
      if (end - begin >= 2 && text[begin] == '(' && text[end - 1] == ')') {
        begin++;
        end--;
      }
      Hidden_source source;
      source.text = text.substr(begin, end - begin);
      source.raw = true;
      source.cte = lower_name(cte->name().str, cte->name().length);
      for (const Hidden_source &other : *sources)
        if (other.cte == source.cte)
          return unsupported("two common table expressions of one name");
      sources->push_back(std::move(source));
    }
  }

  for (Table_ref *tr = qb->get_table_list(); tr != nullptr;
       tr = tr->next_local) {
    if (tr->is_table_function()) return unsupported("table functions");
    if (tr->is_derived() || tr->derived_query_expression() != nullptr) {
      StringBuffer<1024> buffer(sql_text_charset);
      tr->derived_query_expression()->print(thd, &buffer,
                                            QT_TO_ARGUMENT_CHARSET);
      if (tr->common_table_expr() != nullptr) {
        /* a reference to a common table expression of the statement: the
           parser has put its query expression here.  It is printed, as a
           derived table is: the text that was written depends on the SQL
           mode. */
        const std::string name =
            lower_name(tr->table_name, tr->table_name_length);
        size_t found = sources->size();
        for (size_t i = 0; i < sources->size(); i++)
          if ((*sources)[i].cte == name) found = i;
        if (found == sources->size())
          return unsupported("a common table expression of another query");
        if ((*sources)[found].raw) {
          (*sources)[found].text.assign(buffer.ptr(), buffer.length());
          (*sources)[found].raw = false;
        }
        references->emplace_back(tr, found);
        continue;
      }
      if (tr->derived_column_names() != nullptr &&
          tr->derived_column_names()->size() != 0)
        return unsupported("column lists of derived tables");
      Hidden_source source;
      source.text.assign(buffer.ptr(), buffer.length());
      references->emplace_back(tr, sources->size());
      sources->push_back(std::move(source));
      continue;
    }
    if (tr->is_fqtn || tr->table_name == nullptr) continue;
    const std::string name = lower_name(tr->table_name, tr->table_name_length);
    bool found = false;
    for (size_t i = 0; i < sources->size() && !found; i++) {
      if ((*sources)[i].cte == name) {
        references->emplace_back(tr, i);
        found = true;
      }
    }
    if (found || context == nullptr) continue;
    const auto inherited = context->ctes.find(name);
    if (inherited == context->ctes.end()) continue;
    Hidden_source source;
    source.cte = name;
    source.view = inherited->second;
    source.inherited = true;
    references->emplace_back(tr, sources->size());
    sources->push_back(std::move(source));
  }
  return false;
}

bool create_mview(THD *thd, Table_ref *view,
                  Mview_internal_context *context);

/**
  CREATE MATERIALIZED VIEW of a definition with common table expressions or
  derived tables:

    make a hidden view of each of them, not filled (they read each other
    through the context, in the order of the statement);
    print the definition with the tables of the hidden views in their
    place, and make the view from that, not filled;
    a view of a user: REFRESH MATERIALIZED VIEW fills the hidden views and
    the view, while the base tables of all of them do not change.

  @retval true error (reported); nothing is left behind
*/
bool create_with_hidden_views(THD *thd, Table_ref *view,
                              Mview_internal_context *context,
                              const std::string &engine,
                              Mview_refresh_mode refresh_mode,
                              std::vector<Hidden_source> *sources,
                              const std::vector<std::pair<Table_ref *, size_t>>
                                  &references) {
  LEX *const lex = thd->lex;
  const std::string db = view->db;
  const std::string name = view->table_name;
  const sql_mode_t user_sql_mode = thd->variables.sql_mode;
  const bool if_not_exists =
      (lex->create_info->options & HA_LEX_CREATE_IF_NOT_EXISTS) != 0;

  /* The name is checked before anything is made.  The lock is not kept:
     the statements that make and fill the view take it themselves, and
     the sessions that fill the view write to its table. */
  {
    Mview_locks locks(thd);
    {
      std::vector<Lock_request> requests;
      add_once(&requests, db.c_str(), name.c_str(), MDL_EXCLUSIVE);
      const std::string state_name = state_table_name(name);
      if (!state_name.empty())
        add_once(&requests, db.c_str(), state_name.c_str(), MDL_EXCLUSIVE);
      if (locks.lock(requests)) return true;
    }
    bool schema_exists = false;
    if (dd::schema_exists(thd, db.c_str(), &schema_exists)) return true;
    if (!schema_exists) {
      my_error(ER_BAD_DB_ERROR, MYF(0), db.c_str());
      return true;
    }
    {
      const dd::Abstract_table *existing = nullptr;
      if (thd->dd_client()->acquire(db.c_str(), name.c_str(), &existing))
        return true;
      if (existing != nullptr) {
        if (!if_not_exists) {
          my_error(ER_TABLE_EXISTS_ERROR, MYF(0), name.c_str());
          return true;
        }
        push_warning_printf(thd, Sql_condition::SL_NOTE, ER_TABLE_EXISTS_ERROR,
                            ER_THD(thd, ER_TABLE_EXISTS_ERROR), name.c_str());
        if (binlog_and_commit(thd)) return true;
        my_ok(thd);
        return false;
      }
    }
  }

  /* the tables that the definition reads itself */
  for (Table_ref *tr = lex->query_block->get_table_list(); tr != nullptr;
       tr = tr->next_local) {
    bool replaced = false;
    for (const auto &reference : references)
      replaced = replaced || reference.first == tr;
    if (replaced || tr->is_table_function()) continue;
    if (check_single_table_access(thd, SELECT_ACL, tr, false)) return true;
  }

  const std::string head_options =
      " ENGINE=" + engine + " REFRESH " +
      (refresh_mode == Mview_refresh_mode::SYNCHRONOUS ? "SYNCHRONOUS"
                                                       : "MANUAL") +
      " AS ";
  std::vector<std::string> made;
  std::map<std::string, std::string> ctes;
  if (context != nullptr) ctes = context->ctes;
  bool failed = false;
  {
    Internal_session session(thd);
    for (Hidden_source &source : *sources) {
      if (source.inherited) continue;
      if (hidden_view_name(thd, db.c_str(), &source.view)) {
        failed = true;
        break;
      }
      Mview_internal_context child;
      child.owner = name;
      child.ctes = ctes;
      child.no_populate = true;
      /* in the list before it is made: a statement that fails half way
         may have made it */
      made.push_back(source.view);
      if (run_internal(&session, &child,
                       "CREATE MATERIALIZED VIEW " +
                           qualified(db, source.view) + head_options +
                           source.text,
                       source.raw ? user_sql_mode : 0)) {
        failed = true;
        break;
      }
      if (!source.cte.empty()) ctes[source.cte] = source.view;
    }
  }
  if (!failed) failed = check_hidden_access(thd, db, made);

  /* the definition with the tables of the hidden views */
  std::string definition;
  if (!failed) {
    lex->unit->m_with_clause = nullptr;
    for (const auto &reference : references) {
      Table_ref *tr = reference.first;
      const std::string &hidden = (*sources)[reference.second].view;
      tr->set_derived_query_expression(nullptr);
      tr->db = thd->strmake(db.data(), db.size());
      tr->db_length = db.size();
      tr->table_name = thd->strmake(hidden.data(), hidden.size());
      tr->table_name_length = hidden.size();
      tr->is_fqtn = true;
    }
    StringBuffer<1024> buffer(sql_text_charset);
    lex->unit->print(thd, &buffer, QT_TO_ARGUMENT_CHARSET);
    definition.assign(buffer.ptr(), buffer.length());
  }
  if (!failed) {
    Mview_internal_context final_context;
    if (context != nullptr) {
      final_context.owner = context->owner;
      final_context.ctes = context->ctes;
    }
    final_context.hidden_views = made;
    final_context.no_populate = true;
    if (context == nullptr && lex->create_view_query_block.str != nullptr) {
      /* the query of the user, for the statements that are this query */
      final_context.query_text.assign(lex->create_view_query_block.str,
                                      lex->create_view_query_block.length);
      if (thd->db().str != nullptr)
        final_context.query_db.assign(thd->db().str, thd->db().length);
    }
    Internal_session session(thd);
    /* the names that the user gave the columns */
    std::string column_list;
    if (view->derived_column_names() != nullptr &&
        view->derived_column_names()->size() != 0) {
      for (const LEX_CSTRING &column : *view->derived_column_names())
        column_list += (column_list.empty() ? " (" : ", ") +
                       quote(std::string(column.str, column.length));
      column_list += ")";
    }
    failed = run_internal(&session, &final_context,
                          "CREATE MATERIALIZED VIEW " + qualified(db, name) +
                              column_list + head_options + definition);
    if (!failed) made.clear(); /* they belong to the view now */
    /* A view of a user is filled now, with its hidden views.  A hidden
       view is filled by the REFRESH of the view of the user. */
    if (!failed && context == nullptr) {
      Mview_internal_context refresh_context;
      if (run_internal(&session, &refresh_context,
                       "REFRESH MATERIALIZED VIEW " + qualified(db, name))) {
        failed = true;
        made.push_back(name);
      }
    }
  }
  if (!failed) failed = binlog_and_commit(thd);
  if (failed) {
    commit_or_rollback(thd, true);
    drop_hidden_views(thd, db, made);
    return true;
  }
  mview_registry_changed();
  my_ok(thd);
  return false;
}

bool create_mview(THD *thd, Table_ref *view,
                  Mview_internal_context *context) {
  const dd::cache::Dictionary_client::Auto_releaser releaser(thd->dd_client());
  LEX *const lex = thd->lex;
  const char *db = view->db;
  const char *name = view->table_name;
  const bool if_not_exists =
      (lex->create_info->options & HA_LEX_CREATE_IF_NOT_EXISTS) != 0;

  if (check_statement(thd)) return true;

  if (is_infoschema_db(db) || is_perfschema_db(db) ||
      my_strcasecmp(system_charset_info, db, "mysql") == 0) {
    my_error(ER_DBACCESS_DENIED_ERROR, MYF(0),
             thd->security_context()->priv_user().str,
             thd->security_context()->priv_host().str, db);
    return true;
  }
  if (check_access(thd, CREATE_ACL, db, &view->grant.privilege,
                   &view->grant.m_internal, false, false) ||
      check_grant(thd, CREATE_ACL, view, false, 1, false))
    return true;

  /* The engine: ENGINE=, or the default engine, as for CREATE TABLE. */
  handlerton *hton;
  if (lex->mview_engine.str != nullptr) {
    plugin_ref plugin = ha_resolve_by_name(thd, &lex->mview_engine, false);
    if (plugin == nullptr) {
      my_error(ER_UNKNOWN_STORAGE_ENGINE, MYF(0), lex->mview_engine.str);
      return true;
    }
    hton = plugin_data<handlerton *>(plugin);
  } else {
    hton = ha_default_handlerton(thd);
  }

  Mview_def def;
  Mview_build build;
  def.db = db;
  def.name = name;
  def.engine = ha_resolve_storage_engine_name(hton);
  def.refresh_mode = lex->mview_refresh_mode == 0
                         ? Mview_refresh_mode::MANUAL
                         : Mview_refresh_mode::SYNCHRONOUS;

  /* Common table expressions and derived tables become hidden views, and
     the view is made from a definition that reads their tables. */
  {
    std::vector<Hidden_source> sources;
    std::vector<std::pair<Table_ref *, size_t>> references;
    if (find_hidden_sources(thd, context, &sources, &references)) return true;
    if (!sources.empty())
      return create_with_hidden_views(thd, view, context, def.engine,
                                      def.refresh_mode, &sources, references);
  }
  if (check_parsed_query(lex)) return true;
  if (context != nullptr) {
    def.owner = context->owner;
    def.hidden_views = context->hidden_views;
    def.unfilled = context->no_populate;
    def.query_text = context->query_text;
    def.query_db = context->query_db;
  }
  def.epoch = next_epoch(0);
  const bool warp = is_warp(def.engine);
  const std::string state_name = state_table_name(name);

  /*
    The view, its state table, and the base tables, which do not change
    until the view is filled.
  */
  Mview_locks locks(thd);
  {
    std::vector<Lock_request> requests;
    add_once(&requests, db, name, MDL_EXCLUSIVE);
    if (!state_name.empty())
      add_once(&requests, db, state_name.c_str(), MDL_EXCLUSIVE);
    for (Table_ref *tr = lex->query_tables; tr != nullptr;
         tr = tr->next_global)
      add_once(&requests, tr->db, tr->table_name, MDL_SHARED_READ_ONLY);
    if (locks.lock(requests)) return true;
  }

  bool schema_exists = false;
  if (dd::schema_exists(thd, db, &schema_exists)) return true;
  if (!schema_exists) {
    my_error(ER_BAD_DB_ERROR, MYF(0), db);
    return true;
  }
  {
    const dd::Abstract_table *existing = nullptr;
    if (thd->dd_client()->acquire(db, name, &existing)) return true;
    if (existing != nullptr) {
      if (!if_not_exists) {
        my_error(ER_TABLE_EXISTS_ERROR, MYF(0), name);
        return true;
      }
      push_warning_printf(thd, Sql_condition::SL_NOTE, ER_TABLE_EXISTS_ERROR,
                          ER_THD(thd, ER_TABLE_EXISTS_ERROR), name);
      if (binlog_and_commit(thd)) return true;
      my_ok(thd);
      return false;
    }
  }

  if (analyse_definition(thd, view, warp, &def, &build, context)) return true;
  if (def.refresh_mode == Mview_refresh_mode::SYNCHRONOUS &&
      !def.manual_only.empty())
    return unsupported(def.manual_only.c_str());

  /* The definition as the user wrote it, more or less: the definitions of
     the hidden views in the place of their tables. */
  if (context != nullptr) {
    std::vector<std::string> hidden = context->hidden_views;
    for (const auto &cte : context->ctes) hidden.push_back(cte.second);
    for (const std::string &hidden_name : hidden) {
      const std::string token = qualified(db, hidden_name);
      if (def.definition.find(token) == std::string::npos) continue;
      Mview_def hidden_def;
      std::vector<std::string> columns;
      bool exists = false, is_mview = false;
      if (load_definition(thd, db, hidden_name.c_str(), &exists, &is_mview,
                          &hidden_def, &columns))
        return true;
      if (!is_mview) continue;
      const std::string text = "(" + hidden_def.definition + ")";
      size_t at = 0;
      while ((at = def.definition.find(token, at)) != std::string::npos) {
        def.definition.replace(at, token.size(), text);
        at += text.size();
      }
    }
  }

  if (def.is_aggregate) {
    const dd::Abstract_table *existing = nullptr;
    if (thd->dd_client()->acquire(db, def.state_name.c_str(), &existing))
      return true;
    if (existing != nullptr) {
      my_error(ER_TABLE_EXISTS_ERROR, MYF(0), def.state_name.c_str());
      return true;
    }
  }

  /* Create the tables, mark them, fill them. */
  std::string columns;
  for (const std::string &column : build.column_definitions) {
    if (!columns.empty()) columns += ", ";
    columns += column;
  }
  std::string indexes;
  for (const std::string &index : build.index_definitions)
    indexes += ", " + index;
  const std::string table = qualified(db, name);
  const std::string create = "CREATE TABLE " + table + " (" + columns;
  const std::string options = ") ENGINE=" + def.engine;
  std::string drop = "DROP TABLE IF EXISTS " + table;

  bool failed;
  {
    Internal_session session(thd);
    /*
      Without the secondary indexes if the engine refuses them (the length
      of a key depends on the row format, for example).
    */
    failed = indexes.empty() ||
             session.run(create + indexes + options, false);
    if (failed) failed = session.run(create + options);
    if (failed) return true;

    if (def.is_aggregate) {
      const std::string state = qualified(db, def.state_name);
      drop += ", " + state;
      failed = session.run(
          "CREATE TABLE " + state +
          " (binlog_file varchar(255) CHARACTER SET utf8mb4 COLLATE "
          "utf8mb4_bin NULL, binlog_pos bigint unsigned NULL) ENGINE=" +
          def.engine);
    }
    /* the base tables are locked until the view is filled */
    if (!(context != nullptr && context->no_populate))
      binlog_end(&def.filled_file, &def.filled_pos);
    if (!failed)
      failed = commit_or_rollback(
          thd, store_definition(thd, def, build.user_columns) ||
                   (def.is_aggregate &&
                    mark_table(thd, db, def.state_name.c_str(),
                               MVIEW_STATE_TABLE)));
    /* The shares of the tables do not know what the tables are. */
    tdc_remove_table(thd, TDC_RT_REMOVE_ALL, db, name, false);
    if (def.is_aggregate)
      tdc_remove_table(thd, TDC_RT_REMOVE_ALL, db, def.state_name.c_str(),
                       false);
    if (!failed && !(context != nullptr && context->no_populate))
      failed = populate(&session, def, true, &locks);
  }
  if (!failed) failed = binlog_and_commit(thd);
  if (failed) {
    commit_or_rollback(thd, true);
    /* Keep the error of the statement while the tables are dropped. */
    Diagnostics_area cleanup_da(false);
    thd->push_diagnostics_area(&cleanup_da);
    const THD::killed_state killed = thd->killed.load();
    thd->killed = THD::NOT_KILLED;
    {
      Internal_session session(thd);
      session.run(drop, false);
    }
    if (killed != THD::NOT_KILLED) thd->killed = killed;
    thd->pop_diagnostics_area();
    return true;
  }

  mview_registry_changed();
  my_ok(thd);
  return false;
}

}  // namespace

bool Sql_cmd_create_mview::execute(THD *thd) {
  LEX *const lex = thd->lex;
  bool link_to_local;
  /* The first table of the statement is the view. */
  Table_ref *view = lex->unlink_first_table(&link_to_local);
  const bool res = create_mview(thd, view, take_internal_context());
  lex->link_first_table_back(view, link_to_local);
  return res;
}

/* ------------------------------------------------------------------ */
/* DROP MATERIALIZED VIEW                                              */
/* ------------------------------------------------------------------ */

namespace {

/** A hidden view is refreshed, altered and dropped by its owner only. */
bool is_internal(const Mview_def &def, const Mview_internal_context *context) {
  if (def.owner.empty() || context != nullptr) return false;
  my_error(ER_MVIEW_IS_INTERNAL, MYF(0), def.db.c_str(), def.name.c_str(),
           def.owner.c_str());
  return true;
}

/**
  Shared read-only locks on the base tables of the hidden views of a view,
  and of theirs: they do not change while the hidden views and the view
  are filled, one after the other.
*/
bool add_hidden_base_tables(THD *thd, Mview_locks *locks,
                            const Mview_def &def) {
  for (const std::string &hidden : def.hidden_views) {
    Mview_def hidden_def;
    std::vector<std::string> columns;
    bool exists = false, is_mview = false;
    {
      /* The table of the hidden view is locked only to read its
         definition: the statement that fills it writes to it, with
         several sessions. */
      Mview_locks read_lock(thd);
      if (read_lock.lock({{def.db, hidden, MDL_SHARED_READ_ONLY}})) return true;
      if (load_definition(thd, def.db.c_str(), hidden.c_str(), &exists,
                          &is_mview, &hidden_def, &columns))
        return true;
    }
    if (!is_mview) continue;
    std::vector<Lock_request> requests;
    for (const Mview_table &mt : hidden_def.tables) {
      /* not the tables of hidden views: they are filled meanwhile */
      if (has_internal_prefix(mt.table.c_str()) &&
          my_strcasecmp(table_alias_charset, mt.db.c_str(), def.db.c_str()) ==
              0)
        continue;
      add_once(&requests, mt.db.c_str(), mt.table.c_str(),
               MDL_SHARED_READ_ONLY);
    }
    if (locks->lock(requests)) return true;
    if (add_hidden_base_tables(thd, locks, hidden_def)) return true;
  }
  return false;
}

}  // namespace

bool Sql_cmd_drop_mview::execute(THD *thd) {
  Table_ref *const tables = thd->lex->query_tables;
  Mview_internal_context *const context = take_internal_context();
  /* the hidden views of the views, dropped after them */
  std::vector<std::pair<std::string, std::string>> hidden_views;

  if (check_statement(thd)) return true;
  if (check_table_access(thd, DROP_ACL, tables, false, UINT_MAX, false))
    return true;

  Mview_locks locks(thd);
  {
    std::vector<Lock_request> requests;
    for (Table_ref *tr = tables; tr != nullptr; tr = tr->next_global) {
      add_once(&requests, tr->db, tr->table_name, MDL_EXCLUSIVE);
      const std::string state_name = state_table_name(tr->table_name);
      if (!state_name.empty())
        add_once(&requests, tr->db, state_name.c_str(), MDL_EXCLUSIVE);
    }
    if (locks.lock(requests)) return true;
  }

  /* All the names are checked before anything is dropped. */
  std::vector<std::string> drop_tables;
  for (Table_ref *tr = tables; tr != nullptr; tr = tr->next_global) {
    const dd::cache::Dictionary_client::Auto_releaser releaser(
        thd->dd_client());
    const dd::Abstract_table *table = nullptr;
    if (thd->dd_client()->acquire(tr->db, tr->table_name, &table)) return true;
    if (table == nullptr) {
      if (!m_if_exists) return not_a_mview(tr->db, tr->table_name);
      push_warning_printf(thd, Sql_condition::SL_NOTE, ER_MVIEW_NOT_A_MVIEW,
                          ER_THD(thd, ER_MVIEW_NOT_A_MVIEW), tr->db,
                          tr->table_name);
      continue;
    }
    if (mview_kind_from_dd(*table) != MVIEW_VIEW_TABLE) {
      /* As DROP TABLE IF EXISTS of a view. mysqldump makes a view with the
         name of a materialized view until it can create that. */
      if (m_if_exists && table->type() != dd::enum_table_type::BASE_TABLE) {
        push_warning_printf(thd, Sql_condition::SL_NOTE, ER_MVIEW_NOT_A_MVIEW,
                            ER_THD(thd, ER_MVIEW_NOT_A_MVIEW), tr->db,
                            tr->table_name);
        continue;
      }
      return not_a_mview(tr->db, tr->table_name);
    }
    {
      Mview_def def;
      std::vector<std::string> columns;
      std::string reason;
      /* a view whose metadata cannot be read is dropped all the same */
      if (!mview_def_from_dd(tr->db, *table, &def, &columns, &reason)) {
        if (is_internal(def, context)) return true;
        for (const std::string &hidden : def.hidden_views)
          hidden_views.emplace_back(tr->db, hidden);
      }
    }
    const std::string name = qualified(tr->db, tr->table_name);
    if (std::find(drop_tables.begin(), drop_tables.end(), name) !=
        drop_tables.end())
      continue;
    drop_tables.push_back(name);
    /* The state table of an aggregate view goes with it. */
    const std::string state_name = state_table_name(tr->table_name);
    const dd::Abstract_table *state = nullptr;
    if (!state_name.empty()) {
      if (thd->dd_client()->acquire(tr->db, state_name.c_str(), &state))
        return true;
      if (state != nullptr && mview_kind_from_dd(*state) == MVIEW_STATE_TABLE)
        drop_tables.push_back(qualified(tr->db, state_name));
    }
  }

  if (!drop_tables.empty()) {
    std::string drop_list;
    for (const std::string &name : drop_tables) {
      if (!drop_list.empty()) drop_list += ", ";
      drop_list += name;
    }
    Internal_session session(thd);
    if (session.run("DROP TABLE " + drop_list)) return true;
    for (auto it = hidden_views.rbegin(); it != hidden_views.rend(); ++it) {
      Mview_internal_context child;
      if (run_internal(&session, &child,
                       "DROP MATERIALIZED VIEW IF EXISTS " +
                           qualified(it->first, it->second)))
        return true;
    }
  }
  mview_registry_changed();
  if (binlog_and_commit(thd)) return true;
  my_ok(thd);
  return false;
}

/* ------------------------------------------------------------------ */
/* REFRESH MATERIALIZED VIEW                                           */
/* ------------------------------------------------------------------ */

bool Sql_cmd_refresh_mview::execute(THD *thd) {
  const dd::cache::Dictionary_client::Auto_releaser releaser(thd->dd_client());
  Table_ref *const view = thd->lex->query_tables;
  Mview_internal_context *const context = take_internal_context();
  const char *db = view->db;
  const char *name = view->table_name;

  if (check_statement(thd)) return true;
  if (check_table_access(thd, ALTER_ACL, view, false, UINT_MAX, false))
    return true;

  Mview_locks locks(thd);
  {
    std::vector<Lock_request> requests;
    add_once(&requests, db, name, MDL_EXCLUSIVE);
    const std::string state_name = state_table_name(name);
    if (!state_name.empty())
      add_once(&requests, db, state_name.c_str(), MDL_EXCLUSIVE);
    if (locks.lock(requests)) return true;
  }

  Mview_def def;
  std::vector<std::string> user_columns;
  bool exists, is_mview;
  if (load_definition(thd, db, name, &exists, &is_mview, &def, &user_columns))
    return true;
  if (!is_mview) return not_a_mview(db, name);
  if (is_internal(def, context)) return true;

  /* The hidden views first, in their order: the view reads them.  The
     base tables of all of them do not change meanwhile. */
  if (!def.hidden_views.empty()) {
    if (add_hidden_base_tables(thd, &locks, def)) return true;
    Internal_session session(thd);
    for (const std::string &hidden : def.hidden_views) {
      Mview_internal_context child;
      child.owner = def.name;
      if (run_internal(&session, &child,
                       "REFRESH MATERIALIZED VIEW " + qualified(db, hidden)))
        return true;
    }
  }

  /* The base tables do not change while the view is filled, or, for a
     WARP view of WARP tables, while their snapshot is made. */
  {
    std::vector<Lock_request> requests;
    add_base_tables(def, &requests);
    if (locks.lock(requests)) return true;
  }
  bool snapshot = false;
  if (is_warp(def.engine) && def.hidden_views.empty() && def.owner.empty() &&
      all_base_tables_warp(thd, def, &snapshot))
    return true;

  def.epoch = next_epoch(def.epoch);
  def.unfilled = false;
  binlog_end(&def.filled_file, &def.filled_pos);
  bool failed;
  {
    Internal_session session(thd);
    std::string writers_file;
    ulonglong writers_pos = 0;
    failed = populate(&session, def, false, &locks, snapshot, &writers_file,
                      &writers_pos);
    def.writers_file = writers_file;
    def.writers_pos = writers_pos;
  }
  if (!failed) failed = store_definition(thd, def, user_columns);
  if (failed) {
    commit_or_rollback(thd, true);
    return true;
  }
  if (binlog_and_commit(thd)) return true;

  mview_registry_changed();
  my_ok(thd);
  return false;
}

/* ------------------------------------------------------------------ */
/* ALTER MATERIALIZED VIEW                                             */
/* ------------------------------------------------------------------ */

bool Sql_cmd_alter_mview::execute(THD *thd) {
  const dd::cache::Dictionary_client::Auto_releaser releaser(thd->dd_client());
  Table_ref *const view = thd->lex->query_tables;
  Mview_internal_context *const context = take_internal_context();
  const char *db = view->db;
  const char *name = view->table_name;

  if (check_statement(thd)) return true;
  if (check_table_access(thd, ALTER_ACL, view, false, UINT_MAX, false))
    return true;

  Mview_locks locks(thd);
  if (locks.lock({{db, name, MDL_EXCLUSIVE}})) return true;

  Mview_def def;
  std::vector<std::string> user_columns;
  bool exists, is_mview;
  if (load_definition(thd, db, name, &exists, &is_mview, &def, &user_columns))
    return true;
  if (!is_mview) return not_a_mview(db, name);
  if (is_internal(def, context)) return true;

  if (m_mode == Mview_refresh_mode::SYNCHRONOUS) {
    if (!def.manual_only.empty()) return unsupported(def.manual_only.c_str());
    for (const std::string &hidden : def.hidden_views) {
      Mview_def source;
      std::vector<std::string> columns;
      if (load_definition(thd, db, hidden.c_str(), &exists, &is_mview, &source,
                          &columns))
        return true;
      if (is_mview && !source.manual_only.empty())
        return unsupported(source.manual_only.c_str());
    }
  }

  def.refresh_mode = m_mode;
  def.epoch = next_epoch(def.epoch);
  /* the view is not filled: a daemon that starts to follow it refreshes it */
  def.writers_file.clear();
  def.writers_pos = 0;
  if (store_definition(thd, def, user_columns)) {
    commit_or_rollback(thd, true);
    return true;
  }
  /* the hidden views are maintained the way the view is */
  if (!def.hidden_views.empty()) {
    if (commit_or_rollback(thd, false)) return true;
    Internal_session session(thd);
    for (const std::string &hidden : def.hidden_views) {
      Mview_internal_context child;
      child.owner = def.name;
      if (run_internal(&session, &child,
                       "ALTER MATERIALIZED VIEW " + qualified(db, hidden) +
                           " REFRESH " +
                           (m_mode == Mview_refresh_mode::SYNCHRONOUS
                                ? "SYNCHRONOUS"
                                : "MANUAL")))
        return true;
    }
  }
  if (binlog_and_commit(thd)) return true;

  mview_registry_changed();
  my_ok(thd);
  return false;
}

/* ------------------------------------------------------------------ */
/* SHOW CREATE VIEW                                                    */
/* ------------------------------------------------------------------ */

namespace {

/**
  The definition of a view as it is read in the schema of the view: without
  the name of that schema, as SHOW CREATE VIEW prints a view.  mysqldump writes
  this, and the dump can be loaded into another schema.

  The definition is printed by the server: identifiers are in backquotes, with
  up to three parts.  Three parts, and two after FROM or JOIN, begin with a
  schema; two parts elsewhere are a table and a column, and the table can have
  an alias that is equal to the name of the schema.  In a SELECT of a
  materialized view no two tables have the same name (alias), so the names
  without the schema are not ambiguous.
*/
std::string without_schema(const std::string &sql, const std::string &db) {
  struct Chain {  // `a`.`b`.`c`
    size_t start;
    size_t second;  // position of the second part
    std::vector<std::string> parts;
  };
  std::vector<Chain> chains;
  const std::string quoted_db = quote(db);
  const size_t end = sql.size();
  for (size_t pos = 0; pos < end;) {
    const char c = sql[pos];
    if (c == '\'' || c == '"') {
      for (pos++; pos < end && sql[pos] != c; pos++)
        if (sql[pos] == '\\') pos++;
      pos++;  // two quotes in a string: it goes on as the next string
    } else if (c == '`') {
      Chain chain{pos, 0, {}};
      for (;;) {
        const size_t start = pos++;
        while (pos < end && (sql[pos] != '`' ||
                             (pos + 1 < end && sql[pos + 1] == '`')))
          pos += sql[pos] == '`' ? 2 : 1;
        pos++;
        if (pos > end) return sql;
        if (chain.parts.size() == 1) chain.second = start;
        chain.parts.push_back(sql.substr(start, pos - start));
        if (pos + 1 >= end || sql[pos] != '.' || sql[pos + 1] != '`') break;
        pos++;
      }
      chains.push_back(std::move(chain));
    } else
      pos++;
  }

  const bool is_alias =
      std::any_of(chains.begin(), chains.end(), [&](const Chain &chain) {
        return chain.parts.size() == 1 && chain.parts[0] == quoted_db;
      });
  auto after_from = [&](size_t pos) {
    while (pos > 0 && (sql[pos - 1] == '(' || sql[pos - 1] == ' ')) pos--;
    return pos >= 4 && (sql.compare(pos - 4, 4, "from") == 0 ||
                        sql.compare(pos - 4, 4, "join") == 0);
  };

  std::string res;
  size_t copied = 0;
  for (const Chain &chain : chains) {
    if (chain.parts.size() == 1 || chain.parts[0] != quoted_db ||
        (chain.parts.size() == 2 && is_alias && !after_from(chain.start)))
      continue;
    res.append(sql, copied, chain.start - copied);
    copied = chain.second;
  }
  return res.append(sql, copied, std::string::npos);
}

}  // namespace

bool mview_show_create(THD *thd, Table_ref *table_ref, String *buffer) {
  Mview_def def;
  std::vector<std::string> user_columns;
  bool exists, is_mview;
  if (load_definition(thd, table_ref->db, table_ref->table_name, &exists,
                      &is_mview, &def, &user_columns))
    return true;
  if (!is_mview) return not_a_mview(table_ref->db, table_ref->table_name);

  const bool in_schema =
      thd->db().str != nullptr && strcmp(thd->db().str, def.db.c_str()) == 0;
  std::string sql = "CREATE MATERIALIZED VIEW ";
  if (!in_schema) sql += quote(def.db) + ".";
  sql += quote(def.name);
  if (!user_columns.empty()) {
    sql += " (";
    for (size_t i = 0; i < user_columns.size(); i++) {
      if (i != 0) sql += ", ";
      sql += quote(user_columns[i]);
    }
    sql += ")";
  }
  sql += " ENGINE=" + def.engine;
  sql += def.refresh_mode == Mview_refresh_mode::SYNCHRONOUS
             ? " REFRESH SYNCHRONOUS"
             : " REFRESH MANUAL";
  sql += " AS " +
         (in_schema ? without_schema(def.definition, def.db) : def.definition);

  buffer->set_charset(sql_text_charset);
  buffer->length(0);
  return buffer->append(sql.data(), sql.size());
}

ulonglong mview_current_fill() { return current_fill; }
