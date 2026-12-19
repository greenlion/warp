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

#ifndef WARP_MVIEW_INCLUDED
#define WARP_MVIEW_INCLUDED

/**
  @file storage/warp/warp_mview.h

  The WARP_MVIEW daemon plugin: maintains the SYNCHRONOUS table-backed
  materialized views (see sql/mview.h) from the binary log of this server.

  warp_mview_daemon.cc  the plugin, its thread, the binary log reader and
                        the SQL that applies a batch of changed keys
  warp_mview_rows.cc    decodes the row images of row events into SQL
                        literals

  The plugin is the library mview_refresh.so (it was the second plugin of
  ha_warp.so): INSTALL PLUGIN warp_mview SONAME 'mview_refresh.so'.  It does
  not use FastBit or the WARP storage engine.
*/

#include <string>
#include <vector>

#include "my_bitmap.h"
#include "my_inttypes.h"
#include "mysql/plugin.h"
#include "mysql/status_var.h"

/* The plugin, declared in warp_mview_daemon.cc */
extern struct st_mysql_daemon warp_mview_daemon_descriptor;
extern SHOW_VAR warp_mview_status_variables[];
extern SYS_VAR *warp_mview_system_variables[];
int warp_mview_plugin_init(void *p);
int warp_mview_plugin_deinit(void *p);

#ifdef WARP_MVIEW_INTERNAL

class Table_map_log_event;
class Rows_log_event;
class table_def;

namespace warp_mview {

/**
  What a Table_map event says about the columns of a table, in the form the
  row decoder needs.
*/
class Table_map_info {
 public:
  Table_map_info();
  ~Table_map_info();
  Table_map_info(const Table_map_info &) = delete;
  Table_map_info &operator=(const Table_map_info &) = delete;

  /**
    Read the event.
    @retval false the columns can be walked
    @retval true  the event is malformed or has columns whose row format is
                  not known here; the rows of the table cannot be decoded
  */
  bool init(Table_map_log_event *ev);

  std::string db;
  std::string table;
  unsigned long column_count{0};
  /// Parses the field metadata and knows the size of every field.
  table_def *def{nullptr};
  /// The type bytes of the event, before table_def translates them.
  std::vector<unsigned char> raw_type;
  /// Per column: 1 unsigned, 0 signed, -1 not a number or not known.
  std::vector<signed char> is_unsigned;
  /// Per column: the collation number, 0 when not a string or not known.
  std::vector<unsigned> collation;
  /// Number of JSON columns (the width of the partial bits of an update).
  unsigned json_columns{0};
};

enum class Cell_state : unsigned char {
  ABSENT,      ///< The column is not in this row image.
  SQL_NULL,    ///< The value is NULL (literal is "NULL").
  VALUE,       ///< literal is an SQL literal of the value.
  UNSUPPORTED  ///< No literal for this type; literal says why.
};

/**
  One column of one row image: its SQL literal.  A batch holds a cell for
  every wanted column of every changed row, so a cell is small (16 bytes):
  an integer is kept as its value, a literal of up to 8 bytes in the cell,
  a longer one in memory of its own.
*/
class Cell {
 private:
  /* first: the 8 bytes, then the small members (16 bytes in all) */
  enum Form : unsigned char {
    SIGNED_INTEGER,
    UNSIGNED_INTEGER,
    SHORT_TEXT,  ///< in m_value.text
    LONG_TEXT    ///< in m_value.heap
  };
  union {
    long long integer;
    char text[8];
    char *heap;
  } m_value;
  unsigned m_length{0};

 public:
  Cell_state state{Cell_state::ABSENT};
  /// False when the literal does not compare equal to the stored value
  /// (FLOAT), so it must not be used to find the row.
  bool exact{true};

  Cell() { m_value.integer = 0; }
  ~Cell() { release(); }
  Cell(const Cell &other) { copy_from(other); }
  Cell(Cell &&other) noexcept { move_from(&other); }
  Cell &operator=(const Cell &other) {
    if (this != &other) {
      release();
      copy_from(other);
    }
    return *this;
  }
  Cell &operator=(Cell &&other) noexcept {
    if (this != &other) {
      release();
      move_from(&other);
    }
    return *this;
  }

