/*
  Parallel hash join of WARP tables inside the engine.

  MySQL joins the tables of a query one row at a time in one thread: it reads
  the rows of every table through the handler, builds a hash table from one
  input of a join and probes it with the rows of the other one.  A query that
  joins a large table (LINEITEM of TPC-H) to several others spends nearly all of
  its time in that single thread.  Here the engine joins the tables:

   * Every table but the largest one is read through its handler (with the
     conditions that were pushed down and the visibility rules of the
     transaction).  The columns that the join keys are made of are kept as
     arrays of integers, the row is kept as a compact image, and a hash table
     is made on the join key.
   * The partitions of the largest table (the probe table) are processed by
     worker threads: the pushed down conditions are evaluated with the bitmap
     indexes, the rows that the transaction can see are looked up in the hash
     tables, one table after the other, along the tree of the join conditions.
     A row that has no match in a table is dropped (inner join); a row that has
     several matches makes several result rows.
   * The result rows are returned by the handler of the probe table: the row
     of the probe table is read from its partition, the images of the other
     tables are copied into their records, which MySQL reads through the fields
     of those tables.  MySQL does the rest (conditions that are not
     equalities of two columns, aggregation, sorting).

  The plan that push_to_engine receives is changed: the join is replaced by a
  scan of the probe table (with a FILTER above it for the conditions that the
  engine does not evaluate).  It is only changed when the engine can do exactly
  what MySQL would, see warp_pj_collect and warp_pj_make_plan for what is
  accepted.  This file is included by ha_warp.cc, the plugin is a single
  translation unit.
*/

#ifndef WARP_PAR_JOIN_H
#define WARP_PAR_JOIN_H

#include <condition_variable>
#include "sql/mview.h"
#include <array>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "sql/join_optimizer/access_path.h"
#include "sql/filesort.h"
#include "sql/join_optimizer/walk_access_paths.h"
#include "sql/join_optimizer/relational_expression.h"

static inline bool warp_pj_no(int line) {
  if(getenv("WARP_PJ_TRACE") != nullptr) {
    sql_print_warning("WARP: parallel hash join not used, warp_par_join.h:%d", line);
  }
  return false;
}

static const int WARP_PJ_MAX_LEVELS = 16;  // tables of one join, the probe table included
static const int WARP_PJ_MAX_KEY = 4;      // columns of a join key
static const uint32_t WARP_PJ_NULL_ROW = 0xFFFFFFFFU;  // a row of the null supplying table of a left join without a match

struct warp_pj_key {
  int64_t v[WARP_PJ_MAX_KEY] = {0, 0, 0, 0};
  bool operator==(const warp_pj_key &o) const {
    return memcmp(v, o.v, sizeof(v)) == 0;
  }
};
struct warp_pj_key_hash {
  size_t operator()(const warp_pj_key &k) const {
    uint64_t h = 0x9E3779B97F4A7C15ULL;
    for(int i = 0; i < WARP_PJ_MAX_KEY; ++i) {
      h = (h ^ (uint64_t)k.v[i]) * 0xFF51AFD7ED558CCDULL;
      h ^= h >> 32;
    }
    return (size_t)h;
  }
};

/* A hash table made of the rows of a table: join key -> the rows that have
   it.  The rows of a key are chained: head gives the first row + 1 (0 is
   none), next[row] the next one + 1. */
struct warp_pj_hash {
  int width = 1;
  std::vector<uint32_t> next;
  /* a key of one column that is in a small range: a table indexed by key */
  std::vector<uint32_t> dense;
  int64_t dense_min = 0;
  uint64_t dense_range = 0;
  std::unordered_map<int64_t, uint32_t> sparse;
  std::unordered_map<warp_pj_key, uint32_t, warp_pj_key_hash> composite;

  inline uint32_t head(const int64_t *key) const {
    if(width == 1) {
      if(dense_range != 0) {
        const uint64_t k = (uint64_t)key[0] - (uint64_t)dense_min;
        return k < dense_range ? dense[k] : 0;
      }
      auto it = sparse.find(key[0]);
      return it == sparse.end() ? 0 : it->second;
    }
    warp_pj_key k;
    for(int i = 0; i < width; ++i) k.v[i] = key[i];
    auto it = composite.find(k);
    return it == composite.end() ? 0 : it->second;
  }

  /* keys[row * width + i] is the i-th column of the key of the row */
  void build(const std::vector<int64_t> &keys, size_t nrows, int width_arg) {
    width = width_arg;
    next.assign(nrows, 0);
    if(nrows == 0) {
      return;
    }
    if(width == 1) {
      int64_t lo = keys[0], hi = keys[0];
      for(size_t r = 1; r < nrows; ++r) {
        lo = std::min(lo, keys[r]);
        hi = std::max(hi, keys[r]);
      }
      const uint64_t range = (uint64_t)hi - (uint64_t)lo + 1;
      if(range != 0 && range <= (1ULL << 27) &&
         range <= std::max<uint64_t>(nrows * 16, 1ULL << 20)) {
        dense.assign(range, 0);
        dense_min = lo;
        dense_range = range;
        for(size_t r = 0; r < nrows; ++r) {
          uint32_t &slot = dense[(uint64_t)keys[r] - (uint64_t)lo];
          next[r] = slot;
          slot = (uint32_t)r + 1;
        }
      } else {
        sparse.reserve(nrows);
        for(size_t r = 0; r < nrows; ++r) {
          uint32_t &slot = sparse[keys[r]];
          next[r] = slot;
          slot = (uint32_t)r + 1;
        }
      }
      return;
    }
    composite.reserve(nrows);
    for(size_t r = 0; r < nrows; ++r) {
      warp_pj_key k;
      for(int i = 0; i < width; ++i) k.v[i] = keys[r * width + i];
      uint32_t &slot = composite[k];
      next[r] = slot;
      slot = (uint32_t)r + 1;
    }
  }
};

/* A column of a table of the join whose values the probing needs */
struct warp_pj_ref {
  int level = 0;   // 0: the probe table
  int slot = 0;    // probe table: position in warp_pj_plan::root_cols, other tables: in warp_pj_table::vals
};

/* A join condition between two tables that are not neighbours in the tree of
   the join (the tables are joined by other conditions too): it is checked when
   both rows are known. */
struct warp_pj_extra {
  warp_pj_ref a, b;
};

/* The way to a table: the key is made of columns of the parent */
struct warp_pj_edge {
  int parent = 0;
  int width = 0;
  int slot[WARP_PJ_MAX_KEY] = {0, 0, 0, 0};   // in the parent (see warp_pj_ref)
};

/* The columns of the tables of a join that an aggregation of its rows reads
   (see warp_par_gja.h), with their values: the values of a build table by the
   number of its row, the ones of a partition of the probe table by the number of
   the row among the rows that pass the conditions of the table. */
enum { WARP_GJ_INT = 0, WARP_GJ_DEC = 1, WARP_GJ_REAL = 2, WARP_GJ_STR = 3 };

struct warp_gj_colspec {
  uint field = 0;
  int kind = WARP_GJ_INT;     // INT: integers and temporal values (as they are stored), DEC: scaled by 10^scale
  int scale = 0;
  bool nullable = false;
};

struct warp_gj_arr {
  std::vector<int64_t> i;
  std::vector<double> d;
  std::vector<std::string> s;
  std::vector<uint8_t> nulls;   // empty: no NULLs
};

/* "-123.45" with the scale 2 is -12345; false if it does not fit 18 digits */
static bool warp_gj_parse_decimal(const std::string &text, int scale, int64_t *out) {
  size_t i = 0;
  bool negative = false;
  if(i < text.size() && (text[i] == '-' || text[i] == '+')) {
    negative = text[i] == '-';
    ++i;
  }
  __int128 value = 0;
  int fraction = -1;
  int digits = 0;
  for(; i < text.size(); ++i) {
    const char c = text[i];
    if(c == '.') {
      if(fraction >= 0) return false;
      fraction = 0;
      continue;
    }
    if(c < '0' || c > '9') return false;
    if(fraction >= 0) {
      if(fraction >= scale) continue;   // more digits than the scale are zeros
      ++fraction;
    }
    value = value * 10 + (c - '0');
    if(++digits > 24) return false;
  }
  for(int k = fraction < 0 ? 0 : fraction; k < scale; ++k) value *= 10;
  if(value > (__int128)999999999999999999LL) return false;
  *out = negative ? -(int64_t)value : (int64_t)value;
  return true;
}

/* The values of a column for the rows of the mask (count of them), in the order of the rows */
static bool warp_gj_load_column(ibis::part *part, const warp_gj_colspec &spec, const ibis::bitvector &mask,
                                size_t count, warp_gj_arr *out) {
  const std::string name = "c" + std::to_string(spec.field);
  const ibis::column *col = part->getColumn(name.c_str());
  if(col == nullptr) {
    return false;
  }
  auto take = [&](auto *values) {
    std::unique_ptr<std::remove_pointer_t<decltype(values)>> guard(values);
    if(!guard || guard->size() != count) return false;
    out->i.assign(guard->begin(), guard->end());
    return true;
  };
  switch(spec.kind) {
    case WARP_GJ_INT:
      switch(col->type()) {
        case ibis::BYTE:   if(!take(part->selectBytes(name.c_str(), mask))) return false; break;
        case ibis::UBYTE:  if(!take(part->selectUBytes(name.c_str(), mask))) return false; break;
        case ibis::SHORT:  if(!take(part->selectShorts(name.c_str(), mask))) return false; break;
        case ibis::USHORT: if(!take(part->selectUShorts(name.c_str(), mask))) return false; break;
        case ibis::INT:    if(!take(part->selectInts(name.c_str(), mask))) return false; break;
        case ibis::UINT:   if(!take(part->selectUInts(name.c_str(), mask))) return false; break;
        case ibis::LONG:   if(!take(part->selectLongs(name.c_str(), mask))) return false; break;
        case ibis::ULONG:  if(!take(part->selectULongs(name.c_str(), mask))) return false; break;
        default: return false;
      }
      break;
    case WARP_GJ_DEC: {
      std::unique_ptr<std::vector<std::string>> values(part->selectStrings(name.c_str(), mask));
      if(!values || values->size() != count) return false;
      out->i.resize(count);
      for(size_t k = 0; k < count; ++k) {
        if(!warp_gj_parse_decimal((*values)[k], spec.scale, &out->i[k])) return false;
      }
      break;
    }
    case WARP_GJ_REAL:
      if(col->type() == ibis::FLOAT) {
        std::unique_ptr<ibis::array_t<float>> values(part->selectFloats(name.c_str(), mask));
        if(!values || values->size() != count) return false;
        out->d.assign(values->begin(), values->end());
      } else if(col->type() == ibis::DOUBLE) {
        std::unique_ptr<ibis::array_t<double>> values(part->selectDoubles(name.c_str(), mask));
        if(!values || values->size() != count) return false;
        out->d.assign(values->begin(), values->end());
      } else {
        return false;
      }
      break;
    case WARP_GJ_STR: {
      std::unique_ptr<std::vector<std::string>> values(part->selectStrings(name.c_str(), mask));
      if(!values || values->size() != count) return false;
      out->s = std::move(*values);
      break;
    }
    default:
      return false;
  }
  if(spec.nullable) {
    const std::string null_name = "n" + std::to_string(spec.field);
    std::unique_ptr<ibis::array_t<unsigned char>> nulls(part->selectUBytes(null_name.c_str(), mask));
    if(!nulls || nulls->size() != count) return false;
    out->nulls.assign(nulls->begin(), nulls->end());
  }
  return true;
}

/* A part of the record that the rows of a joined table keep.  A string is kept
   without the bytes that its column has and the string does not use: a
   VARCHAR(25) has 101 bytes in the record, and every session that joins the
   table has the rows in memory. */
struct warp_pj_range {
  enum kind_t { BYTES, VAR1, VAR2, CHARS };   // CHARS: a CHAR, padded with spaces
  uint32_t offset;
  uint32_t length;
  kind_t kind;

  void append(std::vector<uchar> &arena, const uchar *record) const {
    const uchar *from = record + offset;
    uint32_t n = length;
    if(kind == VAR1) {
      n = std::min<uint32_t>(length, 1 + from[0]);
    } else if(kind == VAR2) {
      n = std::min<uint32_t>(length, 2 + uint2korr(from));
    } else if(kind == CHARS) {
      while(n > 0 && from[n - 1] == ' ') --n;
      const uchar size[2] = {(uchar)n, (uchar)(n >> 8)};
      arena.insert(arena.end(), size, size + 2);
    }
    arena.insert(arena.end(), from, from + n);
  }

  /* writes the part to the record, returns what follows it in the image */
  const uchar *restore(const uchar *image, uchar *record) const {
    uint32_t n = length;
    if(kind == VAR1) {
      n = std::min<uint32_t>(length, 1 + image[0]);
    } else if(kind == VAR2) {
      n = std::min<uint32_t>(length, 2 + uint2korr(image));
    } else if(kind == CHARS) {
      n = uint2korr(image);
      image += 2;
      memset(record + offset + n, ' ', length - n);
    }
    memcpy(record + offset, image, n);
    return image + n;
  }
};

/* The rows of a table that is joined to the probe table */
struct warp_pj_rows {
  std::vector<std::vector<int64_t>> vals;   // of the value_fields of the table
  std::vector<std::vector<uint8_t>> nulls;
  std::vector<uchar> arena;           // the images of the rows
  std::vector<uint64_t> image_at;     // where the image of a row begins
  std::vector<uint64_t> rowids;       // the row ids of the rows (position() of the handler)
  size_t nrows = 0;
  warp_pj_hash hash;
};

/* A table that is joined to the probe table, directly or through others */
struct warp_pj_table {
  TABLE *table = nullptr;
  ha_warp *handler = nullptr;
  warp_pj_edge edge;
  /* The table is the inner table of a LEFT JOIN: a row of its parent that has
     no match is returned with a row of NULLs.  The conditions of the join
     that are about this table only are checked when its rows are read. */
  bool null_side = false;
  std::vector<Item *> filters;
  std::string pushed_where;           // the conditions that FastBit evaluates when the table is read
  std::vector<std::pair<uint, const std::unordered_set<int64_t> *>> semi;   // column, the values that have a match
  std::vector<uint> own_key_fields;   // columns of this table in the key of its edge
  std::vector<uint> value_fields;     // columns kept as integers
  /* what MySQL reads: the null bytes and the columns of the read set */
  std::vector<warp_pj_range> ranges;
  std::vector<warp_gj_colspec> gj_specs;   // the columns that the aggregation reads, in gj
  std::vector<warp_gj_arr> gj;             // their values for the rows of the table
  uint32_t image_len = 0;             // the bytes of the ranges in the record
  /* not changed after they are read: several sessions can have the same ones
     (warp_pj_build_shared) */
  std::shared_ptr<warp_pj_rows> data = std::make_shared<warp_pj_rows>();
  uint64_t estimate = 0;              // rows of the table, for ordering

  int slot_of(uint field) const {
    for(size_t i = 0; i < value_fields.size(); ++i) {
      if(value_fields[i] == field) return (int)i;
    }
    return -1;
  }
};

/* the result rows of a partition of the probe table */
struct warp_pj_result {
  std::string dir;
  size_t stride = 0;
  std::vector<uint32_t> data;     // stride values per row: the row of the probe table in the partition, rows of the other tables
  std::vector<std::vector<int64_t>> keys;   // the values of the exported columns (warp_pj_plan::exports) for every row
  size_t rows() const { return stride == 0 ? 0 : data.size() / stride; }
};

/* An inner join of the block with a derived table (a subquery that
   MySQL materializes once) on a column of one of the tables: before the tables
   are read, the engine materializes it and drops the rows of the table whose
   column has no match, which MySQL would do for every row of the join result
   (the join of MySQL stays, this only makes the engine's result smaller). */
struct warp_pj_semi {
  AccessPath *materialize = nullptr;
  JOIN *join = nullptr;
  Field *outer = nullptr;       // the column of the table of the join
  Field *inner = nullptr;       // the column of the derived table
  int level = 0;                // the table of the plan that the column belongs to
  std::unordered_set<int64_t> keys;
  std::vector<TABLE *> sources;  // the tables that the subquery reads
};

/* The materialized subquery tables of the semis of the query that is being
   planned (warp_pj_find_semi and warp_pj_find_semi_hash): the columns of
   those tables do not join tables of the plan, the rows of the table that
   an equality compares to one of them are limited to its keys instead. */
static thread_local std::vector<AccessPath *> warp_pj_semi_materializes;
static thread_local std::vector<TABLE *> warp_pj_semi_tables;

/* Does the condition read a column of a materialized subquery table of a
   semi?  Those columns do not join tables of the plan: the equality that
   compares them is the semi, not a join of the plan. */
static bool warp_pj_touches_semi_table(Item *condition) {
  for(TABLE *t : warp_pj_semi_tables) {
    if((condition->used_tables() & t->pos_in_table_list->map()) != 0) {
      return true;
    }
  }
  return false;
}

/* The scans of the statement that are limited to the keys of a table (see
   warp_try_semi_keys): the join of the engine exports the values of those
   columns when it is made. */
static thread_local std::vector<std::shared_ptr<ha_warp::warp_semi_in>> warp_semi_registry;
static thread_local ulonglong warp_semi_registry_query = 0;

/* The values of a column of one of the tables of the join in the rows of its result,
   for the scans of other tables that are limited to them (see
   ha_warp::pj_collect_keys): the join is made before those scans are read. */
struct warp_pj_export {
  TABLE *table = nullptr;
  uint field = 0;
  int level = 0;
  int slot = 0;
  std::vector<int64_t> keys;      // sorted and distinct
  bool ready = false;
};

/* Where the rows of the result of the join go instead of the result: an
   aggregation of the rows (see warp_par_agg.h).  A slice of the rows of a
   partition has its own local state. */
