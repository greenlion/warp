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
  @file storage/warp/warp_mview_rows.cc

  Decodes the rows of binary log row events into SQL literals, for the
  materialized view daemon.

  The caller names the columns it wants; they are rendered for the before
  and the after image of every row, all other fields are skipped with the
  server's own knowledge of the row format (table_def::calc_field_size).
  Join views ask for the primary key columns only.  A column that is not
  in an image (binlog_row_image=MINIMAL or NOBLOB) is reported as ABSENT,
  a type without a literal as UNSUPPORTED; neither fails the decoding.

  The literals:

    integers, YEAR, BIT, ENUM, SET   decimal digits (the sign comes from the
                                     SIGNEDNESS metadata of the table map)
    DECIMAL                          decimal digits
    DOUBLE                           18 significant digits
    FLOAT                            9 significant digits; not "exact": it
                                     must not be used to find a row
    DATE, TIME, DATETIME             quoted strings
    TIMESTAMP                        FROM_UNIXTIME(seconds.microseconds)
    CHAR, VARCHAR, TEXT              _charset X'hex' (the character set
                                     comes from the table map metadata)
    BINARY, VARBINARY, BLOB,
    GEOMETRY, VECTOR                 X'hex'

    JSON                             CAST(... AS JSON) of the text, or of
                                     JSON_OBJECT() and JSON_ARRAY() if it has
                                     values whose type the text does not have

  The diffs of partial updates of JSON (binlog_row_value_options) and columns
  whose signedness or character set is not in the table map are UNSUPPORTED.
*/

#define MYSQL_SERVER 1
#define WARP_MVIEW_INTERNAL 1

#include "warp_mview.h"

#include <algorithm>
#include <charconv>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>

#include "decimal.h"
#include "field_types.h"
#include "my_bitmap.h"
#include "my_byteorder.h"
#include "my_temporal.h"
#include "my_time.h"
#include "mysql/strings/m_ctype.h"
#include "mysql_time.h"
#include "sql-common/json_binary.h"
#include "sql-common/json_diff.h"
#include "sql-common/json_dom.h"
#include "sql-common/json_path.h"
#include "sql-common/my_decimal.h"
#include "sql/field_common_properties.h"  // has_signedess_information_type
#include "sql/psi_memory_key.h"
#include "sql_string.h"
#include "sql/current_thd.h"
#include "sql/log_event.h"
#include "sql/rpl_utility.h"  // table_def

