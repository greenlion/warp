/*
  Aggregation of star schema queries inside the engine.

  A query such as

    SELECT d_year, s_city, SUM(lo_revenue - lo_supplycost)
      FROM lineorder JOIN dim_date ON lo_orderdatekey = d_datekey
                     JOIN supplier ON lo_suppkey = s_suppkey
     WHERE s_nation = 'UNITED STATES' AND d_year = 1997 GROUP BY d_year, s_city

  is normally executed by MySQL: the engine returns the rows of the fact table
  that pass the pushed down conditions and MySQL joins them to the dimension
  tables and aggregates them, in one thread.  Here the engine does all of it:

   * The dimension tables are read with their pushed down conditions into
     lookup tables: join key -> group code, where a group code stands for one
     distinct combination of the GROUP BY columns of that dimension.  A GROUP
     BY column of the fact table has a code as well if it is an integer with
     few different values: the distance from its smallest value.
   * Every partition of the fact table is processed by a worker thread (the
     partitions are independent): the pushed down conditions are evaluated
     with the bitmap indexes, the join keys are looked up, the SUM
     expressions are evaluated and added to the sum of the group.
   * The sums of the workers are merged.

  MySQL gets one row per group.  The plan that push_to_engine receives is
  changed: the join below the aggregation is replaced by a scan of the fact
  table whose rows are the groups.  A row is made of the record images of the
  dimension rows of the group (the GROUP BY items read the fields of the
  dimension tables) and of the sums, which are given to the SUM items through
  constants that replace their arguments.  MySQL aggregates those rows again
  (every group is a row, SUM can be added up), applies HAVING, ORDER BY and
  LIMIT, so what the engine has to know is limited to the join and the sums.

  The query is only changed when the engine can do exactly what MySQL would:
  see warp_star_plan for what is accepted.  This file is included by
  ha_warp.cc, the plugin is a single translation unit.
*/

#ifndef WARP_STAR_AGG_H
#define WARP_STAR_AGG_H

#include <sys/stat.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "sql-common/my_decimal.h"
#include "sql/item_func.h"
#include "sql/item_sum.h"
#include "sql/join_optimizer/access_path.h"
#include "sql/join_optimizer/relational_expression.h"

typedef __int128 warp_i128;

/* WARP_STAR_TRACE=1 in the environment of the server: the line of the check
   that kept the engine from aggregating a query is written to the error log */
static inline bool warp_star_no(int line) {
  if(getenv("WARP_STAR_TRACE") != nullptr) {
    sql_print_warning("WARP: star aggregation not used, warp_star_agg.h:%d", line);
  }
  return false;
}

/* a dimension table of the star */
static const uint64_t WARP_STAR_MIN_SEMI_ROWS = 64000;
static const size_t WARP_STAR_MAX_RANGE_KEYS = 100000;
struct warp_star_dim {
  TABLE *table = nullptr;
  ha_warp *handler = nullptr;
  uint fact_key = 0;                // field index of the join column in the fact table
  uint dim_key = 0;                 // field index of the join column in the dimension
  std::vector<uint> group_fields;   // GROUP BY columns of this dimension

  /* built from the rows of the dimension that pass its conditions */
  std::vector<std::string> images;  // record image of one row of every group code
  uint32_t ncodes = 1;              // number of group codes
  uint64_t stride = 1;              // weight of the code in the group number
  static const uint32_t MULTI = 0x80000000U;
  std::vector<uint32_t> dense;      // code + 1 of the key - dense_min (0: no row) or MULTI | index
  int64_t dense_min = 0;
  uint64_t dense_range = 0;
  /* a bit per entry of dense, set if the key has a row: when few keys have
     one and dense is larger than the processor cache, most lookups end here */
  std::vector<uint64_t> dense_bits;
  /* the same for keys that do not fit a dense table: open addressing, a slot
     is empty if its value is 0 */
  std::vector<int64_t> hash_keys;
  std::vector<uint32_t> hash_values;
  uint64_t hash_mask = 0;
  std::vector<std::vector<uint32_t>> multi;      // the codes of a key that has several rows
  bool has_multi = false;
  /* the keys that have a row, ascending: a partition of the fact table without
     one of them is not read.  Empty if there are more than
     WARP_STAR_MAX_RANGE_KEYS: then only the smallest and the largest. */
  std::vector<int64_t> range_keys;
  int64_t min_key = 0, max_key = 0;
  bool no_keys = false;

  static inline uint64_t hash_of(int64_t key) {
    uint64_t h = (uint64_t)key * 0x9E3779B97F4A7C15ULL;
    return h ^ (h >> 29);
  }
  void hash_init(size_t nkeys) {
    uint64_t size = 16;
    while(size < nkeys * 2) {
      size <<= 1;
    }
    hash_keys.assign(size, 0);
    hash_values.assign(size, 0);
    hash_mask = size - 1;
  }
  /* the slot of the key, an empty one (value 0) if the key is new */
  inline uint32_t &hash_slot(int64_t key) {
    uint64_t at = hash_of(key) & hash_mask;
    while(hash_values[at] != 0 && hash_keys[at] != key) {
      at = (at + 1) & hash_mask;
    }
    hash_keys[at] = key;
    return hash_values[at];
  }
  inline uint32_t hash_find(int64_t key) const {
    uint64_t at = hash_of(key) & hash_mask;
    for(;;) {
      const uint32_t value = hash_values[at];
      if(value == 0 || hash_keys[at] == key) {
        return value;
      }
      at = (at + 1) & hash_mask;
    }
  }

  /* The code of a key: 0 if the key has no row (not a match), code + 1, or
     MULTI | index of the list of codes. */
  inline uint32_t lookup(int64_t key) const {
    if(dense_range != 0) {
      const uint64_t k = (uint64_t)key - (uint64_t)dense_min;
      if(k >= dense_range) {
        return 0;
      }
      if(!dense_bits.empty() && ((dense_bits[k >> 6] >> (k & 63)) & 1) == 0) {
        return 0;
      }
      return dense[k];
    }
    return hash_mask != 0 ? hash_find(key) : 0;
  }
};

/* one operation of the postfix form of a SUM argument */
struct warp_star_op {
  enum Kind { COLUMN, CONSTANT, ADD, SUB, MUL } kind;
  int slot = 0;           // COLUMN: position in warp_star_agg::fact_cols
  int null_slot = -1;     // COLUMN: position in warp_star_agg::null_cols, -1 if not nullable
  int64_t value = 0;      // CONSTANT
};

struct warp_star_sum {
  enum Kind { SUM, AVG, COUNT, MIN, MAX } kind = SUM;
  Item_sum *item = nullptr;
  Item_decimal *holder = nullptr;   // replaces the argument of the SUM and AVG
  Item_int *int_holder = nullptr;   // replaces the argument of MIN and MAX
  std::vector<warp_star_op> ops;
  std::vector<int> null_slots;      // the NULL markers that make the argument NULL
  std::string text;                 // for error messages
};

/* the values of a column of one partition */
struct warp_star_col {
  int type = -1;
  size_t n = 0;
  ibis::array_t<signed char> i8;
  ibis::array_t<unsigned char> u8;
  ibis::array_t<int16_t> i16;
  ibis::array_t<uint16_t> u16;
  ibis::array_t<int32_t> i32;
  ibis::array_t<uint32_t> u32;
  ibis::array_t<int64_t> i64;
  ibis::array_t<uint64_t> u64;

  bool load(const ibis::column *col, size_t nrows) {
    if(col == nullptr) {
      return false;
    }
    type = (int)col->type();
    int rc = -1;
    switch(col->type()) {
      case ibis::BYTE:   rc = col->getValuesArray(&i8);  n = i8.size();  break;
      case ibis::UBYTE:  rc = col->getValuesArray(&u8);  n = u8.size();  break;
      case ibis::SHORT:  rc = col->getValuesArray(&i16); n = i16.size(); break;
      case ibis::USHORT: rc = col->getValuesArray(&u16); n = u16.size(); break;
      case ibis::INT:    rc = col->getValuesArray(&i32); n = i32.size(); break;
      case ibis::UINT:   rc = col->getValuesArray(&u32); n = u32.size(); break;
      case ibis::LONG:   rc = col->getValuesArray(&i64); n = i64.size(); break;
      case ibis::ULONG:  rc = col->getValuesArray(&u64); n = u64.size(); break;
      default: return false;
    }
    return rc == 0 && n == nrows;
  }
  inline int64_t get(size_t i) const {
    switch(type) {
      case ibis::BYTE:   return i8[i];
      case ibis::UBYTE:  return u8[i];
      case ibis::SHORT:  return i16[i];
      case ibis::USHORT: return u16[i];
      case ibis::INT:    return i32[i];
      case ibis::UINT:   return u32[i];
      case ibis::ULONG:  return (int64_t)u64[i];
      default:           return i64[i];
    }
  }
};

/* The columns of the fact table that are in the GROUP BY or that
   COUNT(DISTINCT) reads are part of the key of a group: the group is split by
   the values of these columns (MySQL then counts the distinct values and adds
   the partial sums).  If the ranges of the columns are known and small enough,
   the values are a part of the group number (warp_star_number_dcols),
   otherwise the key is a warp_star_dkey. */
static const size_t WARP_STAR_MAX_DCOLS = 4;
struct warp_star_dkey {
  uint64_t gid = 0;
  uint32_t nulls = 0;
  int64_t value[WARP_STAR_MAX_DCOLS] = {0, 0, 0, 0};
  bool operator==(const warp_star_dkey &o) const {
    return gid == o.gid && nulls == o.nulls &&
           memcmp(value, o.value, sizeof(value)) == 0;
  }
};
struct warp_star_dkey_hash {
  size_t operator()(const warp_star_dkey &k) const {
    uint64_t h = k.gid * 0x9E3779B97F4A7C15ULL + k.nulls;
    for(size_t i = 0; i < WARP_STAR_MAX_DCOLS; ++i) {
      h = (h ^ (uint64_t)k.value[i]) * 0xFF51AFD7ED558CCDULL;
      h ^= h >> 32;
    }
    return (size_t)h;
  }
};

/* The blocks of many groups by their number: an open addressing table of
   indexes, and the blocks in pieces that stay where they are.  A group of two
   sums takes about 100 bytes. */
struct warp_star_table {
  static constexpr size_t PIECE = 1024;
  size_t width = 0;
  std::vector<uint32_t> slots;       // the index of a group plus one, 0: free
  std::vector<uint64_t> gids;
  std::vector<std::unique_ptr<warp_i128[]>> pieces;

  static inline uint64_t hash_of(uint64_t gid) {
    uint64_t h = gid * 0x9E3779B97F4A7C15ULL;
    return h ^ (h >> 32);
  }
  size_t size() const { return gids.size(); }
  warp_i128 *at(size_t index) const { return &pieces[index / PIECE][(index % PIECE) * width]; }
  /* the block of the group, of zeros if it is new */
  inline warp_i128 *find_or_add(uint64_t gid) {
    if((gids.size() + 1) * 4 > slots.size() * 3) grow();
    const size_t mask = slots.size() - 1;
    for(size_t i = hash_of(gid) & mask;; i = (i + 1) & mask) {
      if(slots[i] == 0) return add(i, gid);
      if(gids[slots[i] - 1] == gid) return at(slots[i] - 1);
    }
  }
  /* without the groups; the memory of the pieces is kept for the next ones */
  void clear() {
    std::fill(slots.begin(), slots.end(), 0);
    gids.clear();
  }

 private:
  void grow() {
    std::vector<uint32_t> larger(slots.empty() ? 1024 : slots.size() * 2, 0);
    const size_t mask = larger.size() - 1;
    for(size_t k = 0; k < gids.size(); ++k) {
      size_t i = hash_of(gids[k]) & mask;
      while(larger[i] != 0) i = (i + 1) & mask;
      larger[i] = (uint32_t)(k + 1);
    }
    slots.swap(larger);
  }
  warp_i128 *add(size_t slot, uint64_t gid) {
    const size_t index = gids.size();
    if(index >= UINT32_MAX - 1) throw std::bad_alloc();
    if(index / PIECE == pieces.size()) {
      pieces.emplace_back(new warp_i128[PIECE * width]);
    }
    gids.push_back(gid);
    slots[slot] = (uint32_t)(index + 1);
    warp_i128 *block = at(index);
    std::fill(block, block + width, 0);
    return block;
  }
};

/* The groups of all the workers, if they are many: there is one block per
   group, not one per group and worker. */
struct warp_star_shared {
  static constexpr size_t SHARDS = 256;
  std::mutex mutex[SHARDS];
  warp_star_table table[SHARDS];
  static inline size_t shard_of(uint64_t gid) { return warp_star_table::hash_of(gid) >> 56; }
};

/* Sums per group; a flat array for few groups, a hash table for many.  The
   block of a group is: the sums, the number of values that were not NULL
   for every sum, the number of rows. */
struct warp_star_acc {
  size_t nsums = 0;
  uint64_t groups = 0;
  bool flat = true;
  std::vector<warp_i128> block;                                  // flat
  warp_star_table hash;                                          // not flat
  std::vector<int> extreme;      // per sum: 0 adds, 1 keeps the minimum, 2 the maximum
  bool distinct = false;                                         // keyed by warp_star_dkey
  std::unordered_map<warp_star_dkey, std::vector<warp_i128>, warp_star_dkey_hash> dhash;
  bool overflow = false;
  size_t overflow_sum = 0;
  /* rows that were looked up in every dimension and rows that had a match:
     the dimension that keeps the fewest rows is looked up first */
  std::vector<uint64_t> dim_in, dim_out;

