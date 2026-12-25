/* Skip indexes of the partitions.

   The metadata of a partition (-part.txt) has the smallest and the largest
   value of its columns: the line skip_range of a column, see
   ibis::column::valueRange.  They are written with the rows: a write that
   appends to a partition only looks at the rows that it adds.  A scan
   compares them with the condition that was pushed down and leaves out the
   partitions that can not have a row for which it is true: nothing of them
   is read but the metadata.

   - The numbers, the dates and times, DECIMAL (compared by value) and the
     strings (compared in the collation of the column) have a range.  ENUM,
     SET, JSON and the TEXT and BLOB types do not, and neither does a
     partition in which the smallest or the largest string of the column is
     longer than 128 bytes.
   - NULL is not in the range.  The columns with the NULL markers have a
     range too: IS NULL skips the partitions without a NULL.
   - Rows that are deleted, or that a transaction wrote that was rolled back,
     are in the range until the partition is purged.  A range is never too
     small, but it can be larger than the values that a statement sees.
   - The partitions that an older version wrote have no ranges and are always
     read.  OPTIMIZE TABLE adds them.

   A partition is only left out if the condition is false for every value in
   the ranges.  What is not understood here can be true for any row.

   Included by ha_warp.cc. */

#ifndef WARP_SKIP_H
#define WARP_SKIP_H

/* Warp_partitions_checked, Warp_partitions_skipped */
static std::atomic<unsigned long long> warp_partitions_checked{0};
static std::atomic<unsigned long long> warp_partitions_skipped{0};

/* the range that the partitions of a table keep for a column, see
   ibis::tablex::setRange.  Empty if there is none. */
static std::string warp_range_spec(const Field *field) {
  switch(field->real_type()) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG:
    case MYSQL_TYPE_FLOAT:
    case MYSQL_TYPE_DOUBLE:
    case MYSQL_TYPE_YEAR:
    case MYSQL_TYPE_BIT:
    case MYSQL_TYPE_DATE:
    case MYSQL_TYPE_NEWDATE:
    case MYSQL_TYPE_TIME:
    case MYSQL_TYPE_TIME2:
    case MYSQL_TYPE_DATETIME:
    case MYSQL_TYPE_DATETIME2:
    case MYSQL_TYPE_TIMESTAMP:
    case MYSQL_TYPE_TIMESTAMP2:
      return "n";
    case MYSQL_TYPE_DECIMAL:
    case MYSQL_TYPE_NEWDECIMAL:
      return "d";
    case MYSQL_TYPE_VARCHAR:
    case MYSQL_TYPE_VAR_STRING:
    case MYSQL_TYPE_STRING:
      if(!warp_string_column_supported(field)) return std::string();
      /* the collation that the conditions name, see warp_collate_prefix */
      return "s" + std::to_string(field->charset()->number == 46 ? 0 : field->charset()->number);
    default:
      return std::string();
  }
}

/* The values of a part of a condition for the rows of a partition */
struct warp_skip_truth {
  bool some_true;    // it may be true for a row
  bool some_false;   // it may be false for a row
};
static const warp_skip_truth warp_skip_unknown = {true, true};

/* the numbers that a term of a comparison can have */
struct warp_skip_interval {
  bool known = false;
  bool empty = false;   // no row has a value
  double lo = 0;
  double hi = 0;
};

/* FastBit compares with constants that are doubles.  An integer that a double
   does not hold exactly is rounded there, so the ends of the interval are
   moved to the next double. */
static double warp_skip_outward(double v, bool up) {
  if(std::fabs(v) < 9007199254740992.0) return v;
  return std::nextafter(v, up ? HUGE_VAL : -HUGE_VAL);
}

class warp_skip_condition {
 public:
  explicit warp_skip_condition(const std::string &where) : clause(where.c_str()) {}

  bool valid() const { return clause.getExpr() != nullptr; }