namespace warp_mview {

Table_map_info::Table_map_info() = default;

Table_map_info::~Table_map_info() { delete def; }

/* The columns that have an entry in the charset metadata of a table map:
   see is_character_type() in sql/log_event.cc.  The type is the real type,
   i.e. ENUM and SET are not strings here. */
static bool has_charset_metadata(enum_field_types real_type) {
  switch (real_type) {
    case MYSQL_TYPE_STRING:
    case MYSQL_TYPE_VAR_STRING:
    case MYSQL_TYPE_VARCHAR:
    case MYSQL_TYPE_VECTOR:
    case MYSQL_TYPE_BLOB:
      return true;
    default:
      return false;
  }
}

bool Table_map_info::init(Table_map_log_event *ev) {
  db = ev->get_db_name();
  table = ev->get_table_name();
  column_count = ev->m_colcnt;
  if (column_count == 0 || ev->m_coltype == nullptr) return true;

  raw_type.assign(ev->m_coltype, ev->m_coltype + column_count);
  for (unsigned char t : raw_type) {
    switch (static_cast<enum_field_types>(t)) {
      case MYSQL_TYPE_TYPED_ARRAY: /* multi-valued index, layout not walked */
      case MYSQL_TYPE_INVALID:
      case MYSQL_TYPE_BOOL:
        return true;
      default:
        break;
    }
  }

  typedef mysql::binlog::event::Table_map_event::Optional_metadata_fields
      Optional_metadata;
  Optional_metadata fields(ev->m_optional_metadata,
                           ev->m_optional_metadata_len);
  const bool have_optional =
      ev->m_optional_metadata_len > 0 && fields.is_valid;

  std::vector<unsigned int> vector_dimensionality;
  if (table_def::vector_column_count(ev->m_coltype, column_count) > 0) {
    if (!have_optional) return true;
    vector_dimensionality = fields.m_vector_dimensionality;
  }
  def = new table_def(ev->m_coltype, column_count, ev->m_field_metadata,
                      static_cast<int>(ev->m_field_metadata_size),
                      ev->m_null_bits, ev->m_flags, vector_dimensionality);
  if (!def->is_valid() || def->size() != column_count) return true;

  is_unsigned.assign(column_count, -1);
  collation.assign(column_count, 0);
  json_columns = static_cast<unsigned>(def->json_column_count());

  /* SIGNEDNESS: one bit per numeric column, in column order */
  size_t sign_pos = 0;
  /* DEFAULT_CHARSET (default and exceptions by string column number) or
     COLUMN_CHARSET (one entry per string column) */
  const bool cs_default = !fields.m_default_charset.empty();
  size_t cs_pair = 0;
  size_t cs_pos = 0;
  unsigned string_column = 0;

  for (unsigned long i = 0; i < column_count; i++) {
    const enum_field_types binlog_type =
        static_cast<enum_field_types>(raw_type[i]);
    if (has_signedess_information_type(binlog_type)) {
      if (have_optional && sign_pos < fields.m_signedness.size())
        is_unsigned[i] = fields.m_signedness[sign_pos] ? 1 : 0;
      sign_pos++;
    }
    if (has_charset_metadata(def->type(i))) {
      if (have_optional) {
        if (cs_default) {
          const auto &pairs = fields.m_default_charset.charset_pairs;
          if (cs_pair < pairs.size() && pairs[cs_pair].first == string_column)
            collation[i] = pairs[cs_pair++].second;
          else
            collation[i] = fields.m_default_charset.default_charset;
        } else if (cs_pos < fields.m_column_charset.size()) {
          collation[i] = fields.m_column_charset[cs_pos];
        }
      }
      cs_pos++;
      string_column++;
    }
  }
  return false;
}

/* Rows_log_event keeps the rows in protected members.  A pointer to a
   member that is named through a derived class may be used on any object
   of the base class, so no object of this class is ever made. */
struct Rows_event_peek : public Rows_log_event {
  static const uchar *rows_begin(const Rows_log_event &e) {
    return e.*(&Rows_event_peek::m_rows_buf);
  }
  static const uchar *rows_end(const Rows_log_event &e) {
    return e.*(&Rows_event_peek::m_rows_end);
  }
};

static void append_hex(std::string *out, const uchar *data, size_t length) {
  static const char digits[] = "0123456789ABCDEF";
  out->reserve(out->size() + 2 * length);
  for (size_t i = 0; i < length; i++) {
    out->push_back(digits[data[i] >> 4]);
    out->push_back(digits[data[i] & 15]);
  }
}

/* The length in bytes of a CHAR or BINARY column, from its metadata (see
   max_display_length_for_field() in the binlog event library) */
static unsigned string_field_length(unsigned meta) {
  return (((meta >> 4) & 0x300) ^ 0x300) + (meta & 0x00ff);
}

/**
  The literal of a string value.

  @param pad_to  for BINARY(n), whose trailing 0x00 bytes are not in the
                 row image: the length of the column; 0 otherwise
*/
static bool string_literal(const uchar *data, size_t length, unsigned coll,
                           unsigned pad_to, std::string *out,
                           std::string *why) {
  if (coll == 0) {
    *why = "the character set of the column is not in the table map";
    return true;
  }
  if (coll == my_charset_bin.number) {
    out->append("X'");
    append_hex(out, data, length);
    for (size_t i = length; i < pad_to; i++) out->append("00");
    out->push_back('\'');
    return false;
  }
  const CHARSET_INFO *cs = get_charset(coll, MYF(0));
  if (cs == nullptr || cs->csname == nullptr) {
    *why = "unknown collation " + std::to_string(coll) + " of the column";
    return true;
  }
  out->push_back('_');
  out->append(cs->csname);
  out->append(" X'");
  append_hex(out, data, length);
  out->push_back('\'');
  return false;
}

/**
  The value of a part of a JSON document as SQL.

  @param sql  false: the text of the document has the types of all values,
              only look for one that it does not have
  @retval true  there is no SQL for it (*why is set), or, without sql, the
                text does not have its type
*/
static bool json_part(const Json_wrapper &value, bool sql, std::string *out,
                      std::string *why) {
  auto text = [&](const char *data, size_t length) {
    out->append("_utf8mb4 X'");
    append_hex(out, pointer_cast<const uchar *>(data), length);
    out->push_back('\'');
  };
  /* the text of a date or time, without quotes */
  auto temporal = [&]() {
    String str;
    if (value.to_string(&str, false, "", JsonDepthErrorHandler)) str.length(0);
    out->append(str.ptr(), str.length());
  };
  switch (value.type()) {
    case enum_json_type::J_OBJECT: {
      if (sql) out->append("JSON_OBJECT(");
      bool first = true;
      for (const auto &member : Json_object_wrapper(value)) {
        if (sql) {
          if (!first) out->push_back(',');
          text(member.first.data(), member.first.size());
          out->push_back(',');
        }
        first = false;
        if (json_part(member.second, sql, out, why)) return true;
      }
      break;
    }
    case enum_json_type::J_ARRAY:
      if (sql) out->append("JSON_ARRAY(");
      for (size_t i = 0; i < value.length(); i++) {
        if (sql && i != 0) out->push_back(',');
        if (json_part(value[i], sql, out, why)) return true;
      }
      break;
    case enum_json_type::J_NULL:
    case enum_json_type::J_BOOLEAN:
    case enum_json_type::J_INT:
    case enum_json_type::J_DOUBLE:
    case enum_json_type::J_STRING: {
      if (!sql) return false;
      String str;
      if (value.to_string(&str, true, "", JsonDepthErrorHandler)) {
        *why = "a JSON value cannot be printed";
        return true;
      }
      out->append("CAST(");
      text(str.ptr(), str.length());
      out->append(" AS JSON");
      break;
    }
    case enum_json_type::J_UINT:
      if (!sql) return true;
      out->append("CAST(" + std::to_string(value.get_uint()) + " AS UNSIGNED");
      break;
    case enum_json_type::J_DECIMAL: {
      if (!sql) return true;
      my_decimal dec;
      String str;
      if (value.get_decimal_data(&dec) ||
          my_decimal2string(E_DEC_FATAL_ERROR, &dec, &str) != E_DEC_OK) {
        *why = "a DECIMAL in a JSON value cannot be decoded";
        return true;
      }
      out->append("CAST(");
      out->append(str.ptr(), str.length());
      out->append(" AS DECIMAL(" + std::to_string(std::max(
                      1, std::max(dec.intg, 0) + dec.frac)) +
                  "," + std::to_string(dec.frac) + ")");
      break;
    }
    case enum_json_type::J_DATE:
    case enum_json_type::J_TIME:
    case enum_json_type::J_DATETIME: {
      if (!sql) return true;
      out->append("CAST('");
      temporal();
      out->append(value.type() == enum_json_type::J_DATE ? "' AS DATE"
                  : value.type() == enum_json_type::J_TIME
                      ? "' AS TIME(6)"
                      : "' AS DATETIME(6)");
      break;
    }
    case enum_json_type::J_TIMESTAMP: {
      if (!sql) return true;
      /* a typed column of JSON_TABLE() is the only expression with this
         type */
      out->append("(SELECT `c` FROM JSON_TABLE('[\"");
      temporal();
      out->append("\"]', '$[*]' COLUMNS (`c` TIMESTAMP(6) PATH '$')) `j`");
      break;
    }
    case enum_json_type::J_OPAQUE: {
      if (!sql) return true;
      /* only a column has these types: a column of JSON_TABLE() */
      std::string type;
      switch (value.field_type()) {
        case MYSQL_TYPE_TINY_BLOB:
          type = "TINYBLOB";
          break;
        case MYSQL_TYPE_BLOB:
          type = "BLOB";
          break;
        case MYSQL_TYPE_MEDIUM_BLOB:
          type = "MEDIUMBLOB";
          break;
        case MYSQL_TYPE_LONG_BLOB:
          type = "LONGBLOB";
          break;
        case MYSQL_TYPE_STRING:
          type = "BINARY(" + std::to_string(value.get_data_length()) + ")";
          break;
        case MYSQL_TYPE_VARCHAR:
        case MYSQL_TYPE_VAR_STRING:
        case MYSQL_TYPE_BIT:
          break;
        default:
          *why = "a JSON value has a type without a literal";
          return true;
      }
      const uchar *data = pointer_cast<const uchar *>(value.get_data());
      if (value.field_type() == MYSQL_TYPE_BIT) {
        ulonglong bits = 0;
        for (size_t i = 0; i < value.get_data_length(); i++)
          bits = bits << 8 | data[i];
        out->append("(SELECT `c` FROM JSON_TABLE('[" + std::to_string(bits) +
                    "]', '$[*]' COLUMNS (`c` BIT(" +
                    std::to_string(8 * value.get_data_length()) +
                    ") PATH '$')) `j`");
        break;
      }
      out->append(type.empty() ? "(X'"
                               : "(SELECT JSON_EXTRACT(JSON_ARRAY(`c`), "
                                 "'$[0]') FROM JSON_TABLE(JSON_ARRAY(X'");
      append_hex(out, data, value.get_data_length());
      out->append(type.empty() ? "'"
                               : "'), '$[*]' COLUMNS (`c` " + type +
                                     " PATH '$')) `j`");
      break;
    }
    default:
      *why = "a JSON value has a type without a literal";
      return true;
  }
  if (sql) out->push_back(')');
  return false;
}

/** The literal of a JSON document in the binary format */
static bool json_literal(const uchar *data, size_t length, std::string *out,
                         std::string *why) {
  const json_binary::Value binary =
      json_binary::parse_binary(pointer_cast<const char *>(data), length);
  if (binary.type() == json_binary::Value::ERROR) {
    *why = "a JSON value cannot be decoded";
    return true;
  }
  const Json_wrapper value(binary);
  std::string ignored;
  if (json_part(value, false, nullptr, &ignored)) {
    out->append("CAST(");
    if (json_part(value, true, out, why)) return true;
    out->append(" AS JSON)");
    return false;
  }
  String str;
  if (value.to_string(&str, true, "", JsonDepthErrorHandler)) {
    *why = "a JSON value cannot be printed";
    return true;
  }
  out->append("CAST(_utf8mb4 X'");
  append_hex(out, pointer_cast<const uchar *>(str.ptr()), str.length());
  out->append("' AS JSON)");
  return false;
}

/**
  The document after a partial update (binlog_row_value_options): the changes
  of the row event applied to the literal of the old document.

  @param data  the changes, behind the length of the field
*/
static bool json_diff_literal(const uchar *data, size_t length,
                              const std::string &before, std::string *out,
                              std::string *why) {
  std::string document = before;
  while (length > 0) {
    const std::optional<ReadJsonDiffResult> result =
        read_json_diff(data, length);
    if (!result.has_value()) {
      current_thd->clear_error();
      *why = "a partial update of a JSON column cannot be decoded";
      return true;
    }
    const Json_diff &diff = result->diff;
    String path;
    if (diff.path().to_string(&path)) {
      *why = "the path of a partial update cannot be printed";
      return true;
    }
    const char *function = "JSON_REMOVE(";
    if (diff.operation() == enum_json_diff_operation::REPLACE)
      function = "JSON_REPLACE(";
    else if (diff.operation() == enum_json_diff_operation::INSERT)
      function = diff.path().last_leg()->get_type() == jpl_array_cell
                     ? "JSON_ARRAY_INSERT("
                     : "JSON_INSERT(";
    document.insert(0, function);
    document.append(", _utf8mb4 X'");
    append_hex(&document, pointer_cast<const uchar *>(path.ptr()),
               path.length());
    document.push_back('\'');
    if (diff.operation() != enum_json_diff_operation::REMOVE) {
      document.append(", ");
      if (json_part(diff.value(), true, &document, why)) return true;
    }
    document.push_back(')');
    data += result->bytes_read;
    length -= result->bytes_read;
  }
  out->append(document);
  return false;
}

static void append_fraction(std::string *out, unsigned long usec,
                            unsigned dec) {
  if (dec == 0) return;
  if (dec > 6) dec = 6;
  char buf[16];
  snprintf(buf, sizeof(buf), ".%06lu", usec % 1000000UL);
  out->append(buf, 1 + dec);
}

/**
  Append the literal of one non-NULL key field.

  @param ptr   the field in the row image
  @param size  its size, from table_def::calc_field_size_checked()
*/
/* An integer as a decimal literal (snprintf is a large part of the time
   the reader spends on a row) */
template <typename T>
static void append_integer(std::string *out, T v) {
  char buf[24];
  const std::to_chars_result r = std::to_chars(buf, buf + sizeof(buf), v);
  out->append(buf, r.ptr);
}

/* An integer column (TINYINT .. BIGINT): its value */
static bool field_integer(const Table_map_info &map, unsigned col,
                          const uchar *ptr, uint32 size, longlong *value,
                          bool *is_unsigned, std::string *why) {
  if (map.is_unsigned[col] < 0) {
    *why = "the signedness of the column is not in the table map";
    return true;
  }
  *is_unsigned = map.is_unsigned[col] == 1;
  if (*is_unsigned) {
    ulonglong v = 0;
    switch (size) {
      case 1:
        v = ptr[0];
        break;
      case 2:
        v = uint2korr(ptr);
        break;
      case 3:
        v = uint3korr(ptr);
        break;
      case 4:
        v = uint4korr(ptr);
        break;
      case 8:
        v = uint8korr(ptr);
        break;
      default:
        *why = "unexpected integer size";
        return true;
    }
    *value = static_cast<longlong>(v);
  } else {
    longlong v = 0;
    switch (size) {
      case 1:
        v = static_cast<signed char>(ptr[0]);
        break;
      case 2:
        v = sint2korr(ptr);
        break;
      case 3:
        v = sint3korr(ptr);
        break;
      case 4:
        v = sint4korr(ptr);
        break;
      case 8:
        v = sint8korr(ptr);
        break;
      default:
        *why = "unexpected integer size";
        return true;
    }
    *value = v;
  }
  return false;
}

static bool is_integer_column_type(enum_field_types type) {
  return type == MYSQL_TYPE_TINY || type == MYSQL_TYPE_SHORT ||
         type == MYSQL_TYPE_INT24 || type == MYSQL_TYPE_LONG ||
         type == MYSQL_TYPE_LONGLONG;
}

static bool field_literal(const Table_map_info &map, unsigned col,
                          const uchar *ptr, uint32 size, std::string *out,
                          bool *exact, std::string *why) {
  *exact = true;
  const enum_field_types type = map.def->type(col);
  const unsigned meta = map.def->field_metadata(col);
  char buf[160];

  switch (type) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG: {
      longlong v = 0;
      bool uns = false;
      if (field_integer(map, col, ptr, size, &v, &uns, why)) return true;
      if (uns)
        append_integer(out, static_cast<ulonglong>(v));
      else
        append_integer(out, v);
      return false;
    }

    case MYSQL_TYPE_YEAR: {
      const unsigned y = ptr[0];
      snprintf(buf, sizeof(buf), "%u", y == 0 ? 0U : 1900U + y);
      out->append(buf);
      return false;
    }

    case MYSQL_TYPE_NEWDECIMAL: {
      /* as in calc_field_size(): precision in the high byte */
      const int precision = static_cast<int>(meta >> 8);
      const int scale = static_cast<int>(meta & 0xff);
      if (precision <= 0 || precision > 65 || scale < 0 || scale > 30 ||
          scale > precision ||
          decimal_bin_size(precision, scale) != static_cast<int>(size)) {
        *why = "malformed DECIMAL metadata";
        return true;
      }
      decimal_digit_t digits[9];
      decimal_t dec;
      dec.len = 9;
      dec.buf = digits;
      if (bin2decimal(ptr, &dec, precision, scale) != E_DEC_OK) {
        *why = "a DECIMAL key cannot be decoded";
        return true;
      }
      int len = sizeof(buf) - 1;
      if (decimal2string(&dec, buf, &len) != E_DEC_OK) {
        *why = "a DECIMAL key cannot be printed";
        return true;
      }
      out->append(buf, len);
      return false;
    }

    case MYSQL_TYPE_DOUBLE: {
      if (size != 8) {
        *why = "unexpected DOUBLE size";
        return true;
      }
      double v = float8get(ptr);
      if (!std::isfinite(v)) {
        *why = "a DOUBLE key is not finite";
        return true;
      }
      /* 17 significant digits identify a double; the exponent form is a
         valid approximate-value literal */
      snprintf(buf, sizeof(buf), "%.17e", v);
      out->append(buf);
      return false;
    }

    case MYSQL_TYPE_FLOAT: {
      if (size != 4) {
        *why = "unexpected FLOAT size";
        return true;
      }
      const float v = float4get(ptr);
      if (!std::isfinite(v)) {
        *why = "a FLOAT value is not finite";
        return true;
      }
      snprintf(buf, sizeof(buf), "%.8e", static_cast<double>(v));
      out->append(buf);
      *exact = false; /* a FLOAT column does not compare equal to it */
      return false;
    }

    case MYSQL_TYPE_NEWDATE: {
      const uint32 v = uint3korr(ptr);
      snprintf(buf, sizeof(buf), "'%04u-%02u-%02u'", v >> 9, (v >> 5) & 15,
               v & 31);
      out->append(buf);
      return false;
    }

    case MYSQL_TYPE_TIME2: {
      if (meta > 6) {
        *why = "malformed TIME metadata";
        return true;
      }
      Time_val t;
      Time_val::load_time(ptr, meta, &t);
      snprintf(buf, sizeof(buf), "'%s%02u:%02u:%02u", t.is_negative() ? "-" : "",
               t.hour(), t.minute(), t.second());
      out->append(buf);
      append_fraction(out, t.microsecond(), meta);
      out->push_back('\'');
      return false;
    }

    case MYSQL_TYPE_DATETIME2: {
      if (meta > 6) {
        *why = "malformed DATETIME metadata";
        return true;
      }
      MYSQL_TIME t;
      TIME_from_longlong_datetime_packed(
          &t, my_datetime_packed_from_binary(ptr, meta));
      snprintf(buf, sizeof(buf), "'%04u-%02u-%02u %02u:%02u:%02u", t.year,
               t.month, t.day, t.hour, t.minute, t.second);
      out->append(buf);
      append_fraction(out, t.second_part, meta);
      out->push_back('\'');
      return false;
    }

    case MYSQL_TYPE_TIMESTAMP2: {
      if (meta > 6) {
        *why = "malformed TIMESTAMP metadata";
        return true;
      }
      my_timeval tv;
      my_timestamp_from_binary(&tv, ptr, meta);
      if (tv.m_tv_sec == 0 && tv.m_tv_usec == 0) {
        out->append("'0000-00-00 00:00:00'");
        return false;
      }
      /* The date and time of the time zone of the session, which is UTC
         in the sessions of the daemon: every date and time is one point
         in time there.  A decimal argument keeps the microseconds. */
      snprintf(buf, sizeof(buf), "FROM_UNIXTIME(%lld.%06lld)",
               static_cast<long long>(tv.m_tv_sec),
               static_cast<long long>(tv.m_tv_usec));
      out->append(buf);
      return false;
    }

    case MYSQL_TYPE_BIT: {
      if (size == 0 || size > 8) {
        *why = "unexpected BIT size";
        return true;
      }
      ulonglong v = 0;
      for (uint32 i = 0; i < size; i++) v = (v << 8) | ptr[i]; /* big endian */
      append_integer(out, v);
      return false;
    }

    case MYSQL_TYPE_ENUM:
    case MYSQL_TYPE_SET: {
      if (size == 0 || size > 8) {
        *why = "unexpected ENUM or SET size";
        return true;
      }
      ulonglong v = 0;
      for (uint32 i = 0; i < size; i++)
        v |= static_cast<ulonglong>(ptr[i]) << (8 * i); /* little endian */
      append_integer(out, v);
      return false;
    }

    case MYSQL_TYPE_STRING: {
      const unsigned field_length = string_field_length(meta);
      const unsigned prefix = field_length > 255 ? 2 : 1;
      if (size < prefix) {
        *why = "truncated string";
        return true;
      }
      const size_t length = prefix == 1 ? ptr[0] : uint2korr(ptr);
      if (length != size - prefix) {
        *why = "inconsistent string length";
        return true;
      }
      return string_literal(ptr + prefix, length, map.collation[col],
                            field_length, out, why);
    }

    case MYSQL_TYPE_VARCHAR:
    case MYSQL_TYPE_VAR_STRING: {
      const unsigned prefix = meta > 255 ? 2 : 1;
      if (size < prefix) {
        *why = "truncated string";
        return true;
      }
      const size_t length = prefix == 1 ? ptr[0] : uint2korr(ptr);
      if (length != size - prefix) {
        *why = "inconsistent string length";
        return true;
      }
      return string_literal(ptr + prefix, length, map.collation[col], 0, out,
                            why);
    }

    case MYSQL_TYPE_TINY_BLOB:
    case MYSQL_TYPE_MEDIUM_BLOB:
    case MYSQL_TYPE_LONG_BLOB:
    case MYSQL_TYPE_BLOB: {
      /* the metadata is the number of length bytes, 1 to 4 */
      if (meta < 1 || meta > 4 || size < meta) {
        *why = "malformed BLOB metadata";
        return true;
      }
      return string_literal(ptr + meta, size - meta, map.collation[col], 0,
                            out, why);
    }

    case MYSQL_TYPE_GEOMETRY:
    case MYSQL_TYPE_VECTOR: {
      if (meta < 1 || meta > 4 || size < meta) {
        *why = "malformed GEOMETRY or VECTOR metadata";
        return true;
      }
      out->append("X'");
      append_hex(out, ptr + meta, size - meta);
      out->push_back('\'');
      return false;
    }

    case MYSQL_TYPE_JSON:
      if (meta < 1 || meta > 4 || size < meta) {
        *why = "malformed JSON metadata";
        return true;
      }
      return json_literal(ptr + meta, size - meta, out, why);

    default:
      *why = "a column of type " + std::to_string(static_cast<int>(type)) +
             " has no exact literal";
      return true;
  }
}