  inline size_t width() const { return 2 * nsums + 1; }
  /* the block of the group, the row is not counted */
  inline warp_i128 *group(uint64_t gid) {
    if(flat) {
      return &block[gid * width()];
    }
    return hash.find_or_add(gid);
  }
  /* adds the block of another accumulator */
  void add_block(warp_i128 *dst, const warp_i128 *src) const {
    for(size_t m = 0; m < nsums; ++m) {
      if(extreme[m] == 0) {
        dst[m] += src[m];
      } else if(src[nsums + m] != 0) {
        if(dst[nsums + m] == 0 || (extreme[m] == 1 ? src[m] < dst[m] : src[m] > dst[m])) {
          dst[m] = src[m];
        }
      }
      dst[nsums + m] += src[nsums + m];
    }
    dst[2 * nsums] += src[2 * nsums];
  }
  void init(size_t nsums_arg, uint64_t groups_arg, bool distinct_arg,
            const std::vector<int> &extreme_arg) {
    nsums = nsums_arg;
    extreme = extreme_arg;
    groups = groups_arg;
    distinct = distinct_arg;
    flat = !distinct && groups_arg * (2 * nsums_arg + 1) <= (1ULL << 20);
    hash.width = width();
    if(flat) {
      block.assign(groups * width(), 0);
    }
  }
  /* The groups go to the shared ones.  Stops early if the statement is killed
     (it has no result then). */
  void share(warp_star_shared *shared, THD *thd) {
    std::vector<std::vector<uint32_t>> by_shard(warp_star_shared::SHARDS);
    for(size_t i = 0; i < hash.size(); ++i) {
      by_shard[warp_star_shared::shard_of(hash.gids[i])].push_back((uint32_t)i);
    }
    for(size_t s = 0; s < warp_star_shared::SHARDS && !thd_killed(thd); ++s) {
      if(by_shard[s].empty()) continue;
      std::lock_guard<std::mutex> guard(shared->mutex[s]);
      warp_star_table &to = shared->table[s];
      to.width = width();
      for(uint32_t i : by_shard[s]) {
        add_block(to.find_or_add(hash.gids[i]), hash.at(i));
      }
    }
    hash.clear();
  }
  /* the block of the group, the row is counted */
  inline warp_i128 *row(uint64_t gid) {
    warp_i128 *b;
    if(flat) {
      b = &block[gid * width()];
    } else {
      b = hash.find_or_add(gid);
    }
    b[2 * nsums] += 1;
    return b;
  }
  inline warp_i128 *row(const warp_star_dkey &key) {
    auto &v = dhash[key];
    if(v.empty()) {
      v.assign(width(), 0);
    }
    v[2 * nsums] += 1;
    return v.data();
  }
  /* returns false if the statement was killed: with many groups this takes long */
  bool merge(warp_star_acc &other, THD *thd) {
    size_t n = 0;
    const auto stop = [&n, thd]() { return (++n & 0xFFFF) == 0 && thd_killed(thd); };
    if(other.overflow) {
      overflow = true;
      overflow_sum = other.overflow_sum;
    }
    if(distinct) {
      for(auto &entry : other.dhash) {
        if(stop()) return false;
        auto &v = dhash[entry.first];
        if(v.empty()) {
          v.assign(width(), 0);
        }
        add_block(v.data(), entry.second.data());
      }
    } else if(flat) {
      for(size_t g = 0; g * width() < block.size(); ++g) {
        add_block(&block[g * width()], &other.block[g * width()]);
      }
    }
    return true;
  }
};

/* what a transaction may see, taken once for the whole query */
struct warp_star_snapshot {
  uint64_t trx_id = 0;
  uint64_t limit = 0;
  /* see warp_trx::snapshot_uncommitted */
  std::shared_ptr<const std::vector<uint64_t>> uncommitted;
  bool excludes(uint64_t id) const {
    return uncommitted != nullptr &&
           std::binary_search(uncommitted->begin(), uncommitted->end(), id);
  }
  bool check_rowids = false;      // rows may be deleted or have history locks
};

struct warp_star_result_row {
  std::vector<uint32_t> codes;    // group code of every dimension
  std::vector<warp_i128> sums;
  std::vector<warp_i128> counts;  // values that were not NULL, per sum
  warp_i128 rows = 0;             // rows of the group
  std::vector<uint8_t> is_null;   // the sum is NULL: all its values were NULL
  warp_star_dkey dkey;            // values of warp_star_agg::dcols
};

struct warp_star_agg {
  THD *thd = nullptr;
  TABLE *fact_table = nullptr;
  ha_warp *fact_handler = nullptr;
  std::vector<warp_star_dim> dims;
  std::vector<warp_star_sum> sums;
  std::vector<int> extreme;           // per sum: 0 adds, 1 MIN, 2 MAX
  std::vector<uint> dcols;            // fact table fields that split the groups: GROUP BY, COUNT(DISTINCT)
  std::vector<int> dcol_slot;         // their position in fact_cols
  std::vector<int> dcol_null_slot;    // and in null_cols, -1 if not nullable
  /* the values of dcols are in the group number: the code of a value is its
     distance from the smallest one, the code of NULL is the last one */
  bool numbered = false;
  std::vector<int64_t> dcol_min;
  std::vector<uint64_t> dcol_codes, dcol_stride;
  /* fact table fields that WHERE makes constant and that MySQL reads */
  std::vector<std::pair<uint, Item *>> const_cols;
  std::vector<uint> fact_cols;    // fields of the fact table read from every partition
  std::vector<uint> null_cols;    // fields whose NULL markers are read
  std::vector<int> key_slot;      // position of the join column of every dimension in fact_cols
  bool blocks = true;             // warp_star_aggregation_blocks
  std::string fact_where;         // pushed down conditions of the fact table (FastBit syntax)
  std::vector<uint> where_fields; // fields in fact_where

  /* the result */
  std::vector<warp_star_result_row> rows;
  size_t pos = 0;
  /* many groups: the rows are made from them when MySQL reads them */
  std::unique_ptr<warp_star_shared> many;
  size_t many_shard = 0, many_index = 0;
  warp_star_result_row many_row;
  /* a row of a group from its block */
  void make_row(uint64_t gid, const warp_i128 *block, warp_star_result_row *row) const;
  /* the next row of the result, a nil pointer after the last one */
  const warp_star_result_row *next_row();
  bool computed = false;
  const warp_star_result_row *current = nullptr;   // the row that MySQL is aggregating
  void set_current(const warp_star_result_row *row);

  ~warp_star_agg();
};

/* The aggregations that have a row that MySQL is aggregating, for
   warp_star_count: more than one if a subquery is evaluated between the rows of
   the outer query. */
static thread_local std::vector<warp_star_agg *> warp_star_now;

inline void warp_star_agg::set_current(const warp_star_result_row *row) {
  if((current == nullptr) != (row == nullptr)) {
    if(row != nullptr) {
      warp_star_now.push_back(this);
    } else {
      warp_star_now.erase(std::remove(warp_star_now.begin(), warp_star_now.end(), this), warp_star_now.end());
    }
  }
  current = row;
}

inline warp_star_agg::~warp_star_agg() { set_current(nullptr); }

static bool warp_star_count_of(const Item *item, longlong *count) {
  for(const warp_star_agg *plan : warp_star_now) {
    for(size_t m = 0; m < plan->sums.size(); ++m) {
      if(plan->sums[m].item == item) {
        *count = (longlong)plan->current->counts[m];
        return true;
      }
    }
  }
  return false;
}

/* COUNT of a row of the engine: the row stands for many rows, MySQL adds the
   number of them.  The class of a COUNT that the engine takes over is changed
   to this one (warp_star_adopt_count); it has no members of its own, so the
   object is the same but for the virtual table. */
/* Item_sum_count::count is private; the pointer to it is taken through the
   explicit instantiation of a template, which the language allows. */
struct warp_star_count_tag {
  typedef longlong Item_sum_count::*type;
  friend type warp_star_count_member(warp_star_count_tag);
};
template <typename Tag, typename Tag::type Member>
struct warp_star_count_rob {
  friend typename Tag::type warp_star_count_member(Tag) { return Member; }
};
template struct warp_star_count_rob<warp_star_count_tag, &Item_sum_count::count>;

class warp_star_count final : public Item_sum_count {
 public:
  warp_star_count(THD *thd, Item_sum_count *item) : Item_sum_count(thd, item) {}

 protected:
  bool add() override {
    longlong n;
    /* a prepared statement that is executed again, without the engine */
    if(!warp_star_count_of(this, &n)) {
      if(aggr->arg_is_null(false)) return false;
      n = 1;
    }
    this->*warp_star_count_member(warp_star_count_tag()) += n;
    return false;
  }
  void reset_field() override {
    longlong n;
    if(!warp_star_count_of(this, &n)) {
      Item_sum_count::reset_field();
      return;
    }
    int8store(result_field->field_ptr(), n);
  }
  void update_field() override {
    longlong n;
    if(!warp_star_count_of(this, &n)) {
      Item_sum_count::update_field();
      return;
    }
    uchar *res = result_field->field_ptr();
    int8store(res, sint8korr(res) + n);
  }
};
static_assert(sizeof(warp_star_count) == sizeof(Item_sum_count),
              "warp_star_count must not add members");

static void warp_star_adopt_count(THD *thd, Item_sum *item) {
  warp_star_count *spare =
      new (thd->mem_root) warp_star_count(thd, down_cast<Item_sum_count *>(item));
  memcpy((void *)item, (const void *)spare, sizeof(void *));  // the virtual table
}

/* ---------------------------------------------------------------------- */
/* the part of the work that does not depend on the data                  */
/* ---------------------------------------------------------------------- */

/* the largest absolute value that an integer expression of + - * can have */
static long double warp_star_unsigned_bound(Item *item) {
  item = item->real_item();
  if(item->type() == Item::FIELD_ITEM) {
    const Field *field = down_cast<Item_field *>(item)->field;
    return field == nullptr ? HUGE_VALL
                            : ldexpl(1.0L, 8 * (int)field->pack_length() - (field->is_flag_set(UNSIGNED_FLAG) ? 0 : 1));
  }
  if(item->type() == Item::INT_ITEM) return fabsl((long double)item->val_int());
  if(item->type() != Item::FUNC_ITEM) return HUGE_VALL;
  Item_func *func = down_cast<Item_func *>(item);
  if(func->argument_count() != 2) return HUGE_VALL;
  const long double a = warp_star_unsigned_bound(func->arguments()[0]);
  const long double b = warp_star_unsigned_bound(func->arguments()[1]);
  return func->functype() == Item_func::MUL_FUNC ? a * b : a + b;
}

/* Postfix form of a SUM argument made of integer columns of the fact table,
   integer constants and + - *.  The result is what MySQL computes with
   BIGINT arithmetic. */
static bool warp_star_compile(Item *item, TABLE *fact, std::vector<uint> *cols,
                              std::vector<uint> *null_cols, std::vector<warp_star_op> *ops) {
  if(item->type() == Item::FIELD_ITEM) {
    Field *field = down_cast<Item_field *>(item)->field;
    if(field == nullptr || field->table != fact) {
      return warp_star_no(__LINE__);
    }
    switch(field->real_type()) {
      case MYSQL_TYPE_TINY:
      case MYSQL_TYPE_SHORT:
      case MYSQL_TYPE_INT24:
      case MYSQL_TYPE_LONG:
        break;
      case MYSQL_TYPE_LONGLONG:
        if(field->is_flag_set(UNSIGNED_FLAG)) {
          return warp_star_no(__LINE__);
        }
        break;
      default:
        return warp_star_no(__LINE__);
    }
    const uint index = field->field_index();
    size_t slot = 0;
    while(slot < cols->size() && (*cols)[slot] != index) {
      ++slot;
    }
    if(slot == cols->size()) {
      cols->push_back(index);
    }
    warp_star_op op;
    op.kind = warp_star_op::COLUMN;
    op.slot = (int)slot;
    if(field->is_nullable()) {
      size_t n = 0;
      while(n < null_cols->size() && (*null_cols)[n] != index) {
        ++n;
      }
      if(n == null_cols->size()) {
        null_cols->push_back(index);
      }
      op.null_slot = (int)n;
    }
    ops->push_back(op);
    return true;
  }
  if(item->type() == Item::INT_ITEM) {
    if(item->unsigned_flag && (ulonglong)item->val_int() > (ulonglong)INT64_MAX) {
      return warp_star_no(__LINE__);
    }
    warp_star_op op;
    op.kind = warp_star_op::CONSTANT;
    op.value = item->val_int();
    ops->push_back(op);
    return true;
  }
  if(item->type() == Item::FUNC_ITEM && item->result_type() == INT_RESULT) {
    Item_func *func = down_cast<Item_func *>(item);
    warp_star_op::Kind kind;
    switch(func->functype()) {
      case Item_func::PLUS_FUNC:  kind = warp_star_op::ADD; break;
      case Item_func::MINUS_FUNC: kind = warp_star_op::SUB; break;
      case Item_func::MUL_FUNC:   kind = warp_star_op::MUL; break;
      default: return warp_star_no(__LINE__);
    }
    if(func->argument_count() != 2) {
      return warp_star_no(__LINE__);
    }
    /* BIGINT UNSIGNED: a negative result is an error, and one above the largest
       BIGINT is not */
    if(func->unsigned_flag &&
       (kind == warp_star_op::SUB || warp_star_unsigned_bound(func) > (long double)INT64_MAX)) {
      return warp_star_no(__LINE__);
    }
    if(!warp_star_compile(func->arguments()[0], fact, cols, null_cols, ops) ||
       !warp_star_compile(func->arguments()[1], fact, cols, null_cols, ops)) {
      return warp_star_no(__LINE__);
    }
    warp_star_op op;
    op.kind = kind;
    ops->push_back(op);
    return true;
  }
  return warp_star_no(__LINE__);
}

/* Fits the program in the stacks of the evaluation? */
template <typename Op, typename Kind>
static bool warp_star_depth_fits(const std::vector<Op> &ops, Kind column, Kind constant) {
  int top = 0;
  for(const Op &op : ops) {
    if(op.kind != column && op.kind != constant) --top;
    else if(++top > 16) return false;
  }
  return true;
}

/* An equality of two columns of two tables: a join condition. */
typedef std::pair<Field *, Field *> warp_star_join_pair;

static bool warp_star_add_condition(Item_eq_base *condition,
                                    std::vector<warp_star_join_pair> *pairs) {
  Item *left = condition->get_arg(0)->real_item();
  Item *right = condition->get_arg(1)->real_item();
  if(left->type() != Item::FIELD_ITEM || right->type() != Item::FIELD_ITEM) {
    return warp_star_no(__LINE__);
  }
  Field *lf = down_cast<Item_field *>(left)->field;
  Field *rf = down_cast<Item_field *>(right)->field;
  if(lf == nullptr || rf == nullptr) {
    return warp_star_no(__LINE__);
  }
  pairs->push_back(warp_star_join_pair(lf, rf));
  return true;
}