struct warp_pj_prober;
struct warp_pj_sink {
  virtual ~warp_pj_sink() {}
  virtual void *begin() = 0;
  virtual void add(void *local, const warp_pj_prober &prober) = 0;
  virtual void end(void *local) = 0;
};

struct warp_pj_plan {
  THD *thd = nullptr;
  TABLE *probe = nullptr;
  ha_warp *probe_handler = nullptr;
  std::vector<warp_pj_table> tables;     // [0] is the probe table (only table and handler are set)
  std::vector<std::vector<warp_pj_extra>> extras;   // by the level that completes them
  std::vector<uint> root_cols;           // columns of the probe table that are read from every partition
  std::vector<int> root_null_slot;       // position of the NULL markers in root_nulls, -1: not nullable
  std::vector<uint> root_nulls;
  std::vector<warp_gj_colspec> gj_probe;  // the columns of the probe table that the aggregation reads
  std::string probe_where;               // pushed down conditions of the probe table
  /* The keys of the small tables that are joined to the probe table: only the rows
     of the probe table that have one of them can match (set when the join is made) */
  struct warp_pj_key_limit {
    uint field = 0;
    std::vector<int64_t> keys;           // ascending
  };
  std::vector<warp_pj_key_limit> probe_limits;
  /* The rows of the probe table that a semi demands: the keys of the
     materialized subquery of the semi (level 0, read when the join is made).
     A row is looked up in them while it is read, whatever their number: the
     condition that limits the partition is only an optimization. */
  struct warp_pj_probe_semi {
    int slot = -1;        // position of the column in root_cols
    size_t semi = 0;      // position in semis (level 0)
  };
  std::vector<warp_pj_probe_semi> probe_semis;
  std::vector<uint> where_fields;
  int nbuild = 0;                        // tables[1..nbuild] are joined to the probe table
  std::vector<warp_pj_semi> semis;
  /* The rows of the join are read for the distinct values of columns of one
     table only (the subquery of IN, a materialization that removes the
     duplicates, see warp_pj_distinct_fields): a row of that table is returned
     in one row of the join, not in every row that it is joined to.
     distinct_seen has one flag for every row of that table. */
  int distinct_level = 0;                // 0: every row of the join is returned
  std::unique_ptr<std::atomic<uint8_t>[]> distinct_seen;

  /* the result */
  std::vector<warp_pj_result> results;
  bool computed = false;
  /* The values of a column of the probe table in the result rows are kept, for
     the scans of other tables that are limited to them (see
     ha_warp::pj_collect_keys): the join is made before the tables of those
     scans are read. */
  std::vector<warp_pj_export> exports;
  std::shared_ptr<warp_pj_sink> sink;
  bool prefetched = false;           // the join was made, pj_run does not make it again
  /* the failure is that the FastBit cache is too small for the columns that
     the join reads */
  std::atomic<bool> out_of_cache{false};

  /* the tables that follow the probe table (see ha_warp::pj_follower) read
     their row from here once the join is made */
  bool serving = false;
  uint32_t current[WARP_PJ_MAX_LEVELS] = {0};

  /* the scan that returns it */
  size_t out_part = 0;
  size_t out_pos = 0;
  std::vector<uint32_t> out_rows;      // the rows of the probe partition that the result has, ascending
  ibis::table *out_base = nullptr;
  ibis::table *out_filtered = nullptr;
  ibis::table::cursor *out_cursor = nullptr;

  void close_output() {
    delete out_cursor;
    delete out_filtered;
    delete out_base;
    out_cursor = nullptr;
    out_filtered = nullptr;
    out_base = nullptr;
  }
  ~warp_pj_plan() { close_output(); }
};

/* ---------------------------------------------------------------------- */
/* the part of the work that does not depend on the data                  */
/* ---------------------------------------------------------------------- */

static bool warp_pj_int_key(Field *field) {
  if(field == nullptr) {
    return warp_pj_no(__LINE__);
  }
  switch(field->real_type()) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
      return true;
    case MYSQL_TYPE_LONGLONG:
      return !field->is_flag_set(UNSIGNED_FLAG);
    default:
      return warp_pj_no(__LINE__);
  }
}

typedef std::pair<Field *, Field *> warp_pj_pair;

/* an equality of two columns of two tables; null_table is the inner table of
   the LEFT JOIN that the equality is a condition of, if it is */
struct warp_pj_pair_info {
  Field *a = nullptr;
  Field *b = nullptr;
  TABLE *null_table = nullptr;
  Item *item = nullptr;      // the condition (of a filter), to leave it to MySQL
};

struct warp_pj_collector {
  std::vector<TABLE *> tables;
  std::vector<warp_pj_pair_info> pairs;       // the join conditions
  std::vector<warp_pj_pair_info> candidates;  // equalities of filters, join keys if no outer join is involved
  std::vector<Item *> residual;               // conditions that MySQL evaluates for the result rows
  std::set<TABLE *> null_side;
  std::map<TABLE *, std::vector<Item *>> leaf_filters;  // conditions of the null side tables
};

/* An integer column that the engine can join on, without a trace */
static bool warp_pj_int_field(const Field *field) {
  if(field == nullptr) {
    return false;
  }
  switch(field->real_type()) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
      return true;
    case MYSQL_TYPE_LONGLONG:
      return !field->is_flag_set(UNSIGNED_FLAG);
    default:
      return false;
  }
}

/* Can the lookup by part k of the key find rows that are NULL for a value that
   is NULL?  The lookup is marked as one that rejects NULL if the comparison is
   not <=> and the value can be NULL (also in a row that an outer join made). */
static bool warp_ref_matches_null(const Index_lookup *ref, uint k) {
  const Item *value = ref->items[k]->real_item();
  if((ref->null_rejecting & ((key_part_map)1 << k)) != 0 || value->type() != Item::FIELD_ITEM) {
    return false;
  }
  const Field *field = down_cast<const Item_field *>(value)->field;
  return field != nullptr && (field->is_nullable() || field->table->is_nullable());
}

static bool warp_pj_add_equality(Item_eq_base *condition, warp_pj_collector &collector, TABLE *null_table) {
  if(condition->functype() != Item_func::EQ_FUNC) {
    return warp_pj_no(__LINE__);  // <=> is NULL safe
  }
  Item *left = condition->get_arg(0)->real_item();
  Item *right = condition->get_arg(1)->real_item();
  if(left->type() != Item::FIELD_ITEM || right->type() != Item::FIELD_ITEM) {
    return warp_pj_no(__LINE__);
  }
  Field *lf = down_cast<Item_field *>(left)->field;
  Field *rf = down_cast<Item_field *>(right)->field;
  if(lf == nullptr || rf == nullptr || lf->table == rf->table) {
    return warp_pj_no(__LINE__);
  }
  warp_pj_pair_info pair;
  pair.a = lf;
  pair.b = rf;
  pair.null_table = null_table;
  collector.pairs.push_back(pair);
  return true;
}

/* A condition of the block that MySQL has not made a join condition of (the
   FILTER of an inner table of a nested loop, for example): an equality of two
   integer columns of two tables is a candidate for a join key, the tables of
   the block can be joined along it (see warp_pj_make_plan).  The other
   conditions are evaluated by MySQL for the result rows.  A condition joined
   by AND is taken apart. */
/* an equality of two integer columns of two tables */
static bool warp_pj_eq_pair(Item *item, Field **a, Field **b) {
  if(item->type() != Item::FUNC_ITEM || down_cast<Item_func *>(item)->functype() != Item_func::EQ_FUNC) {
    return false;
  }
  Item_func *eq = down_cast<Item_func *>(item);
  Item *left = eq->arguments()[0]->real_item();
  Item *right = eq->arguments()[1]->real_item();
  if(left->type() != Item::FIELD_ITEM || right->type() != Item::FIELD_ITEM) {
    return false;
  }
  Field *lf = down_cast<Item_field *>(left)->field;
  Field *rf = down_cast<Item_field *>(right)->field;
  if(lf == nullptr || rf == nullptr || lf->table == rf->table || !warp_pj_int_field(lf) || !warp_pj_int_field(rf)) {
    return false;
  }
  *a = lf;
  *b = rf;
  return true;
}

static void warp_pj_flatten_and(Item *item, std::vector<Item *> *out) {
  if(item->type() == Item::COND_ITEM && down_cast<Item_cond *>(item)->functype() == Item_func::COND_AND_FUNC) {
    List_iterator_fast<Item> it(*down_cast<Item_cond *>(item)->argument_list());
    for(Item *part = it++; part != nullptr; part = it++) warp_pj_flatten_and(part, out);
  } else {
    out->push_back(item);
  }
}

static void warp_pj_add_filter(Item *item, warp_pj_collector &collector) {
  if(item == nullptr) {
    return;
  }
  /* The condition of every branch of an OR has an equality of two columns:
     the rows of the join have it, it is a key of the join (the OR is still
     evaluated for the rows of the join). */
  if(item->type() == Item::COND_ITEM && down_cast<Item_cond *>(item)->functype() == Item_func::COND_OR_FUNC) {
    std::vector<std::vector<Item *>> branches;
    List_iterator_fast<Item> it(*down_cast<Item_cond *>(item)->argument_list());
    for(Item *branch = it++; branch != nullptr; branch = it++) {
      branches.emplace_back();
      warp_pj_flatten_and(branch, &branches.back());
    }
    if(branches.size() >= 2) {
      for(Item *first : branches[0]) {
        Field *a, *b;
        if(!warp_pj_eq_pair(first, &a, &b)) continue;
        bool in_all = true;
        for(size_t k = 1; k < branches.size() && in_all; ++k) {
          bool found = false;
          for(Item *other : branches[k]) {
            Field *x, *y;
            if(warp_pj_eq_pair(other, &x, &y) && ((x == a && y == b) || (x == b && y == a))) found = true;
          }
          in_all = found;
        }
        if(in_all) {
          warp_pj_pair_info pair;
          pair.a = a;
          pair.b = b;
          pair.item = first;
          collector.candidates.push_back(pair);
        }
      }
    }
    collector.residual.push_back(item);
    return;
  }
  if(item->type() == Item::COND_ITEM &&
     down_cast<Item_cond *>(item)->functype() == Item_func::COND_AND_FUNC) {
    List_iterator_fast<Item> it(*down_cast<Item_cond *>(item)->argument_list());
    for(Item *part = it++; part != nullptr; part = it++) {
      warp_pj_add_filter(part, collector);
    }
    return;
  }
  if(item->type() == Item::FUNC_ITEM &&
     down_cast<Item_func *>(item)->functype() == Item_func::EQ_FUNC) {
    Item_func *eq = down_cast<Item_func *>(item);
    Item *left = eq->arguments()[0]->real_item();
    Item *right = eq->arguments()[1]->real_item();
    if(left->type() == Item::FIELD_ITEM && right->type() == Item::FIELD_ITEM) {
      Field *lf = down_cast<Item_field *>(left)->field;
      Field *rf = down_cast<Item_field *>(right)->field;
      if(lf != nullptr && rf != nullptr && lf->table != rf->table &&
         warp_pj_int_field(lf) && warp_pj_int_field(rf)) {
        warp_pj_pair_info pair;
        pair.a = lf;
        pair.b = rf;
        pair.item = item;
        collector.candidates.push_back(pair);
        return;
      }
    }
  }
  collector.residual.push_back(item);
}

/* The tables of the table map of the condition: is it about this table only? */
static bool warp_pj_only_table(Item *condition, TABLE *table) {
  const table_map used = condition->used_tables() & ~(OUTER_REF_TABLE_BIT | RAND_TABLE_BIT);
  return used == table->pos_in_table_list->map() && !condition->has_subquery() &&
         !condition->has_stored_program();
}

/* The inner side of a LEFT JOIN: one table, read with its conditions (the part
   of a condition of the join that the engine did not push down is evaluated
   when the rows are read, before the join) */
static bool warp_pj_collect_null_side(AccessPath *path, warp_pj_collector &collector) {
  std::vector<Item *> filters;
  while(path->type == AccessPath::FILTER) {
    filters.push_back(path->filter().condition);
    path = path->filter().child;
  }
  TABLE *table = nullptr;
  if(path->type == AccessPath::TABLE_SCAN) {
    table = path->table_scan().table;
  } else if(path->type == AccessPath::REF || path->type == AccessPath::EQ_REF) {
    table = path->type == AccessPath::REF ? path->ref().table : path->eq_ref().table;
    Index_lookup *ref = path->type == AccessPath::REF ? path->ref().ref : path->eq_ref().ref;
    if(table == nullptr || ref == nullptr || ref->key_parts != 1) {
      return warp_pj_no(__LINE__);
    }
    Item *value = ref->items[0]->real_item();
    if(value->type() != Item::FIELD_ITEM) {
      return warp_pj_no(__LINE__);
    }
    Field *outer_field = down_cast<Item_field *>(value)->field;
    Field *key_field = table->key_info[ref->key].key_part[0].field;
    if(outer_field == nullptr || key_field == nullptr || outer_field->table == table) {
      return warp_pj_no(__LINE__);
    }
    if(key_field->is_nullable() && warp_ref_matches_null(ref, 0)) {
      return warp_pj_no(__LINE__);  // <=> is NULL safe
    }
    warp_pj_pair_info pair;
    pair.a = outer_field;
    pair.b = key_field;
    pair.null_table = table;
    collector.pairs.push_back(pair);
  } else {
    return warp_pj_no(__LINE__);
  }
  if(table == nullptr || dynamic_cast<ha_warp *>(table->file) == nullptr) {
    return warp_pj_no(__LINE__);
  }
  for(Item *filter : filters) {
    if(!warp_pj_only_table(filter, table)) {
      return warp_pj_no(__LINE__);
    }
  }
  collector.tables.push_back(table);
  collector.null_side.insert(table);
  collector.leaf_filters[table] = filters;
  return true;
}

/* The tables, the equalities between two columns and the other conditions of a
   tree of joins.  Inner joins: a FILTER in the tree (the part of a condition
   that the engine did not take over) or a condition that is not an equality
   is not given up: it is evaluated by MySQL for the result rows, which is the
   same for inner joins.  A LEFT JOIN whose inner side is one table is joined
   by the engine too (the table that has no match gets a row of NULLs). */
static bool warp_pj_collect(AccessPath *path, warp_pj_collector &collector) {
  switch(path->type) {
    case AccessPath::TABLE_SCAN: {
      TABLE *table = path->table_scan().table;
      if(table == nullptr || dynamic_cast<ha_warp *>(table->file) == nullptr) {
        return warp_pj_no(__LINE__);
      }
      collector.tables.push_back(table);
      return true;
    }
    case AccessPath::REF:
    case AccessPath::EQ_REF: {
      TABLE *table = path->type == AccessPath::REF ? path->ref().table : path->eq_ref().table;
      Index_lookup *ref = path->type == AccessPath::REF ? path->ref().ref : path->eq_ref().ref;
      /* every part of the key is a column of a table before it: a lookup by
         several columns (the key of partsupp) joins by all of them */
      if(table == nullptr || ref == nullptr || ref->key_parts < 1 ||
         ref->key_parts > (uint)WARP_PJ_MAX_KEY || dynamic_cast<ha_warp *>(table->file) == nullptr) {
        return warp_pj_no(__LINE__);
      }
      std::vector<warp_pj_pair_info> parts;
      for(uint k = 0; k < ref->key_parts; ++k) {
        Item *value = ref->items[k]->real_item();
        if(value->type() != Item::FIELD_ITEM) {
          return warp_pj_no(__LINE__);
        }
        Field *outer_field = down_cast<Item_field *>(value)->field;
        Field *key_field = table->key_info[ref->key].key_part[k].field;
        if(outer_field == nullptr || key_field == nullptr || outer_field->table == table) {
          return warp_pj_no(__LINE__);
        }
        if(key_field->is_nullable() && warp_ref_matches_null(ref, k)) {
          return warp_pj_no(__LINE__);  // <=> is NULL safe
        }
        warp_pj_pair_info pair;
        pair.a = outer_field;
        pair.b = key_field;
        parts.push_back(pair);
      }
      collector.tables.push_back(table);
      collector.pairs.insert(collector.pairs.end(), parts.begin(), parts.end());
      return true;
    }
    case AccessPath::FILTER:
      warp_pj_add_filter(path->filter().condition, collector);
      return warp_pj_collect(path->filter().child, collector);
    case AccessPath::NESTED_LOOP_JOIN: {
      const auto &join = path->nested_loop_join();
      if(join.join_type != JoinType::INNER && join.join_type != JoinType::OUTER) {
        return warp_pj_no(__LINE__);
      }
      const bool outer_join = join.join_type == JoinType::OUTER;
      if(outer_join) {
        if(!warp_pj_collect(join.outer, collector)) {
          return false;
        }
        TABLE *null_table = nullptr;
        const size_t before = collector.tables.size();
        if(!warp_pj_collect_null_side(join.inner, collector)) {
          return false;
        }
        null_table = collector.tables[before];
        /* the conditions of the join are the ones of the inner table's filters
           (the reference of an index lookup was added above) */
        if(join.join_predicate != nullptr && join.join_predicate->expr != nullptr) {
          const RelationalExpression *expr = join.join_predicate->expr;
          for(Item *condition : expr->join_conditions) {
            if(!warp_pj_only_table(condition, null_table)) {
              return warp_pj_no(__LINE__);
            }
            collector.leaf_filters[null_table].push_back(condition);
          }
          for(Item_eq_base *condition : expr->equijoin_conditions) {
            if(!warp_pj_add_equality(condition, collector, null_table)) {
              return false;
            }
          }
        }
        return true;
      }
      if(join.join_predicate != nullptr && join.join_predicate->expr != nullptr) {
        const RelationalExpression *expr = join.join_predicate->expr;
        for(Item *condition : expr->join_conditions) {
          if(warp_pj_touches_semi_table(condition)) continue;
          warp_pj_add_filter(condition, collector);
        }
        for(Item_eq_base *condition : expr->equijoin_conditions) {
          if(warp_pj_touches_semi_table(condition)) continue;
          if(!warp_pj_add_equality(condition, collector, nullptr)) {
            return false;
          }
        }
      }
      return warp_pj_collect(join.outer, collector) && warp_pj_collect(join.inner, collector);
    }
    case AccessPath::HASH_JOIN: {
      const JoinPredicate *predicate = path->hash_join().join_predicate;
      if(predicate == nullptr || predicate->expr == nullptr ||
         (predicate->expr->type != RelationalExpression::INNER_JOIN &&
          predicate->expr->type != RelationalExpression::LEFT_JOIN) ||
         path->hash_join().rewrite_semi_to_inner) {
        return warp_pj_no(__LINE__);
      }
      if(predicate->expr->type == RelationalExpression::LEFT_JOIN) {
        if(!warp_pj_collect(path->hash_join().outer, collector)) {
          return false;
        }
        const size_t before = collector.tables.size();
        if(!warp_pj_collect_null_side(path->hash_join().inner, collector)) {
          return false;
        }
        TABLE *null_table = collector.tables[before];
        for(Item *condition : predicate->expr->join_conditions) {
          if(!warp_pj_only_table(condition, null_table)) {
            return warp_pj_no(__LINE__);
          }
          collector.leaf_filters[null_table].push_back(condition);
        }
        for(Item_eq_base *condition : predicate->expr->equijoin_conditions) {
          if(!warp_pj_add_equality(condition, collector, null_table)) {
            return false;
          }
        }
        return true;
      }
      for(Item *condition : predicate->expr->join_conditions) {
        if(warp_pj_touches_semi_table(condition)) continue;
        warp_pj_add_filter(condition, collector);
      }
      for(Item_eq_base *condition : predicate->expr->equijoin_conditions) {
        if(warp_pj_touches_semi_table(condition)) continue;
        if(!warp_pj_add_equality(condition, collector, nullptr)) {
          return false;
        }
      }
      return warp_pj_collect(path->hash_join().outer, collector) &&
             warp_pj_collect(path->hash_join().inner, collector);
    }
    case AccessPath::MATERIALIZE:
      /* the materialized subquery table of a semi: it is not a table of
         the join, the rows of the table that its equality compares to
         one of its columns are limited to its keys instead */
      for(AccessPath *m : warp_pj_semi_materializes) {
        if(m == path) {
          return true;
        }
      }
      return warp_pj_no(__LINE__);
    default:
      return warp_pj_no(__LINE__);
  }
}