/* A length-encoded integer (net_store_length) */
static bool read_packed_int(const uchar **ptr, const uchar *end,
                            ulonglong *value) {
  if (*ptr >= end) return true;
  const uchar first = **ptr;
  size_t bytes;
  if (first < 251) {
    *value = first;
    (*ptr)++;
    return false;
  } else if (first == 252) {
    bytes = 2;
  } else if (first == 253) {
    bytes = 3;
  } else if (first == 254) {
    bytes = 8;
  } else {
    return true;
  }
  if (static_cast<size_t>(end - *ptr) < 1 + bytes) return true;
  ulonglong v = 0;
  for (size_t i = 0; i < bytes; i++)
    v |= static_cast<ulonglong>((*ptr)[1 + i]) << (8 * i);
  *value = v;
  *ptr += 1 + bytes;
  return false;
}

/**
  Walk one row image (see pack_row() in sql/rpl_record.cc):

    [value_options [partial_bits]]   after image of a PARTIAL_UPDATE only
    null_bits                        one bit per column of the image
    field ...                        the columns that are not NULL

  @param columns     the wanted columns
  @param before      the cells of the before image, for an after image
  @param[out] cells  one cell per wanted column
  @return the end of the image, nullptr when it cannot be walked
*/
static const uchar *walk_image(const Table_map_info &map, const uchar *ptr,
                               const uchar *end, const MY_BITMAP *cols,
                               bool has_value_options,
                               const std::vector<unsigned> &columns,
                               const std::vector<Cell> *before,
                               std::vector<Cell> *cells, std::string *why) {
  cells->assign(columns.size(), Cell());
  const uchar *partial_bits = nullptr;

  if (has_value_options) {
    ulonglong value_options = 0;
    if (read_packed_int(&ptr, end, &value_options) || value_options > 1) {
      *why = "unknown value options in a partial update";
      return nullptr;
    }
    if (value_options & 1) { /* PARTIAL_JSON_UPDATES: one bit per JSON column */
      const size_t bytes = (map.json_columns + 7) / 8;
      if (static_cast<size_t>(end - ptr) < bytes) {
        *why = "truncated partial bits";
        return nullptr;
      }
      partial_bits = ptr;
      ptr += bytes;
    }
  }

  unsigned image_columns = 0;
  for (unsigned long i = 0; i < map.column_count; i++)
    if (bitmap_is_set(cols, i)) image_columns++;
  const size_t null_bytes = (image_columns + 7) / 8;
  if (static_cast<size_t>(end - ptr) < null_bytes) {
    *why = "truncated null bits";
    return nullptr;
  }
  const uchar *null_bits = ptr;
  ptr += null_bytes;

  unsigned image_pos = 0;
  unsigned json_pos = 0;
  for (unsigned long i = 0; i < map.column_count; i++) {
    const bool is_json =
        map.def->type(static_cast<uint>(i)) == MYSQL_TYPE_JSON;
    const unsigned json_column = json_pos;
    if (is_json) json_pos++;
    if (!bitmap_is_set(cols, i)) continue;
    const bool is_null = (null_bits[image_pos / 8] >> (image_pos % 8)) & 1;
    image_pos++;

    uint32 size = 0;
    if (!is_null) {
      /* A JSON column of a partial update holds a diff, behind the same
         length bytes as a whole document, so its size is found the same
         way. */
      /* (9.7 has no table_def::calc_field_size_checked(): the length
         bytes of the field are read before the size is compared with
         what is left of the event) */
      if (ptr >= end ||
          (size = map.def->calc_field_size(static_cast<uint>(i), ptr),
           static_cast<size_t>(end - ptr) < size)) {
        *why = "a field does not fit in the row event";
        return nullptr;
      }
    }
    for (size_t k = 0; k < columns.size(); k++) {
      if (columns[k] != i) continue;
      Cell &cell = (*cells)[k];
      if (is_null) {
        cell.state = Cell_state::SQL_NULL;
        cell.set_text("NULL", 4);
        continue;
      }
      std::string reason;
      if (is_json && partial_bits != nullptr &&
          ((partial_bits[json_column / 8] >> (json_column % 8)) & 1) != 0) {
        const unsigned meta = map.def->field_metadata(static_cast<uint>(i));
        std::string document;
        if (before == nullptr || (*before)[k].state != Cell_state::VALUE)
          reason = "a partial update of a JSON column without the old value";
        if (!reason.empty() || size < meta ||
            json_diff_literal(ptr + meta, size - meta, (*before)[k].literal(),
                              &document, &reason)) {
          cell.state = Cell_state::UNSUPPORTED;
          cell.set_text(reason);
        } else {
          cell.state = Cell_state::VALUE;
          cell.exact = (*before)[k].exact;
          cell.set_text(document);
        }
        continue;
      }
      if (is_integer_column_type(map.def->type(static_cast<uint>(i)))) {
        /* the value itself, no text */
        longlong value = 0;
        bool is_unsigned = false;
        if (field_integer(map, static_cast<unsigned>(i), ptr, size, &value,
                          &is_unsigned, &reason)) {
          cell.state = Cell_state::UNSUPPORTED;
          cell.set_text(reason);
        } else {
          cell.state = Cell_state::VALUE;
          cell.set_integer(value, is_unsigned);
        }
        continue;
      }
      std::string literal;
      if (field_literal(map, static_cast<unsigned>(i), ptr, size, &literal,
                        &cell.exact, &reason)) {
        cell.state = Cell_state::UNSUPPORTED;
        cell.set_text(reason);
      } else {
        cell.state = Cell_state::VALUE;
        cell.set_text(literal);
      }
    }
    ptr += size;
  }
  return ptr;
}