/* The tables and the join conditions below an aggregation.  Accepted are
   inner joins: a hash join whose conditions are equalities of two columns,
   and a nested loop join whose inner table is read with an index lookup on
   one column (that is how MySQL joins a table that has an index on the join
   column).  The engine reads the dimension tables with their own conditions
   and does not use the index. */
static bool warp_star_collect(AccessPath *path, std::vector<TABLE *> *tables,
                              std::vector<warp_star_join_pair> *pairs) {
  switch(path->type) {
    case AccessPath::TABLE_SCAN: {
      TABLE *table = path->table_scan().table;
      if(table == nullptr || dynamic_cast<ha_warp *>(table->file) == nullptr) {
        return warp_star_no(__LINE__);
      }
      tables->push_back(table);
      return true;
    }
    case AccessPath::REF:
    case AccessPath::EQ_REF: {
      TABLE *table = path->type == AccessPath::REF ? path->ref().table : path->eq_ref().table;
      Index_lookup *ref = path->type == AccessPath::REF ? path->ref().ref : path->eq_ref().ref;
      if(table == nullptr || ref == nullptr || ref->key_parts != 1 ||
         dynamic_cast<ha_warp *>(table->file) == nullptr) {
        return warp_star_no(__LINE__);
      }
      Item *value = ref->items[0]->real_item();
      if(value->type() != Item::FIELD_ITEM) {
        return warp_star_no(__LINE__);
      }
      Field *outer_field = down_cast<Item_field *>(value)->field;
      Field *key_field = table->key_info[ref->key].key_part[0].field;
      if(outer_field == nullptr || key_field == nullptr) {
        return warp_star_no(__LINE__);
      }
      tables->push_back(table);
      pairs->push_back(warp_star_join_pair(outer_field, key_field));
      return true;
    }
    case AccessPath::NESTED_LOOP_JOIN: {
      const auto &join = path->nested_loop_join();
      if(join.join_type != JoinType::INNER) {
        return warp_star_no(__LINE__);
      }
      if(join.join_predicate != nullptr && join.join_predicate->expr != nullptr) {
        const RelationalExpression *expr = join.join_predicate->expr;
        if(!expr->join_conditions.empty()) {
          return warp_star_no(__LINE__);
        }
        for(Item_eq_base *condition : expr->equijoin_conditions) {
          if(!warp_star_add_condition(condition, pairs)) {
            return false;
          }
        }
      }
      return warp_star_collect(join.outer, tables, pairs) &&
             warp_star_collect(join.inner, tables, pairs);
    }
    case AccessPath::HASH_JOIN: {
      const JoinPredicate *predicate = path->hash_join().join_predicate;
      if(predicate == nullptr || predicate->expr == nullptr ||
         predicate->expr->type != RelationalExpression::INNER_JOIN ||
         !predicate->expr->join_conditions.empty() ||
         path->hash_join().rewrite_semi_to_inner) {
        return warp_star_no(__LINE__);
      }
      for(Item_eq_base *condition : predicate->expr->equijoin_conditions) {
        if(!warp_star_add_condition(condition, pairs)) {
          return false;
        }
      }
      return warp_star_collect(path->hash_join().outer, tables, pairs) &&
             warp_star_collect(path->hash_join().inner, tables, pairs);
    }
    default:
      /* a FILTER is a condition that the engine did not take over */
      return warp_star_no(__LINE__);
  }
}

static bool warp_star_int_key(Field *field, bool may_be_null) {
  if(field == nullptr || (field->is_nullable() && !may_be_null)) {
    return warp_star_no(__LINE__);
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
      return warp_star_no(__LINE__);
  }
}

/* Is the query below the aggregation a star join that the engine can
   evaluate?  If so, the plan is made and returned. */
/* The item above a STREAM path reads a column of the temporary table of the
   stream; the item that fills the column is what the engine has to know. */
static Item *warp_star_resolve(THD *thd, Item *item, AccessPath *stream) {
  if(stream == nullptr || item == nullptr) {
    return item;
  }
  Item *real = item->real_item();
  if(real->type() != Item::FIELD_ITEM) {
    return item;
  }
  Field *field = down_cast<Item_field *>(real)->field;
  if(field == nullptr || field->table != stream->stream().table) {
    return item;
  }
  Temp_table_param *param = stream->stream().temp_table_param;
  if(param->items_to_copy != nullptr) {
    for(const Func_ptr &fp : *param->items_to_copy) {
      if(fp.result_field() == field) {
        return fp.func();
      }
    }
  }
  for(const Copy_field &cf : param->copy_fields) {
    if(cf.to_field() == field) {
      return new (thd->mem_root) Item_field(cf.from_field());
    }
  }
  return nullptr;
}

/* The integers that a column can have by its type. */
static void warp_star_type_bounds(const Field *field, int64_t *lo, int64_t *hi) {
  const bool is_unsigned = field->is_flag_set(UNSIGNED_FLAG);
  switch(field->real_type()) {
    case MYSQL_TYPE_TINY:
      *lo = is_unsigned ? 0 : INT8_MIN;
      *hi = is_unsigned ? (int64_t)UINT8_MAX : INT8_MAX;
      break;
    case MYSQL_TYPE_SHORT:
      *lo = is_unsigned ? 0 : INT16_MIN;
      *hi = is_unsigned ? (int64_t)UINT16_MAX : INT16_MAX;
      break;
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
      *lo = is_unsigned ? 0 : INT32_MIN;
      *hi = is_unsigned ? (int64_t)UINT32_MAX : INT32_MAX;
      break;
    default:
      *lo = INT64_MIN;
      *hi = INT64_MAX;
      break;
  }
}

/* The smallest and the largest value that the metadata of the partitions has
   for an integer column, NULL is not a value.  The bounds of the type if a
   partition has no range (it is of an older version). */
template <class Parts>
static void warp_star_range(const Parts &parts, const Field *field, int64_t *lo, int64_t *hi) {
  const std::string name = "c" + std::to_string(field->field_index());
  bool have = false;
  for(const ibis::part *part : parts) {
    if(part == nullptr || part->nRows() == 0) {
      continue;
    }
    const ibis::column *col = part->getColumn(name.c_str());
    if(col == nullptr) {
      continue;   // the directory of the table, which has no rows of its own
    }
    const ibis::column::valueRange *range = col->usableRange();
    int64_t first, last;
    if(range != nullptr && range->empty) {
      continue;   // NULL in every row
    }
    if(range != nullptr && range->kind == ibis::column::valueRange::SIGNED) {
      first = range->imin;
      last = range->imax;
    } else if(range != nullptr && range->kind == ibis::column::valueRange::UNSIGNED &&
              range->umax <= (uint64_t)INT64_MAX) {
      first = (int64_t)range->umin;
      last = (int64_t)range->umax;
    } else {
      warp_star_type_bounds(field, lo, hi);
      return;
    }
    *lo = have ? std::min(*lo, first) : first;
    *hi = have ? std::max(*hi, last) : last;
    have = true;
  }
  if(!have) {
    *lo = *hi = 0;
  }
}

/* The number of different values that a GROUP BY column of the fact table can
   have, for the plan; 0 if it is 2^64.  The ranges are kept until the files of
   the table change. */
static uint64_t warp_star_values_of(ha_warp *handler, const Field *field) {
  int64_t lo, hi;
  warp_star_type_bounds(field, &lo, &hi);
  if(field->real_type() == MYSQL_TYPE_TINY) {
    return (uint64_t)hi - (uint64_t)lo + 1;
  }
  struct ranges {
    std::string signature;
    std::unordered_map<uint, std::pair<int64_t, int64_t>> fields;
  };
  static std::mutex known_mutex;
  static std::unordered_map<std::string, ranges> known;
  const std::string dir = handler->get_warp_share()->data_dir_name;
  try {
    const std::string signature = warp_table_signature(dir);
    bool found = false;
    if(!signature.empty()) {
      std::lock_guard<std::mutex> guard(known_mutex);
      auto table = known.find(dir);
      if(table != known.end() && table->second.signature == signature) {
        auto range = table->second.fields.find(field->field_index());
        if(range != table->second.fields.end()) {
          lo = range->second.first;
          hi = range->second.second;
          found = true;
        }
      }
    }
    if(!found) {
      warp_table_read_lock lock(handler->get_warp_share()->data_dir_name);
      ibis::partList parts;
      ibis::util::gatherParts(parts, dir.c_str(), true);
      warp_star_range(parts, field, &lo, &hi);
      for(auto &part : parts) {
        delete part;
        part = nullptr;
      }
      if(!signature.empty()) {
        std::lock_guard<std::mutex> guard(known_mutex);
        if(known.size() >= 10000) known.clear();
        auto &table = known[dir];
        if(table.signature != signature) {
          table.signature = signature;
          table.fields.clear();
        }
        table.fields[field->field_index()] = std::make_pair(lo, hi);
      }
    }
  } catch(...) {
    warp_star_type_bounds(field, &lo, &hi);
  }
  return (uint64_t)hi - (uint64_t)lo + 1;
}

/* The constant that WHERE compares the column with (a = 7), if there is one. */
static Item *warp_star_constant_of(const JOIN *join, const Field *field) {
  if(join->cond_equal == nullptr) {
    return nullptr;
  }
  List_iterator_fast<Item_multi_eq> it(join->cond_equal->current_level);
  for(Item_multi_eq *equal = it++; equal != nullptr; equal = it++) {
    if(equal->const_arg() == nullptr) {
      continue;
    }
    for(const Item_field &item : equal->get_fields()) {
      if(item.field == field) {
        return equal->const_arg();
      }
    }
  }
  return nullptr;
}

/* The fields that the query reads outside of the aggregate functions: the
   select list, HAVING and ORDER BY. */
static std::vector<Field *> warp_star_fields_read(const JOIN *join) {
  std::map<Field *, int> total, inside;
  std::vector<Item_sum *> sums;
  std::vector<Field *> seen;   // in the order of the query
  auto count = [&](Item *root, std::map<Field *, int> *counts, bool collect_sums) {
    if(root == nullptr) {
      return;
    }
    WalkItem(root, enum_walk::PREFIX, [&](Item *item) {
      if(collect_sums && item->type() == Item::SUM_FUNC_ITEM) {
        sums.push_back(down_cast<Item_sum *>(item));
      }
      if(item->type() == Item::FIELD_ITEM) {
        Field *field = down_cast<Item_field *>(item)->field;
        if(field != nullptr && ++(*counts)[field] == 1 && collect_sums) {
          seen.push_back(field);
        }
      }
      return false;
    });
  };
  for(Item *item : join->query_block->fields) count(item, &total, true);
  count(join->query_block->having_cond(), &total, true);
  for(ORDER *o = join->query_block->order_list.first; o != nullptr; o = o->next) {
    count(*o->item, &total, true);
  }
  if(join->fields != nullptr) {
    for(Item *item : *join->fields) count(item, &total, true);
  }
  count(join->having_cond, &total, true);
  count(join->having_for_explain, &total, true);
  for(Item_sum *sum : sums) count(sum, &inside, false);
  std::vector<Field *> fields;
  for(Field *field : seen) {
    if(total[field] > inside[field]) {
      fields.push_back(field);
    }
  }
  return fields;
}

/* The columns of the fact table that the engine groups by can have this many
   combinations of values.  With more the query is left to the parallel
   aggregation and to the parallel hash join. */
static const uint64_t WARP_STAR_MAX_FACT_GROUPS = 1ULL << 20;

/* The GROUP BY columns of an aggregation of sorted rows.  MySQL empties the
   list of the join when the sort for it is made and the result is sorted
   again (GROUP BY a ORDER BY COUNT(DISTINCT b)); the aggregation still has
   the values that it compares.  The list of the query has all columns then,
   the constant ones too, which no plan is made for. */
static ORDER *warp_star_group_list(const JOIN *join) {
  if(join->group_list.order != nullptr || join->group_fields.is_empty()) {
    return join->group_list.order;
  }
  return join->query_block->group_list.first;
}

/* agg_path is the aggregation, child_slot points to the join below it; stream
   is the STREAM path between them if there is one, sorted tells that a SORT is
   above the stream (the groups arrive sorted from it). */