/* Can MySQL read the column from a compact image of the record?  A BLOB or
   JSON value is a pointer to memory of the scan. */
static bool warp_pj_copyable(Field *field) {
  switch(field->real_type()) {
    case MYSQL_TYPE_TINY_BLOB:
    case MYSQL_TYPE_MEDIUM_BLOB:
    case MYSQL_TYPE_BLOB:
    case MYSQL_TYPE_LONG_BLOB:
    case MYSQL_TYPE_JSON:
    case MYSQL_TYPE_GEOMETRY:
      return false;
    default:
      return !(field->all_flags() & BLOB_FLAG);
  }
}

static uint64_t warp_pj_rows_of(ha_warp *handler) {
  try {
    warp_table_read_lock lock(handler->get_warp_share()->data_dir_name);
    return warp_table_estimate(handler->get_warp_share()->data_dir_name, "");
  } catch(...) {
    return 0;
  }
}

/* The plan for the tree of joins of path, or none. */
static std::shared_ptr<warp_pj_plan> warp_pj_make_plan(THD *thd, AccessPath *path,
                                                       std::vector<Item *> *residual) {
  std::shared_ptr<warp_pj_plan> none;
  warp_pj_collector collector;
  if(!warp_pj_collect(path, collector)) {
    return none;
  }
  std::vector<TABLE *> &tables = collector.tables;
  /* the equalities of the filters join the tables of the block, unless a table
     of an outer join is one of them (MySQL evaluates the condition: it is
     about rows that may have NULLs) */
  std::vector<warp_pj_pair_info> pairs = collector.pairs;
  *residual = collector.residual;
  for(const warp_pj_pair_info &candidate : collector.candidates) {
    if(collector.null_side.count(candidate.a->table) || collector.null_side.count(candidate.b->table)) {
      residual->push_back(candidate.item);
    } else {
      pairs.push_back(candidate);
    }
  }
  if(tables.size() < 2 || tables.size() > (size_t)WARP_PJ_MAX_LEVELS) {
    return (warp_pj_no(__LINE__), none);
  }
  for(size_t i = 0; i < tables.size(); ++i) {
    for(size_t j = i + 1; j < tables.size(); ++j) {
      if(tables[i] == tables[j]) {
        return (warp_pj_no(__LINE__), none);  // the same table twice (a REF below a scan)
      }
    }
  }
  const uint64_t min_rows = THDVAR(thd, parallel_join_min_rows);

  /* the probe table is the largest one that is not the inner table of a LEFT
     JOIN (the rows of the outer table are all returned) */
  std::vector<uint64_t> rows(tables.size());
  size_t probe_index = tables.size();
  uint64_t largest = 0;
  for(size_t i = 0; i < tables.size(); ++i) {
    ha_warp *ha = dynamic_cast<ha_warp *>(tables[i]->file);
    if(ha->locks_rows_on_read() || ha->is_partition_child) {
      return (warp_pj_no(__LINE__), none);
    }
    rows[i] = warp_pj_rows_of(ha);
    largest = std::max(largest, rows[i]);
    if(collector.null_side.count(tables[i]) == 0 &&
       (probe_index == tables.size() || rows[i] > rows[probe_index])) {
      probe_index = i;
    }
  }
  if(probe_index == tables.size() || largest < min_rows) {
    return (warp_pj_no(__LINE__), none);
  }
  {
    warp_trx *trx = warp_get_trx(dynamic_cast<ha_warp *>(tables[0]->file)->ht, thd);
    if(trx != nullptr && (trx->isolation_level == ISO_SERIALIZABLE || trx->lock_in_share_mode)) {
      return (warp_pj_no(__LINE__), none);
    }
  }

  /* the tables by level: the probe table, then the others in the order they
     are reached from it (the small ones first on each depth) */
  const size_t n = tables.size();
  auto index_of = [&](TABLE *t) -> int {
    for(size_t i = 0; i < n; ++i) {
      if(tables[i] == t) return (int)i;
    }
    return -1;
  };
  struct join_edge {
    int a, b;
    std::vector<std::pair<Field *, Field *>> columns;  // a's column, b's column
    int null_index = -1;                               // the inner table of the LEFT JOIN, a or b
  };
  std::vector<join_edge> edges;
  for(const warp_pj_pair_info &pair : pairs) {
    const int a = index_of(pair.a->table);
    const int b = index_of(pair.b->table);
    if(a < 0 || b < 0 || !warp_pj_int_key(pair.a) || !warp_pj_int_key(pair.b)) {
      return (warp_pj_no(__LINE__), none);
    }
    const int null_index = pair.null_table != nullptr ? index_of(pair.null_table) : -1;
    if(pair.null_table != nullptr && a != null_index && b != null_index) {
      return (warp_pj_no(__LINE__), none);
    }
    bool found = false;
    for(auto &edge : edges) {
      if((edge.a == a && edge.b == b) || (edge.a == b && edge.b == a)) {
        const bool same = edge.a == a;
        Field *edge_a = same ? pair.a : pair.b;
        Field *edge_b = same ? pair.b : pair.a;
        /* a condition can be seen twice (the reference of a lookup and the
           condition of the join) */
        bool duplicate = false;
        for(const auto &column : edge.columns) {
          if(column.first == edge_a && column.second == edge_b) duplicate = true;
        }
        if(!duplicate) {
          edge.columns.push_back({edge_a, edge_b});
        }
        if(null_index >= 0) {
          edge.null_index = null_index;
        }
        found = true;
        break;
      }
    }
    if(!found) {
      join_edge edge;
      edge.a = a;
      edge.b = b;
      edge.columns.push_back({pair.a, pair.b});
      edge.null_index = null_index;
      edges.push_back(edge);
    }
  }

  /* The tree of the joins: every table is joined to one table that is
     before it by the columns of one edge, the other equalities are checked
     when their second table is reached (extras).  The edge of a table is the
     one that matches the fewest of its rows per row of the other table (its
     rows over the number of distinct values of its columns of the edge): the
     first edge that reaches a table may be on a column that has few values,
     whose hash chains are long, while another edge is on a key of the table.
     A table is added when its edge to the tables of the tree is the best of
     all, the ties go to the shallowest parent and the smallest table. */
  std::vector<int> depth(n, -1), parent(n, -1), order;
  std::vector<int> parent_edge(n, -1);
  std::map<std::pair<int, uint>, double> ndv_of;   // (table, column): distinct values, -1 unknown
  auto ndv = [&](int t, Field *field) -> double {
    const auto key = std::make_pair(t, (uint)field->field_index());
    auto it = ndv_of.find(key);
    if(it != ndv_of.end()) return it->second;
    double d = -1.0;
    try {
      ha_warp *ha = dynamic_cast<ha_warp *>(tables[t]->file);
      warp_table_read_lock lock(ha->get_warp_share()->data_dir_name);
      uint64_t total = 0;
      d = warp_column_ndv(ha->get_warp_share()->data_dir_name, field->field_index(), &total);
    } catch(...) {
      d = -1.0;
    }
    ndv_of[key] = d;
    return d;
  };
  /* the rows of table t that match one row of the other table of edge e */
  auto fanout = [&](int t, const join_edge &e) -> double {
    const double table_rows = std::max<double>((double)rows[t], 1.0);
    double distinct = 1.0;
    for(const auto &column : e.columns) {
      Field *own = e.a == t ? column.first : column.second;
      const double d = ndv(t, own);
      if(d < 1.0) {
        return std::sqrt(table_rows);   // no estimate
      }
      distinct = std::min(distinct * d, table_rows);
    }
    return std::max(table_rows / distinct, 1.0);
  };
  depth[probe_index] = 0;
  order.push_back((int)probe_index);
  while(order.size() < n) {
    int best = -1, best_edge = -1, best_parent = -1;
    double best_cost = 0;
    for(size_t e = 0; e < edges.size(); ++e) {
      for(int side = 0; side < 2; ++side) {
        const int current = side == 0 ? edges[e].a : edges[e].b;
        const int other = side == 0 ? edges[e].b : edges[e].a;
        if(depth[current] < 0 || depth[other] >= 0) continue;
        /* the tables of the inner side of a LEFT JOIN have no tables below
           them, and are reached from the other side only */
        if(collector.null_side.count(tables[current])) continue;
        if(edges[e].null_index >= 0 && edges[e].null_index == current) continue;
        const double cost = fanout(other, edges[e]);
        const bool better =
          best < 0 || cost < best_cost ||
          (cost == best_cost && (depth[current] < depth[best_parent] ||
                                 (depth[current] == depth[best_parent] && rows[other] < rows[best])));
        if(better) {
          best = other;
          best_edge = (int)e;
          best_parent = current;
          best_cost = cost;
        }
      }
    }
    if(best < 0) break;
    depth[best] = depth[best_parent] + 1;
    parent[best] = best_parent;
    parent_edge[best] = best_edge;
    order.push_back(best);
  }
  if(order.size() != n) {
    return (warp_pj_no(__LINE__), none);  // a table that is not joined by a column: a cross product
  }
  /* the small tables first among the ones of the same depth, the parents
     are always before their children */
  std::stable_sort(order.begin() + 1, order.end(), [&](int x, int y) {
    return depth[x] != depth[y] ? depth[x] < depth[y] : rows[x] < rows[y];
  });

  /* build memory: the keys and images of the other tables */
  uint64_t bytes = 0;
  for(size_t i = 0; i < n; ++i) {
    if(i != probe_index) {
      bytes += rows[i] * 48;
    }
  }
  if(bytes > (6ULL << 30)) {
    return (warp_pj_no(__LINE__), none);
  }

  auto plan = std::make_shared<warp_pj_plan>();
  plan->thd = thd;
  plan->probe = tables[probe_index];
  plan->probe_handler = dynamic_cast<ha_warp *>(plan->probe->file);
  plan->nbuild = (int)n - 1;
  plan->tables.resize(n);
  plan->extras.resize(n);
  plan->tables[0].table = plan->probe;
  plan->tables[0].handler = plan->probe_handler;
  std::vector<int> level_of(n, -1);
  level_of[probe_index] = 0;
  for(size_t l = 1; l < n; ++l) {
    const int t = order[l];
    level_of[t] = (int)l;
    plan->tables[l].table = tables[t];
    plan->tables[l].handler = dynamic_cast<ha_warp *>(tables[t]->file);
    plan->tables[l].estimate = rows[t];
    plan->tables[l].null_side = collector.null_side.count(tables[t]) != 0;
    auto filters = collector.leaf_filters.find(tables[t]);
    if(filters != collector.leaf_filters.end()) {
      plan->tables[l].filters = filters->second;
    }
  }

  auto root_slot = [&](uint field) -> int {
    for(size_t i = 0; i < plan->root_cols.size(); ++i) {
      if(plan->root_cols[i] == field) return (int)i;
    }
    plan->root_cols.push_back(field);
    return (int)plan->root_cols.size() - 1;
  };
  auto value_slot = [&](int level, uint field) -> int {
    warp_pj_table &t = plan->tables[level];
    int s = t.slot_of(field);
    if(s < 0) {
      t.value_fields.push_back(field);
      s = (int)t.value_fields.size() - 1;
    }
    return s;
  };
  auto ref_of = [&](Field *field) -> warp_pj_ref {
    warp_pj_ref ref;
    ref.level = level_of[index_of(field->table)];
    ref.slot = ref.level == 0 ? root_slot(field->field_index()) : value_slot(ref.level, field->field_index());
    return ref;
  };

  /* the key of every table to its parent; the other conditions are checked
     when the second of their tables is reached */
  std::vector<bool> used_edge(edges.size(), false);
  for(size_t l = 1; l < n; ++l) {
    const int t = order[l];
    const int p = parent[t];
    const join_edge &edge = edges[parent_edge[t]];
    used_edge[parent_edge[t]] = true;
    if(edge.columns.size() > (size_t)WARP_PJ_MAX_KEY) {
      return (warp_pj_no(__LINE__), none);
    }
    warp_pj_table &table = plan->tables[l];
    table.edge.parent = level_of[p];
    table.edge.width = (int)edge.columns.size();
    for(size_t c = 0; c < edge.columns.size(); ++c) {
      Field *parent_field = edge.a == p ? edge.columns[c].first : edge.columns[c].second;
      Field *own_field = edge.a == p ? edge.columns[c].second : edge.columns[c].first;
      table.own_key_fields.push_back(own_field->field_index());
      value_slot((int)l, own_field->field_index());
      table.edge.slot[c] = table.edge.parent == 0 ? root_slot(parent_field->field_index())
                                                  : value_slot(table.edge.parent, parent_field->field_index());
    }
  }
  for(size_t e = 0; e < edges.size(); ++e) {
    if(used_edge[e]) continue;
    for(const auto &column : edges[e].columns) {
      warp_pj_extra extra;
      extra.a = ref_of(column.first);
      extra.b = ref_of(column.second);
      /* a condition of an outer join with a second table is not supported */
      if(plan->tables[extra.a.level].null_side || plan->tables[extra.b.level].null_side) {
        return (warp_pj_no(__LINE__), none);
      }
      plan->extras[std::max(extra.a.level, extra.b.level)].push_back(extra);
    }
  }

  /* what MySQL reads from the other tables, and the key columns: the fields
     must be in the read set, and be copyable */
  for(size_t l = 1; l < n; ++l) {
    warp_pj_table &t = plan->tables[l];
    TABLE *table = t.table;
    for(uint f : t.value_fields) {
      bitmap_set_bit(table->read_set, f);
    }
    t.ranges.push_back({0, (uint32_t)table->s->null_bytes, warp_pj_range::BYTES});
    for(Field **field = table->field; *field; ++field) {
      if(!bitmap_is_set(table->read_set, (*field)->field_index())) continue;
      if(!warp_pj_copyable(*field)) {
        return (warp_pj_no(__LINE__), none);
      }
      const uint32_t offset = (uint32_t)((*field)->field_ptr() - table->record[0]);
      const uint32_t bytes = (*field)->pack_length();
      warp_pj_range::kind_t kind = warp_pj_range::BYTES;
      if((*field)->real_type() == MYSQL_TYPE_VARCHAR) {
        kind = (*field)->get_length_bytes() == 1 ? warp_pj_range::VAR1 : warp_pj_range::VAR2;
      } else if((*field)->real_type() == MYSQL_TYPE_STRING && bytes > 4 && bytes < 65536) {
        kind = warp_pj_range::CHARS;
      }
      t.ranges.push_back({offset, bytes, kind});
    }
    uint32_t len = 0;
    for(const auto &r : t.ranges) len += r.length;
    t.image_len = len;
    t.data->vals.resize(t.value_fields.size());
    t.data->nulls.resize(t.value_fields.size());
  }
  /* the probe table is read through the normal scan of the rows that are
     returned */
  plan->probe_where = plan->probe_handler->push_where_clause;
  for(size_t i = 0; i + 1 < plan->probe_where.size(); ++i) {
    const std::string &w = plan->probe_where;
    if(w[i] == 'c' && (i == 0 || !isalnum((unsigned char)w[i - 1])) && isdigit((unsigned char)w[i + 1])) {
      uint f = 0;
      size_t j = i + 1;
      while(j < w.size() && isdigit((unsigned char)w[j])) {
        f = f * 10 + (w[j] - '0');
        ++j;
      }
      if(std::find(plan->where_fields.begin(), plan->where_fields.end(), f) == plan->where_fields.end()) {
        plan->where_fields.push_back(f);
      }
    }
  }
  /* NULL markers of the nullable columns of the probe table that are read */
  plan->root_null_slot.assign(plan->root_cols.size(), -1);
  for(size_t i = 0; i < plan->root_cols.size(); ++i) {
    if(plan->probe->field[plan->root_cols[i]]->is_nullable()) {
      plan->root_null_slot[i] = (int)plan->root_nulls.size();
      plan->root_nulls.push_back(plan->root_cols[i]);
    }
  }
  /* a condition about one build table of an inner join is evaluated when the
     table is read: the rows that do not pass it never join, so the probe rows
     that would be dropped later are not produced */
  for(auto it = residual->begin(); it != residual->end();) {
    bool moved = false;
    for(size_t l = 1; l < n && !moved; ++l) {
      warp_pj_table &t = plan->tables[l];
      if(!t.null_side && warp_pj_only_table(*it, t.table)) {
        t.filters.push_back(*it);
        moved = true;
      }
    }
    it = moved ? residual->erase(it) : it + 1;
  }
  /* the conditions of the tables that FastBit can evaluate are not evaluated by
     MySQL for every row that is read */
  for(size_t l = 1; l < n; ++l) {
    warp_pj_table &t = plan->tables[l];
    std::vector<Item *> remaining;
    for(Item *filter : t.filters) {
      std::string where;
      if(filter->type() == Item::FUNC_ITEM && t.handler->push_filter(filter, where)) {
        t.pushed_where += t.pushed_where.empty() ? "(" + where + ")" : " AND (" + where + ")";
      } else {
        remaining.push_back(filter);
      }
    }
    t.filters = remaining;
  }
  return plan;
}

