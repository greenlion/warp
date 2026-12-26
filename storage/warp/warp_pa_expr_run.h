/* The evaluation of the expressions of warp_pa_expr.h, by the workers and by the
   thread of the statement.  This file is included by warp_par_agg.h. */

#ifndef WARP_PA_EXPR_RUN_H
#define WARP_PA_EXPR_RUN_H

/* ---------------------------------------------------------------------- */
/* the evaluation of a general program                                    */
/* ---------------------------------------------------------------------- */

struct warp_pa_gval {
  warp_i128 i = 0;
  double d = 0;
  bool null = false;
  uint8_t flags = 0;         // what MySQL would have reported (WARP_PA_OVERFLOW, ...)
};

static inline double warp_pa_double(const warp_pa_gval &v, bool real, int scale) {
  if(real) return v.d;
  return scale == 0 ? (double)v.i : (double)v.i / (double)warp_pa_pow10(scale);
}

static inline bool warp_pa_order(warp_pa_gop::Kind kind, int c) {
  switch(kind) {
    case warp_pa_gop::EQ: return c == 0;
    case warp_pa_gop::NE: return c != 0;
    case warp_pa_gop::LT: return c < 0;
    case warp_pa_gop::LE: return c <= 0;
    case warp_pa_gop::GT: return c > 0;
    default: return c >= 0;
  }
}