static std::shared_ptr<warp_star_agg> warp_star_make_plan(THD *thd, AccessPath *agg_path,
                                                          AccessPath **child_slot,
                                                          JOIN *join, AccessPath *stream,
                                                          bool sorted) {
  std::shared_ptr<warp_star_agg> none;

  std::vector<TABLE *> tables;
  std::vector<warp_star_join_pair> conditions;
  if(!warp_star_collect(*child_slot, &tables, &conditions)) {
    return (warp_star_no(__LINE__), none);
  }
  if(tables.size() < 2) {
    return (warp_star_no(__LINE__), none);
  }

  /* the fact table is the largest one */
  TABLE *fact = nullptr;
  for(TABLE *table : tables) {
    auto info = get_pushdown_info(thd, warp_pd_key(table->pos_in_table_list, table->alias).c_str());
    if(info != nullptr && info->is_fact_table) {
      if(fact != nullptr) {
        return (warp_star_no(__LINE__), none);
      }
      fact = table;
    }
  }
  if(fact == nullptr) {
    return (warp_star_no(__LINE__), none);
  }

  /* reads that lock rows are done by the normal scan */
  for(TABLE *table : tables) {
    ha_warp *ha = dynamic_cast<ha_warp *>(table->file);
    if(ha->locks_rows_on_read()) {
      return (warp_star_no(__LINE__), none);
    }
  }
  {
    warp_trx *trx = warp_get_trx(dynamic_cast<ha_warp *>(fact->file)->ht, thd);
    if(trx != nullptr && (trx->isolation_level == ISO_SERIALIZABLE || trx->lock_in_share_mode)) {
      return (warp_star_no(__LINE__), none);
    }
  }

  auto plan = std::make_shared<warp_star_agg>();
  plan->thd = thd;
  plan->fact_table = fact;
  plan->fact_handler = dynamic_cast<ha_warp *>(fact->file);

  /* every other table is joined to the fact table by one column */
  for(TABLE *table : tables) {
    if(table == fact) {
      continue;
    }
    warp_star_dim dim;
    dim.table = table;
    dim.handler = dynamic_cast<ha_warp *>(table->file);
    bool found = false;
    for(const warp_star_join_pair &condition : conditions) {
      Field *lf = condition.first;
      Field *rf = condition.second;
      Field *fact_field = nullptr, *dim_field = nullptr;
      if(lf->table == fact && rf->table == table) {
        fact_field = lf;
        dim_field = rf;
      } else if(rf->table == fact && lf->table == table) {
        fact_field = rf;
        dim_field = lf;
      } else {
        continue;
      }
      if(found) {
        return (warp_star_no(__LINE__), none);  // two conditions between the same tables
      }
      if(!warp_star_int_key(fact_field, false) || !warp_star_int_key(dim_field, true)) {
        return (warp_star_no(__LINE__), none);
      }
      dim.fact_key = fact_field->field_index();
      dim.dim_key = dim_field->field_index();
      found = true;
    }
    if(!found) {
      return (warp_star_no(__LINE__), none);  // not joined to the fact table (a snowflake or a cross join)
    }
    plan->dims.push_back(std::move(dim));
  }
  /* every condition joins the fact table to a dimension */
  for(const warp_star_join_pair &condition : conditions) {
    Field *lf = condition.first;
    Field *rf = condition.second;
    if(lf->table != fact && rf->table != fact) {
      return (warp_star_no(__LINE__), none);
    }
  }

  /* GROUP BY: columns of the dimension tables, integers of the fact table */
  ORDER *group = nullptr;
  if(agg_path->type == AccessPath::TEMPTABLE_AGGREGATE) {
    group = agg_path->temptable_aggregate().table->group;
    if(group == nullptr) {
      return (warp_star_no(__LINE__), none);
    }
  } else {
    if(agg_path->aggregate().olap != UNSPECIFIED_OLAP_TYPE) {
      return (warp_star_no(__LINE__), none);
    }
    group = warp_star_group_list(join);
    if(group != nullptr && !sorted) {
      return (warp_star_no(__LINE__), none);
    }
  }
  /* a column of a dimension table that is grouped by, or counted distinct */
  auto add_dim_column = [&](Field *field) -> bool {
    for(auto &dim : plan->dims) {
      if(dim.table == field->table) {
        switch(field->type()) {
          case MYSQL_TYPE_BLOB:
          case MYSQL_TYPE_TINY_BLOB:
          case MYSQL_TYPE_MEDIUM_BLOB:
          case MYSQL_TYPE_LONG_BLOB:
          case MYSQL_TYPE_JSON:
          case MYSQL_TYPE_GEOMETRY:
            return warp_star_no(__LINE__);
          default:
            break;
        }
        if(std::find(dim.group_fields.begin(), dim.group_fields.end(), field->field_index()) ==
           dim.group_fields.end()) {
          dim.group_fields.push_back(field->field_index());
        }
        return true;
      }
    }
    return warp_star_no(__LINE__);
  };
  auto add_dim_field = [&](Item *item) -> bool {
    item = warp_star_resolve(thd, item, stream);
    if(item == nullptr) {
      return warp_star_no(__LINE__);
    }
    item = item->real_item();
    if(item->type() != Item::FIELD_ITEM) {
      return warp_star_no(__LINE__);
    }
    Field *field = down_cast<Item_field *>(item)->field;
    if(field == nullptr || field->table == fact) {
      return warp_star_no(__LINE__);
    }
    return add_dim_column(field);
  };
  /* a column of the fact table that is grouped by */
  auto add_fact_column = [&](Field *field) -> bool {
    const uint index = field->field_index();
    if(std::find(plan->dcols.begin(), plan->dcols.end(), index) == plan->dcols.end()) {
      if(!warp_star_int_key(field, true)) {
        return warp_star_no(__LINE__);
      }
      plan->dcols.push_back(index);
    }
    return true;
  };
  for(; group != nullptr; group = group->next) {
    Item *item = warp_star_resolve(thd, *group->item, stream);
    if(item == nullptr || item->real_item()->type() != Item::FIELD_ITEM) {
      return (warp_star_no(__LINE__), none);
    }
    Field *field = down_cast<Item_field *>(item->real_item())->field;
    if(field == nullptr || !(field->table == fact ? add_fact_column(field) : add_dim_column(field))) {
      return (warp_star_no(__LINE__), none);
    }
  }
  /* The other columns that MySQL reads from the rows of the engine.  They are
     not in the GROUP BY because the condition makes them constant (MySQL
     removes b from the GROUP BY for WHERE b = 7 GROUP BY a, b), because the
     GROUP BY determines them (the join column of a dimension, the columns of a
     table whose key is grouped by), or because ONLY_FULL_GROUP_BY is off. */
  for(Field *field : warp_star_fields_read(join)) {
    if(field->table != fact) {
      for(const auto &dim : plan->dims) {
        if(dim.table == field->table) {
          if(!add_dim_column(field)) {
            return (warp_star_no(__LINE__), none);
          }
          break;
        }
      }
      continue;
    }
    if(std::find(plan->dcols.begin(), plan->dcols.end(), field->field_index()) != plan->dcols.end()) {
      continue;
    }
    if(!warp_star_int_key(field, true)) {
      return (warp_star_no(__LINE__), none);
    }
    Item *constant = warp_star_constant_of(join, field);
    if(constant != nullptr) {
      plan->const_cols.push_back(std::make_pair((uint)field->field_index(), constant));
    } else if(!add_fact_column(field)) {
      return (warp_star_no(__LINE__), none);
    }
  }
  if(plan->dcols.size() > WARP_STAR_MAX_DCOLS) {
    return (warp_star_no(__LINE__), none);
  }
  {
    uint64_t combinations = 1;
    for(uint index : plan->dcols) {
      const uint64_t values = warp_star_values_of(plan->fact_handler, fact->field[index]);
      if(values == 0 || values > WARP_STAR_MAX_FACT_GROUPS / combinations) {
        return (warp_star_no(__LINE__), none);
      }
      combinations *= values;
    }
  }

  /* the aggregate functions: SUM of integer expressions over the fact table */
  if(join->sum_funcs == nullptr || *join->sum_funcs == nullptr) {
    return (warp_star_no(__LINE__), none);
  }
  for(Item_sum **it = join->sum_funcs; *it != nullptr; ++it) {
    Item_sum *sum = *it;
    if(sum->sum_func() == Item_sum::COUNT_DISTINCT_FUNC) {
      /* The group is split by the columns that are counted: the engine
         returns a row for every distinct combination, with the sums of its
         rows, and MySQL counts the distinct values and adds the sums.  The
         columns of the dimensions are group columns, the columns of the
         fact table are set in the record of the fact table. */
      for(uint i = 0; i < sum->argument_count(); ++i) {
        Item *arg = warp_star_resolve(thd, sum->get_arg(i), stream);
        if(arg == nullptr) {
          return (warp_star_no(__LINE__), none);
        }
        if(arg->real_item()->type() == Item::FIELD_ITEM &&
           down_cast<Item_field *>(arg->real_item())->field != nullptr &&
           down_cast<Item_field *>(arg->real_item())->field->table != fact) {
          if(!add_dim_field(arg)) {
            return (warp_star_no(__LINE__), none);
          }
          continue;
        }
        std::vector<warp_star_op> ops;
        if(!warp_star_compile(arg, fact, &plan->fact_cols, &plan->null_cols, &ops)) {
          return (warp_star_no(__LINE__), none);
        }
        for(const auto &op : ops) {
          if(op.kind != warp_star_op::COLUMN) {
            continue;
          }
          const uint index = plan->fact_cols[op.slot];
          if(std::find(plan->dcols.begin(), plan->dcols.end(), index) == plan->dcols.end()) {
            plan->dcols.push_back(index);
          }
        }
      }
      if(plan->dcols.size() > WARP_STAR_MAX_DCOLS) {
        return (warp_star_no(__LINE__), none);
      }
      continue;
    }
    warp_star_sum entry;
    int extreme = 0;
    switch(sum->sum_func()) {
      case Item_sum::SUM_FUNC:
        entry.kind = warp_star_sum::SUM;
        break;
      case Item_sum::AVG_FUNC:
        entry.kind = warp_star_sum::AVG;
        break;
      case Item_sum::COUNT_FUNC:
        entry.kind = warp_star_sum::COUNT;
        break;
      case Item_sum::MIN_FUNC:
        entry.kind = warp_star_sum::MIN;
        extreme = 1;
        break;
      case Item_sum::MAX_FUNC:
        entry.kind = warp_star_sum::MAX;
        extreme = 2;
        break;
      default:
        return (warp_star_no(__LINE__), none);
    }
    const Item_result expected = entry.kind == warp_star_sum::COUNT || extreme != 0
                                     ? INT_RESULT : DECIMAL_RESULT;
    if(sum->has_with_distinct() || sum->argument_count() != 1 || sum->result_type() != expected) {
      return (warp_star_no(__LINE__), none);
    }
    plan->extreme.push_back(extreme);
    entry.item = sum;
    Item *sum_arg = warp_star_resolve(thd, sum->get_arg(0), stream);
    if(sum_arg == nullptr ||
       !warp_star_compile(sum_arg, fact, &plan->fact_cols, &plan->null_cols, &entry.ops) ||
       !warp_star_depth_fits(entry.ops, warp_star_op::COLUMN, warp_star_op::CONSTANT)) {
      return (warp_star_no(__LINE__), none);
    }
    for(const auto &op : entry.ops) {
      if(op.kind == warp_star_op::COLUMN && op.null_slot >= 0 &&
         std::find(entry.null_slots.begin(), entry.null_slots.end(), op.null_slot) == entry.null_slots.end()) {
        entry.null_slots.push_back(op.null_slot);
      }
    }
    String text;
    sum_arg->print(thd, &text, QT_ORDINARY);
    entry.text.assign(text.ptr(), text.length());
    plan->sums.push_back(std::move(entry));
  }

  /* The sums are read from the holders when the row arrives.  A SORT between
     the engine and the aggregation delays the read, the sums would be the ones
     of the last row. */
  if(sorted && !plan->sums.empty()) {
    return (warp_star_no(__LINE__), none);
  }

  /* An average is not the sum of the averages of the rows of the engine, and
     MySQL keeps the sum of a group with the scale of the argument, which an
     average does not have: the engine takes an average over only if its
     result is one row and MySQL does not keep the sums in a temporary table. */
  for(const auto &sum : plan->sums) {
    if(sum.kind != warp_star_sum::AVG) {
      continue;
    }
    bool grouped = !plan->dcols.empty() || agg_path->type != AccessPath::AGGREGATE;
    for(const auto &dim : plan->dims) {
      grouped = grouped || !dim.group_fields.empty();
    }
    if(grouped) {
      return (warp_star_no(__LINE__), none);
    }
  }

  /* the join columns of the fact table are read first */
  std::vector<uint> measure_cols;
  measure_cols.swap(plan->fact_cols);
  for(auto &dim : plan->dims) {
    size_t slot = 0;
    while(slot < plan->fact_cols.size() && plan->fact_cols[slot] != dim.fact_key) {
      ++slot;
    }
    if(slot == plan->fact_cols.size()) {
      plan->fact_cols.push_back(dim.fact_key);
    }
    plan->key_slot.push_back((int)slot);
  }
  /* the measure columns were numbered before the keys were added, map them */
  for(auto &sum : plan->sums) {
    for(auto &op : sum.ops) {
      if(op.kind != warp_star_op::COLUMN) {
        continue;
      }
      const uint index = measure_cols[op.slot];
      size_t slot = 0;
      while(slot < plan->fact_cols.size() && plan->fact_cols[slot] != index) {
        ++slot;
      }
      if(slot == plan->fact_cols.size()) {
        plan->fact_cols.push_back(index);
      }
      op.slot = (int)slot;
    }
  }
  /* the columns that split the groups */
  for(uint index : plan->dcols) {
    size_t slot = 0;
    while(slot < plan->fact_cols.size() && plan->fact_cols[slot] != index) {
      ++slot;
    }
    if(slot == plan->fact_cols.size()) {
      plan->fact_cols.push_back(index);
    }
    plan->dcol_slot.push_back((int)slot);
    int null_slot = -1;
    if(fact->field[index]->is_nullable()) {
      size_t n = 0;
      while(n < plan->null_cols.size() && plan->null_cols[n] != index) {
        ++n;
      }
      if(n == plan->null_cols.size()) {
        plan->null_cols.push_back(index);
      }
      null_slot = (int)n;
    }
    plan->dcol_null_slot.push_back(null_slot);
  }
  return plan;
}


/* ---------------------------------------------------------------------- */
/* execution                                                              */
/* ---------------------------------------------------------------------- */

static bool warp_star_trx_visible(const warp_star_snapshot &snap, uint64_t row_trx) {
  if(snap.trx_id == row_trx) {
    return true;
  }
  /* only the rows of committed transactions are visible to others */
  if(row_trx == 0 || !warp_state->is_trx_committed(row_trx)) {
    return false;
  }
  return row_trx < snap.limit && !snap.excludes(row_trx);
}

static bool warp_star_row_visible(const warp_star_snapshot &snap, uint64_t rowid) {
  /* the bitmap first, see ha_warp::is_row_visible_to_read */
  const bool deleted = warp_state->delete_bitmap->is_set(rowid);
  const uint64_t history = warp_state->get_history_lock(rowid);
  /* deleted or updated by this transaction */
  if(history != 0 && history == snap.trx_id) {
    return false;
  }
  /* deleted or updated by a transaction that the snapshot does not see */
  if(history != 0 && (history >= snap.limit || snap.excludes(history))) {
    return true;
  }
  return !deleted;
}