/* Columns that an aggregation of the rows of the join (warp_par_agg.h) reads,
   added to the plan after it was made: a column of the probe table is read from
   every partition, a column of another table is kept with its values. */
static int warp_pj_add_root(warp_pj_plan &plan, uint field) {
  for(size_t i = 0; i < plan.root_cols.size(); ++i) {
    if(plan.root_cols[i] == field) return (int)i;
  }
  plan.root_cols.push_back(field);
  if(plan.probe->field[field]->is_nullable()) {
    plan.root_null_slot.push_back((int)plan.root_nulls.size());
    plan.root_nulls.push_back(field);
  } else {
    plan.root_null_slot.push_back(-1);
  }
  return (int)plan.root_cols.size() - 1;
}

static int warp_pj_add_value(warp_pj_plan &plan, int level, uint field) {
  warp_pj_table &t = plan.tables[level];
  int s = t.slot_of(field);
  if(s < 0) {
    t.value_fields.push_back(field);
    s = (int)t.value_fields.size() - 1;
    t.data->vals.resize(t.value_fields.size());
    t.data->nulls.resize(t.value_fields.size());
    bitmap_set_bit(t.table->read_set, field);
  }
  return s;
}

/* ---------------------------------------------------------------------- */
/* execution                                                              */
/* ---------------------------------------------------------------------- */

/* the rows of a table that pass its conditions -> images, key columns and hash */
/* A table that only gives the values of its columns to an aggregation (no images
   of its rows are kept, no condition is left to MySQL) is read by the threads of
   the statement, a partition each. */
static bool warp_pj_build_parallel(warp_pj_table &t, const warp_star_snapshot &snap, THD *thd, std::string *error) {
  ha_warp *handler = t.handler;
  const size_t width = t.edge.width;
  std::vector<int> own_slots;
  for(uint f : t.own_key_fields) own_slots.push_back(t.slot_of(f));
  t.data = std::make_shared<warp_pj_rows>();
  t.data->vals.resize(t.value_fields.size());
  t.data->nulls.resize(t.value_fields.size());
  t.gj.assign(t.gj_specs.size(), warp_gj_arr());

  /* the conditions that FastBit evaluates */
  const std::string saved_where = handler->push_where_clause;
  std::string where = saved_where;
  if(!t.pushed_where.empty()) {
    where = (saved_where.empty() || saved_where == "1=1") ? t.pushed_where
                                                          : "(" + saved_where + ") AND (" + t.pushed_where + ")";
  }
  if(where == "1=1") where.clear();
  std::vector<uint> where_fields;
  for(size_t i = 0; i + 1 < where.size(); ++i) {
    if(where[i] == 'c' && (i == 0 || !isalnum((unsigned char)where[i - 1])) && isdigit((unsigned char)where[i + 1])) {
      uint f = 0;
      size_t k = i + 1;
      while(k < where.size() && isdigit((unsigned char)where[k])) {
        f = f * 10 + (where[k] - '0');
        ++k;
      }
      if(std::find(where_fields.begin(), where_fields.end(), f) == where_fields.end()) where_fields.push_back(f);
    }
  }

  warp_table_read_lock lock(handler->get_warp_share()->data_dir_name);
  ibis::partList parts;
  ibis::util::gatherParts(parts, handler->get_warp_share()->data_dir_name, true);
  warp_skip_partitions(thd, parts, where);
  std::vector<ibis::part *> work;
  for(ibis::part *part : parts) {
    if(part != nullptr && part->nRows() > 0 &&
       std::string(part->currentDataDir()) != std::string(handler->get_warp_share()->data_dir_name)) {
      work.push_back(part);
    }
  }
  struct partial {
    std::vector<std::vector<int64_t>> vals;
    std::vector<std::vector<uint8_t>> nulls;
    std::vector<int64_t> keys;
    std::vector<warp_gj_arr> gj;
    size_t rows = 0;
  };
  std::vector<partial> partials(work.size());
  size_t workers = THDVAR(thd, max_degree_of_parallelism);
  if(workers < 1) workers = 1;
  if(!work.empty()) {
    const uint64_t per_worker =
        std::max<uint64_t>(work[0]->nRows(), 1) * 8 * (t.value_fields.size() * 2 + 3);
    workers = std::min<uint64_t>(workers, std::max<uint64_t>(1, (ibis::fileManager::currentCacheSize() / 2) / per_worker));
  }
  workers = std::min(workers, std::max<size_t>(work.size(), 1));
  std::atomic<size_t> next(0);
  std::atomic<bool> failed(false);
  std::mutex error_mutex;
  std::string first_error;
  std::shared_ptr<ibis::util::ThreadBudget> budget = ibis::util::ThreadBudget::current();
  auto worker = [&]() {
    ibis::util::ThreadBudgetScope scope(budget);
    try {
      for(;;) {
        const size_t k = next.fetch_add(1);
        if(k >= work.size() || failed.load()) break;
        if(thd_killed(thd)) {
          failed = true;
          break;
        }
        ibis::part *part = work[k];
        const size_t nrows = part->nRows();
        const char *dir = part->currentDataDir();
        {
          std::vector<uint> stale;
          for(uint f : where_fields) {
            const std::string data = std::string(dir) + "/c" + std::to_string(f);
            struct stat dst, ist;
            if(stat((data + ".idx").c_str(), &ist) == 0 &&
               (stat(data.c_str(), &dst) != 0 || dst.st_mtime > ist.st_mtime)) {
              stale.push_back(f);
            }
          }
          if(!stale.empty()) warp_maintain_partition_indexes(dir, stale);
        }
        ibis::bitvector everything;
        std::unique_ptr<ibis::query> query;
        const ibis::bitvector *hits = nullptr;
        if(where.empty()) {
          everything.set(1, nrows);
          hits = &everything;
        } else {
          query.reset(new ibis::query((const char *)0, part, (const char *)0));
          query->addConditions(where.c_str());
          if(query->evaluate() < 0) {
            std::lock_guard<std::mutex> guard(error_mutex);
            if(first_error.empty()) first_error = std::string("could not evaluate the condition on ") + dir;
            failed = true;
            break;
          }
          hits = query->getHitVector();
        }
        partial &out = partials[k];
        out.vals.resize(t.value_fields.size());
        out.nulls.resize(t.value_fields.size());
        if(hits != nullptr && hits->cnt() > 0) {
          std::vector<uint8_t> invisible;
          if(!warp_star_invisible(part, snap, &invisible)) {
            std::lock_guard<std::mutex> guard(error_mutex);
            if(first_error.empty()) first_error = std::string("could not read the transactions of ") + dir;
            failed = true;
            break;
          }
          std::vector<warp_star_col> cols(t.value_fields.size());
          std::vector<warp_star_col> nulls(t.value_fields.size());
          std::vector<bool> has_nulls(t.value_fields.size(), false);
          bool ok = true;
          for(size_t c = 0; c < t.value_fields.size() && ok; ++c) {
            const std::string name = "c" + std::to_string(t.value_fields[c]);
            ok = cols[c].load(part->getColumn(name.c_str()), nrows);
            if(ok && t.table->field[t.value_fields[c]]->is_nullable()) {
              const std::string nname = "n" + std::to_string(t.value_fields[c]);
              ok = nulls[c].load(part->getColumn(nname.c_str()), nrows);
              has_nulls[c] = true;
            }
          }
          if(!ok) {
            std::lock_guard<std::mutex> guard(error_mutex);
            if(first_error.empty()) first_error = std::string("could not read the columns of ") + dir;
            failed = true;
            break;
          }
          const size_t expected = hits->cnt();
          for(size_t c = 0; c < t.value_fields.size(); ++c) {
            out.vals[c].reserve(expected);
            out.nulls[c].reserve(expected);
          }
          std::vector<int64_t> row_vals(t.value_fields.size());
          std::vector<uint8_t> row_nulls(t.value_fields.size());
          ibis::bitvector keep;
          auto take = [&](size_t row) {
            if(!invisible.empty() && invisible[row]) return;
            for(size_t c = 0; c < t.value_fields.size(); ++c) {
              if(has_nulls[c] && nulls[c].get(row) != 0) {
                row_nulls[c] = 1;
                row_vals[c] = 0;
              } else {
                row_nulls[c] = 0;
                row_vals[c] = cols[c].get(row);
              }
            }
            for(int s : own_slots) {
              if(row_nulls[s]) return;   // NULL does not join
            }
            for(size_t c = 0; c < row_vals.size(); ++c) {
              out.vals[c].push_back(row_vals[c]);
              out.nulls[c].push_back(row_nulls[c]);
            }
            for(int s : own_slots) out.keys.push_back(row_vals[s]);
            if(!t.gj_specs.empty()) keep.setBit(row, 1);
            ++out.rows;
          };
          for(ibis::bitvector::indexSet ix = hits->firstIndexSet(); ix.nIndices() > 0; ++ix) {
            const ibis::bitvector::word_t *indices = ix.indices();
            if(ix.isRange()) {
              for(ibis::bitvector::word_t row = indices[0]; row < indices[1]; ++row) take(row);
            } else {
              for(ibis::bitvector::word_t j = 0; j < ix.nIndices(); ++j) take(indices[j]);
            }
          }
          /* the typed columns of the aggregation for the rows that were kept */
          if(!t.gj_specs.empty()) {
            keep.adjustSize(0, nrows);
            out.gj.resize(t.gj_specs.size());
            for(size_t c = 0; c < t.gj_specs.size(); ++c) {
              if(!warp_gj_load_column(part, t.gj_specs[c], keep, out.rows, &out.gj[c])) {
                std::lock_guard<std::mutex> guard(error_mutex);
                if(first_error.empty()) first_error = std::string("could not read the columns of ") + dir;
                failed = true;
                break;
              }
            }
            if(failed) break;
          }
        }
        warp_release_partition(dir);
      }
    } catch(const std::exception &e) {
      std::lock_guard<std::mutex> guard(error_mutex);
      if(first_error.empty()) first_error = e.what();
      failed = true;
    } catch(...) {
      std::lock_guard<std::mutex> guard(error_mutex);
      if(first_error.empty()) first_error = "unknown exception";
      failed = true;
    }
  };
  std::vector<std::thread> threads;
  for(size_t id = 1; id < workers; ++id) threads.emplace_back(worker);
  worker();
  for(auto &th : threads) th.join();
  for(auto &part : parts) delete part;
  if(thd_killed(thd)) {
    *error = "interrupted";
    return false;
  }
  if(!first_error.empty()) {
    *error = first_error;
    return false;
  }
  /* the partitions one after the other */
  size_t total = 0;
  for(const partial &p : partials) total += p.rows;
  if(total >= 0xFFFFFFF0ULL) {
    *error = "a table of the join has too many rows";
    return false;
  }
  std::vector<int64_t> keys;
  keys.reserve(total * own_slots.size());
  for(size_t c = 0; c < t.data->vals.size(); ++c) {
    t.data->vals[c].reserve(total);
    t.data->nulls[c].reserve(total);
  }
  for(partial &p : partials) {
    for(size_t c = 0; c < p.vals.size() && c < t.data->vals.size(); ++c) {
      t.data->vals[c].insert(t.data->vals[c].end(), p.vals[c].begin(), p.vals[c].end());
      t.data->nulls[c].insert(t.data->nulls[c].end(), p.nulls[c].begin(), p.nulls[c].end());
      std::vector<int64_t>().swap(p.vals[c]);
      std::vector<uint8_t>().swap(p.nulls[c]);
    }
    keys.insert(keys.end(), p.keys.begin(), p.keys.end());
    std::vector<int64_t>().swap(p.keys);
    for(size_t c = 0; c < p.gj.size() && c < t.gj.size(); ++c) {
      warp_gj_arr &from = p.gj[c];
      warp_gj_arr &to = t.gj[c];
      to.i.insert(to.i.end(), from.i.begin(), from.i.end());
      to.d.insert(to.d.end(), from.d.begin(), from.d.end());
      to.s.insert(to.s.end(), std::make_move_iterator(from.s.begin()), std::make_move_iterator(from.s.end()));
      to.nulls.insert(to.nulls.end(), from.nulls.begin(), from.nulls.end());
      warp_gj_arr().i.swap(from.i);
      std::vector<double>().swap(from.d);
      std::vector<std::string>().swap(from.s);
      std::vector<uint8_t>().swap(from.nulls);
    }
  }
  t.data->nrows = total;
  t.data->hash.build(keys, t.data->nrows, (int)width);
  return true;
}

static bool warp_pj_build(warp_pj_table &t, std::string *error) {
  TABLE *table = t.table;
  ha_warp *handler = t.handler;
  uchar *record = table->record[0];
  const size_t width = t.edge.width;
  std::vector<int64_t> keys;
  std::vector<int> own_slots;
  for(uint f : t.own_key_fields) {
    own_slots.push_back(t.slot_of(f));
  }
  t.data = std::make_shared<warp_pj_rows>();
  t.data->vals.resize(t.value_fields.size());
  t.data->nulls.resize(t.value_fields.size());
  if(t.estimate > 0) {
    if(t.image_len != 0) t.data->image_at.reserve(std::min<uint64_t>(t.estimate, 1ULL << 26));
  }

  handler->pj_plain_scan = true;
  const std::string saved_where = handler->push_where_clause;
  if(!t.pushed_where.empty()) {
    handler->push_where_clause = (saved_where.empty() || saved_where == "1=1")
                                     ? t.pushed_where
                                     : "(" + saved_where + ") AND (" + t.pushed_where + ")";
  }
  int rc = handler->ha_rnd_init(true);
  handler->push_where_clause = saved_where;
  handler->pj_plain_scan = false;
  if(rc != 0) {
    *error = "could not scan a table of the join";
    return false;
  }
  std::vector<int64_t> row_vals(t.value_fields.size());
  std::vector<uint8_t> row_nulls(t.value_fields.size());
  while((rc = handler->ha_rnd_next(record)) == 0) {
    bool joinable = true;
    for(size_t k = 0; k < t.value_fields.size(); ++k) {
      Field *field = table->field[t.value_fields[k]];
      if(field->is_null()) {
        row_nulls[k] = 1;
        row_vals[k] = 0;
      } else {
        row_nulls[k] = 0;
        row_vals[k] = field->val_int();
      }
    }
    for(int s : own_slots) {
      if(row_nulls[s]) joinable = false;  // NULL does not join
    }
    if(!joinable) {
      continue;
    }
    /* the conditions of the join about this table: a row that does not pass
       them does not match (and is not read by the joins above) */
    for(Item *filter : t.filters) {
      if(filter->val_int() == 0 || filter->null_value) {
        joinable = false;
        break;
      }
    }
    for(const auto &sf : t.semi) {
      Field *field = table->field[sf.first];
      if(field->is_null() || sf.second->count(field->val_int()) == 0) {
        joinable = false;
        break;
      }
    }
    if(!joinable) {
      continue;
    }
    for(size_t k = 0; k < row_vals.size(); ++k) {
      t.data->vals[k].push_back(row_vals[k]);
      t.data->nulls[k].push_back(row_nulls[k]);
    }
    for(int s : own_slots) {
      keys.push_back(row_vals[s]);
    }
    if(t.image_len != 0) {
      t.data->image_at.push_back(t.data->arena.size());
      for(const auto &r : t.ranges) {
        r.append(t.data->arena, record);
      }
      /* the size of the rows is known after some of them: the array is made
         large enough for all, instead of doubled and copied */
      if(t.data->image_at.size() == 65536 && t.estimate > 65536) {
        const uint64_t expected = std::min<uint64_t>(t.estimate, 1ULL << 26);
        t.data->arena.reserve((size_t)((double)t.data->arena.size() / 65536 * 1.03 * (double)expected));
      }
    }
    t.data->rowids.push_back(handler->pj_rowid());
    ++t.data->nrows;
    if(t.data->nrows >= 0xFFFFFFF0ULL) {
      handler->ha_rnd_end();
      *error = "a table of the join has too many rows";
      return false;
    }
  }
  handler->ha_rnd_end();
  if(rc != HA_ERR_END_OF_FILE) {
    *error = "could not read a table of the join";
    return false;
  }
  t.data->hash.build(keys, t.data->nrows, (int)width);
  return true;
}

/* The rows of a table that the sessions that fill a materialized view have in
   common */
struct warp_pj_shared_rows {
  std::mutex mtx;
  std::condition_variable changed;
  enum { BUILDING, READY, FAILED } state = BUILDING;
  std::shared_ptr<warp_pj_rows> data;
};