void Cell::set_text(const char *text, size_t length) {
  release();
  m_length = static_cast<unsigned>(length);
  if (length <= sizeof(m_value.text)) {
    if (length > 0) memcpy(m_value.text, text, length);
    m_form = SHORT_TEXT;
  } else {
    m_value.heap = new char[length];
    memcpy(m_value.heap, text, length);
    m_form = LONG_TEXT;
  }
}

void Cell::copy_from(const Cell &other) {
  state = other.state;
  exact = other.exact;
  if (other.m_form == LONG_TEXT) {
    m_form = SIGNED_INTEGER;
    set_text(other.m_value.heap, other.m_length);
  } else {
    m_value = other.m_value;
    m_length = other.m_length;
    m_form = other.m_form;
  }
}

void Cell::append_literal(std::string *out) const {
  switch (m_form) {
    case SIGNED_INTEGER:
      append_integer(out, m_value.integer);
      break;
    case UNSIGNED_INTEGER:
      append_integer(out, static_cast<ulonglong>(m_value.integer));
      break;
    case SHORT_TEXT:
    case LONG_TEXT:
      out->append(text(), m_length);
      break;
  }
}

bool Cell::same_literal(const Cell &other) const {
  if (is_integer() && other.is_integer())
    return m_value.integer == other.m_value.integer &&
           (m_value.integer >= 0 || m_form == other.m_form);
  if (!is_integer() && !other.is_integer())
    return m_length == other.m_length &&
           memcmp(text(), other.text(), m_length) == 0;
  return literal() == other.literal();
}