/* the dimension rows that pass the conditions of the dimension -> lookup */
static bool warp_star_build_dim(warp_star_dim &dim, std::string *error) {
  TABLE *table = dim.table;
  ha_warp *handler = dim.handler;
  struct entry {
    int64_t key;
    uint32_t code;
  };
  std::vector<entry> keys;
  std::unordered_map<std::string, uint32_t> codes;
  uchar *record = table->record[0];

  /* The scan of a small dimension is not limited to the keys that the fact
     table has: to find them the partitions of the fact table are opened, which
     takes longer than to read the rows of the dimension. */
  handler->semi_skip = handler->small_table(WARP_STAR_MIN_SEMI_ROWS);
  int rc = handler->ha_rnd_init(true);
  handler->semi_skip = false;
  if(rc != 0) {
    *error = "could not scan the dimension table";
    return false;
  }
  while((rc = handler->ha_rnd_next(record)) == 0) {
    Field *key_field = table->field[dim.dim_key];
    if(key_field->is_null()) {
      continue;  // NULL does not join
    }
    uint32_t code = 0;
    if(!dim.group_fields.empty()) {
      std::string signature;
      for(uint f : dim.group_fields) {
        Field *field = table->field[f];
        if(field->is_null()) {
          signature.push_back('\1');
          continue;
        }
        signature.push_back('\0');
        StringBuffer<128> buffer;
        field->val_str(&buffer, &buffer);
        const uint32_t length = (uint32_t)buffer.length();
        signature.append((const char *)&length, sizeof(length));
        signature.append(buffer.ptr(), buffer.length());
      }
      auto found = codes.find(signature);
      if(found == codes.end()) {
        code = (uint32_t)dim.images.size();
        dim.images.emplace_back((const char *)record, table->s->reclength);
        codes.emplace(std::move(signature), code);
      } else {
        code = found->second;
      }
    }
    keys.push_back({key_field->val_int(), code});
  }
  handler->ha_rnd_end();
  if(rc != HA_ERR_END_OF_FILE) {
    *error = "could not read the dimension table";
    return false;
  }
  dim.ncodes = dim.group_fields.empty() ? 1 : (uint32_t)dim.images.size();
  if(dim.ncodes == 0) {
    dim.ncodes = 1;
  }

  /* the keys in order, for the ranges of the partitions (warp_star_may_join):
     of many keys only the smallest and the largest */
  dim.range_keys.clear();
  dim.no_keys = keys.empty();
  if(!keys.empty()) {
    if(keys.size() <= WARP_STAR_MAX_RANGE_KEYS) {
      dim.range_keys.reserve(keys.size());
      for(const entry &e : keys) {
        dim.range_keys.push_back(e.key);
      }
      std::sort(dim.range_keys.begin(), dim.range_keys.end());
      dim.min_key = dim.range_keys.front();
      dim.max_key = dim.range_keys.back();
    } else {
      dim.min_key = dim.max_key = keys[0].key;
      for(const entry &e : keys) {
        dim.min_key = std::min(dim.min_key, e.key);
        dim.max_key = std::max(dim.max_key, e.key);
      }
    }
  }

  /* the lookup: a table indexed by key if the keys are close together */
  auto add = [&dim](uint32_t &slot, uint32_t code) {
    if(slot == 0) {
      slot = code + 1;
    } else if(slot & warp_star_dim::MULTI) {
      dim.multi[slot & ~warp_star_dim::MULTI].push_back(code);
    } else {
      dim.multi.push_back({slot - 1, code});
      slot = warp_star_dim::MULTI | (uint32_t)(dim.multi.size() - 1);
      dim.has_multi = true;
    }
  };
  if(!keys.empty()) {
    int64_t lo = keys[0].key, hi = keys[0].key;
    for(const entry &e : keys) {
      lo = std::min(lo, e.key);
      hi = std::max(hi, e.key);
    }
    const uint64_t range = (uint64_t)hi - (uint64_t)lo + 1;
    /* A table indexed by the key is the fastest lookup, also when few of
       the keys have a row (a dimension with a selective condition): up to
       2^24 entries (64 MB) whatever the number of keys, and more if the
       table is at least 1/16 full. */
    if(range != 0 && range <= (1ULL << 27) &&
       range <= std::max<uint64_t>(keys.size() * 16, 1ULL << 24)) {
      dim.dense.assign(range, 0);
      dim.dense_min = lo;
      dim.dense_range = range;
      for(const entry &e : keys) {
        add(dim.dense[(uint64_t)e.key - (uint64_t)lo], e.code);
      }
      /* the bits: for a table of more than 256 KB of which less than half
         of the entries have a row */
      if(range > (1ULL << 16) && keys.size() < range / 2) {
        dim.dense_bits.assign((range + 63) / 64, 0);
        for(const entry &e : keys) {
          const uint64_t k = (uint64_t)e.key - (uint64_t)lo;
          dim.dense_bits[k >> 6] |= 1ULL << (k & 63);
        }
      }
    } else {
      dim.hash_init(keys.size());
      for(const entry &e : keys) {
        add(dim.hash_slot(e.key), e.code);
      }
    }
  }
  return true;
}

/* Can a row of the partition join every dimension?  Only if the range that
   the metadata of the partition has for the join column (see warp_skip.h)
   has a key of the dimension in it.  A partition of an older version has no
   range: *known is false if none of the join columns has one. */
static bool warp_star_may_join(const warp_star_agg &plan, const ibis::part *part, bool *known) {
  *known = false;
  for(const auto &dim : plan.dims) {
    const ibis::column *col = part->getColumn(("c" + std::to_string(dim.fact_key)).c_str());
    int64_t lo, hi;
    if(col == nullptr || col->usableRange() == nullptr) {
      continue;
    }
    *known = true;
    if(dim.no_keys || !warp_column_key_range(col, &lo, &hi) || dim.max_key < lo || dim.min_key > hi) {
      return false;
    }
    if(!dim.range_keys.empty()) {
      auto first = std::lower_bound(dim.range_keys.begin(), dim.range_keys.end(), lo);
      if(first == dim.range_keys.end() || *first > hi) {
        return false;
      }
    }
  }
  return true;
}

/* The rows of the partition that the transaction may not see: empty if it
   may see all of them, else a marker per row. */
static bool warp_star_invisible(ibis::part *part, const warp_star_snapshot &snap,
                                std::vector<uint8_t> *invisible) {
  invisible->clear();
  const size_t nrows = part->nRows();
  const std::string dir = part->currentDataDir();
  ibis::array_t<uint64_t> trx_array, rowid_array;
  const ibis::column *tcol = part->getColumn("t");
  const ibis::column *rcol = part->getColumn("r");
  if(tcol == nullptr) {
    return false;
  }

  std::shared_ptr<const warp_part_facts> facts;
  warp_file_id trx_file, rowid_file;
  const bool have_files =
      rcol != nullptr && trx_file.read(dir + "/t") && rowid_file.read(dir + "/r");
  if(have_files) {
    facts = warp_known_part_facts(dir, nrows, trx_file, rowid_file);
    if(facts == nullptr) {
      /* the two columns are read once, for the queries that follow */
      if(tcol->getValuesArray(&trx_array) != 0 || trx_array.size() != nrows ||
         rcol->getValuesArray(&rowid_array) != 0 || rowid_array.size() != nrows) {
        return false;
      }
      facts = warp_remember_part_facts(dir, nrows, trx_file, rowid_file, trx_array.begin(),
                                       rowid_array.begin());
    }

    bool all_visible = !facts->many_trx;
    for(size_t k = 0; all_visible && k < facts->trx_ids.size(); ++k) {
      all_visible = warp_star_trx_visible(snap, facts->trx_ids[k]);
    }
    if(all_visible && snap.check_rowids) {
      all_visible = !warp_state->has_history_locks() &&
                    !warp_state->delete_bitmap->any_set_in_range(facts->min_rowid,
                                                                 facts->max_rowid);
    }
    if(all_visible) {
      return true;
    }
  }

  /* row by row */
  if(trx_array.size() != nrows &&
     (tcol->getValuesArray(&trx_array) != 0 || trx_array.size() != nrows)) {
    return false;
  }
  const uint64_t *trx_ids = trx_array.begin();
  const uint64_t *row_ids = nullptr;
  if(snap.check_rowids) {
    if(rowid_array.size() != nrows &&
       (rcol == nullptr || rcol->getValuesArray(&rowid_array) != 0 ||
        rowid_array.size() != nrows)) {
      return false;
    }
    row_ids = rowid_array.begin();
  }
  uint64_t previous = 0;
  bool have_previous = false, visible = false;
  for(size_t i = 0; i < nrows; ++i) {
    if(!have_previous || trx_ids[i] != previous) {
      previous = trx_ids[i];
      have_previous = true;
      visible = warp_star_trx_visible(snap, previous);
    }
    bool ok = visible;
    if(ok && row_ids != nullptr) {
      ok = warp_star_row_visible(snap, row_ids[i]);
    }
    if(!ok) {
      if(invisible->empty()) {
        invisible->assign(nrows, 0);
      }
      (*invisible)[i] = 1;
    }
  }
  return true;
}

static inline bool warp_star_eval(const warp_star_sum &sum,
                                  const std::vector<warp_star_col> &cols, size_t row,
                                  int64_t *result) {
  int64_t stack[16];
  int top = 0;
  for(const warp_star_op &op : sum.ops) {
    switch(op.kind) {
      case warp_star_op::COLUMN:
        stack[top++] = cols[op.slot].get(row);
        break;
      case warp_star_op::CONSTANT:
        stack[top++] = op.value;
        break;
      default: {
        const int64_t b = stack[--top];
        const int64_t a = stack[--top];
        int64_t r;
        bool overflow;
        if(op.kind == warp_star_op::ADD) {
          overflow = __builtin_add_overflow(a, b, &r);
        } else if(op.kind == warp_star_op::SUB) {
          overflow = __builtin_sub_overflow(a, b, &r);
        } else {
          overflow = __builtin_mul_overflow(a, b, &r);
        }
        if(overflow) {
          return false;
        }
        stack[top++] = r;
      }
    }
  }
  *result = stack[0];
  return true;
}

/* ---------------------------------------------------------------------- */
/* Blocks of rows.  The rows of a partition that pass the conditions are   */
/* processed WARP_STAR_BLOCK at a time: a block is a list of row numbers.  */
/* Every step is a loop over the block that does one thing with one type  */
/* of column (the join keys of a dimension are looked up and the rows     */
/* without a match leave the list, an operation of a SUM argument is      */
/* computed for all the rows, the values are added to the groups), which  */
/* is what the compiler and the processor are good at.                    */
/* ---------------------------------------------------------------------- */
static const size_t WARP_STAR_BLOCK = 2048;

/* calls f with the values of the column in their type */
template <class F>
static inline auto warp_star_typed(const warp_star_col &col, F &&f) {
  switch(col.type) {
    case ibis::BYTE:   return f(col.i8.begin());
    case ibis::UBYTE:  return f(col.u8.begin());
    case ibis::SHORT:  return f(col.i16.begin());
    case ibis::USHORT: return f(col.u16.begin());
    case ibis::INT:    return f(col.i32.begin());
    case ibis::UINT:   return f(col.u32.begin());
    default:           return f(col.i64.begin());
  }
}

/* the values that a column of this type can have */
static void warp_star_col_bounds(const warp_star_col &col, warp_i128 *lo, warp_i128 *hi) {
  switch(col.type) {
    case ibis::BYTE:   *lo = INT8_MIN;  *hi = INT8_MAX;   break;
    case ibis::UBYTE:  *lo = 0;         *hi = UINT8_MAX;  break;
    case ibis::SHORT:  *lo = INT16_MIN; *hi = INT16_MAX;  break;
    case ibis::USHORT: *lo = 0;         *hi = UINT16_MAX; break;
    case ibis::INT:    *lo = INT32_MIN; *hi = INT32_MAX;  break;
    case ibis::UINT:   *lo = 0;         *hi = UINT32_MAX; break;
    default:           *lo = INT64_MIN; *hi = INT64_MAX;  break;
  }
}

/* Can the argument of the SUM overflow a BIGINT?  The answer comes from the
   types of the columns: INT * INT can not, so the operations need no
   check.  *magnitude is the largest absolute value of the result (only if
   the answer is no), *depth the number of values on the stack. */
static bool warp_star_sum_fits(const warp_star_sum &sum, const std::vector<warp_star_col> &cols,
                               warp_i128 *magnitude, size_t *depth) {
  warp_i128 lo[16], hi[16];
  int top = 0;
  bool fits = true;
  *depth = 1;
  for(const warp_star_op &op : sum.ops) {
    if(op.kind == warp_star_op::COLUMN) {
      warp_star_col_bounds(cols[op.slot], &lo[top], &hi[top]);
      ++top;
    } else if(op.kind == warp_star_op::CONSTANT) {
      lo[top] = hi[top] = op.value;
      ++top;
    } else {
      const warp_i128 blo = lo[top - 1], bhi = hi[top - 1];
      --top;
      const warp_i128 alo = lo[top - 1], ahi = hi[top - 1];
      warp_i128 rlo, rhi;
      if(!fits) {
        rlo = INT64_MIN;
        rhi = INT64_MAX;
      } else if(op.kind == warp_star_op::ADD) {
        rlo = alo + blo;
        rhi = ahi + bhi;
      } else if(op.kind == warp_star_op::SUB) {
        rlo = alo - bhi;
        rhi = ahi - blo;
      } else {
        const warp_i128 c[4] = {alo * blo, alo * bhi, ahi * blo, ahi * bhi};
        rlo = std::min(std::min(c[0], c[1]), std::min(c[2], c[3]));
        rhi = std::max(std::max(c[0], c[1]), std::max(c[2], c[3]));
      }
      if(rlo < INT64_MIN || rhi > INT64_MAX) {
        fits = false;
        rlo = INT64_MIN;
        rhi = INT64_MAX;
      }
      lo[top - 1] = rlo;
      hi[top - 1] = rhi;
    }
    *depth = std::max(*depth, (size_t)top);
  }
  *magnitude = top > 0 ? std::max(-lo[0], hi[0]) : 0;
  return fits;
}