  /* false: the condition is not true for any row of the partition */
  bool may_match(const ibis::part &part) const {
    return evaluate(clause.getExpr(), part, std::set<std::string>()).some_true;
  }

 private:
  ibis::whereClause clause;

  typedef std::set<std::string> name_set;

  /* The range of a column, nullptr if it can not be used.  The rows that are
     NULL are not in the range, and have some value in the column: they must
     be excluded by the condition (n5 = 0 AND c5 > 10). */
  static const ibis::column::valueRange *range_of(const char *name, const ibis::part &part,
                                                  const name_set &not_null) {
    if(name == nullptr || *name == 0) return nullptr;
    const ibis::column *col = part.getColumn(name);
    if(col == nullptr) return nullptr;
    const ibis::column::valueRange *range = col->usableRange();
    if(range != nullptr && name[0] == 'c') {
      const std::string marker = std::string("n") + (name + 1);
      if(not_null.count(marker) == 0 && part.getColumn(marker.c_str()) != nullptr) {
        return nullptr;
      }
    }
    return range;
  }

  static warp_skip_interval interval_of(const char *name, const ibis::part &part,
                                        const name_set &not_null) {
    warp_skip_interval out;
    const ibis::column::valueRange *range = range_of(name, part, not_null);
    if(range == nullptr) return out;
    switch(range->kind) {
      case ibis::column::valueRange::SIGNED:
        out.lo = warp_skip_outward((double)range->imin, false);
        out.hi = warp_skip_outward((double)range->imax, true);
        break;
      case ibis::column::valueRange::UNSIGNED:
        out.lo = warp_skip_outward((double)range->umin, false);
        out.hi = warp_skip_outward((double)range->umax, true);
        break;
      case ibis::column::valueRange::REAL:
        out.lo = range->dmin;
        out.hi = range->dmax;
        if(part.getColumn(name)->type() == ibis::FLOAT) {
          /* the constant may be rounded to a float */
          out.lo = std::nextafter((float)range->dmin, -HUGE_VALF);
          out.hi = std::nextafter((float)range->dmax, HUGE_VALF);
        }
        break;
      default:
        return out;
    }
    out.empty = range->empty;
    out.known = true;
    return out;
  }

  static warp_skip_interval interval_of(const ibis::qExpr *expr, const ibis::part &part,
                                        const name_set &not_null) {
    warp_skip_interval out;
    const ibis::math::term *term = dynamic_cast<const ibis::math::term *>(expr);
    if(term == nullptr) return out;
    if(term->termType() == ibis::math::VARIABLE) {
      return interval_of(static_cast<const ibis::math::variable *>(term)->variableName(), part, not_null);
    }
    if(term->termType() == ibis::math::NUMBER) {
      out.lo = out.hi = term->eval();
      out.known = !std::isnan(out.lo);
    }
    return out;
  }

  static warp_skip_truth compare(const warp_skip_interval &a, ibis::qExpr::COMPARE op,
                                 const warp_skip_interval &b) {
    if(!a.known || !b.known) return warp_skip_unknown;
    if(a.empty || b.empty) return {false, true};
    switch(op) {
      case ibis::qExpr::OP_LT: return {a.lo < b.hi, a.hi >= b.lo};
      case ibis::qExpr::OP_LE: return {a.lo <= b.hi, a.hi > b.lo};
      case ibis::qExpr::OP_GT: return {a.hi > b.lo, a.lo <= b.hi};
      case ibis::qExpr::OP_GE: return {a.hi >= b.lo, a.lo < b.hi};
      case ibis::qExpr::OP_EQ:
        return {a.lo <= b.hi && b.lo <= a.hi, !(a.lo == a.hi && b.lo == b.hi && a.lo == b.lo)};
      default: return warp_skip_unknown;
    }
  }

  static warp_skip_truth both(warp_skip_truth a, warp_skip_truth b) {
    return {a.some_true && b.some_true, a.some_false || b.some_false};
  }