static void warp_pa_eval_general(const warp_pa_prog &prog, const std::vector<warp_pa_col> &cols,
                                 const std::vector<warp_pa_loaded> &loaded,
                                 const std::vector<warp_pa_calculated> &calculated, size_t i, size_t row,
                                 warp_pa_gval *result) {
  warp_pa_gval stack[WARP_PA_STACK];
  int top = 0;
  for(const warp_pa_gop &op : prog.gops) {
    switch(op.kind) {
      case warp_pa_gop::COLUMN: {
        warp_pa_gval &v = stack[top++];
        const warp_pa_loaded &ld = loaded[op.slot];
        v.flags = 0;
        v.null = ld.has_nulls && ld.nulls.get(row) != 0;
        if(v.null) break;
        if(op.real) v.d = ld.is_float ? (double)ld.floats[row] : ld.doubles[row];
        else v.i = cols[op.slot].kind == PA_DEC ? ld.dec[i] : ld.ints.get(row);
        break;
      }
      case warp_pa_gop::STRING: {
        warp_pa_gval &v = stack[top++];
        const warp_pa_loaded &ld = loaded[op.slot];
        v.flags = 0;
        v.null = ld.has_nulls && ld.nulls.get(row) != 0;
        if(!v.null) v.i = warp_pa_order(op.compare, warp_pa_collation_cmp(op.cs, (*ld.strs)[i], op.text)) ? 1 : 0;
        break;
      }
      case warp_pa_gop::CONSTANT: {
        warp_pa_gval &v = stack[top++];
        v.flags = 0;
        v.null = op.null;
        v.i = op.value;
        v.d = op.dvalue;
        break;
      }
      case warp_pa_gop::CALC: {
        warp_pa_gval &v = stack[top++];
        const warp_pa_value &value = calculated[op.slot].of(i);
        v.flags = 0;
        v.null = value.null;
        v.i = value.i;
        v.d = value.d;
        break;
      }
      case warp_pa_gop::TRUTH: {
        warp_pa_gval &v = stack[top - 1];
        v.i = !v.null && (op.real ? v.d != 0 : v.i != 0) ? 1 : 0;
        break;
      }
      case warp_pa_gop::NOT: {
        warp_pa_gval &v = stack[top - 1];
        v.i = v.i != 0 ? 0 : 1;
        break;
      }
      case warp_pa_gop::ISNULL: {
        warp_pa_gval &v = stack[top - 1];
        v.i = v.null ? 1 : 0;
        v.null = false;
        break;
      }
      case warp_pa_gop::AND:
      case warp_pa_gop::OR: {
        const warp_pa_gval b = stack[--top];
        warp_pa_gval &a = stack[top - 1];
        const warp_i128 decides = op.kind == warp_pa_gop::AND ? 0 : 1;
        if(!a.null && a.i == decides) break;     // the second operand is not evaluated
        a.flags |= b.flags;
        if(!b.null && b.i == decides) {
          a.null = false;
          a.i = decides;
        } else {
          a.null = a.null || b.null;
          a.i = a.null ? 0 : 1 - decides;
        }
        break;
      }
      case warp_pa_gop::SELECT:
      case warp_pa_gop::COALESCE: {
        const warp_pa_gval b = stack[--top];
        const warp_pa_gval a = stack[--top];
        bool first;
        uint8_t flags = 0;
        if(op.kind == warp_pa_gop::SELECT) {
          const warp_pa_gval &c = stack[--top];
          first = !c.null && c.i != 0;
          flags = c.flags;
        } else {
          first = !a.null;
          if(!first) flags = a.flags;
        }
        warp_pa_gval &r = stack[top++];
        r = first ? a : b;
        r.flags |= flags;
        if(r.null) break;
        if(op.real) r.d = first ? warp_pa_double(a, op.real_a, op.scale_a) : warp_pa_double(b, op.real_b, op.scale_b);
        else r.i *= first ? op.shift_a : op.shift_b;
        break;
      }
      default: {
        const warp_pa_gval b = stack[--top];
        warp_pa_gval &a = stack[top - 1];
        a.flags |= b.flags;
        a.null = a.null || b.null;
        if(a.null) break;
        if(op.kind <= warp_pa_gop::GE) {
          int c;
          if(op.real) {
            const double x = warp_pa_double(a, op.real_a, op.scale_a), y = warp_pa_double(b, op.real_b, op.scale_b);
            c = x < y ? -1 : (x > y ? 1 : 0);
          } else {
            const warp_i128 x = a.i * op.shift_a, y = b.i * op.shift_b;
            c = x < y ? -1 : (x > y ? 1 : 0);
          }
          a.i = warp_pa_order(op.kind, c) ? 1 : 0;
          break;
        }
        if(op.real) {
          const double x = warp_pa_double(a, op.real_a, op.scale_a), y = warp_pa_double(b, op.real_b, op.scale_b);
          if(op.kind == warp_pa_gop::DIV && y == 0) {
            a.null = true;
            a.flags |= WARP_PA_DIVIDED_BY_ZERO;
            break;
          }
          a.d = op.kind == warp_pa_gop::ADD ? x + y : op.kind == warp_pa_gop::SUB ? x - y
                : op.kind == warp_pa_gop::MUL ? x * y : x / y;
          if(!std::isfinite(a.d)) a.flags |= WARP_PA_DOUBLE_OVERFLOW;
          break;
        }
        switch(op.kind) {
          case warp_pa_gop::ADD: a.i = a.i * op.shift_a + b.i * op.shift_b; break;
          case warp_pa_gop::SUB: a.i = a.i * op.shift_a - b.i * op.shift_b; break;
          case warp_pa_gop::MUL: a.i = a.i * b.i; break;
          default:
            if(b.i == 0) {
              a.null = true;
              a.flags |= WARP_PA_DIVIDED_BY_ZERO;
            } else if(op.kind == warp_pa_gop::DIV) {
              a.i = a.i * op.shift_a / b.i;
              if(op.round) a.i = (a.i + (a.i < 0 ? -5 : 5)) / 10;
            } else {
              a.i = a.i % b.i;
            }
        }
        if(op.bigint && !a.null &&
           (op.is_unsigned ? (a.i < 0 || a.i > (warp_i128)UINT64_MAX) : (a.i < INT64_MIN || a.i > INT64_MAX))) {
          a.flags |= WARP_PA_BIGINT_OVERFLOW;
          a.i = 0;           // the statement fails, unless the value is not used
        }
      }
    }
  }
  *result = stack[0];
}

/* ---------------------------------------------------------------------- */
/* calculated values                                                      */
/* ---------------------------------------------------------------------- */