/* The argument of the SUM for the n rows of sel, into out.  scratch has
   room for the other values of the stack.  checked: the operations are
   checked for overflow, false is returned if one of the rows whose argument
   is not NULL (valid, nullptr: all) overflows. */
static bool warp_star_eval_block(const warp_star_sum &sum, const std::vector<warp_star_col> &cols,
                                 const uint32_t *sel, size_t n, bool checked,
                                 const uint8_t *valid, int64_t *out, int64_t *scratch) {
  int64_t *level[16];
  level[0] = out;
  for(int k = 1; k < 16; ++k) {
    level[k] = scratch + (size_t)(k - 1) * WARP_STAR_BLOCK;
  }
  int top = 0;
  for(const warp_star_op &op : sum.ops) {
    if(op.kind == warp_star_op::COLUMN) {
      int64_t *dst = level[top++];
      warp_star_typed(cols[op.slot], [&](const auto *data) {
        for(size_t i = 0; i < n; ++i) {
          dst[i] = (int64_t)data[sel[i]];
        }
        return 0;
      });
    } else if(op.kind == warp_star_op::CONSTANT) {
      int64_t *dst = level[top++];
      const int64_t value = op.value;
      for(size_t i = 0; i < n; ++i) {
        dst[i] = value;
      }
    } else {
      const int64_t *b = level[--top];
      int64_t *a = level[top - 1];
      if(!checked) {
        /* the unsigned operations have the same bits and are defined */
        if(op.kind == warp_star_op::ADD) {
          for(size_t i = 0; i < n; ++i) a[i] = (int64_t)((uint64_t)a[i] + (uint64_t)b[i]);
        } else if(op.kind == warp_star_op::SUB) {
          for(size_t i = 0; i < n; ++i) a[i] = (int64_t)((uint64_t)a[i] - (uint64_t)b[i]);
        } else {
          for(size_t i = 0; i < n; ++i) a[i] = (int64_t)((uint64_t)a[i] * (uint64_t)b[i]);
        }
      } else {
        bool overflow = false;
        for(size_t i = 0; i < n; ++i) {
          int64_t r = 0;
          bool o;
          if(op.kind == warp_star_op::ADD) {
            o = __builtin_add_overflow(a[i], b[i], &r);
          } else if(op.kind == warp_star_op::SUB) {
            o = __builtin_sub_overflow(a[i], b[i], &r);
          } else {
            o = __builtin_mul_overflow(a[i], b[i], &r);
          }
          overflow = overflow || (o && (valid == nullptr || valid[i] != 0));
          a[i] = r;
        }
        if(overflow) {
          return false;
        }
      }
    }
  }
  return true;
}

/* The rows of the block that have a row in the dimension stay in sel (n of
   them come in, the number that stay is returned); the code of the
   dimension row is added to their group number in gid.  rows is nullptr if
   the block is the n rows that follow first_row.  first: no dimension was
   looked up yet, the group numbers start at 0.  Not for dimensions that
   have several rows for a key. */
static size_t warp_star_probe(const warp_star_dim &dim, const warp_star_col &col,
                              const uint32_t *rows, uint32_t first_row, size_t n, bool first,
                              uint32_t *sel, uint64_t *gid) {
  return warp_star_typed(col, [&](const auto *data) -> size_t {
    const uint64_t stride = dim.stride;
    size_t out = 0;
    if(dim.dense_range != 0) {
      const uint32_t *dense = dim.dense.data();
      const uint64_t min = (uint64_t)dim.dense_min, range = dim.dense_range;
      if(!dim.dense_bits.empty()) {
        /* few keys have a row: the bit is tested, the table is read for
           the rows that stay */
        const uint64_t *bits = dim.dense_bits.data();
        for(size_t i = 0; i < n; ++i) {
          const uint32_t row = rows != nullptr ? rows[i] : first_row + (uint32_t)i;
          const uint64_t k = (uint64_t)(int64_t)data[row] - min;
          if(k < range && ((bits[k >> 6] >> (k & 63)) & 1) != 0) {
            const uint64_t g = first ? 0 : gid[i];
            sel[out] = row;
            gid[out] = g + (uint64_t)(dense[k] - 1) * stride;
            ++out;
          }
        }
      } else {
        /* without a branch: the row is written and stays if it has a match */
        for(size_t i = 0; i < n; ++i) {
          const uint32_t row = rows != nullptr ? rows[i] : first_row + (uint32_t)i;
          const uint64_t k = (uint64_t)(int64_t)data[row] - min;
          const uint32_t slot = k < range ? dense[k] : 0;
          const uint64_t g = first ? 0 : gid[i];
          sel[out] = row;
          gid[out] = g + (uint64_t)(slot - 1) * stride;
          out += slot != 0;
        }
      }
    } else if(dim.hash_mask != 0) {
      for(size_t i = 0; i < n; ++i) {
        const uint32_t row = rows != nullptr ? rows[i] : first_row + (uint32_t)i;
        const uint32_t slot = dim.hash_find((int64_t)data[row]);
        const uint64_t g = first ? 0 : gid[i];
        sel[out] = row;
        gid[out] = g + (uint64_t)(slot - 1) * stride;
        out += slot != 0;
      }
    }
    return out;
  });
}

/* what the blocks of a partition need */
struct warp_star_blocks {
  warp_star_agg &plan;
  const std::vector<warp_star_col> &cols;
  const std::vector<warp_star_col> &nulls;
  const std::vector<uint8_t> &invisible;
  warp_star_acc *acc;
  size_t ndims, nsums;
  std::vector<size_t> order;        // the dimensions, the most selective first
  std::vector<uint8_t> checked;     // per sum: the operations can overflow
  std::vector<uint8_t> small;       // per sum: a block of values can be added as BIGINT
  std::vector<uint32_t> sel;
  std::vector<uint64_t> gid;
  std::vector<int64_t> values;      // per sum, WARP_STAR_BLOCK each
  std::vector<uint8_t> valid;       // per sum: the argument is not NULL
  std::vector<int64_t> scratch;

  warp_star_blocks(warp_star_agg &plan_arg, const std::vector<warp_star_col> &cols_arg,
                   const std::vector<warp_star_col> &nulls_arg,
                   const std::vector<uint8_t> &invisible_arg, warp_star_acc *acc_arg)
      : plan(plan_arg), cols(cols_arg), nulls(nulls_arg), invisible(invisible_arg),
        acc(acc_arg), ndims(plan_arg.dims.size()), nsums(plan_arg.sums.size()) {
    if(acc->dim_in.size() != ndims) {
      acc->dim_in.assign(ndims, 0);
      acc->dim_out.assign(ndims, 0);
    }
    for(size_t d = 0; d < ndims; ++d) {
      order.push_back(d);
    }
    /* by the part of the rows that had a match in the partitions before */
    std::stable_sort(order.begin(), order.end(), [this](size_t a, size_t b) {
      const double ra = acc->dim_in[a] == 0 ? 1.0 : (double)acc->dim_out[a] / acc->dim_in[a];
      const double rb = acc->dim_in[b] == 0 ? 1.0 : (double)acc->dim_out[b] / acc->dim_in[b];
      return ra < rb;
    });
    size_t depth = 1;
    checked.assign(nsums, 0);
    small.assign(nsums, 0);
    for(size_t m = 0; m < nsums; ++m) {
      warp_i128 magnitude = 0;
      size_t d = 1;
      checked[m] = !warp_star_sum_fits(plan.sums[m], cols, &magnitude, &d);
      small[m] = !checked[m] && magnitude <= INT64_MAX / (int64_t)WARP_STAR_BLOCK;
      depth = std::max(depth, d);
    }
    sel.resize(WARP_STAR_BLOCK);
    gid.resize(WARP_STAR_BLOCK);
    values.resize(nsums * WARP_STAR_BLOCK);
    valid.resize(nsums * WARP_STAR_BLOCK);
    scratch.resize(depth * WARP_STAR_BLOCK);
  }

  /* A block: the n rows of rows, or the n rows that follow first_row if
     rows is nullptr.  False: a SUM overflowed (it is in the accumulator). */
  bool block(const uint32_t *rows, uint32_t first_row, size_t n) {
    uint32_t *s = sel.data();
    uint64_t *g = gid.data();
    if(!invisible.empty()) {
      size_t out = 0;
      for(size_t i = 0; i < n; ++i) {
        const uint32_t row = rows != nullptr ? rows[i] : first_row + (uint32_t)i;
        s[out] = row;
        out += invisible[row] == 0;
      }
      n = out;
      rows = s;
    }
    if(ndims == 0) {
      for(size_t i = 0; i < n; ++i) {
        s[i] = rows != nullptr ? rows[i] : first_row + (uint32_t)i;
        g[i] = 0;
      }
    }
    for(size_t k = 0; k < ndims && n > 0; ++k) {
      const size_t d = order[k];
      acc->dim_in[d] += n;
      n = warp_star_probe(plan.dims[d], cols[plan.key_slot[d]], rows, first_row, n, k == 0, s, g);
      acc->dim_out[d] += n;
      rows = s;
    }
    if(n == 0) {
      return true;
    }

    /* the columns of the fact table that split the groups */
    for(size_t k = 0; k < plan.dcols.size(); ++k) {
      const uint64_t min = (uint64_t)plan.dcol_min[k], codes = plan.dcol_codes[k];
      const uint64_t stride = plan.dcol_stride[k];
      const bool ok = warp_star_typed(cols[plan.dcol_slot[k]], [&](const auto *data) {
        bool inside = true;
        if(plan.dcol_null_slot[k] < 0) {
          for(size_t i = 0; i < n; ++i) {
            const uint64_t code = (uint64_t)(int64_t)data[s[i]] - min;
            inside &= code < codes;
            g[i] += code * stride;
          }
          return inside;
        }
        return warp_star_typed(nulls[plan.dcol_null_slot[k]], [&](const auto *null) {
          for(size_t i = 0; i < n; ++i) {
            const uint64_t code = null[s[i]] != 0 ? codes - 1 : (uint64_t)(int64_t)data[s[i]] - min;
            inside &= code < codes;
            g[i] += code * stride;
          }
          return inside;
        });
      });
      if(!ok) {
        throw std::runtime_error("a value is not in the range of the metadata");
      }
    }

    /* the arguments of the sums */
    for(size_t m = 0; m < nsums; ++m) {
      const warp_star_sum &sum = plan.sums[m];
      uint8_t *ok = nullptr;
      if(!sum.null_slots.empty()) {
        ok = &valid[m * WARP_STAR_BLOCK];
        bool is_first = true;
        for(int ns : sum.null_slots) {
          warp_star_typed(nulls[ns], [&](const auto *data) {
            if(is_first) {
              for(size_t i = 0; i < n; ++i) ok[i] = data[s[i]] == 0;
            } else {
              for(size_t i = 0; i < n; ++i) ok[i] &= data[s[i]] == 0;
            }
            return 0;
          });
          is_first = false;
        }
      }
      if(sum.kind != warp_star_sum::COUNT &&
         !warp_star_eval_block(sum, cols, s, n, checked[m] != 0, ok,
                               &values[m * WARP_STAR_BLOCK], scratch.data())) {
        acc->overflow = true;
        acc->overflow_sum = m;
        return false;
      }
    }

    /* into the groups */
    if(!acc->flat) {
      for(size_t i = 0; i < n; ++i) {
        warp_i128 *b = acc->group(g[i]);
        b[2 * nsums] += 1;
        for(size_t m = 0; m < nsums; ++m) {
          if(!plan.sums[m].null_slots.empty() && valid[m * WARP_STAR_BLOCK + i] == 0) {
            continue;
          }
          add_value(b, m, values[m * WARP_STAR_BLOCK + i]);
        }
      }
      return true;
    }
    const size_t width = acc->width();
    warp_i128 *base = acc->block.data();
    if(acc->groups == 1) {
      base[2 * nsums] += n;
    } else {
      for(size_t i = 0; i < n; ++i) {
        g[i] *= width;
        base[g[i] + 2 * nsums] += 1;
      }
    }
    for(size_t m = 0; m < nsums; ++m) {
      const uint8_t *ok = plan.sums[m].null_slots.empty() ? nullptr : &valid[m * WARP_STAR_BLOCK];
      const int64_t *v = &values[m * WARP_STAR_BLOCK];
      const bool adds = plan.extreme[m] == 0;
      if(acc->groups == 1 && adds) {
        /* one group: the values of the block are added up */
        uint64_t count = 0;
        if(plan.sums[m].kind == warp_star_sum::COUNT) {
          if(ok == nullptr) {
            count = n;
          } else {
            for(size_t i = 0; i < n; ++i) count += ok[i];
          }
          base[nsums + m] += count;
          continue;
        }
        if(small[m]) {
          int64_t total = 0;
          if(ok == nullptr) {
            for(size_t i = 0; i < n; ++i) total += v[i];
            count = n;
          } else {
            for(size_t i = 0; i < n; ++i) {
              total += ok[i] ? v[i] : 0;
              count += ok[i];
            }
          }
          base[m] += total;
        } else {
          warp_i128 total = 0;
          for(size_t i = 0; i < n; ++i) {
            if(ok == nullptr || ok[i]) {
              total += v[i];
              ++count;
            }
          }
          base[m] += total;
        }
        base[nsums + m] += count;
        continue;
      }
      const size_t scale = acc->groups == 1 ? 0 : 1;
      for(size_t i = 0; i < n; ++i) {
        if(ok != nullptr && ok[i] == 0) {
          continue;
        }
        add_value(base + g[i] * scale, m, v[i]);
      }
    }
    return true;
  }

  /* the value of one row for sum m of the block b of its group */
  inline void add_value(warp_i128 *b, size_t m, int64_t value) {
    if(plan.sums[m].kind == warp_star_sum::COUNT) {
      b[nsums + m] += 1;
      return;
    }
    if(plan.extreme[m] == 0) {
      b[m] += value;
    } else if(b[nsums + m] == 0 || (plan.extreme[m] == 1 ? value < b[m] : value > b[m])) {
      b[m] = value;
    }
    b[nsums + m] += 1;
  }