  static warp_skip_interval number(double v) {
    warp_skip_interval out;
    out.known = !std::isnan(v);
    out.lo = out.hi = v;
    return out;
  }

  /* is one of the values, which are in ascending order, from lo to hi? */
  template <typename T>
  static warp_skip_truth in_list(const ibis::array_t<T> &values, T lo, T hi) {
    const T *first = std::lower_bound(values.begin(), values.end(), lo);
    return {first != values.end() && !(hi < *first), true};
  }

  /* comparisons with 64-bit integers, which are exact */
  static warp_skip_truth integers(const ibis::qIntHod &expr, const ibis::column::valueRange *range) {
    if(range == nullptr) return warp_skip_unknown;
    int64_t lo = 0, hi = 0;
    if(range->kind == ibis::column::valueRange::SIGNED) {
      lo = range->imin;
      hi = range->imax;
    } else if(range->kind == ibis::column::valueRange::UNSIGNED && range->umax <= (uint64_t)INT64_MAX) {
      lo = (int64_t)range->umin;
      hi = (int64_t)range->umax;
    } else {
      return warp_skip_unknown;
    }
    if(range->empty) return {false, true};
    if(!expr.isRange()) return in_list(expr.getValues(), lo, hi);
    return {lo <= expr.upperBound() && hi >= expr.lowerBound() && !expr.empty(),
            lo < expr.lowerBound() || hi > expr.upperBound()};
  }

  static warp_skip_truth integers(const ibis::qUIntHod &expr, const ibis::column::valueRange *range) {
    if(range == nullptr) return warp_skip_unknown;
    uint64_t lo = 0, hi = 0;
    if(range->kind == ibis::column::valueRange::UNSIGNED) {
      lo = range->umin;
      hi = range->umax;
    } else if(range->kind == ibis::column::valueRange::SIGNED && range->imin >= 0) {
      lo = (uint64_t)range->imin;
      hi = (uint64_t)range->imax;
    } else {
      return warp_skip_unknown;
    }
    if(range->empty) return {false, true};
    if(!expr.isRange()) return in_list(expr.getValues(), lo, hi);
    return {lo <= expr.upperBound() && hi >= expr.lowerBound() && !expr.empty(),
            lo < expr.lowerBound() || hi > expr.upperBound()};
  }

  /* is the range one of strings that are compared like the condition? */
  static bool same_strings(const ibis::column::valueRange *range, bool decimal, uint32_t coll) {
    if(range == nullptr) return false;
    if(decimal) return range->kind == ibis::column::valueRange::DECIMAL;
    return range->kind == ibis::column::valueRange::STRING && range->coll == coll;
  }

  static warp_skip_truth strings(const ibis::qString &expr, const ibis::part &part,
                                 const name_set &not_null) {
    const ibis::column::valueRange *range = range_of(expr.leftString(), part, not_null);
    if(!same_strings(range, expr.isDecimal(), expr.collation()) || expr.rightString() == nullptr) {
      return warp_skip_unknown;
    }
    if(range->empty) return {false, true};
    const char *value = expr.rightString();
    const size_t len = strlen(value);
    /* the smallest and the largest value, compared with the constant */
    const int lo = range->compare(range->smin.data(), range->smin.size(), value, len);
    const int hi = range->compare(range->smax.data(), range->smax.size(), value, len);
    switch(expr.comparison()) {
      case ibis::qString::STR_EQ: return {lo <= 0 && hi >= 0, lo != 0 || hi != 0};
      case ibis::qString::STR_LT: return {lo < 0, hi >= 0};
      case ibis::qString::STR_LE: return {lo <= 0, hi > 0};
      case ibis::qString::STR_GT: return {hi > 0, lo <= 0};
      case ibis::qString::STR_GE: return {hi >= 0, lo < 0};
      case ibis::qString::STR_BETWEEN: {
        const char *upper = expr.upperString();
        if(upper == nullptr) return warp_skip_unknown;
        const size_t ulen = strlen(upper);
        const int lo2 = range->compare(range->smin.data(), range->smin.size(), upper, ulen);
        const int hi2 = range->compare(range->smax.data(), range->smax.size(), upper, ulen);
        return {hi >= 0 && lo2 <= 0, lo < 0 || hi2 > 0};
      }
    }
    return warp_skip_unknown;
  }