/* The sessions that fill a view (mview_current_fill) join the same tables,
   whose rows do not change meanwhile, for every range of the root table: the
   first session reads a table, the others use its rows.  A session keeps them
   for its next range, its thread ends with the fill.  A table that is read
   with conditions that depend on the session is not shared. */
static bool warp_pj_build_shared(warp_pj_table &t, THD *thd, std::string *error) {
  const ulonglong fill = mview_current_fill();
  if(fill == 0 || !t.filters.empty() || !t.semi.empty() || !t.handler->pj_scan_is_plain()) {
    return warp_pj_build(t, error);
  }
  std::string key = std::to_string(fill) + "\n" + t.handler->get_warp_share()->data_dir_name + "\n" +
                    t.handler->push_where_clause + "\n" + t.pushed_where + "\n" + std::to_string(t.edge.width);
  for(uint f : t.own_key_fields) key += "," + std::to_string(f);
  key += "\n";
  for(uint f : t.value_fields) key += "," + std::to_string(f);
  key += "\n";
  for(const auto &r : t.ranges) {
    key += "," + std::to_string(r.offset) + ":" + std::to_string(r.length) + ":" + std::to_string((int)r.kind);
  }

  static std::mutex registry_mtx;
  static std::unordered_map<std::string, std::weak_ptr<warp_pj_shared_rows>> registry;
  static thread_local std::unordered_map<std::string, std::shared_ptr<warp_pj_shared_rows>> kept;
  std::shared_ptr<warp_pj_shared_rows> rows;
  bool build = false;
  {
    std::lock_guard<std::mutex> guard(registry_mtx);
    auto known = registry.find(key);
    if(known != registry.end()) rows = known->second.lock();
    if(!rows) {
      for(auto it = registry.begin(); it != registry.end();) {
        it = it->second.expired() ? registry.erase(it) : std::next(it);
      }
      rows = std::make_shared<warp_pj_shared_rows>();
      registry[key] = rows;
      build = true;
    }
    kept[key] = rows;
  }
  if(build) {
    bool built = false;
    try {
      built = warp_pj_build(t, error);
    } catch(...) {
      std::lock_guard<std::mutex> guard(rows->mtx);
      rows->state = warp_pj_shared_rows::FAILED;
      rows->changed.notify_all();
      throw;
    }
    std::lock_guard<std::mutex> guard(rows->mtx);
    if(built) rows->data = t.data;
    rows->state = built ? warp_pj_shared_rows::READY : warp_pj_shared_rows::FAILED;
    rows->changed.notify_all();
    return built;
  }
  std::unique_lock<std::mutex> guard(rows->mtx);
  while(rows->state == warp_pj_shared_rows::BUILDING) {
    rows->changed.wait_for(guard, std::chrono::milliseconds(100));
    if(thd_killed(thd)) {
      *error = "the statement was killed";
      return false;
    }
  }
  if(rows->state == warp_pj_shared_rows::FAILED) {
    *error = "another session could not read a table of the join";
    return false;
  }
  t.data = rows->data;
  return true;
}

/* expands one row of the probe table through the tables of the join */
struct warp_pj_prober {
  const warp_pj_plan &plan;
  const std::vector<warp_star_col> &cols;
  const std::vector<warp_star_col> &nulls;
  size_t row = 0;
  uint32_t ordinal = 0;
  uint32_t chosen[WARP_PJ_MAX_LEVELS] = {};
  std::vector<uint32_t> *out = nullptr;
  warp_pj_sink *sink = nullptr;
  void *local = nullptr;
  const void *extra = nullptr;      // the typed columns of the partition (std::vector<warp_gj_arr>)
  size_t index = 0;                 // the number of the row among the rows that pass the conditions
  std::atomic<uint8_t> *distinct = nullptr;   // plan.distinct_seen, if only distinct rows are returned

  inline bool value(const warp_pj_ref &ref, int64_t *v) const {
    if(ref.level == 0) {
      const int ns = plan.root_null_slot[ref.slot];
      if(ns >= 0 && nulls[ns].get(row) != 0) return false;
      *v = cols[ref.slot].get(row);
      return true;
    }
    const warp_pj_table &t = plan.tables[ref.level];
    const uint32_t r = chosen[ref.level];
    if(r == WARP_PJ_NULL_ROW || t.data->nulls[ref.slot][r]) return false;
    *v = t.data->vals[ref.slot][r];
    return true;
  }

  uint64_t steps = 0;       // rows of the join, matches that were looked at
  bool stopped = false;     // KILL

  bool expand(int level) {
    if(level > plan.nbuild) {
      if(sink != nullptr) {
        sink->add(local, *this);
        return true;
      }
      if(distinct != nullptr) {
        /* the reader only wants the distinct rows of this table */
        std::atomic<uint8_t> &seen = distinct[chosen[plan.distinct_level]];
        if(seen.load(std::memory_order_relaxed) != 0 || seen.exchange(1, std::memory_order_relaxed) != 0) {
          return true;
        }
      }
      out->push_back(ordinal);
      for(int l = 1; l <= plan.nbuild; ++l) {
        out->push_back(chosen[l]);
      }
      return true;
    }
    const warp_pj_table &t = plan.tables[level];
    int64_t key[WARP_PJ_MAX_KEY];
    for(int c = 0; c < t.edge.width; ++c) {
      warp_pj_ref ref;
      ref.level = t.edge.parent;
      ref.slot = t.edge.slot[c];
      if(!value(ref, &key[c])) {
        /* NULL does not join: the row of the table of a LEFT JOIN is a row of NULLs */
        if(t.null_side) {
          chosen[level] = WARP_PJ_NULL_ROW;
          return expand(level + 1);
        }
        return true;
      }
    }
    bool matched = false;
    for(uint32_t at = t.data->hash.head(key); at != 0; at = t.data->hash.next[at - 1]) {
      if((++steps & 0xFFFF) == 0 && thd_killed(plan.thd)) {
        stopped = true;
        return false;
      }
      chosen[level] = at - 1;
      bool ok = true;
      for(const warp_pj_extra &extra : plan.extras[level]) {
        int64_t a, b;
        if(!value(extra.a, &a) || !value(extra.b, &b) || a != b) {
          ok = false;
          break;
        }
      }
      if(!ok) {
        continue;
      }
      matched = true;
      if(!expand(level + 1)) {
        return false;
      }
      if(out->size() > ((size_t)1 << 31)) {
        return false;  // the result is too large
      }
    }
    if(!matched && t.null_side) {
      chosen[level] = WARP_PJ_NULL_ROW;
      return expand(level + 1);
    }
    return true;
  }
};

/* the rows of one partition of the probe table that join */
static bool warp_pj_partition(warp_pj_plan &plan, ibis::part *part, const warp_star_snapshot &snap,
                              warp_pj_result *result, std::string *error) {
  const size_t nrows = part->nRows();
  const char *dir = part->currentDataDir();

  /* the indexes of the columns of the condition are brought up to date */
  {
    std::vector<uint> stale;
    std::vector<uint> checked = plan.where_fields;
    for(const auto &limit : plan.probe_limits) checked.push_back(limit.field);
    for(uint f : checked) {
      const std::string data = std::string(dir) + "/c" + std::to_string(f);
      struct stat dst, ist;
      if(stat((data + ".idx").c_str(), &ist) == 0 &&
         (stat(data.c_str(), &dst) != 0 || dst.st_mtime > ist.st_mtime)) {
        stale.push_back(f);
      }
    }
    if(!stale.empty()) {
      warp_maintain_partition_indexes(dir, stale);
    }
  }

  /* the keys of the small tables that fall in the range of the values of the partition */
  std::string where = (plan.probe_where.empty() || plan.probe_where == "1=1") ? std::string() : plan.probe_where;
  for(const auto &limit : plan.probe_limits) {
    const std::string name = "c" + std::to_string(limit.field);
    ibis::column *col = part->getColumn(name.c_str());
    if(col == nullptr) continue;
    int64_t lo, hi;
    const bool has_values = warp_column_key_range(col, &lo, &hi);
    auto first = std::lower_bound(limit.keys.begin(), limit.keys.end(), lo);
    auto last = std::upper_bound(limit.keys.begin(), limit.keys.end(), hi);
    if(!has_values || first == last) {
      if(col->usableRange() != nullptr) {
        warp_partitions_checked.fetch_add(1, std::memory_order_relaxed);
        warp_partitions_skipped.fetch_add(1, std::memory_order_relaxed);
      }
      return true;   // no row of the partition has a key of the other table
    }
    if((size_t)(last - first) > 10000) continue;
    /* the keys are ascending and unique: FAST_IN uses the list as it is */
    std::string cond = name + " FAST_IN (";
    for(auto it = first; it != last; ++it) {
      if(it != first) cond += ",";
      cond += std::to_string(*it);
    }
    cond += ")";
    where = where.empty() ? cond : "(" + where + ") AND (" + cond + ")";
  }
  ibis::bitvector everything;
  ibis::bitvector filtered;
  std::unique_ptr<ibis::query> query;
  const ibis::bitvector *hits = nullptr;
  if(where.empty()) {
    everything.set(1, nrows);
    hits = &everything;
  } else {
    query.reset(new ibis::query((const char *)0, part, (const char *)0));
    query->addConditions(where.c_str());
    if(query->evaluate() < 0) {
      *error = std::string("could not evaluate the condition on ") + dir;
      plan.out_of_cache = true;
      return false;
    }
    hits = query->getHitVector();
    if(hits == nullptr || hits->cnt() == 0) {
      return true;
    }
  }

  std::vector<uint8_t> invisible;
  if(!warp_star_invisible(part, snap, &invisible)) {
    *error = std::string("could not read the transactions of ") + dir;
    plan.out_of_cache = true;
    return false;
  }

  std::vector<warp_star_col> cols(plan.root_cols.size());
  for(size_t k = 0; k < plan.root_cols.size(); ++k) {
    const std::string name = "c" + std::to_string(plan.root_cols[k]);
    if(!cols[k].load(part->getColumn(name.c_str()), nrows)) {
      *error = std::string("could not read column ") + name + " of " + dir;
      plan.out_of_cache = true;
      return false;
    }
  }
  std::vector<warp_star_col> nulls(plan.root_nulls.size());
  for(size_t k = 0; k < plan.root_nulls.size(); ++k) {
    const std::string name = "n" + std::to_string(plan.root_nulls[k]);
    if(!nulls[k].load(part->getColumn(name.c_str()), nrows)) {
      *error = std::string("could not read column ") + name + " of " + dir;
      plan.out_of_cache = true;
      return false;
    }
  }

  /* the rows that pass the conditions, in the order of the partition */
  std::vector<uint32_t> hit_rows;
  hit_rows.reserve(hits->cnt());
  for(ibis::bitvector::indexSet ix = hits->firstIndexSet(); ix.nIndices() > 0; ++ix) {
    const ibis::bitvector::word_t *indices = ix.indices();
    if(ix.isRange()) {
      for(ibis::bitvector::word_t row = indices[0]; row < indices[1]; ++row) {
        hit_rows.push_back(row);
      }
    } else {
      for(ibis::bitvector::word_t j = 0; j < ix.nIndices(); ++j) {
        hit_rows.push_back(indices[j]);
      }
    }
  }

  /* the rows that have a key of a subquery of a semi of the probe table: the
     condition that limited the partition is not enough (a partition of many
     keys was read with only the conditions of the table) */
  if(!plan.probe_semis.empty()) {
    for(const warp_pj_plan::warp_pj_probe_semi &probe_semi : plan.probe_semis) {
      const warp_pj_semi &semi = plan.semis[probe_semi.semi];
      const warp_star_col &column = cols[probe_semi.slot];
      const int null_slot = plan.root_null_slot[probe_semi.slot];
      std::vector<uint32_t> keep;
      keep.reserve(hit_rows.size());
      for(uint32_t row : hit_rows) {
        if(null_slot >= 0 && nulls[null_slot].get(row) != 0) continue;
        if(semi.keys.count(column.get(row)) == 0) continue;
        keep.push_back(row);
      }
      hit_rows.swap(keep);
      if(hit_rows.empty()) {
        break;
      }
    }
    if(hit_rows.empty()) {
      return true;   // no row of the partition is a row of the join
    }
    filtered.set(0, nrows);
    for(uint32_t row : hit_rows) {
      filtered.setBit(row, 1);
    }
    hits = &filtered;   // the columns of the aggregation are read for these rows
  }

  result->dir = dir;
  result->stride = 1 + (size_t)plan.nbuild;

  /* the typed columns of the aggregation, for the rows that pass the conditions (by the number among them) */
  std::vector<warp_gj_arr> gj_arrays;
  if(!plan.gj_probe.empty()) {
    gj_arrays.resize(plan.gj_probe.size());
    for(size_t c = 0; c < plan.gj_probe.size(); ++c) {
      if(!warp_gj_load_column(part, plan.gj_probe[c], *hits, hit_rows.size(), &gj_arrays[c])) {
        *error = std::string("could not read the columns of ") + dir;
        plan.out_of_cache = true;
        return false;
      }
    }
  }

  /* the rows are probed in slices, at the same time if the thread budget of
     the statement has threads to spare */
  const size_t min_slice = std::max<size_t>(THDVAR(plan.thd, parallel_min_rows), 1);
  size_t nslices = 1;
  if(hit_rows.size() >= 2 * min_slice) {
    nslices = std::min<size_t>(hit_rows.size() / min_slice, 64);
  }
  ibis::util::ThreadLease lease(nslices > 1 ? (unsigned)(nslices - 1) : 0);
  nslices = lease.granted() + 1;
  std::vector<std::vector<uint32_t>> slice_out(nslices);
  std::vector<std::exception_ptr> slice_error(nslices);
  std::atomic<bool> too_large(false);
  std::atomic<bool> killed(false);
  auto run_slice = [&](size_t k) {
    try {
      const size_t lo = hit_rows.size() * k / nslices;
      const size_t hi = hit_rows.size() * (k + 1) / nslices;
      warp_pj_prober prober{plan, cols, nulls};
      prober.out = &slice_out[k];
      /* the local state of the sink is ended when the slice is done */
      struct sink_scope {
        warp_pj_sink *sink;
        void *local;
        ~sink_scope() {
          if(sink != nullptr) sink->end(local);
        }
      } scope{plan.sink.get(), plan.sink ? plan.sink->begin() : nullptr};
      prober.sink = scope.sink;
      prober.local = scope.local;
      prober.extra = &gj_arrays;
      prober.distinct = plan.sink ? nullptr : plan.distinct_seen.get();
      for(size_t i = lo; i < hi; ++i) {
        /* a row can expand to many rows of the join: KILL is checked while
           the slice is probed, not only between partitions */
        if(((i - lo) & 0xFFFF) == 0xFFFF && (thd_killed(plan.thd) || killed.load(std::memory_order_relaxed))) {
          killed = true;
          return;
        }
        const size_t row = hit_rows[i];
        if(!invisible.empty() && invisible[row]) {
          continue;
        }
        prober.row = row;
        prober.index = i;
        prober.ordinal = (uint32_t)row;
        if(!prober.expand(1)) {
          if(prober.stopped) killed = true;
          else too_large = true;
          return;
        }
      }
    } catch(...) {
      slice_error[k] = std::current_exception();
    }
  };
  std::vector<std::thread> threads;
  size_t started = 1;
  for(; started < nslices; ++started) {
    try {
      const size_t k = started;
      const std::shared_ptr<ibis::util::ThreadBudget> budget = lease.budget();
      threads.emplace_back([&run_slice, budget, k]() {
        ibis::util::ThreadBudgetScope scope(budget);
        run_slice(k);
      });
    } catch(...) {
      break;
    }
  }
  run_slice(0);
  for(size_t k = started; k < nslices; ++k) {
    run_slice(k);
  }
  for(auto &t : threads) {
    t.join();
  }
  for(size_t k = 0; k < nslices; ++k) {
    if(slice_error[k]) {
      std::rethrow_exception(slice_error[k]);
    }
  }
  if(killed) {
    *error = "interrupted";
    return false;
  }
  if(too_large) {
    *error = "the result of the join is too large";
    return false;
  }
  size_t total = 0;
  for(auto &v : slice_out) total += v.size();
  result->data.reserve(total);
  for(auto &v : slice_out) {
    result->data.insert(result->data.end(), v.begin(), v.end());
    std::vector<uint32_t>().swap(v);
  }
  if(!plan.exports.empty() && !plan.sink) {
    result->keys.assign(plan.exports.size(), std::vector<int64_t>());
    for(size_t x = 0; x < plan.exports.size(); ++x) {
      const warp_pj_export &e = plan.exports[x];
      std::vector<int64_t> &out = result->keys[x];
      out.reserve(result->rows());
      for(size_t r = 0; r < result->rows(); ++r) {
        const uint32_t *tuple = &result->data[r * result->stride];
        if(e.level == 0) {
          const size_t row = tuple[0];
          const int null_slot = plan.root_null_slot[e.slot];
          if(null_slot >= 0 && nulls[null_slot].get(row) != 0) continue;
          out.push_back(cols[e.slot].get(row));
        } else {
          const uint32_t chosen = tuple[e.level];
          const warp_pj_table &t = plan.tables[e.level];
          if(chosen == WARP_PJ_NULL_ROW || t.data->nulls[e.slot][chosen]) continue;
          out.push_back(t.data->vals[e.slot][chosen]);
        }
      }
    }
  }
  return true;
}

/* the values of the column of the derived table (it is materialized once, MySQL
   uses it as it is later) */