  /* all the rows of hits */
  bool run(const ibis::bitvector *hits) {
    std::vector<uint32_t> pending(WARP_STAR_BLOCK);
    size_t npending = 0;
    for(ibis::bitvector::indexSet ix = hits->firstIndexSet(); ix.nIndices() > 0; ++ix) {
      const ibis::bitvector::word_t *indices = ix.indices();
      if(ix.isRange() && indices[1] - indices[0] >= 64) {
        if(npending > 0) {
          if(!block(pending.data(), 0, npending)) return false;
          npending = 0;
        }
        for(uint32_t row = indices[0]; row < indices[1];) {
          const size_t n = std::min<size_t>(WARP_STAR_BLOCK, indices[1] - row);
          if(!block(nullptr, row, n)) return false;
          row += (uint32_t)n;
        }
        continue;
      }
      const size_t count = ix.isRange() ? indices[1] - indices[0] : ix.nIndices();
      for(size_t j = 0; j < count; ++j) {
        pending[npending++] = ix.isRange() ? indices[0] + (uint32_t)j : indices[j];
        if(npending == WARP_STAR_BLOCK) {
          if(!block(pending.data(), 0, npending)) return false;
          npending = 0;
        }
      }
    }
    return npending == 0 || block(pending.data(), 0, npending);
  }
};