  static warp_skip_truth strings(const ibis::qAnyString &expr, const ibis::part &part,
                                 const name_set &not_null) {
    const ibis::column::valueRange *range = range_of(expr.colName(), part, not_null);
    if(!same_strings(range, false, expr.collation())) return warp_skip_unknown;
    if(range->empty) return {false, true};
    for(const std::string &value : expr.valueList()) {
      if(range->compare(range->smin.data(), range->smin.size(), value.data(), value.size()) <= 0 &&
         range->compare(range->smax.data(), range->smax.size(), value.data(), value.size()) >= 0) {
        return warp_skip_unknown;
      }
    }
    return {false, true};
  }

  /* the NULL markers that have to be 0 for the condition to be true: the
     n5 = 0 of (n5 = 0 AND c5 > 10) */
  static void find_not_null(const ibis::qExpr *expr, name_set &names) {
    if(expr == nullptr) return;
    if(expr->getType() == ibis::qExpr::LOGICAL_AND) {
      find_not_null(expr->getLeft(), names);
      find_not_null(expr->getRight(), names);
    } else if(expr->getType() == ibis::qExpr::RANGE) {
      const ibis::qContinuousRange *range = static_cast<const ibis::qContinuousRange *>(expr);
      if(range->colName() != nullptr && range->colName()[0] == 'n' &&
         range->leftOperator() == ibis::qExpr::OP_UNDEFINED &&
         range->rightOperator() == ibis::qExpr::OP_EQ && range->rightBound() == 0) {
        names.insert(range->colName());
      }
    }
  }

  static warp_skip_truth evaluate(const ibis::qExpr *expr, const ibis::part &part,
                                  const name_set &not_null) {
    if(expr == nullptr) return warp_skip_unknown;
    switch(expr->getType()) {
      case ibis::qExpr::LOGICAL_AND: {
        /* where a marker is not 0 the AND is false, whatever is said here
           about the rest of it.  The marker itself says that such rows may
           exist. */
        name_set names(not_null);
        find_not_null(expr, names);
        return both(evaluate(expr->getLeft(), part, names), evaluate(expr->getRight(), part, names));
      }
      case ibis::qExpr::LOGICAL_OR: {
        const warp_skip_truth a = evaluate(expr->getLeft(), part, not_null);
        const warp_skip_truth b = evaluate(expr->getRight(), part, not_null);
        return {a.some_true || b.some_true, a.some_false && b.some_false};
      }
      case ibis::qExpr::LOGICAL_NOT: {
        const warp_skip_truth a = evaluate(expr->getLeft(), part, not_null);
        return {a.some_false, a.some_true};
      }
      case ibis::qExpr::RANGE: {
        const ibis::qContinuousRange *range = static_cast<const ibis::qContinuousRange *>(expr);
        const warp_skip_interval col = interval_of(range->colName(), part, not_null);
        warp_skip_truth out = {true, false};
        if(range->leftOperator() == ibis::qExpr::OP_UNDEFINED &&
           range->rightOperator() == ibis::qExpr::OP_UNDEFINED) {
          return warp_skip_unknown;
        }
        if(range->leftOperator() != ibis::qExpr::OP_UNDEFINED) {
          out = both(out, compare(number(range->leftBound()), range->leftOperator(), col));
        }
        if(range->rightOperator() != ibis::qExpr::OP_UNDEFINED) {
          out = both(out, compare(col, range->rightOperator(), number(range->rightBound())));
        }
        return out;
      }
      case ibis::qExpr::DRANGE: {
        const ibis::qDiscreteRange *list = static_cast<const ibis::qDiscreteRange *>(expr);
        const warp_skip_interval col = interval_of(list->colName(), part, not_null);
        if(!col.known) return warp_skip_unknown;
        if(col.empty) return {false, true};
        return in_list(list->getValues(), col.lo, col.hi);
      }
      case ibis::qExpr::INTHOD: {
        const ibis::qIntHod *ints = static_cast<const ibis::qIntHod *>(expr);
        return integers(*ints, range_of(ints->colName(), part, not_null));
      }
      case ibis::qExpr::UINTHOD: {
        const ibis::qUIntHod *ints = static_cast<const ibis::qUIntHod *>(expr);
        return integers(*ints, range_of(ints->colName(), part, not_null));
      }
      case ibis::qExpr::COMPRANGE: {
        const ibis::compRange *comp = static_cast<const ibis::compRange *>(expr);
        const warp_skip_interval middle = interval_of(comp->getRight(), part, not_null);
        warp_skip_truth out =
            compare(interval_of(comp->getLeft(), part, not_null), comp->leftOperator(), middle);
        if(comp->getTerm3() != nullptr) {
          out = both(out, compare(middle, comp->rightOperator(),
                                  interval_of(comp->getTerm3(), part, not_null)));
        }
        return out;
      }
      case ibis::qExpr::STRING:
        return strings(*static_cast<const ibis::qString *>(expr), part, not_null);
      case ibis::qExpr::ANYSTRING:
        return strings(*static_cast<const ibis::qAnyString *>(expr), part, not_null);
      default:
        return warp_skip_unknown;   // LIKE and the others
    }
  }
};