  /// The literal is this text (an SQL literal, "NULL", or why there is none)
  void set_text(const char *text, size_t length);
  void set_text(const std::string &text) { set_text(text.data(), text.size()); }
  /// The literal is this integer
  void set_integer(long long value, bool is_unsigned) {
    release();
    m_value.integer = value;
    m_length = 0;
    m_form = is_unsigned ? UNSIGNED_INTEGER : SIGNED_INTEGER;
  }
  bool is_integer() const {
    return m_form == SIGNED_INTEGER || m_form == UNSIGNED_INTEGER;
  }
  bool is_unsigned() const { return m_form == UNSIGNED_INTEGER; }
  long long integer() const { return m_value.integer; }
  /// Append the literal to out
  void append_literal(std::string *out) const;
  /// The literal
  std::string literal() const {
    std::string out;
    append_literal(&out);
    return out;
  }
  /// The literals are the same
  bool same_literal(const Cell &other) const;
  /// Memory of the literal outside the cell
  size_t heap_bytes() const { return m_form == LONG_TEXT ? m_length : 0; }

 private:
  void release() {
    if (m_form == LONG_TEXT) delete[] m_value.heap;
    m_form = SIGNED_INTEGER;
  }
  void copy_from(const Cell &other);
  void move_from(Cell *other) {
    state = other->state;
    exact = other->exact;
    m_value = other->m_value;
    m_length = other->m_length;
    m_form = other->m_form;
    other->m_form = SIGNED_INTEGER;
  }
  const char *text() const {
    return m_form == LONG_TEXT ? m_value.heap : m_value.text;
  }

  Form m_form{SIGNED_INTEGER};
};
static_assert(sizeof(Cell) == 16, "a cell of a row image is 16 bytes");

/**
  One changed row: the wanted columns of its before and after image.
  before is empty for an INSERT, after is empty for a DELETE; otherwise
  both have one cell per wanted column.
*/
struct Row_change {
  enum Kind { INSERT, UPDATE, DELETE } kind{INSERT};
  /// Set by the reader: which transaction of the batch the row belongs to
  /// (the transaction's end position in the binary log is kept there).
  unsigned trx{0};
  /// The row is not from the binary log: it is a row of the table of a
  /// hidden view that the daemon changed itself (see "Hidden views" in
  /// warp_mview_daemon.cc).
  bool synthetic{false};
  std::vector<Cell> before;
  std::vector<Cell> after;
};

/**
  Decode the rows of a row event, in the order of the event.

  @param map        the table map of the event's table
  @param ev         WRITE, UPDATE, DELETE or PARTIAL_UPDATE rows event
  @param columns    positions of the wanted columns among the columns of
                    the table (as in Mview_table::pk_ordinals)
  @param[out] rows  the rows are appended
  @param[out] why   on failure, what could not be decoded

  @retval false success
  @retval true  the rows cannot be walked (the layout of the event does not
                match the table map or the wanted columns); rows appended
                so far must not be used and the caller should refresh the
                views of the table completely.
*/
bool decode_rows(const Table_map_info &map, Rows_log_event *ev,
                 const std::vector<unsigned> &columns,
                 std::vector<Row_change> *rows, std::string *why);

/**
  A row event, copied so that its rows can be decoded later in another
  thread (the event itself is deleted when the next one is read).
*/
struct Rows_event_copy {
  int type{0};  ///< Log_event_type
  unsigned long width{0};
  std::vector<unsigned char> images;
  std::vector<my_bitmap_map> cols, cols_ai;
  unsigned cols_bits{0}, cols_ai_bits{0};
};

void copy_rows_event(Rows_log_event *ev, Rows_event_copy *copy);

/** decode_rows() of a copied event */
bool decode_rows_copy(const Table_map_info &map, Rows_event_copy *copy,
                      const std::vector<unsigned> &columns,
                      std::vector<Row_change> *rows, std::string *why);

}  // namespace warp_mview

#endif  // WARP_MVIEW_INTERNAL
#endif  // WARP_MVIEW_INCLUDED