/* one partition of the fact table */
static bool warp_star_partition(warp_star_agg &plan, ibis::part *part,
                                const warp_star_snapshot &snap, warp_star_acc *acc,
                                std::string *error) {
  const size_t nrows = part->nRows();
  const char *dir = part->currentDataDir();

  /* the indexes of the columns of the condition are brought up to date */
  {
    std::vector<uint> stale;
    for(uint f : plan.where_fields) {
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

  /* the rows that pass the conditions of the fact table */
  ibis::bitvector everything;
  std::unique_ptr<ibis::query> query;
  const ibis::bitvector *hits = nullptr;
  if(plan.fact_where.empty() || plan.fact_where == "1=1") {
    everything.set(1, nrows);
    hits = &everything;
  } else {
    query.reset(new ibis::query((const char *)0, part, (const char *)0));
    if(query->addConditions(plan.fact_where.c_str()) < 0 || query->evaluate() < 0) {
      *error = std::string("could not evaluate the condition on ") + dir;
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
    return false;
  }

  std::vector<warp_star_col> cols(plan.fact_cols.size());
  for(size_t k = 0; k < plan.fact_cols.size(); ++k) {
    const std::string name = "c" + std::to_string(plan.fact_cols[k]);
    if(!cols[k].load(part->getColumn(name.c_str()), nrows)) {
      *error = std::string("could not read column ") + name + " of " + dir;
      return false;
    }
  }

  std::vector<warp_star_col> nulls(plan.null_cols.size());
  for(size_t k = 0; k < plan.null_cols.size(); ++k) {
    const std::string name = "n" + std::to_string(plan.null_cols[k]);
    if(!nulls[k].load(part->getColumn(name.c_str()), nrows)) {
      *error = std::string("could not read column ") + name + " of " + dir;
      return false;
    }
  }

  const size_t ndims = plan.dims.size();
  const size_t nsums = plan.sums.size();
  bool has_multi = false;
  for(const auto &dim : plan.dims) {
    has_multi = has_multi || dim.has_multi;
  }
  std::vector<int64_t> values(nsums);

  /* adds the row to the groups; a key with several dimension rows makes
     several groups */
  std::vector<std::vector<uint32_t>> choices(ndims);
  const size_t ndcols = plan.dcols.size();
  auto add_row = [&](size_t row, uint64_t gid) -> bool {
    warp_i128 *block;
    if(ndcols == 0) {
      block = acc->row(gid);
    } else if(plan.numbered) {
      for(size_t k = 0; k < ndcols; ++k) {
        const bool null = plan.dcol_null_slot[k] >= 0 && nulls[plan.dcol_null_slot[k]].get(row) != 0;
        const uint64_t code = null ? plan.dcol_codes[k] - 1
                                   : (uint64_t)cols[plan.dcol_slot[k]].get(row) - (uint64_t)plan.dcol_min[k];
        if(code >= plan.dcol_codes[k]) {
          throw std::runtime_error("a value is not in the range of the metadata");
        }
        gid += code * plan.dcol_stride[k];
      }
      block = acc->row(gid);
    } else {
      warp_star_dkey key;
      key.gid = gid;
      for(size_t k = 0; k < ndcols; ++k) {
        if(plan.dcol_null_slot[k] >= 0 && nulls[plan.dcol_null_slot[k]].get(row) != 0) {
          key.nulls |= 1U << k;
        } else {
          key.value[k] = cols[plan.dcol_slot[k]].get(row);
        }
      }
      block = acc->row(key);
    }
    for(size_t m = 0; m < nsums; ++m) {
      /* a NULL makes the argument NULL, SUM does not add it */
      bool is_null = false;
      for(int ns : plan.sums[m].null_slots) {
        if(nulls[ns].get(row) != 0) {
          is_null = true;
          break;
        }
      }
      if(is_null) {
        continue;
      }
      if(plan.sums[m].kind == warp_star_sum::COUNT) {
        block[nsums + m] += 1;
        continue;
      }
      int64_t value;
      if(!warp_star_eval(plan.sums[m], cols, row, &value)) {
        acc->overflow = true;
        acc->overflow_sum = m;
        return false;
      }
      if(plan.extreme[m] == 0) {
        block[m] += value;
      } else if(block[nsums + m] == 0 ||
                (plan.extreme[m] == 1 ? value < block[m] : value > block[m])) {
        block[m] = value;
      }
      block[nsums + m] += 1;
    }
    return true;
  };
  uint64_t combinations = 0;
  auto process = [&](size_t row) -> bool {
    if(!invisible.empty() && invisible[row]) {
      return true;
    }
    uint64_t gid = 0;
    if(!has_multi) {
      for(size_t d = 0; d < ndims; ++d) {
        const uint32_t slot = plan.dims[d].lookup(cols[plan.key_slot[d]].get(row));
        if(slot == 0) {
          return true;
        }
        gid += (uint64_t)(slot - 1) * plan.dims[d].stride;
      }
      return add_row(row, gid);
    }
    /* generic: every combination of the matching dimension rows */
    for(size_t d = 0; d < ndims; ++d) {
      const uint32_t slot = plan.dims[d].lookup(cols[plan.key_slot[d]].get(row));
      if(slot == 0) {
        return true;
      }
      choices[d].clear();
      if(slot & warp_star_dim::MULTI) {
        choices[d] = plan.dims[d].multi[slot & ~warp_star_dim::MULTI];
      } else {
        choices[d].push_back(slot - 1);
      }
    }
    std::vector<size_t> at(ndims, 0);
    for(;;) {
      if((++combinations & 0xFFFFF) == 0 && thd_killed(plan.thd)) {
        return false;
      }
      uint64_t g = 0;
      for(size_t d = 0; d < ndims; ++d) {
        g += (uint64_t)choices[d][at[d]] * plan.dims[d].stride;
      }
      if(!add_row(row, g)) {
        return false;
      }
      size_t d = 0;
      while(d < ndims && ++at[d] == choices[d].size()) {
        at[d++] = 0;
      }
      if(d == ndims) {
        break;
      }
    }
    return true;
  };

  /* a block of rows at a time, unless a key of a dimension has several rows
     or the groups are split by columns whose values are not in the group
     number: row by row */
  if(!has_multi && (ndcols == 0 || plan.numbered) && plan.blocks) {
    warp_star_blocks blocks(plan, cols, nulls, invisible, acc);
    blocks.run(hits);
    return true;  // an overflow is in acc
  }

  for(ibis::bitvector::indexSet ix = hits->firstIndexSet(); ix.nIndices() > 0; ++ix) {
    const ibis::bitvector::word_t *indices = ix.indices();
    if(ix.isRange()) {
      for(ibis::bitvector::word_t row = indices[0]; row < indices[1]; ++row) {
        if(!process(row)) {
          return true;  // the overflow is in acc
        }
      }
    } else {
      for(ibis::bitvector::word_t j = 0; j < ix.nIndices(); ++j) {
        if(!process(indices[j])) {
          return true;
        }
      }
    }
  }
  return true;
}

void warp_star_agg::make_row(uint64_t gid, const warp_i128 *block, warp_star_result_row *row) const {
  const size_t nsums = sums.size();
  row->codes.resize(dims.size());
  for(size_t d = 0; d < dims.size(); ++d) {
    row->codes[d] = (uint32_t)((gid / dims[d].stride) % dims[d].ncodes);
  }
  if(numbered) {
    row->dkey = warp_star_dkey();
    for(size_t k = 0; k < dcols.size(); ++k) {
      const uint64_t code = (gid / dcol_stride[k]) % dcol_codes[k];
      if(dcol_null_slot[k] >= 0 && code == dcol_codes[k] - 1) {
        row->dkey.nulls |= 1U << k;
      } else {
        row->dkey.value[k] = (int64_t)((uint64_t)dcol_min[k] + code);
      }
    }
  }
  row->sums.assign(block, block + nsums);
  row->counts.assign(block + nsums, block + 2 * nsums);
  row->rows = block[2 * nsums];
  row->is_null.resize(nsums);
  for(size_t m = 0; m < nsums; ++m) {
    row->is_null[m] = block[nsums + m] == 0 && sums[m].kind != warp_star_sum::COUNT;
  }
}

const warp_star_result_row *warp_star_agg::next_row() {
  if(!many) {
    return pos < rows.size() ? &rows[pos++] : nullptr;
  }
  for(; many_shard < warp_star_shared::SHARDS; ++many_shard, many_index = 0) {
    warp_star_table &table = many->table[many_shard];
    if(many_index < table.size()) {
      make_row(table.gids[many_index], table.at(many_index), &many_row);
      ++many_index;
      return &many_row;
    }
    table = warp_star_table();   // these groups are read
  }
  return nullptr;
}

/* Gives the values of the columns that split the groups a part of the group
   number, if the ranges of the columns in the partitions that are read allow
   it.  *groups is the number of groups. */
static void warp_star_number_dcols(warp_star_agg &plan, const std::vector<ibis::part *> &parts,
                                   uint64_t *groups) {
  plan.numbered = false;
  plan.dcol_min.clear();
  plan.dcol_codes.clear();
  plan.dcol_stride.clear();
  uint64_t total = *groups;
  for(size_t k = 0; k < plan.dcols.size(); ++k) {
    int64_t lo, hi;
    warp_star_range(parts, plan.fact_table->field[plan.dcols[k]], &lo, &hi);
    const uint64_t distance = (uint64_t)hi - (uint64_t)lo;
    if(distance >= (1ULL << 62)) {
      return;
    }
    const uint64_t codes = distance + 1 + (plan.dcol_null_slot[k] >= 0 ? 1 : 0);
    if(total > (1ULL << 62) / codes) {
      return;
    }
    plan.dcol_min.push_back(lo);
    plan.dcol_codes.push_back(codes);
    plan.dcol_stride.push_back(total);
    total *= codes;
  }
  plan.numbered = !plan.dcols.empty();
  *groups = total;
}

/* Computes the groups.  Returns false and sets *error if it can not. */
static bool warp_star_execute(warp_star_agg &plan, std::string *error) {
  THD *thd = plan.thd;
  plan.set_current(nullptr);
  plan.rows.clear();
  plan.pos = 0;

  /* what the transaction may see */
  warp_star_snapshot snap;
  warp_trx *trx = warp_get_trx(plan.fact_handler->ht, thd);
  if(trx == nullptr) {
    *error = "no transaction";
    return false;
  }
  snap.trx_id = trx->trx_id;
  snap.limit = trx->snapshot_limit;
  snap.uncommitted = trx->snapshot_uncommitted;
  snap.check_rowids = warp_state->has_history_locks() || warp_state->delete_bitmap->may_have_bits();
  plan.blocks = THDVAR(thd, star_aggregation_blocks);

  /* no row is written while the columns are read */
  warp_table_read_lock fact_lock(plan.fact_handler->get_warp_share()->data_dir_name);

  uint64_t groups = 1;
  for(auto &dim : plan.dims) {
    if(!warp_star_build_dim(dim, error)) {
      return false;
    }
    dim.stride = groups;
    if(groups > UINT64_MAX / dim.ncodes) {
      *error = "too many groups";
      return false;
    }
    groups *= dim.ncodes;
  }

  ibis::partList parts;
  ibis::util::gatherParts(parts, plan.fact_handler->get_warp_share()->data_dir_name, true);
  warp_skip_partitions(thd, parts, plan.fact_where);
  /* the partitions that have no key of a dimension are not read either.  The
     ones that warp_skip_partitions looked at are counted there. */
  const bool skip = THDVAR(thd, skip_indexes);
  const bool counted = !plan.fact_where.empty() && plan.fact_where != "1=1";
  std::vector<ibis::part *> work;
  for(ibis::part *part : parts) {
    if(part != nullptr && part->nRows() > 0 &&
       std::string(part->currentDataDir()) !=
           std::string(plan.fact_handler->get_warp_share()->data_dir_name)) {
      if(skip) {
        bool known = false;
        const bool may_join = warp_star_may_join(plan, part, &known);
        if(known && !counted) {
          warp_partitions_checked.fetch_add(1, std::memory_order_relaxed);
        }
        if(!may_join) {
          warp_partitions_skipped.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
      }
      work.push_back(part);
    }
  }

  warp_star_number_dcols(plan, work, &groups);

  /* the workers: as many as the degree of parallelism allows, and as many
     as the cache can hold (every worker has the columns of a partition) */
  size_t workers = THDVAR(thd, max_degree_of_parallelism);
  if(workers < 1) {
    workers = 1;
  }
  if(!work.empty()) {
    const uint64_t per_worker =
        std::max<uint64_t>(work[0]->nRows(), 1) * 8 * (plan.fact_cols.size() + 3);
    workers = std::min<uint64_t>(
        workers, std::max<uint64_t>(1, (ibis::fileManager::currentCacheSize() / 2) / per_worker));
  }
  workers = std::min(workers, std::max<size_t>(work.size(), 1));

  std::vector<warp_star_acc> accs(workers);
  for(auto &acc : accs) {
    acc.init(plan.sums.size(), groups, !plan.dcols.empty() && !plan.numbered, plan.extreme);
  }
  plan.many.reset();
  plan.many_shard = plan.many_index = 0;
  if(!accs[0].flat && !accs[0].distinct) {
    plan.many.reset(new warp_star_shared);
  }
  std::atomic<size_t> next(0);
  std::atomic<bool> failed(false);
  std::mutex error_mutex;
  std::string first_error;

  const bool exceed_cache = ibis::fileManager::mayExceedLimit();
  auto worker = [&](size_t id) {
    ibis::fileManager::exceedLimitScope exceed_scope(exceed_cache);
    try {
      for(;;) {
        const size_t k = next.fetch_add(1);
        if(k >= work.size() || failed.load()) {
          break;
        }
        /* a statement that is killed stops at the next partition */
        if(thd_killed(thd)) {
          failed = true;
          break;
        }
        std::string message;
        if(!warp_star_partition(plan, work[k], snap, &accs[id], &message)) {
          std::lock_guard<std::mutex> guard(error_mutex);
          if(first_error.empty()) {
            first_error = message;
          }
          failed = true;
          break;
        }
        if(accs[id].overflow) {
          failed = true;
          break;
        }
        /* a few groups that every partition has are kept by the worker */
        if(plan.many && accs[id].hash.size() > 65536) {
          accs[id].share(plan.many.get(), thd);
        }
        warp_release_partition(work[k]->currentDataDir());
      }
      if(plan.many && !failed.load()) {
        accs[id].share(plan.many.get(), thd);
        accs[id].hash = warp_star_table();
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

  for(size_t id = 0; id < workers; ++id) {
    if(accs[id].overflow) {
      char message[256];
      snprintf(message, sizeof(message), "BIGINT value is out of range in '%s'",
               plan.sums[accs[id].overflow_sum].text.c_str());
      *error = message;
      return false;
    }
  }
  if(!first_error.empty()) {
    *error = first_error;
    return false;
  }
  if(plan.many) {
    return true;   // the rows are made when they are read
  }
  for(size_t id = 1; id < workers; ++id) {
    if(!accs[0].merge(accs[id], thd)) {
      *error = "interrupted";
      return false;
    }
    accs[id] = warp_star_acc();   // the groups of a worker can need much memory
  }

  /* one row per group that has rows */
  const size_t nsums = plan.sums.size();
  auto emit = [&](uint64_t gid, const warp_i128 *block) {
    warp_star_result_row row;
    plan.make_row(gid, block, &row);
    plan.rows.push_back(std::move(row));
  };
  size_t emitted = 0;
  const auto stop = [&]() { return (++emitted & 0xFFFF) == 0 && thd_killed(thd); };
  bool killed = false;
  if(accs[0].distinct) {
    for(auto &entry : accs[0].dhash) {
      if((killed = stop())) break;
      emit(entry.first.gid, entry.second.data());
      plan.rows.back().dkey = entry.first;
    }
  } else if(accs[0].flat) {
    for(uint64_t g = 0; g < groups; ++g) {
      if((killed = stop())) break;
      const warp_i128 *block = &accs[0].block[g * accs[0].width()];
      if(block[2 * nsums] != 0) {
        emit(g, block);
      }
    }
  }
  if(killed) {
    *error = "interrupted";
    return false;
  }
  return true;
}

static void warp_star_to_decimal(my_decimal *decimal_out, warp_i128 value) {
  my_decimal &decimal = *decimal_out;
  if(value >= INT64_MIN && value <= INT64_MAX) {
    int2my_decimal(E_DEC_FATAL_ERROR, (longlong)value, false, &decimal);
  } else {
    char text[64];
    char *end = text + sizeof(text);
    char *at = end;
    const bool negative = value < 0;
    unsigned __int128 magnitude = negative ? -(unsigned __int128)value : (unsigned __int128)value;
    *--at = 0;
    do {
      *--at = '0' + (char)(magnitude % 10);
      magnitude /= 10;
    } while(magnitude != 0);
    if(negative) {
      *--at = '-';
    }
    /* the end of the text goes in, the end of the number comes out */
    const char *parsed_end = at + strlen(at);
    str2my_decimal(E_DEC_FATAL_ERROR, at, &decimal, &parsed_end);
  }
}

static void warp_star_set_decimal(Item_decimal *holder, warp_i128 value) {
  my_decimal decimal;
  warp_star_to_decimal(&decimal, value);
  holder->set_decimal_value(&decimal);
}

/* ---------------------------------------------------------------------- */
/* the handler                                                            */
/* ---------------------------------------------------------------------- */

void ha_warp::print_error(int error, myf errflag) {
  THD *thd = current_thd;
  if(thd != nullptr && thd->is_error()) {
    return;
  }
  handler::print_error(error, errflag);
}

bool ha_warp::star_agg_run() {
  warp_star_agg &plan = *star_agg;
  std::string error;
  try {
    if(!warp_star_execute(plan, &error)) {
      if(thd_killed(plan.thd)) {
        plan.thd->send_kill_message();
        return true;
      }
      sql_print_error("WARP: aggregation of %s failed: %s", share->data_dir_name, error.c_str());
      if(error.compare(0, 6, "BIGINT") == 0) {
        my_error(ER_DATA_OUT_OF_RANGE, MYF(0), "BIGINT", error.c_str());
      } else {
        my_error(ER_UNKNOWN_ERROR, MYF(0));
      }
      return true;
    }
  } catch(const std::exception &e) {
    sql_print_error("WARP: aggregation of %s failed: %s", share->data_dir_name, e.what());
    my_error(ER_UNKNOWN_ERROR, MYF(0));
    return true;
  }
  plan.computed = true;
  plan.pos = 0;
  return false;
}

int ha_warp::star_agg_next(uchar *) {
  warp_star_agg &plan = *star_agg;
  if(thd_killed(plan.thd)) {
    return HA_ERR_QUERY_INTERRUPTED;
  }
  const warp_star_result_row *next = plan.next_row();
  if(next == nullptr) {
    plan.set_current(nullptr);
    return HA_ERR_END_OF_FILE;
  }
  const warp_star_result_row &row = *next;
  for(size_t d = 0; d < plan.dims.size(); ++d) {
    warp_star_dim &dim = plan.dims[d];
    if(!dim.group_fields.empty()) {
      memcpy(dim.table->record[0], dim.images[row.codes[d]].data(), dim.table->s->reclength);
    }
  }
  /* the columns that split the groups are read from the record of the fact table */
  if(!plan.dcols.empty() || !plan.const_cols.empty()) {
    TABLE *fact = plan.fact_table;
    my_bitmap_map *old_write = tmp_use_all_columns(fact, fact->write_set);
    for(size_t k = 0; k < plan.dcols.size(); ++k) {
      Field *field = fact->field[plan.dcols[k]];
      if(row.dkey.nulls & (1U << k)) {
        field->set_null();
      } else {
        field->set_notnull();
        field->store((longlong)row.dkey.value[k], field->is_flag_set(UNSIGNED_FLAG));
      }
    }
    for(const auto &column : plan.const_cols) {
      Field *field = fact->field[column.first];
      field->set_notnull();
      column.second->save_in_field(field, true);
    }
    tmp_restore_column_map(fact->write_set, old_write);
  }
  for(size_t m = 0; m < plan.sums.size(); ++m) {
    warp_star_sum &sum = plan.sums[m];
    switch(sum.kind) {
      case warp_star_sum::SUM:
        warp_star_set_decimal(sum.holder, row.is_null[m] ? 0 : row.sums[m]);
        sum.holder->null_value = row.is_null[m] != 0;
        break;
      case warp_star_sum::AVG: {
        if(row.is_null[m]) {
          warp_star_set_decimal(sum.holder, 0);
        } else {
          /* the division of Item_sum_avg::val_decimal */
          my_decimal total, count, average;
          warp_star_to_decimal(&total, row.sums[m]);
          warp_star_to_decimal(&count, row.counts[m]);
          my_decimal_div(E_DEC_FATAL_ERROR, &average, &total, &count,
                         plan.thd->variables.div_precincrement);
          sum.holder->set_decimal_value(&average);
        }
        sum.holder->null_value = row.is_null[m] != 0;
        break;
      }
      case warp_star_sum::MIN:
      case warp_star_sum::MAX:
        sum.int_holder->value = row.is_null[m] ? 0 : (longlong)row.sums[m];
        sum.int_holder->null_value = row.is_null[m] != 0;
        break;
      case warp_star_sum::COUNT:
        break;  // warp_star_count adds the count of the row
    }
  }
  plan.set_current(&row);
  return 0;
}

/* Called from push_to_engine: changes the plan if the engine can aggregate. */
static void warp_try_star_aggregation(THD *thd, AccessPath *root, JOIN *join) {
  if(getenv("WARP_STAR_TRACE") != nullptr) {
    sql_print_warning("WARP: star aggregation check, enabled=%d command=%d",
                          (int)THDVAR(thd, star_aggregation), (int)thd->lex->sql_command);
  }
  if(!THDVAR(thd, star_aggregation) ||
     (thd->lex->sql_command != SQLCOM_SELECT && thd->lex->sql_command != SQLCOM_CREATE_TABLE &&
      thd->lex->sql_command != SQLCOM_INSERT_SELECT)) {
    return;
  }
  if(join->query_block->outer_query_block() != nullptr ||
     join->query_expression()->is_set_operation() ||
     join->query_block->has_windows()) {
    warp_star_no(__LINE__);
    return;
  }
  AccessPath *agg = nullptr;
  int aggregations = 0;
  bool other_blocks = false;
  int streams = 0;
  WalkAccessPaths(root, join, WalkAccessPathPolicy::ENTIRE_QUERY_BLOCK,
                  [&](AccessPath *path, const JOIN *) {
                    if(path->type == AccessPath::AGGREGATE ||
                       path->type == AccessPath::TEMPTABLE_AGGREGATE) {
                      agg = path;
                      ++aggregations;
                    } else if(path->type == AccessPath::STREAM) {
                      ++streams;
                    } else if(path->type == AccessPath::MATERIALIZE ||
                              path->type == AccessPath::WINDOW) {
                      other_blocks = true;
                    }
                    return false;
                  });
  if(aggregations != 1 || other_blocks) {
    warp_star_no(__LINE__);
    return;
  }
  AccessPath **slot = agg->type == AccessPath::AGGREGATE
                          ? &agg->aggregate().child
                          : &agg->temptable_aggregate().subquery_path;
  /* COUNT(DISTINCT) is aggregated over sorted rows that a STREAM path copies
     into a temporary table: the engine takes the place of the join below */
  AccessPath *stream = nullptr;
  bool sorted = false;
  int chain_streams = 0;
  while((*slot)->type == AccessPath::SORT || (*slot)->type == AccessPath::STREAM) {
    if((*slot)->type == AccessPath::SORT) {
      sorted = true;
      slot = &(*slot)->sort().child;
    } else {
      stream = *slot;
      ++chain_streams;
      slot = &(*slot)->stream().child;
    }
  }
  if(chain_streams != streams || chain_streams > 1) {
    warp_star_no(__LINE__);
    return;
  }
  std::shared_ptr<warp_star_agg> plan = warp_star_make_plan(thd, agg, slot, join, stream, sorted);
  if(!plan) {
    return;
  }

  /* the server computes a virtual column of the fact table again after a row
     is read, from columns that are not in the row of a group */
  for(uint f : plan->dcols) {
    if(plan->fact_table->field[f]->is_virtual_gcol()) {
      warp_star_no(__LINE__);
      return;
    }
  }
  for(const auto &column : plan->const_cols) {
    if(plan->fact_table->field[column.first]->is_virtual_gcol()) {
      warp_star_no(__LINE__);
      return;
    }
  }

  /* the fields the engine reads and sets must be in the read set */
  for(auto &dim : plan->dims) {
    bitmap_set_bit(dim.table->read_set, dim.dim_key);
    for(uint f : dim.group_fields) {
      bitmap_set_bit(dim.table->read_set, f);
    }
  }
  for(uint f : plan->dcols) {
    bitmap_set_bit(plan->fact_table->read_set, f);
  }
  for(const auto &column : plan->const_cols) {
    bitmap_set_bit(plan->fact_table->read_set, column.first);
  }
  plan->fact_where = plan->fact_handler->push_where_clause;
  /* the columns in the condition, "c<N>" */
  for(size_t i = 0; i + 1 < plan->fact_where.size(); ++i) {
    if(plan->fact_where[i] == 'c' && (i == 0 || !isalnum((unsigned char)plan->fact_where[i - 1]) ) &&
       isdigit((unsigned char)plan->fact_where[i + 1])) {
      uint n = 0;
      size_t j = i + 1;
      while(j < plan->fact_where.size() && isdigit((unsigned char)plan->fact_where[j])) {
        n = n * 10 + (plan->fact_where[j] - '0');
        ++j;
      }
      if(std::find(plan->where_fields.begin(), plan->where_fields.end(), n) == plan->where_fields.end()) {
        plan->where_fields.push_back(n);
      }
    }
  }

  /* SUM(a) becomes the sum of the sums of the groups: the argument is a
     constant that the handler sets to the sum of the group */
  for(auto &sum : plan->sums) {
    switch(sum.kind) {
      case warp_star_sum::SUM:
      case warp_star_sum::AVG:
        sum.holder = new (thd->mem_root) Item_decimal((longlong)0, false);
        sum.item->set_arg(thd, 0, sum.holder);
        break;
      case warp_star_sum::MIN:
      case warp_star_sum::MAX:
        sum.int_holder = new (thd->mem_root) Item_int((longlong)0);
        sum.int_holder->unsigned_flag = sum.item->get_arg(0)->unsigned_flag;
        sum.item->set_arg(thd, 0, sum.int_holder);
        break;
      case warp_star_sum::COUNT:
        warp_star_adopt_count(thd, sum.item);
        break;
    }
  }

  AccessPath *scan = NewTableScanAccessPath(thd, plan->fact_table, false);
  scan->set_num_output_rows((*slot)->num_output_rows());
  scan->set_cost((*slot)->cost());
  *slot = scan;
  plan->fact_handler->star_agg = plan;
}

#endif