static bool warp_pj_read_semi(THD *thd, warp_pj_semi &semi, std::string *error) {
  semi.keys.clear();
  TABLE *derived = semi.inner->table;
  /* the subquery can read a table of the join: while its rows are read, the
     tables of the join are read by the scans of the table, not by the scan of
     the join (the scan of the join reads the subquery again): the plan is one
     of warp_pj_running, see warp_pj_execute.  The joins and the aggregations
     of the subquery itself are made by the engine. */
  unique_ptr_destroy_only<RowIterator> iterator =
      CreateIteratorFromAccessPath(thd, semi.materialize, semi.join, false);
  if(!iterator || iterator->Init()) {
    *error = "could not materialize a derived table of the join";
    return false;
  }
  handler *file = derived->file;
  file->ha_index_or_rnd_end();
  if(file->ha_rnd_init(true) != 0) {
    *error = "could not read a derived table of the join";
    return false;
  }
  int rc;
  while((rc = file->ha_rnd_next(derived->record[0])) == 0) {
    if(!semi.inner->is_null()) {
      semi.keys.insert(semi.inner->val_int());
    }
  }
  file->ha_rnd_end();
  if(rc != HA_ERR_END_OF_FILE) {
    *error = "could not read a derived table of the join";
    return false;
  }
  return true;
}

/* The plan that the thread makes the rows of the join with: the subquery of a
   semi can read a table of the join, and a scan that the subquery makes of the
   table must not make the join again. */
static thread_local warp_pj_plan *warp_pj_executing = nullptr;

/* Is the table a table of a join that the thread is making (the join whose
   semis are read, and the joins that are made around it)? */
bool warp_pj_table_is_running(const TABLE *table) {
  for(const warp_pj_plan *plan : warp_pj_running) {
    if(plan->probe == table) {
      return true;
    }
    for(int l = 1; l <= plan->nbuild; ++l) {
      if(plan->tables[l].table == table) {
        return true;
      }
    }
  }
  return false;
}

static bool warp_pj_execute(warp_pj_plan &plan, std::string *error) {
  THD *thd = plan.thd;
  if(warp_pj_executing == &plan) {
    *error = "the rows of the join are read while the subquery of a semi is read";
    return false;
  }
  struct executing_scope {
    warp_pj_plan *saved;
    executing_scope(warp_pj_plan *plan) : saved(warp_pj_executing) {
      warp_pj_executing = plan;
      /* the tables of the plan are read by the scans of the tables while the
         rows of the join are made: the subqueries of the semis and the tables
         that the join builds are read by the engine itself, and a scan that
         would make the join again would never end.  The tables of other
         plans (a join or an aggregation of the subquery of a semi) are not
         tables of this join: the engine makes those plans. */
      warp_pj_running.push_back(plan);
    }
    ~executing_scope() {
      warp_pj_executing = saved;
      warp_pj_running.pop_back();
    }
  } executing(&plan);
  for(warp_pj_export &e : plan.exports) {
    e.ready = false;
    e.keys.clear();
  }
  plan.serving = false;
  plan.results.clear();
  plan.close_output();
  plan.out_part = 0;
  plan.out_pos = 0;

  warp_star_snapshot snap;
  warp_trx *trx = warp_get_trx(plan.probe_handler->ht, thd);
  if(trx == nullptr) {
    *error = "no transaction";
    return false;
  }
  snap.trx_id = trx->trx_id;
  snap.repeatable_read = (trx->isolation_level == ISO_REPEATABLE_READ ||
                          trx->isolation_level == ISO_SERIALIZABLE);
  snap.uncommitted = trx->snapshot_uncommitted;
  snap.check_rowids = warp_state->has_history_locks() || warp_state->delete_bitmap->may_have_bits();

  for(int l = 1; l <= plan.nbuild; ++l) plan.tables[l].semi.clear();
  /* a table of the join that the subquery of a semi reads too (the same
     instance of the table, another one has a handler of its own): MySQL
     pushed the conditions of the subquery into the handler of the table
     (it starts a new scan of the table for the subquery, and it clears
     what it pushed when the next scan starts), and the scan of the join
     that the engine drives would read them: its rows are the rows of the
     join, not the rows of the subquery.  Clear what the subquery pushed
     (the conditions of the table of the join are the filters of its rows,
     the engine evaluates them itself). */
  for(const warp_pj_semi &semi : plan.semis) {
    for(TABLE *source : semi.sources) {
      if(source == plan.probe) {
        plan.probe_handler->push_where_clause = "";
      }
      for(int l = 1; l <= plan.nbuild; ++l) {
        if(plan.tables[l].table == source) {
          plan.tables[l].handler->push_where_clause = "";
        }
      }
    }
  }
  for(warp_pj_semi &semi : plan.semis) {
    if(!warp_pj_read_semi(thd, semi, error)) {
      return false;
    }
    if(semi.level == 0) {
      ++warp_join_semi_keys;
      continue;   // the rows of the probe table are looked up in the keys
    }
    ++warp_join_semi_keys;
    plan.tables[semi.level].semi.push_back({semi.outer->field_index(), &semi.keys});
  }

  /* the other tables first: what they hold decides which rows of the probe
     table are looked at */
  for(int l = 1; l <= plan.nbuild; ++l) {
    if(thd_killed(thd)) {
      *error = "interrupted";
      return false;
    }
    warp_pj_table &build_table = plan.tables[l];
    const bool parallel = plan.sink && build_table.image_len == 0 && build_table.filters.empty() &&
                          build_table.semi.empty();
    /* the keys that the rows of the table must have (the ones of a derived table that
       the engine materialized, the ones of the rows of the table that this one is
       joined to) go into the condition of the scan: FastBit leaves the other rows
       out, they are not read */
    const std::string saved_where = build_table.pushed_where;
    auto limit_scan = [&](uint field, const std::vector<int64_t> &keys) {
      if(keys.empty() || keys.size() > 10000) return;
      /* the keys are ascending and unique: FAST_IN uses the list as it is */
      std::string cond = "c" + std::to_string(field) + " FAST_IN (";
      for(size_t i = 0; i < keys.size(); ++i) {
        if(i > 0) cond += ",";
        cond += std::to_string(keys[i]);
      }
      cond += ")";
      build_table.pushed_where = build_table.pushed_where.empty() ? cond : "(" + build_table.pushed_where + ") AND (" + cond + ")";
    };
    for(const auto &sf : build_table.semi) {
      std::vector<int64_t> keys(sf.second->begin(), sf.second->end());
      std::sort(keys.begin(), keys.end());
      limit_scan(sf.first, keys);
    }
    for(const auto &candidate : build_table.handler->semi_candidates) {
      std::vector<int64_t> keys;
      if(build_table.handler->semi_keys_of(candidate, &keys, 10000)) {
        limit_scan(candidate->inner_col, keys);
      }
    }
    if(!build_table.null_side && build_table.edge.parent >= 1 && build_table.edge.parent < l && build_table.edge.width == 1 &&
       build_table.own_key_fields.size() == 1) {
      const warp_pj_table &parent = plan.tables[build_table.edge.parent];
      const int slot = build_table.edge.slot[0];
      if(slot >= 0 && (size_t)slot < parent.data->vals.size() && parent.data->nrows <= 10000 &&
         parent.data->vals[slot].size() == parent.data->nrows) {
        std::vector<int64_t> keys;
        for(size_t r = 0; r < parent.data->nrows; ++r) {
          if(!parent.data->nulls[slot][r]) keys.push_back(parent.data->vals[slot][r]);
        }
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        if(keys.empty()) {
          build_table.pushed_where = "1=0";   // no row can match
        } else {
          limit_scan(build_table.own_key_fields[0], keys);
        }
      }
    }
    const bool built = parallel ? warp_pj_build_parallel(build_table, snap, thd, error) : warp_pj_build_shared(build_table, thd, error);
    build_table.pushed_where = saved_where;
    if(!built) {
      return false;
    }
  }

  plan.distinct_seen.reset();
  if(plan.distinct_level >= 1 && plan.distinct_level <= plan.nbuild && !plan.sink && plan.exports.empty()) {
    plan.distinct_seen.reset(new std::atomic<uint8_t>[plan.tables[plan.distinct_level].data->nrows + 1]());
  }

  /* a table that is joined to the probe table by one column and has few rows (it
     was limited by its own conditions or by a derived table): the probe table is
     read for the rows that have one of its keys */
  plan.probe_limits.clear();
  /* the rows of the probe table that a semi demands limit the scan (the rows
     are looked up in the keys when they are read, this only leaves rows out) */
  for(const warp_pj_semi &semi : plan.semis) {
    if(semi.level != 0) continue;
    warp_pj_plan::warp_pj_key_limit limit;
    limit.field = semi.outer->field_index();
    limit.keys.assign(semi.keys.begin(), semi.keys.end());
    std::sort(limit.keys.begin(), limit.keys.end());
    plan.probe_limits.push_back(std::move(limit));
  }
  /* the keys that the block above found after the join of the engine replaced the scans (a
     derived table that the join is the source of): the candidates that were found before
     are for the hash joins that the engine's join replaced, and are dropped */
  for(const auto &candidate : plan.probe_handler->semi_candidates) {
    std::vector<int64_t> keys;
    if(plan.probe_handler->semi_keys_of(candidate, &keys, 5000000)) {
      warp_pj_plan::warp_pj_key_limit limit;
      limit.field = candidate->inner_col;
      limit.keys = std::move(keys);
      plan.probe_limits.push_back(std::move(limit));
    }
  }
  for(int l = 1; l <= plan.nbuild; ++l) {
    const warp_pj_table &t = plan.tables[l];
    if(t.null_side || t.edge.parent != 0 || t.edge.width != 1 || t.edge.slot[0] < 0 ||
       (size_t)t.edge.slot[0] >= plan.root_cols.size()) {
      continue;
    }
    std::vector<int64_t> keys;
    bool small = true;
    if(t.data->hash.dense_range != 0) {
      for(uint64_t i = 0; i < t.data->hash.dense_range && small; ++i) {
        if(t.data->hash.dense[i] != 0) {
          keys.push_back(t.data->hash.dense_min + (int64_t)i);
          small = keys.size() <= 200000;
        }
      }
    } else if(t.data->hash.sparse.size() <= 200000) {
      for(const auto &entry : t.data->hash.sparse) keys.push_back(entry.first);
    } else {
      small = false;
    }
    if(!small) continue;
    std::sort(keys.begin(), keys.end());
    warp_pj_plan::warp_pj_key_limit limit;
    limit.field = plan.root_cols[t.edge.slot[0]];
    limit.keys = std::move(keys);
    plan.probe_limits.push_back(std::move(limit));
  }

  if(getenv("WARP_PA_TRACE") != nullptr) {
    for(const auto &limit : plan.probe_limits) {
      sql_print_warning("WARP: the probe table is limited to %zu keys of column %u", limit.keys.size(), limit.field);
    }
    sql_print_warning("WARP: the join tables are built, %zu limits", plan.probe_limits.size());
  }
  /* no row is written while the columns are read */
  warp_table_read_lock probe_lock(plan.probe_handler->get_warp_share()->data_dir_name);

  ibis::partList parts;
  ibis::util::gatherParts(parts, plan.probe_handler->get_warp_share()->data_dir_name, true);
  warp_skip_partitions(thd, parts, plan.probe_where);
  std::vector<ibis::part *> work;
  for(ibis::part *part : parts) {
    if(part != nullptr && part->nRows() > 0 &&
       std::string(part->currentDataDir()) !=
           std::string(plan.probe_handler->get_warp_share()->data_dir_name)) {
      work.push_back(part);
    }
  }

  size_t workers = THDVAR(thd, max_degree_of_parallelism);
  if(workers < 1) {
    workers = 1;
  }
  if(!work.empty()) {
    const uint64_t per_worker =
        std::max<uint64_t>(work[0]->nRows(), 1) * 8 * (plan.root_cols.size() + plan.root_nulls.size() + 3);
    workers = std::min<uint64_t>(
        workers, std::max<uint64_t>(1, (ibis::fileManager::currentCacheSize() / 2) / per_worker));
  }
  workers = std::min(workers, std::max<size_t>(work.size(), 1));

  plan.results.resize(work.size());
  std::atomic<size_t> next(0);
  std::atomic<bool> failed(false);
  std::mutex error_mutex;
  std::string first_error;
  std::shared_ptr<ibis::util::ThreadBudget> budget = ibis::util::ThreadBudget::current();

  auto worker = [&](size_t id) {
    ibis::util::ThreadBudgetScope scope(budget);
    try {
      for(;;) {
        const size_t k = next.fetch_add(1);
        if(k >= work.size() || failed.load()) {
          break;
        }
        if(thd_killed(thd)) {
          failed = true;
          break;
        }
        std::string message;
        if(!warp_pj_partition(plan, work[k], snap, &plan.results[k], &message)) {
          std::lock_guard<std::mutex> guard(error_mutex);
          if(first_error.empty()) {
            first_error = message;
          }
          failed = true;
          break;
        }
        warp_release_partition(work[k]->currentDataDir());
      }
    } catch(const std::exception &e) {
      std::lock_guard<std::mutex> guard(error_mutex);
      if(first_error.empty()) {
        first_error = e.what();
      }
      failed = true;
    } catch(...) {
      std::lock_guard<std::mutex> guard(error_mutex);
      if(first_error.empty()) {
        first_error = "unknown exception";
      }
      failed = true;
    }
    (void)id;
  };
  std::vector<std::thread> threads;
  for(size_t id = 1; id < workers; ++id) {
    threads.emplace_back(worker, id);
  }
  worker(0);
  for(auto &t : threads) {
    t.join();
  }
  for(auto &part : parts) {
    delete part;
    part = nullptr;
  }
  if(thd_killed(thd)) {
    *error = "interrupted";
    return false;
  }
  if(!first_error.empty()) {
    *error = first_error;
    return false;
  }
  /* the values of the exported columns */
  for(size_t x = 0; x < plan.exports.size(); ++x) {
    warp_pj_export &e = plan.exports[x];
    e.keys.clear();
    for(warp_pj_result &r : plan.results) {
      if(x < r.keys.size()) {
        e.keys.insert(e.keys.end(), r.keys[x].begin(), r.keys[x].end());
        std::vector<int64_t>().swap(r.keys[x]);
      }
    }
    std::sort(e.keys.begin(), e.keys.end());
    e.keys.erase(std::unique(e.keys.begin(), e.keys.end()), e.keys.end());
    e.ready = !plan.sink;
  }
  /* partitions without a result row are not opened again */
  plan.results.erase(std::remove_if(plan.results.begin(), plan.results.end(),
                                    [](const warp_pj_result &r) { return r.rows() == 0; }),
                     plan.results.end());
  return true;
}

/* ---------------------------------------------------------------------- */
/* the handler                                                            */
/* ---------------------------------------------------------------------- */

int ha_warp::pj_run() {
  warp_pj_plan &plan = *par_join;
  /* the columns that MySQL reads from the probe table */
  set_column_set();
  if(plan.prefetched) {
    /* the join was made for the keys of a scan (pj_collect_keys) */
    plan.prefetched = false;
    plan.close_output();
    plan.out_part = 0;
    plan.out_pos = 0;
    plan.serving = true;
    return 0;
  }
  std::string error;
  try {
    if(!warp_pj_execute(plan, &error)) {
      if(thd_killed(plan.thd)) {
        plan.thd->send_kill_message();
        return HA_ERR_QUERY_INTERRUPTED;
      }
      if(plan.out_of_cache) {
        sql_print_error("WARP: the parallel hash join of %s failed: %s.  The FastBit cache "
                        "(warp_cache_size = %llu bytes) may be too small for this query.",
                        share->data_dir_name, error.c_str(), (unsigned long long)my_cache_size);
        return HA_ERR_OUT_OF_MEM;
      }
      sql_print_error("WARP: parallel hash join of %s failed: %s", share->data_dir_name, error.c_str());
      my_error(ER_UNKNOWN_ERROR, MYF(0));
      return HA_ERR_INTERNAL_ERROR;
    }
  } catch(const std::bad_alloc &) {
    sql_print_error("WARP: the parallel hash join of %s ran out of memory", share->data_dir_name);
    return HA_ERR_OUT_OF_MEM;
  } catch(const std::exception &e) {
    sql_print_error("WARP: parallel hash join of %s failed: %s", share->data_dir_name, e.what());
    my_error(ER_UNKNOWN_ERROR, MYF(0));
    return HA_ERR_INTERNAL_ERROR;
  }
  plan.computed = true;
  plan.serving = true;
  return 0;
}

/* The values of a column of a table of the join in the rows of its result (the
   join is made now, if it was not, the scan of the probe table uses the
   result later). */
bool ha_warp::pj_collect_keys(TABLE *table, uint field, std::vector<int64_t> *keys) {
  std::shared_ptr<warp_pj_plan> plan = par_join ? par_join : pj_follower;
  if(!plan) {
    return false;
  }
  warp_pj_export *found = nullptr;
  for(warp_pj_export &e : plan->exports) {
    if(e.table == table && e.field == field) found = &e;
  }
  if(found == nullptr) {
    return false;
  }
  if(!found->ready) {
    if(plan->computed || plan->prefetched) {
      return false;
    }
    if(plan->probe_handler->pj_run() != 0) {
      return false;
    }
    plan->computed = true;
    plan->prefetched = true;
    if(!found->ready) {
      return false;
    }
  }
  *keys = found->keys;
  return true;
}

void ha_warp::pj_close() {
  if(par_join) {
    par_join->close_output();
  }
}

/* Reads the values of a column in the rows of the mask.  FastBit returns the
   values it has when it can not read the column (the cache is full), which are
   none or not all: these are not a column of the result.  Returns a nil
   pointer then. */
template <class V>
static void *warp_pj_all_values(V *values, size_t rows) {
  if(values != nullptr && values->size() != rows) {
    delete values;
    values = nullptr;
  }
  return values;
}

/* The rows of a partition that the result of the join has, as a table in memory
   with the columns of the select list: the columns are read for those rows
   only, the conditions of the probe table are not evaluated again.  Returns a
   nil pointer and the reason in error if it can not be made; out_of_cache is
   false if the reason is not that the data could not be read into memory. */