/* Takes the partitions that have no row for which the condition is true out
   of the list, and deletes them.  The directory of the table, which is in
   the list as a partition without rows, stays. */
static void warp_skip_partitions(THD *thd, ibis::partList &parts, const std::string &where) {
  if(where.empty() || where == "1=1" || !THDVAR(thd, skip_indexes)) return;
  try {
    /* the condition is not parsed for the partitions of an older version */
    bool ranges = false;
    for(size_t k = 0; k < parts.size() && !ranges; ++k) {
      if(parts[k] == nullptr || parts[k]->nRows() == 0) continue;
      for(uint32_t c = 0; c < parts[k]->nColumns() && !ranges; ++c) {
        const ibis::column *col = parts[k]->getColumn(c);
        ranges = col != nullptr && col->usableRange() != nullptr;
      }
    }
    if(!ranges) return;
    const warp_skip_condition condition(where);
    if(!condition.valid()) return;
    ibis::partList kept;
    std::vector<ibis::part *> skipped;
    unsigned long long checked = 0;
    for(ibis::part *part : parts) {
      if(part == nullptr || part->nRows() == 0) {
        kept.push_back(part);
        continue;
      }
      ++checked;
      if(condition.may_match(*part)) {
        kept.push_back(part);
      } else {
        skipped.push_back(part);
      }
    }
    parts.swap(kept);
    for(ibis::part *part : skipped) delete part;
    warp_partitions_checked.fetch_add(checked, std::memory_order_relaxed);
    warp_partitions_skipped.fetch_add(skipped.size(), std::memory_order_relaxed);
  } catch(...) {
    /* a condition that can not be parsed here, or no memory: the partitions
       that are in the list are read */
  }
}

/* The integers that a column of a partition has in its file, for the keys of
   another table: from the metadata, or from the values if it has none.  A
   row that is NULL has a 0 there, and the keys of a <=> join have a 0 for
   NULL too: 0 is one of the integers if the partition may have a NULL.
   Returns false if there are none. */