/* The rows of a row event: its type, column count, column bitmaps and the
   images; see decode_rows() */
static bool decode_images(const Table_map_info &map,
                          mysql::binlog::event::Log_event_type type,
                          unsigned long width, const MY_BITMAP *cols,
                          const MY_BITMAP *cols_ai, const uchar *ptr,
                          const uchar *end,
                          const std::vector<unsigned> &columns,
                          std::vector<Row_change> *rows, std::string *why) {
  using namespace mysql::binlog::event;

  if (map.def == nullptr) {
    *why = "the table map cannot be decoded";
    return true;
  }
  for (unsigned ord : columns) {
    if (ord >= map.column_count) {
      *why = "the table map has fewer columns than the table definition";
      return true;
    }
  }
  if (width != map.column_count) {
    *why = "the row event and the table map disagree on the column count";
    return true;
  }

  const bool is_update =
      type == UPDATE_ROWS_EVENT || type == PARTIAL_UPDATE_ROWS_EVENT;
  const bool is_partial = type == PARTIAL_UPDATE_ROWS_EVENT;
  const bool is_write = type == WRITE_ROWS_EVENT;
  if (!is_update && !is_write && type != DELETE_ROWS_EVENT) {
    *why = "unknown row event type";
    return true;
  }

  if (cols->n_bits != map.column_count ||
      (is_update && cols_ai->n_bits != map.column_count)) {
    *why = "the column bitmaps of the row event have the wrong width";
    return true;
  }

  if (ptr == nullptr || end == nullptr || end < ptr) return false; /* no rows */

  while (ptr < end) {
    const uchar *row_begin = ptr;
    Row_change row;
    if (is_write) {
      row.kind = Row_change::INSERT;
      ptr = walk_image(map, ptr, end, cols, false, columns, nullptr,
                       &row.after, why);
    } else {
      row.kind = is_update ? Row_change::UPDATE : Row_change::DELETE;
      ptr = walk_image(map, ptr, end, cols, false, columns, nullptr,
                       &row.before, why);
      if (ptr != nullptr && is_update)
        ptr = walk_image(map, ptr, end, cols_ai, is_partial, columns,
                         &row.before, &row.after, why);
    }
    if (ptr == nullptr) return true;
    if (ptr <= row_begin) {
      /* a row of no bytes: the images cannot be walked */
      *why = "a row image of the row event is empty";
      return true;
    }
    rows->push_back(std::move(row));
  }
  return false;
}