static ibis::table *warp_pj_rows_table(const std::string &dir, const std::string &columns,
                                       const std::vector<uint32_t> &rows, std::string *error,
                                       bool *out_of_cache) {
  *error = "could not open " + dir;
  *out_of_cache = true;
  /* No row is written while the columns are read: a partition that a writer
     appends to has columns of different lengths, and more rows than its
     metadata says.  The join released its lock when it had the row numbers,
     which stay the same: rows are only appended, and a merge waits for the
     scans that run. */
  warp_partition_read_lock data_lock(dir);
  ibis::partList parts;
  ibis::util::gatherParts(parts, dir.c_str(), true);
  ibis::table *result = nullptr;
  if(parts.size() == 1 && parts[0] != nullptr) {
    ibis::part *part = parts[0];
    ibis::bitvector mask;
    for(uint32_t row : rows) mask.setBit(row, 1);
    mask.adjustSize(0, part->nRows());
    ibis::table::bufferArray buffers;
    ibis::table::typeArray types;
    std::vector<std::string> names;
    bool ok = true;
    size_t start = 0;
    while(ok && start <= columns.size()) {
      size_t end = columns.find(',', start);
      if(end == std::string::npos) end = columns.size();
      const std::string name = columns.substr(start, end - start);
      start = end + 1;
      if(name.empty()) continue;
      const ibis::column *col = part->getColumn(name.c_str());
      void *values = nullptr;
      if(col == nullptr) {
        *error = "there is no column " + name + " in " + dir;
        *out_of_cache = false;
        ok = false;
        break;
      }
      switch(col->type()) {
        case ibis::BYTE:   values = warp_pj_all_values(part->selectBytes(name.c_str(), mask), rows.size()); break;
        case ibis::UBYTE:  values = warp_pj_all_values(part->selectUBytes(name.c_str(), mask), rows.size()); break;
        case ibis::SHORT:  values = warp_pj_all_values(part->selectShorts(name.c_str(), mask), rows.size()); break;
        case ibis::USHORT: values = warp_pj_all_values(part->selectUShorts(name.c_str(), mask), rows.size()); break;
        case ibis::INT:    values = warp_pj_all_values(part->selectInts(name.c_str(), mask), rows.size()); break;
        case ibis::UINT:   values = warp_pj_all_values(part->selectUInts(name.c_str(), mask), rows.size()); break;
        case ibis::LONG:   values = warp_pj_all_values(part->selectLongs(name.c_str(), mask), rows.size()); break;
        case ibis::ULONG:  values = warp_pj_all_values(part->selectULongs(name.c_str(), mask), rows.size()); break;
        case ibis::FLOAT:  values = warp_pj_all_values(part->selectFloats(name.c_str(), mask), rows.size()); break;
        case ibis::DOUBLE: values = warp_pj_all_values(part->selectDoubles(name.c_str(), mask), rows.size()); break;
        case ibis::TEXT:
        case ibis::CATEGORY:   // an ENUM column
          values = warp_pj_all_values(part->selectStrings(name.c_str(), mask), rows.size());
          break;
        default:
          *error = "column " + name + " of " + dir + " has a type that the join can not read";
          *out_of_cache = false;
          ok = false;
          break;
      }
      if(!ok) break;
      if(values == nullptr) {
        *error = "could not read column " + name + " of " + dir;
        ok = false;
        break;
      }
      buffers.push_back(values);
      types.push_back(col->type());
      names.push_back(name);
    }
    if(ok) {
      ibis::table::stringArray name_array;
      for(const std::string &name : names) name_array.push_back(name.c_str());
      result = new ibis::bord("pjrows", "", rows.size(), buffers, types, name_array);
    } else {
      for(size_t i = 0; i < buffers.size(); ++i) {
        ibis::table::freeBuffer(buffers[i], types[i]);
      }
    }
  }
  for(ibis::part *part : parts) delete part;
  return result;
}

int ha_warp::pj_next(uchar *buf) {
  /* FastBit throws when it has no memory: the statement fails, not the server */
  std::string error;
  try {
    return pj_next_row(buf);
  } catch(const std::exception &e) {
    error = e.what();
  } catch(const char *message) {
    error = message;
  } catch(...) {
    error = "unknown exception";
  }
  sql_print_error("WARP: could not read the rows of the parallel hash join of %s: %s.  The FastBit cache "
                  "(warp_cache_size = %llu bytes) may be too small for this query.",
                  share->data_dir_name, error.c_str(), (unsigned long long)my_cache_size);
  return HA_ERR_OUT_OF_MEM;
}

int ha_warp::pj_next_row(uchar *buf) {
  warp_pj_plan &plan = *par_join;
  for(;;) {
    if(plan.out_part >= plan.results.size()) {
      plan.close_output();
      return HA_ERR_END_OF_FILE;
    }
    if(thd_killed(plan.thd)) {
      return HA_ERR_QUERY_INTERRUPTED;
    }
    const warp_pj_result &result = plan.results[plan.out_part];
    if(plan.out_cursor == nullptr) {
      plan.out_rows.clear();
      for(size_t r = 0; r < result.rows(); ++r) {
        const uint32_t row = result.data[r * result.stride];
        if(plan.out_rows.empty() || plan.out_rows.back() != row) plan.out_rows.push_back(row);
      }
      std::string error;
      bool out_of_cache = false;
      plan.out_filtered = warp_pj_rows_table(result.dir, column_set, plan.out_rows, &error, &out_of_cache);
      if(plan.out_filtered == nullptr) {
        plan.close_output();
        if(out_of_cache) {
          sql_print_error("WARP: could not read the rows of the parallel hash join of %s: %s.  The FastBit cache "
                          "(warp_cache_size = %llu bytes) may be too small for this query.",
                          share->data_dir_name, error.c_str(), (unsigned long long)my_cache_size);
          return HA_ERR_OUT_OF_MEM;
        }
        sql_print_error("WARP: could not read the rows of the parallel hash join of %s: %s",
                        share->data_dir_name, error.c_str());
        my_error(ER_UNKNOWN_ERROR, MYF(0));
        return HA_ERR_INTERNAL_ERROR;
      }
      plan.out_cursor = plan.out_filtered->createCursor();
      register_cursor(plan.out_cursor, plan.out_filtered);
      plan.out_pos = 0;
    }
    if(plan.out_pos >= result.rows()) {
      plan.close_output();
      warp_release_partition(result.dir.c_str());
      ++plan.out_part;
      continue;
    }
    const uint32_t *tuple = &result.data[plan.out_pos * result.stride];
    ++plan.out_pos;
    if(plan.out_cursor->fetch(std::lower_bound(plan.out_rows.begin(), plan.out_rows.end(), tuple[0]) - plan.out_rows.begin()) != 0) {
      return HA_ERR_INTERNAL_ERROR;
    }
    const int rc = find_current_row(buf, plan.out_cursor);
    if(rc != 0) {
      return rc;
    }
    uint64_t rowid = 0;
    plan.out_cursor->getColumnAsULong("r", rowid);
    pj_set_rowid(rowid);
    /* The joins that were below this one called position() and the ones above
       copy the row id from the handler (ref): the join of the engine has to
       keep it up to date for every table. */
    position(buf);
    /* the tables that follow the probe table copy their rows when MySQL reads them */
    for(int l = 1; l <= plan.nbuild; ++l) {
      plan.current[l] = tuple[l];
    }
    return 0;
  }
}

bool ha_warp::pj_following() const {
  return pj_follower && pj_follower->serving;
}

int ha_warp::pj_follower_next(uchar *buf) {
  if(!pj_follower_pending) {
    return HA_ERR_END_OF_FILE;
  }
  pj_follower_pending = false;
  warp_pj_table &t = pj_follower->tables[pj_follower_level];
  const uint32_t row = pj_follower->current[pj_follower_level];
  if(row == WARP_PJ_NULL_ROW) {
    /* the inner table of a LEFT JOIN has no match: the join of MySQL (a left
       join with this scan as its inner side) makes the row of NULLs */
    return HA_ERR_END_OF_FILE;
  }
  pj_set_rowid(t.data->rowids[row]);
  position(buf);  // see pj_next
  if(t.image_len != 0) {
    const uchar *image = &t.data->arena[t.data->image_at[row]];
    for(const auto &r : t.ranges) {
      image = r.restore(image, buf);
    }
  }
  return 0;
}

/* The access path `path` (a tree of joins) is replaced by a scan of the probe
   table, with a FILTER for the conditions that MySQL has to evaluate. */
static bool warp_pj_replace(THD *thd, AccessPath *path, JOIN *join, const std::vector<warp_pj_semi> &semis,
                            const std::vector<Field *> *distinct_fields = nullptr) {
  std::vector<Item *> residual;
  std::shared_ptr<warp_pj_plan> plan = warp_pj_make_plan(thd, path, &residual);
  if(!plan) {
    return false;
  }
  /* the tables are joined by the engine now, not by the hash joins that the keys
     were meant for (and the scans of the engine's join read the tables) */
  plan->probe_handler->semi_in.reset();
  plan->probe_handler->semi_candidates.clear();
  for(int l = 1; l <= plan->nbuild; ++l) {
    plan->tables[l].handler->semi_in.reset();
    plan->tables[l].handler->semi_candidates.clear();
  }
  /* the scans of other tables that are limited to the values of columns of these
     tables: the join exports them */
  if((long)warp_semi_registry_query == (long)plan->thd->query_id) {
    for(const auto &candidate : warp_semi_registry) {
      int level = -1;
      if(candidate->outer_table == plan->probe) {
        level = 0;
      } else {
        for(int l = 1; l <= plan->nbuild; ++l) {
          if(plan->tables[l].table == candidate->outer_table) level = l;
        }
      }
      bool inside = candidate->inner_table == plan->probe;
      for(int l = 1; l <= plan->nbuild; ++l) inside = inside || candidate->inner_table == plan->tables[l].table;
      bool have = false;
      for(const warp_pj_export &e : plan->exports) {
        have = have || (e.table == candidate->outer_table && e.field == candidate->outer_col);
      }
      if(level < 0 || inside || have) continue;
      warp_pj_export e;
      e.table = candidate->outer_table;
      e.field = candidate->outer_col;
      e.level = level;
      e.slot = level == 0 ? warp_pj_add_root(*plan, e.field) : warp_pj_add_value(*plan, level, e.field);
      plan->exports.push_back(e);
    }
  }
  for(const warp_pj_semi &candidate : semis) {
    if(candidate.outer->table == plan->probe) {
      /* the keys limit the rows of the probe table itself: the subquery table
         is read before the probe table is read, and a row that does not have
         one of its keys is not a row of the join */
      plan->semis.push_back(candidate);
      plan->semis.back().level = 0;
      warp_pj_plan::warp_pj_probe_semi probe_semi;
      probe_semi.slot = warp_pj_add_root(*plan, candidate.outer->field_index());
      probe_semi.semi = plan->semis.size() - 1;
      plan->probe_semis.push_back(probe_semi);
      continue;
    }
    bool placed = false;
    for(int l = 1; l <= plan->nbuild && !placed; ++l) {
      if(plan->tables[l].table == candidate.outer->table && !plan->tables[l].null_side) {
        plan->semis.push_back(candidate);
        plan->semis.back().level = l;
        placed = true;
      }
    }
    if(!placed) {
      /* the rows of the table of the semi are not limited by this join, and
         the condition of the semi was not collected: the join would have rows
         that the semi removes.  The join is made by MySQL if the materialized
         subquery of the semi is read by it. */
      bool inside = false;
      WalkAccessPaths(path, join, WalkAccessPathPolicy::ENTIRE_QUERY_BLOCK,
                      [&](AccessPath *p, const JOIN *) {
                        inside = inside || p == candidate.materialize;
                        return inside;
                      });
      if(inside) {
        return false;
      }
    }
  }
  /* The reader of the join only looks at the distinct values of columns of
     one of the tables that are joined to the probe table: every row of that
     table that is in the join is returned once.  MySQL must not have a
     condition left to evaluate (the row that is returned could be one that it
     drops), and no other scan reads the values of a column of the join. */
  if(distinct_fields != nullptr && !distinct_fields->empty() && residual.empty() && plan->exports.empty()) {
    int level = 0;
    for(int l = 1; l <= plan->nbuild; ++l) {
      if(plan->tables[l].table == (*distinct_fields)[0]->table) level = l;
    }
    for(const Field *field : *distinct_fields) {
      if(level == 0 || field->table != plan->tables[level].table) level = 0;
    }
    for(int l = 1; l <= plan->nbuild; ++l) {
      if(plan->tables[l].null_side) level = 0;
    }
    plan->distinct_level = level;
  }
  AccessPath *scan = NewTableScanAccessPath(thd, plan->probe, false);
  scan->set_num_output_rows(path->num_output_rows());
  scan->set_cost(path->cost());
  AccessPath *top = scan;
  /* the other tables of the join stay in the plan, joined to the probe table
     by a nested loop whose inner side returns the row that the engine chose */
  for(int l = 1; l <= plan->nbuild; ++l) {
    AccessPath *follower = NewTableScanAccessPath(thd, plan->tables[l].table, false);
    follower->set_num_output_rows(1.0);
    follower->set_cost(0.0);
    AccessPath *nested = new (thd->mem_root) AccessPath;
    nested->type = AccessPath::NESTED_LOOP_JOIN;
    nested->nested_loop_join().outer = top;
    nested->nested_loop_join().inner = follower;
    nested->nested_loop_join().join_type =
        plan->tables[l].null_side ? JoinType::OUTER : JoinType::INNER;
    nested->nested_loop_join().pfs_batch_mode = false;
    nested->nested_loop_join().already_expanded_predicates = false;
    nested->nested_loop_join().join_predicate = nullptr;
    nested->set_num_output_rows(path->num_output_rows());
    nested->set_cost(path->cost());
    top = nested;
    plan->tables[l].handler->pj_follower = plan;
    plan->tables[l].handler->pj_follower_level = l;
    plan->tables[l].handler->pj_follower_pending = false;
  }
  for(Item *condition : residual) {
    top = NewFilterAccessPath(thd, top, condition);
    top->set_num_output_rows(path->num_output_rows());
    top->set_cost(path->cost());
  }
  *path = *top;
  plan->probe_handler->par_join = plan;
  return true;
}

/* the inner side of a nested loop is a derived table that is read by a unique
   index on one column, with a column of another table as the key (the
   materialized subquery of a semi: every key has one row) */
static void warp_pj_find_semi(AccessPath *inner, JOIN *join, std::vector<warp_pj_semi> *semis) {
  if(inner->type != AccessPath::MATERIALIZE || inner->materialize().param == nullptr ||
     inner->materialize().param->rematerialize) {
    return;
  }
  AccessPath *table_path = inner->materialize().table_path;
  if(table_path == nullptr || (table_path->type != AccessPath::REF && table_path->type != AccessPath::EQ_REF)) {
    return;
  }
  const bool is_ref = table_path->type == AccessPath::REF;
  TABLE *derived = is_ref ? table_path->ref().table : table_path->eq_ref().table;
  Index_lookup *ref = is_ref ? table_path->ref().ref : table_path->eq_ref().ref;
  if(derived == nullptr || ref == nullptr || ref->key_parts != 1) {
    return;
  }
  /* The keys of the materialized subquery limit the rows of the table that
     they are compared with: every row of the table with one of the keys is a
     row of the join, and a row without one is not.  That is the subquery of a
     semi only if the index that the subquery is read by has one row for a key
     (the deduplicated table of an IN): a derived table that the equality joins
     can have more than one row for a key (a table of MIN() values), and its
     rows are the rows of the join. */
  if(is_ref && (derived->key_info[ref->key].flags & HA_NOSAME) == 0) {
    return;
  }
  Item *value = ref->items[0]->real_item();
  if(value->type() != Item::FIELD_ITEM) {
    return;
  }
  Field *outer = down_cast<Item_field *>(value)->field;
  Field *key = derived->key_info[ref->key].key_part[0].field;
  if(outer == nullptr || key == nullptr || outer->table == derived || !warp_pj_int_key(outer) ||
     !warp_pj_int_key(key) || dynamic_cast<ha_warp *>(outer->table->file) == nullptr) {
    return;
  }
  if(key->is_nullable() && warp_ref_matches_null(ref, 0)) {
    return;  // <=> is NULL safe, the keys that are read have no NULL
  }
  warp_pj_semi semi;
  semi.materialize = inner;
  semi.join = join;
  semi.outer = outer;
  semi.inner = key;
  semis->push_back(semi);
}

/* The inner side of a hash join is a materialized subquery table (an IN
   that MySQL made a semijoin of) that the join reads with a scan: the
   equality of the join gives the column of the table of the plan and the
   column of the subquery table, as the key of an index lookup does in
   warp_pj_find_semi.  The engine reads the keys of the subquery table
   into a set and limits the rows of the table of the plan to them. */