static bool warp_column_key_range(const ibis::column *col, int64_t *lo, int64_t *hi) {
  const ibis::column::valueRange *range = col->usableRange();
  *lo = INT64_MIN;
  *hi = INT64_MAX;
  if(range != nullptr) {
    bool nulls = false;
    if(col->name()[0] == 'c') {
      const ibis::column *marker =
          col->partition()->getColumn((std::string("n") + (col->name() + 1)).c_str());
      if(marker != nullptr) {
        const ibis::column::valueRange *marks = marker->usableRange();
        nulls = marks == nullptr || marks->empty || marks->umax != 0;
      }
    }
    if(range->empty) {
      *lo = *hi = 0;
      return nulls;
    }
    if(range->kind == ibis::column::valueRange::SIGNED) {
      *lo = range->imin;
      *hi = range->imax;
    } else if(range->kind == ibis::column::valueRange::UNSIGNED && range->umax <= (uint64_t)INT64_MAX) {
      *lo = (int64_t)range->umin;
      *hi = (int64_t)range->umax;
    }
    if(nulls) {
      *lo = std::min<int64_t>(*lo, 0);
      *hi = std::max<int64_t>(*hi, 0);
    }
    return true;
  }
  const double dlo = std::floor(col->getActualMin());
  const double dhi = std::ceil(col->getActualMax());
  if(std::fabs(dlo) < 9007199254740992.0) *lo = (int64_t)dlo;
  if(std::fabs(dhi) < 9007199254740992.0) *hi = (int64_t)dhi;
  return *lo <= *hi;
}

/* ---- the ranges in the text of the metadata, for ALTER TABLE and OPTIMIZE ---- */

typedef std::map<std::string, ibis::column::valueRange> warp_range_map;

/* the value of a line "key = value", without quotes */
static std::string warp_meta_value(const std::string &line) {
  const size_t eq = line.find('=');
  if(eq == std::string::npos) return std::string();
  const size_t first = line.find_first_not_of(" \t\"'", eq + 1);
  if(first == std::string::npos) return std::string();
  return line.substr(first, line.find_last_not_of(" \t\"'\r") + 1 - first);
}

/* Reads the ranges of the columns, and returns the text with others in their
   place: of the columns that are in replace (nullptr: the text as it is). */
static std::string warp_meta_ranges(const std::string &text, warp_range_map *found,
                                    const warp_range_map *replace) {
  std::istringstream in(text);
  std::string line, name, out;
  while(std::getline(in, line)) {
    if(line.compare(0, 12, "Begin Column") == 0) {
      name.clear();
    } else if(line.compare(0, 4, "name") == 0) {
      name = warp_meta_value(line);
    } else if(line.compare(0, 10, "skip_range") == 0) {
      if(found != nullptr) {
        ibis::column::valueRange range;
        range.parse(line.substr(line.find('=') + 1).c_str(), name.c_str());
        if(range.kind != ibis::column::valueRange::NONE) (*found)[name] = range;
      }
      if(replace != nullptr) continue;
    } else if(line.compare(0, 10, "End Column") == 0 && replace != nullptr) {
      auto range = replace->find(name);
      if(range != replace->end() && range->second.kind != ibis::column::valueRange::NONE) {
        out += "skip_range = " + range->second.text(name.c_str()) + "\n";
      }
    }
    out += line + "\n";
  }
  return out;
}