bool decode_rows(const Table_map_info &map, Rows_log_event *ev,
                 const std::vector<unsigned> &columns,
                 std::vector<Row_change> *rows, std::string *why) {
  return decode_images(map, ev->get_type_code(), ev->get_width(),
                       ev->get_cols(), ev->get_cols_ai(),
                       Rows_event_peek::rows_begin(*ev),
                       Rows_event_peek::rows_end(*ev), columns, rows, why);
}

static void copy_bitmap(const MY_BITMAP *from, std::vector<my_bitmap_map> *to,
                        unsigned *bits) {
  *bits = from == nullptr ? 0 : from->n_bits;
  to->clear();
  if (from == nullptr || from->bitmap == nullptr) return;
  to->assign(from->bitmap, from->bitmap + no_words_in_map(from));
}

void copy_rows_event(Rows_log_event *ev, Rows_event_copy *copy) {
  copy->type = static_cast<int>(ev->get_type_code());
  copy->width = ev->get_width();
  const uchar *begin = Rows_event_peek::rows_begin(*ev);
  const uchar *end = Rows_event_peek::rows_end(*ev);
  if (begin != nullptr && end != nullptr && end > begin)
    copy->images.assign(begin, end);
  else
    copy->images.clear();
  copy_bitmap(ev->get_cols(), &copy->cols, &copy->cols_bits);
  copy_bitmap(ev->get_cols_ai(), &copy->cols_ai, &copy->cols_ai_bits);
}