/* the value of a column of a row in the record of MySQL */
static bool warp_pa_store(Field *field, const warp_pa_col &col, const warp_pa_loaded &ld, size_t i, size_t row) {
  if(ld.has_nulls && ld.nulls.get(row) != 0) {
    field->set_null();
    return true;
  }
  field->set_notnull();
  switch(col.kind) {
    case PA_INT:
      field->store((longlong)ld.ints.get(row), col.is_unsigned);
      return true;
    case PA_REAL:
      field->store(ld.is_float ? (double)ld.floats[row] : ld.doubles[row]);
      return true;
    case PA_DEC: {
      const std::string text = warp_pa_decimal_text(ld.dec[i], col.scale);
      field->store(text.data(), text.size(), &my_charset_latin1);
      return true;
    }
    case PA_RAW_INT: {
      const uint64_t value = (uint64_t)ld.ints.get(row);
      const enum_field_types type = field->real_type();
      if(warp_is_time_type(type)) {
        field->store_time(warp_decode_time(value), field->decimals());
      } else if(warp_is_timestamp_type(type)) {
        my_timeval tv;
        warp_unpack_utc(value, &tv);
        field->store_timestamp(&tv);
      } else if(type == MYSQL_TYPE_YEAR || type == MYSQL_TYPE_LONGLONG || type == MYSQL_TYPE_BIT) {
        field->store((longlong)value, true);
      } else {
        MYSQL_TIME ltime;
        TIME_from_longlong_datetime_packed(&ltime, value);
        field->store_time(&ltime, field->decimals());
      }
      return true;
    }
    default: {
      const std::string &s = (*ld.strs)[i];
      if(warp_is_binary_string(field)) {
        std::string decoded;
        warp_decode_binary(s, decoded);
        field->store(decoded.data(), decoded.size(), field->charset());
      } else {
        field->store(s.data(), s.size(), field->charset());
      }
      return true;
    }
  }
}

/* evaluates the expression with the values that are in the record */
static void warp_pa_calculate(const warp_pa_calc &calc, warp_pa_value *v) {
  Item *item = calc.item;
  switch(calc.kind) {
    case PA_INT: {
      const longlong value = item->val_int();
      v->i = item->unsigned_flag ? (warp_i128)(ulonglong)value : (warp_i128)value;
      v->null = item->null_value;
      break;
    }
    case PA_REAL:
      v->d = item->val_real();
      v->null = item->null_value;
      break;
    case PA_DEC: {
      my_decimal buffer;
      const my_decimal *value = item->val_decimal(&buffer);
      v->null = item->null_value || value == nullptr;
      if(!v->null && !warp_pa_split_decimal(value, &v->i, &v->part)) {
        /* more digits than the two parts have */
        String text;
        my_decimal2string(E_DEC_FATAL_ERROR, value, 0, 0, &text);
        v->s.assign(text.ptr(), text.length());
      }
      break;
    }
    case PA_STR: {
      String buffer;
      const String *value = item->val_str(&buffer);
      v->null = item->null_value || value == nullptr;
      if(!v->null) v->s.assign(value->ptr(), value->length());
      break;
    }
    case PA_TEMPORAL:
      v->i = (warp_i128)warp_item_temporal_value(item);
      v->null = item->null_value;
      break;
    default:   // PA_NULL
      v->null = item->is_null();
  }
}

/* The thread of the statement evaluates the expressions for the workers until
   the last one is done. */
static void warp_pa_service(warp_pa_plan &plan) {
  warp_pa_calculator &c = plan.calculator;
  TABLE *table = plan.table;
  std::vector<uchar> saved(table->record[0], table->record[0] + table->s->reclength);
  my_bitmap_map *old_write = tmp_use_all_columns(table, table->write_set);
  my_bitmap_map *old_read = tmp_use_all_columns(table, table->read_set);
  std::unique_lock<std::mutex> lock(c.mutex);
  for(;;) {
    c.wake_service.wait(lock, [&]() { return c.workers == 0 || !c.requests.empty(); });
    if(c.requests.empty()) break;
    warp_pa_request *request = c.requests.front();
    c.requests.pop_front();
    lock.unlock();
    const warp_pa_calc &calc = *request->calc;
    bool ok = true;
    try {
      request->values->resize(request->rows.size());
      for(size_t k = 0; ok && k < request->rows.size(); ++k) {
        if(plan.thd->is_error() || ((k & 255) == 0 && thd_killed(plan.thd))) {
          ok = false;
          break;
        }
        for(int slot : calc.cols) {
          warp_pa_store(table->field[plan.cols[slot].field], plan.cols[slot], (*request->loaded)[slot],
                        request->rows[k].first, request->rows[k].second);
        }
        warp_pa_calculate(calc, &(*request->values)[k]);
      }
    } catch(const std::bad_alloc &) {
      ok = false;
    }
    if(plan.thd->is_error()) ok = false;
    warp_calculated_expressions += request->rows.size();
    lock.lock();
    request->ok = ok;
    request->done = true;
    c.wake_workers.notify_all();
  }
  lock.unlock();
  tmp_restore_column_map(table->read_set, old_read);
  tmp_restore_column_map(table->write_set, old_write);
  memcpy(table->record[0], saved.data(), saved.size());
}