/* the range of the values that a column of a partition has on disk */
static bool warp_read_range(const ibis::part &part, const char *name, const std::string &spec,
                            const std::vector<unsigned char> *nulls,
                            ibis::column::valueRange *range) {
  const ibis::column *col = part.getColumn(name);
  if(col == nullptr || !range->start(spec.c_str(), col->type())) return false;
  const size_t rows = part.nRows();
  const unsigned char *marks = nullptr;
  if(nulls != nullptr) {
    if(nulls->size() != rows) return false;
    marks = nulls->data();
  }
  ibis::bitvector all;
  all.set(1, rows);
#define WARP_READ_RANGE(TYPE, SELECT)                                        \
  {                                                                          \
    std::unique_ptr<ibis::array_t<TYPE>> v(col->SELECT(all));                \
    if(!v || v->size() != rows) return false;                                \
    range->add(v->begin(), col->type(), 0, rows, marks);                     \
    return true;                                                             \
  }
  switch(col->type()) {
    case ibis::BYTE: WARP_READ_RANGE(signed char, selectBytes)
    case ibis::UBYTE: WARP_READ_RANGE(unsigned char, selectUBytes)
    case ibis::SHORT: WARP_READ_RANGE(int16_t, selectShorts)
    case ibis::USHORT: WARP_READ_RANGE(uint16_t, selectUShorts)
    case ibis::INT: WARP_READ_RANGE(int32_t, selectInts)
    case ibis::UINT: WARP_READ_RANGE(uint32_t, selectUInts)
    case ibis::LONG: WARP_READ_RANGE(int64_t, selectLongs)
    case ibis::ULONG: WARP_READ_RANGE(uint64_t, selectULongs)
    case ibis::FLOAT: WARP_READ_RANGE(float, selectFloats)
    case ibis::DOUBLE: WARP_READ_RANGE(double, selectDoubles)
    case ibis::TEXT: {
      std::unique_ptr<std::vector<std::string>> v(col->selectStrings(all));
      if(!v || v->size() != rows) return false;
      range->add(v.get(), col->type(), 0, rows, marks);
      return true;
    }
    default:
      return false;
  }
#undef WARP_READ_RANGE
}

/* Makes the ranges that the metadata of a partition does not have (OPTIMIZE
   TABLE).  The caller holds the write lock of the partition.  Returns false
   if they could not be written. */
static bool warp_add_ranges(const std::string &part_dir, Field **fields) {
  warp_range_map ranges;
  bool added = false;
  {
    ibis::part part(part_dir.c_str(), static_cast<const char *>(0));
    if(part.nRows() == 0) return true;
    for(Field **field = fields; *field; ++field) {
      const std::string number = std::to_string((*field)->field_index());
      const std::string name = "c" + number, marker = "n" + number;
      const std::string spec = warp_range_spec(*field);
      const ibis::column *col = part.getColumn(name.c_str());
      const ibis::column *marks = part.getColumn(marker.c_str());
      auto missing = [&](const ibis::column *c) {
        /* a range that is "unknown" was looked at: a string is too long.
           The rows with it may be gone, it is made again. */
        return c != nullptr && c->usableRange() == nullptr;
      };
      const bool value_missing = !spec.empty() && missing(col);
      if(!value_missing && !missing(marks)) continue;
      std::vector<unsigned char> nulls;
      if(marks != nullptr) {
        ibis::bitvector all;
        all.set(1, part.nRows());
        std::unique_ptr<ibis::array_t<unsigned char>> v(marks->selectUBytes(all));
        if(!v || v->size() != part.nRows()) return false;
        nulls.assign(v->begin(), v->end());
        if(missing(marks) && warp_read_range(part, marker.c_str(), "n", nullptr, &ranges[marker])) {
          added = true;
        }
      }
      if(value_missing && warp_read_range(part, name.c_str(), spec,
                                          marks != nullptr ? &nulls : nullptr, &ranges[name])) {
        added = true;
      }
    }
  }
  if(!added) return true;
  const std::string file = part_dir + "/-part.txt";
  std::ifstream in(file, std::ios::binary);
  std::ostringstream content;
  content << in.rdbuf();
  if(!in || content.str().find("END HEADER") == std::string::npos) return false;
  in.close();
  warp_range_map all;
  (void) warp_meta_ranges(content.str(), &all, nullptr);
  for(auto &range : ranges) all[range.first] = range.second;
  const std::string meta = warp_meta_ranges(content.str(), nullptr, &all);
  const std::string tmp = file + ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out << meta;
    out.close();
    if(!out) {
      (void) unlink(tmp.c_str());
      return false;
    }
  }
  warp_sync_path(tmp, false);
  if(rename(tmp.c_str(), file.c_str()) != 0) {
    (void) unlink(tmp.c_str());
    return false;
  }
  warp_sync_path(part_dir, true);
  return true;
}

#endif /* WARP_SKIP_H */