static void warp_pj_find_semi_hash(AccessPath *inner, JOIN *join,
                                   const RelationalExpression *expr,
                                   std::vector<warp_pj_semi> *semis) {
  if(inner == nullptr || inner->type != AccessPath::MATERIALIZE ||
     inner->materialize().param == nullptr ||
     inner->materialize().param->rematerialize) {
    return;
  }
  AccessPath *table_path = inner->materialize().table_path;
  if(table_path == nullptr || table_path->type != AccessPath::TABLE_SCAN) {
    return;
  }
  TABLE *derived = table_path->table_scan().table;
  if(derived == nullptr || expr == nullptr) {
    return;
  }
  /* The keys replace the join only if a row of the table of the plan has at most
     one row in the other table, whose columns nobody reads: the table without
     duplicates of an IN with one column.  A derived table can have several rows
     for a key, and columns that are read. */
  if(derived->pos_in_table_list == nullptr || derived->pos_in_table_list->is_view_or_derived() ||
     derived->visible_field_count() != 1 || expr->equijoin_conditions.size() != 1 ||
     !expr->join_conditions.empty()) {
    return;
  }
  for(Item_eq_base *condition : expr->equijoin_conditions) {
    if(condition->functype() != Item_func::EQ_FUNC) {
      return;  // <=> is NULL safe, the keys that are read have no NULL
    }
  }
  for(Item_eq_base *condition : expr->equijoin_conditions) {
    if(condition->argument_count() != 2) {
      continue;
    }
    Item *a = condition->arguments()[0]->real_item();
    Item *b = condition->arguments()[1]->real_item();
    if(a == nullptr || b == nullptr || a->type() != Item::FIELD_ITEM ||
       b->type() != Item::FIELD_ITEM) {
      continue;
    }
    Field *fa = down_cast<Item_field *>(a)->field;
    Field *fb = down_cast<Item_field *>(b)->field;
    if(fa == nullptr || fb == nullptr) {
      continue;
    }
    Field *inner_f = fa->table == derived ? fa :
                     (fb->table == derived ? fb : nullptr);
    if(inner_f == nullptr) {
      continue;  // not an equality with a column of the subquery table
    }
    Field *outer_f = inner_f == fa ? fb : fa;
    if(outer_f->table == derived || !warp_pj_int_key(outer_f) ||
       !warp_pj_int_key(inner_f) ||
       dynamic_cast<ha_warp *>(outer_f->table->file) == nullptr) {
      continue;
    }
    warp_pj_semi semi;
    semi.materialize = inner;
    semi.join = join;
    semi.outer = outer_f;
    semi.inner = inner_f;
    /* the tables of the subquery: a semijoin of an IN shares the table
       instance of a table of the join (the subquery is part of the query
       block, MySQL does not open another instance of a table that it reads
       twice), and the conditions that MySQL pushes into the handler of the
       table for the subquery must not limit the scan of the join */
    WalkAccessPaths(inner, join, WalkAccessPathPolicy::ENTIRE_TREE,
                    [&](AccessPath *p, const JOIN *) {
                      TABLE *source = nullptr;
                      if(p->type == AccessPath::TABLE_SCAN) {
                        source = p->table_scan().table;
                      } else if(p->type == AccessPath::REF) {
                        source = p->ref().table;
                      } else if(p->type == AccessPath::EQ_REF) {
                        source = p->eq_ref().table;
                      }
                      if(source != nullptr) {
                        semi.sources.push_back(source);
                      }
                      return false;
                    });
    semis->push_back(semi);
    return;
  }
}

/* Called from push_to_engine: the joins that the engine can evaluate are
   replaced. */
/* A nested loop whose outer side is sorted (the order of a GROUP BY that is
   aggregated as the rows come, by columns of the outer table) is
   NLJ(SORT(x), y): the rows of the nested loop are in the order of x.  The
   engine can join x and y if the sort is done after the join instead,
   SORT(join of x and y), which returns the rows in the same order (the keys
   of the sort are columns of the tables of x).  The sort is made again for
   all the tables of the join (it keeps the columns of all of them).  Before,
   every row of x looked up y with an index (TPC-H Q16: an index lookup of
   partsupp for each of 3 million parts). */
static bool warp_pj_replace_below_sort(THD *thd, AccessPath *path, JOIN *join,
                                       const std::vector<warp_pj_semi> &semis) {
  if(path->type != AccessPath::NESTED_LOOP_JOIN || path->nested_loop_join().join_type != JoinType::INNER) {
    return false;
  }
  AccessPath *sort = path->nested_loop_join().outer;
  if(sort == nullptr || sort->type != AccessPath::SORT || sort->sort().filesort == nullptr ||
     sort->sort().order == nullptr || sort->sort().remove_duplicates || sort->sort().unwrap_rollup) {
    return false;
  }
  Mem_root_array<TABLE *> tables(thd->mem_root);
  WalkTablesUnderAccessPath(path, [&](TABLE *t) {
    tables.push_back(t);
    return false;
  }, /*include_pruned_tables=*/false);
  AccessPath *nested = new (thd->mem_root) AccessPath(*path);
  nested->nested_loop_join().outer = sort->sort().child;
  if(!warp_pj_replace(thd, nested, join, semis)) {
    return false;
  }
  Filesort *filesort = new (thd->mem_root)
      Filesort(thd, std::move(tables), sort->sort().filesort->keep_buffers, sort->sort().order,
               sort->sort().limit, /*remove_duplicates=*/false, sort->sort().force_sort_rowids,
               /*unwrap_rollup=*/false);
  AccessPath *top = NewSortAccessPath(thd, nested, filesort, sort->sort().order,
                                      /*count_examined_rows=*/false);
  top->sort().limit = sort->sort().limit;
  top->set_num_output_rows(path->num_output_rows());
  top->set_cost(path->cost());
  *path = *top;
  return true;
}

/* The child that a join or a filter returns the rows of first */
static AccessPath **warp_pj_outer_slot(AccessPath *path) {
  switch(path->type) {
    case AccessPath::NESTED_LOOP_JOIN:
      return path->nested_loop_join().join_type == JoinType::INNER ? &path->nested_loop_join().outer : nullptr;
    case AccessPath::HASH_JOIN:
      return path->hash_join().join_predicate != nullptr &&
                     path->hash_join().join_predicate->expr->type == RelationalExpression::INNER_JOIN
                 ? &path->hash_join().outer
                 : nullptr;
    case AccessPath::FILTER:
      return &path->filter().child;
    default:
      return nullptr;
  }
}

/* A scalar subquery that MySQL made a derived table (subquery_to_derived)
   is joined by a LEFT JOIN without a condition: the derived table is an
   aggregate without GROUP BY, it has one row.  Such a join is
   (a LEFT JOIN d ON TRUE) JOIN b JOIN c, which is the same as
   (a JOIN b JOIN c) LEFT JOIN d ON TRUE when no condition of the other
   joins uses d.  The engine joins a, b and c, and the derived table is
   joined to the rows of their join.  Before, the derived table stopped
   the engine's join, and the other tables were joined by index lookups
   (TPC-H Q11: a lookup of partsupp for each supplier of a nation, over all
   the partitions of partsupp, 142 seconds at SF50). */
static bool warp_pj_replace_around_one_row(THD *thd, AccessPath *path, JOIN *join,
                                           const std::vector<warp_pj_semi> &semis) {
  /* the LEFT JOIN on the side of the rows that come first */
  AccessPath *left = nullptr;
  for(AccessPath *at = path; at != nullptr;) {
    if(at != path && at->type == AccessPath::HASH_JOIN && at->hash_join().join_predicate != nullptr &&
       at->hash_join().join_predicate->expr->type == RelationalExpression::LEFT_JOIN) {
      left = at;
      break;
    }
    AccessPath **slot = warp_pj_outer_slot(at);
    at = slot == nullptr ? nullptr : *slot;
  }
  if(left == nullptr || left->hash_join().rewrite_semi_to_inner) {
    return false;
  }
  const RelationalExpression *expr = left->hash_join().join_predicate->expr;
  if(!expr->equijoin_conditions.empty() || !expr->join_conditions.empty()) {
    return false;
  }
  AccessPath *inner = left->hash_join().inner;
  if(inner->type != AccessPath::MATERIALIZE || inner->materialize().table_path == nullptr ||
     inner->materialize().table_path->type != AccessPath::TABLE_SCAN) {
    return false;
  }
  TABLE *derived = inner->materialize().table_path->table_scan().table;
  if(derived == nullptr || derived->pos_in_table_list == nullptr || !derived->pos_in_table_list->is_derived()) {
    return false;
  }
  /* exactly one row: an aggregate without GROUP BY */
  Query_expression *unit = derived->pos_in_table_list->derived_query_expression();
  if(unit == nullptr || !unit->is_simple()) {
    return false;
  }
  Query_block *block = unit->first_query_block();
  if(block == nullptr || block->group_list.elements != 0 || !block->is_implicitly_grouped() ||
     block->having_cond() != nullptr || block->has_limit()) {
    return false;
  }
  /* nothing below the join to the derived table uses it, but the derived
     table itself */
  const table_map dmap = derived->pos_in_table_list->map();
  bool uses_derived = false;
  auto uses = [&](Item *item) {
    if(item != nullptr && (item->used_tables() & dmap)) uses_derived = true;
  };
  WalkAccessPaths(path, join, WalkAccessPathPolicy::ENTIRE_QUERY_BLOCK, [&](AccessPath *p, const JOIN *) {
    if(p == inner) return true;   // the derived table itself
    switch(p->type) {
      case AccessPath::FILTER:
        uses(p->filter().condition);
        break;
      case AccessPath::REF:
        for(uint k = 0; k < p->ref().ref->key_parts; ++k) uses(p->ref().ref->items[k]);
        break;
      case AccessPath::EQ_REF:
        for(uint k = 0; k < p->eq_ref().ref->key_parts; ++k) uses(p->eq_ref().ref->items[k]);
        break;
      case AccessPath::NESTED_LOOP_JOIN:
        if(p->nested_loop_join().join_predicate != nullptr) {
          for(Item *c : p->nested_loop_join().join_predicate->expr->join_conditions) uses(c);
          for(Item *c : p->nested_loop_join().join_predicate->expr->equijoin_conditions) uses(c);
        }
        break;
      case AccessPath::HASH_JOIN:
        if(p != left && p->hash_join().join_predicate != nullptr) {
          for(Item *c : p->hash_join().join_predicate->expr->join_conditions) uses(c);
          for(Item *c : p->hash_join().join_predicate->expr->equijoin_conditions) uses(c);
        }
        break;
      default:
        break;
    }
    return false;
  });
  if(uses_derived) {
    return false;
  }
  /* the path without the LEFT JOIN (a copy of the nodes above it) */
  AccessPath *copy = new (thd->mem_root) AccessPath(*path);
  AccessPath *at = copy;
  for(;;) {
    AccessPath **slot = warp_pj_outer_slot(at);
    if(slot == nullptr) {
      return false;
    }
    if(*slot == left) {
      *slot = left->hash_join().outer;
      break;
    }
    *slot = new (thd->mem_root) AccessPath(**slot);
    at = *slot;
  }
  if(!warp_pj_replace(thd, copy, join, semis)) {
    return false;
  }
  AccessPath *top = new (thd->mem_root) AccessPath(*left);
  top->hash_join().outer = copy;
  top->set_num_output_rows(path->num_output_rows());
  top->set_cost(path->cost());
  *path = *top;
  return true;
}

/* Are the rows that `path` returns read for their distinct values only, and
   are those values columns of tables?  The columns are returned in `fields`.

   - `path` is the root of the block of the subquery of IN (it is not grouped,
     has no window, no HAVING and no LIMIT, and is not a UNION): MySQL
     materializes the distinct rows of the subquery, or looks for one row.
   - `path` is what a materialization that removes the duplicates reads (the
     materialized subquery of a semijoin, SELECT DISTINCT in a derived table),
     alone or in a product with other row sources.

   A join that feeds such a reader may return any subset of its rows that has
   the same distinct values (TPC-DS query 14: the items of the brands, classes
   and categories that were sold, 100 million rows of the join for 16 thousand
   items). */
static bool warp_pj_distinct_fields(AccessPath *root, AccessPath *path, JOIN *join,
                                    const std::vector<AccessPath *> &dedup_materializes,
                                    std::vector<Field *> *fields) {
  fields->clear();
  auto add = [&](Item *item) {
    if(item == nullptr || item->real_item()->type() != Item::FIELD_ITEM) return false;
    Field *field = down_cast<Item_field *>(item->real_item())->field;
    if(field == nullptr || field->table == nullptr) return false;
    fields->push_back(field);
    return true;
  };
  if(path == root) {
    if(join == nullptr || join->query_block == nullptr) return false;
    Query_block *block = join->query_block;
    Query_expression *unit = block->master_query_expression();
    if(unit == nullptr || unit->item == nullptr || unit->item->subquery_type() != Item_subselect::IN_SUBQUERY ||
       !unit->is_simple() || block->is_grouped() || block->is_implicitly_grouped() || block->has_windows() ||
       block->having_cond() != nullptr || block->has_limit() || block->is_ordered() ||
       block->olap != UNSPECIFIED_OLAP_TYPE) {
      return false;
    }
    for(Item *item : block->visible_fields()) {
      if(!add(item)) {
        fields->clear();
        return false;
      }
    }
    return !fields->empty();
  }
  for(AccessPath *materialize : dedup_materializes) {
    const MaterializePathParameters *param = materialize->materialize().param;
    const MaterializePathParameters::Operand &operand = param->m_operands[0];
    /* what the materialization reads is `path`, or the product of `path` and
       other row sources (inner joins without a condition, the derived tables
       of uncorrelated EXISTS): a product has the distinct values that `path`
       has if it has a row at all */
    bool feeds = false;
    std::vector<AccessPath *> pending{operand.subquery_path};
    while(!pending.empty() && !feeds) {
      AccessPath *p = pending.back();
      pending.pop_back();
      if(p == nullptr) continue;
      if(p == path) {
        feeds = true;
      } else if(p->type == AccessPath::HASH_JOIN && p->hash_join().join_predicate != nullptr &&
                p->hash_join().join_predicate->expr != nullptr &&
                p->hash_join().join_predicate->expr->type == RelationalExpression::INNER_JOIN &&
                p->hash_join().join_predicate->expr->equijoin_conditions.empty() &&
                p->hash_join().join_predicate->expr->join_conditions.empty()) {
        pending.push_back(p->hash_join().outer);
        pending.push_back(p->hash_join().inner);
      }
    }
    if(!feeds) continue;
    if(operand.temp_table_param == nullptr || operand.temp_table_param->items_to_copy == nullptr) return false;
    for(const Func_ptr &entry : *operand.temp_table_param->items_to_copy) {
      if(!add(entry.func())) {
        fields->clear();
        return false;
      }
    }
    return !fields->empty();
  }
  return false;
}

static void warp_try_parallel_join(THD *thd, AccessPath *root, JOIN *join) {
  if(!THDVAR(thd, parallel_hash_join) ||
     (thd->lex->sql_command != SQLCOM_SELECT && thd->lex->sql_command != SQLCOM_CREATE_TABLE &&
      thd->lex->sql_command != SQLCOM_INSERT_SELECT)) {
    return;
  }
  /* a block that is executed again and again would build its hash tables
     every time */
  if(warp_block_is_executed_again(join)) {
    warp_pj_no(__LINE__);
    return;
  }
  std::vector<warp_pj_semi> semis;
  /* find the semis before the joins are replaced: a join that contains
     the materialized subquery table of a semi is visited before the
     join whose equality compares its keys, and warp_pj_collect skips
     the tables of the semis of this list */
  warp_pj_semi_materializes.clear();
  warp_pj_semi_tables.clear();
  WalkAccessPaths(root, join, WalkAccessPathPolicy::ENTIRE_QUERY_BLOCK,
                  [&](AccessPath *path, const JOIN *) {
                    const JoinPredicate *predicate = nullptr;
                    AccessPath *inner = nullptr;
                    if(path->type == AccessPath::HASH_JOIN) {
                      predicate = path->hash_join().join_predicate;
                      inner = path->hash_join().inner;
                    } else if(path->type == AccessPath::NESTED_LOOP_JOIN &&
                              path->nested_loop_join().join_type == JoinType::INNER) {
                      predicate = path->nested_loop_join().join_predicate;
                      inner = path->nested_loop_join().inner;
                      /* the derived table of a semi that is read by a key */
                      warp_pj_find_semi(inner, join, &semis);
                    }
                    if(predicate != nullptr && predicate->expr != nullptr &&
                       predicate->expr->type == RelationalExpression::INNER_JOIN) {
                      warp_pj_find_semi_hash(inner, join, predicate->expr, &semis);
                    }
                    return false;
                  });
  for(const warp_pj_semi &semi : semis) {
    warp_pj_semi_materializes.push_back(semi.materialize);
    warp_pj_semi_tables.push_back(semi.inner->table);
  }
  /* the materializations of the block that remove the duplicates of what they read */
  std::vector<AccessPath *> dedup_materializes;
  WalkAccessPaths(root, join, WalkAccessPathPolicy::ENTIRE_QUERY_BLOCK,
                  [&](AccessPath *path, const JOIN *) {
                    if(path->type == AccessPath::MATERIALIZE && path->materialize().param != nullptr) {
                      const MaterializePathParameters *param = path->materialize().param;
                      if(param->m_operands.size() == 1 && param->table != nullptr &&
                         param->limit_rows == HA_POS_ERROR && param->cte == nullptr &&
                         !param->m_operands[0].is_recursive_reference &&
                         MaterializeIsDoingDeduplication(param->table)) {
                        dedup_materializes.push_back(path);
                      }
                    }
                    return false;
                  });
  WalkAccessPaths(root, join, WalkAccessPathPolicy::ENTIRE_QUERY_BLOCK,
                  [&](AccessPath *path, const JOIN *) {
                    /* the conditions on top of a join are conditions of the join too */
                    bool join_below = path->type == AccessPath::HASH_JOIN || path->type == AccessPath::NESTED_LOOP_JOIN;
                    if(path->type == AccessPath::FILTER) {
                      AccessPath *below = path->filter().child;
                      while(below->type == AccessPath::FILTER) below = below->filter().child;
                      join_below = below->type == AccessPath::HASH_JOIN || below->type == AccessPath::NESTED_LOOP_JOIN;
                    }
                    if(join_below) {
                      std::vector<Field *> distinct_fields;
                      warp_pj_distinct_fields(root, path, join, dedup_materializes, &distinct_fields);
                      if(warp_pj_replace(thd, path, join, semis, &distinct_fields)) {
                        return true;  // everything below it is the engine's now
                      }
                      if(warp_pj_replace_below_sort(thd, path, join, semis)) {
                        return true;
                      }
                      if(warp_pj_replace_around_one_row(thd, path, join, semis)) {
                        return true;
                      }
                    }
                    return false;
                  });
}

#endif