/* The values of an expression for the rows of a partition (called by a worker).
   The bytes of the values of the columns are compared, not the strings in
   their collation: LENGTH(s) differs for strings that are equal. */
static bool warp_pa_calculate_partition(warp_pa_plan &plan, const warp_pa_calc &calc,
                                        const std::vector<warp_pa_loaded> &loaded,
                                        const std::vector<uint32_t> &hit_rows,
                                        const std::function<bool(size_t)> &counts, warp_pa_calculated *out) {
  warp_pa_request request;
  request.calc = &calc;
  request.loaded = &loaded;
  out->id.assign(hit_rows.size(), 0);
  std::unordered_map<std::string, uint32_t> known;
  std::vector<std::string> keys;             // of the rows of the request
  std::vector<std::pair<uint32_t, warp_pa_value>> cached;
  std::string key;
  for(size_t i = 0; i < hit_rows.size(); ++i) {
    const size_t row = hit_rows[i];
    if(!counts(row)) continue;
    key.clear();
    for(int slot : calc.cols) {
      const warp_pa_loaded &ld = loaded[slot];
      if(ld.has_nulls && ld.nulls.get(row) != 0) {
        key.push_back('\1');
        continue;
      }
      key.push_back('\0');
      switch(plan.cols[slot].kind) {
        case PA_INT:
        case PA_RAW_INT: {
          const int64_t v = ld.ints.get(row);
          key.append((const char *)&v, sizeof(v));
          break;
        }
        case PA_DEC:
          key.append((const char *)&ld.dec[i], sizeof(int64_t));
          break;
        case PA_REAL: {
          const double v = ld.is_float ? (double)ld.floats[row] : ld.doubles[row];
          key.append((const char *)&v, sizeof(v));
          break;
        }
        default: {
          const std::string &s = (*ld.strs)[i];
          const uint32_t length = (uint32_t)s.size();
          key.append((const char *)&length, sizeof(length));
          key.append(s);
        }
      }
    }
    const auto found = known.emplace(key, (uint32_t)request.rows.size());
    if(found.second) {
      request.rows.push_back({(uint32_t)i, (uint32_t)row});
      keys.push_back(key);
    }
    out->id[i] = found.first->second;
  }
  if(request.rows.empty()) return true;
  /* the values that other partitions had are not evaluated again */
  warp_pa_cache &cache = *calc.cache;
  std::vector<uint32_t> position;            // of the rows that are left
  {
    std::vector<std::pair<uint32_t, uint32_t>> left;
    std::shared_lock<std::shared_mutex> guard(cache.mutex);
    for(size_t k = 0; k < keys.size(); ++k) {
      const auto found = cache.values.find(keys[k]);
      if(found != cache.values.end()) {
        cached.push_back({(uint32_t)k, found->second});
      } else {
        position.push_back((uint32_t)k);
        left.push_back(request.rows[k]);
      }
    }
    request.rows.swap(left);
  }
  std::vector<warp_pa_value> fresh;
  request.values = &fresh;
  if(!request.rows.empty()) {
    warp_pa_calculator &c = plan.calculator;
    std::unique_lock<std::mutex> lock(c.mutex);
    c.requests.push_back(&request);
    c.wake_service.notify_one();
    c.wake_workers.wait(lock, [&]() { return request.done; });
    if(!request.ok) return false;
  }
  if(!fresh.empty()) {
    std::unique_lock<std::shared_mutex> guard(cache.mutex);
    for(size_t k = 0; k < fresh.size() && cache.values.size() < warp_pa_cache::LIMIT; ++k) {
      cache.values.emplace(keys[position[k]], fresh[k]);
    }
  }
  out->values.resize(keys.size());
  for(auto &entry : cached) out->values[entry.first] = std::move(entry.second);
  for(size_t k = 0; k < fresh.size(); ++k) out->values[position[k]] = std::move(fresh[k]);
  return true;
}

#endif /* WARP_PA_EXPR_RUN_H */