bool decode_rows_copy(const Table_map_info &map, Rows_event_copy *copy,
                      const std::vector<unsigned> &columns,
                      std::vector<Row_change> *rows, std::string *why) {
  /* bitmap_init() clears the buffer: the bits are copied back */
  std::vector<my_bitmap_map> cols_buf(copy->cols), cols_ai_buf(copy->cols_ai);
  MY_BITMAP cols, cols_ai;
  cols.bitmap = nullptr;
  cols_ai.bitmap = nullptr;
  if (cols_buf.empty() ||
      bitmap_init(&cols, cols_buf.data(), copy->cols_bits)) {
    *why = "the row event has no column bitmap";
    return true;
  }
  std::copy(copy->cols.begin(), copy->cols.end(), cols_buf.begin());
  const bool has_ai = !cols_ai_buf.empty() &&
                      !bitmap_init(&cols_ai, cols_ai_buf.data(),
                                   copy->cols_ai_bits);
  if (has_ai)
    std::copy(copy->cols_ai.begin(), copy->cols_ai.end(),
              cols_ai_buf.begin());
  const uchar *begin = copy->images.empty() ? nullptr : copy->images.data();
  return decode_images(
      map, static_cast<mysql::binlog::event::Log_event_type>(copy->type),
      copy->width, &cols, has_ai ? &cols_ai : &cols, begin,
      begin == nullptr ? nullptr : begin + copy->images.size(), columns, rows,
      why);
}

}  // namespace warp_mview
