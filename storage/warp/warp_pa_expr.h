/* The arguments of the aggregates of warp_par_agg.h that are more than + - *
   and a division by a constant.  An argument is evaluated in two ways:

   * As a general program (warp_pa_gop): a postfix form with NULL, evaluated by
     the worker threads for every row.  It knows + - * / %, comparisons, AND,
     OR, NOT, IS NULL, CASE, IF, COALESCE, IFNULL, IN and BETWEEN of numbers,
     and comparisons of a string column with a constant.
   * As a calculated value (warp_pa_calc): every other expression, or a part of
     a program, is evaluated by MySQL's own Item.  An Item can only be used by
     one thread, the one of the statement.  A worker finds the distinct
     combinations of the values of the columns that the expression reads in a
     partition, and the thread of the statement evaluates the expression once
     for each of them (warp_pa_service).  So any function has the result that
     MySQL gives.

   A part of an expression that MySQL does not evaluate for every row (the
   values of a CASE, the second operand of AND) is only a calculated value of a
   program if it can not raise a warning or an error: otherwise the whole CASE
   is the calculated value.

   This file has what the plan of a query needs, warp_pa_expr_run.h the
   evaluation.  Both are included by warp_par_agg.h. */

#ifndef WARP_PA_EXPR_H
#define WARP_PA_EXPR_H

/* ---------------------------------------------------------------------- */
/* what may be evaluated                                                  */
/* ---------------------------------------------------------------------- */

/* Has the expression the same value for the same values of the columns of the
   table, and no other effect? */
static bool warp_pa_can_calculate(Item *item, const TABLE *table) {
  if(item->has_subquery() || item->has_stored_program() || item->is_non_deterministic() ||
     (item->used_tables() & OUTER_REF_TABLE_BIT)) {
    return warp_pa_no(__LINE__);
  }
  bool ok = true;
  WalkItem(item, enum_walk::PREFIX, [&](Item *i) {
    switch(i->type()) {
      case Item::FIELD_ITEM: {
        Field *field = down_cast<Item_field *>(i)->field;
        if(field == nullptr || field->table != table) ok = false;
        break;
      }
      case Item::STRING_ITEM:
      case Item::INT_ITEM:
      case Item::DECIMAL_ITEM:
      case Item::REAL_ITEM:
      case Item::NULL_ITEM:
      case Item::HEX_BIN_ITEM:
      case Item::JSON_ITEM:
      case Item::COND_ITEM:
      case Item::REF_ITEM:
      case Item::ROW_ITEM:
      case Item::CACHE_ITEM:
      case Item::PARAM_ITEM:
        break;
      case Item::FUNC_ITEM: {
        Item_func *func = down_cast<Item_func *>(i);
        switch(func->functype()) {
          case Item_func::SUSERVAR_FUNC:
          case Item_func::GUSERVAR_FUNC:
          case Item_func::UDF_FUNC:
          case Item_func::FUNC_SP:
          case Item_func::FT_FUNC:
          case Item_func::MATCH_FUNC:
          case Item_func::GROUPING_FUNC:
          case Item_func::ROLLUP_GROUP_ITEM_FUNC:
          case Item_func::TABLE_FUNC:
          case Item_func::DD_INTERNAL_FUNC:
          case Item_func::TRIG_COND_FUNC:
            ok = false;
            break;
          default: {
            /* functions that do something, or that depend on it */
            static const char *const refused[] = {
                "get_lock", "release_lock", "release_all_locks", "is_free_lock", "is_used_lock", "sleep",
                "benchmark", "last_insert_id", "row_count", "found_rows", "load_file", "master_pos_wait",
                "source_pos_wait", "wait_for_executed_gtid_set", "uuid", "uuid_short", "rand", "random_bytes",
                "gtid_subset"};
            for(const char *name : refused) {
              if(my_strcasecmp(&my_charset_latin1, func->func_name(), name) == 0) ok = false;
            }
          }
        }
        break;
      }
      default:
        ok = false;
    }
    return !ok;
  });
  return ok || warp_pa_no(__LINE__);
}

static inline bool warp_pa_is_number(const Item *item) {
  return !is_temporal_type(item->data_type()) && item->data_type() != MYSQL_TYPE_YEAR &&
         item->data_type() != MYSQL_TYPE_BIT &&
         (item->result_type() == INT_RESULT || item->result_type() == DECIMAL_RESULT ||
          item->result_type() == REAL_RESULT);
}

/* Can the evaluation raise neither a warning nor an error? */
static bool warp_pa_is_quiet(Item *item) {
  item = item->real_item();
  if(item->type() == Item::FIELD_ITEM || item->basic_const_item()) return true;
  if(item->type() == Item::COND_ITEM) {
    List_iterator_fast<Item> it(*down_cast<Item_cond *>(item)->argument_list());
    for(Item *part = it++; part != nullptr; part = it++) {
      if(!warp_pa_is_quiet(part) || part->result_type() == STRING_RESULT) return false;
    }
    return true;
  }
  if(item->type() != Item::FUNC_ITEM) return false;
  Item_func *func = down_cast<Item_func *>(item);
  for(uint i = 0; i < func->argument_count(); ++i) {
    if(!warp_pa_is_quiet(func->arguments()[i])) return false;
  }
  switch(func->functype()) {
    case Item_func::EQ_FUNC:
    case Item_func::NE_FUNC:
    case Item_func::LT_FUNC:
    case Item_func::LE_FUNC:
    case Item_func::GT_FUNC:
    case Item_func::GE_FUNC:
    case Item_func::EQUAL_FUNC:
    case Item_func::BETWEEN:
    case Item_func::IN_FUNC:
    case Item_func::LIKE_FUNC: {
      /* operands of one type: nothing is converted */
      bool numbers = true, strings = true;
      for(uint i = 0; i < func->argument_count(); ++i) {
        Item *arg = func->arguments()[i];
        if(!warp_pa_is_number(arg)) numbers = false;
        if(arg->result_type() != STRING_RESULT || is_temporal_type(arg->data_type()) ||
           arg->data_type() == MYSQL_TYPE_JSON) {
          strings = false;
        }
      }
      return strings || (numbers && func->functype() != Item_func::LIKE_FUNC);
    }
    case Item_func::ISNULL_FUNC:
    case Item_func::ISNOTNULL_FUNC:
      return true;
    case Item_func::NOT_FUNC:
      return func->arguments()[0]->result_type() != STRING_RESULT;
    default:
      return false;
  }
}

/* ---------------------------------------------------------------------- */
/* the columns of calculated values                                       */
/* ---------------------------------------------------------------------- */

/* a column of any type, which only the Items read */
static int warp_pa_add_any_col(warp_pa_plan *plan, Field *field) {
  for(size_t i = 0; i < plan->cols.size(); ++i) {
    if(plan->cols[i].field == field->field_index()) return (int)i;
  }
  warp_pa_col col;
  if(!warp_pa_field_kind(field, &col)) {
    col.scale = 0;
    col.cs = field->charset();
    switch(field->real_type()) {
      case MYSQL_TYPE_YEAR:
      case MYSQL_TYPE_LONGLONG:
      case MYSQL_TYPE_BIT:
      case MYSQL_TYPE_DATE:
      case MYSQL_TYPE_NEWDATE:
      case MYSQL_TYPE_TIME:
      case MYSQL_TYPE_TIME2:
      case MYSQL_TYPE_DATETIME:
      case MYSQL_TYPE_DATETIME2:
      case MYSQL_TYPE_TIMESTAMP:
      case MYSQL_TYPE_TIMESTAMP2:
        col.kind = PA_RAW_INT;
        break;
      case MYSQL_TYPE_VAR_STRING:
      case MYSQL_TYPE_VARCHAR:
      case MYSQL_TYPE_STRING:
      case MYSQL_TYPE_TINY_BLOB:
      case MYSQL_TYPE_MEDIUM_BLOB:
      case MYSQL_TYPE_BLOB:
      case MYSQL_TYPE_LONG_BLOB:
      case MYSQL_TYPE_JSON:
      case MYSQL_TYPE_NEWDECIMAL:
      case MYSQL_TYPE_SET:
        col.kind = PA_RAW_STR;
        break;
      default:
        return warp_pa_no(__LINE__), -1;
    }
  }
  plan->cols.push_back(col);
  return (int)plan->cols.size() - 1;
}

/* the calculated value of an expression, or -1 */
static int warp_pa_add_calc(warp_pa_plan *plan, Item *item, int kind) {
  for(size_t i = 0; i < plan->calcs.size(); ++i) {
    if(plan->calcs[i].item == item && plan->calcs[i].kind == kind) return (int)i;
  }
  if(!warp_pa_can_calculate(item, plan->table)) return -1;
  /* the fraction of a decimal has WARP_PA_PART_SCALE digits (a quotient has
     more with a large div_precision_increment) */
  if(kind == PA_DEC && item->decimals > WARP_PA_PART_SCALE) return warp_pa_no(__LINE__), -1;
  warp_pa_calc calc;
  calc.item = item;
  calc.kind = kind;
  calc.cache = std::make_shared<warp_pa_cache>();
  bool ok = true;
  WalkItem(item, enum_walk::PREFIX, [&](Item *i) {
    if(i->type() == Item::FIELD_ITEM) {
      const int slot = warp_pa_add_any_col(plan, down_cast<Item_field *>(i)->field);
      if(slot < 0) {
        ok = false;
      } else if(std::find(calc.cols.begin(), calc.cols.end(), slot) == calc.cols.end()) {
        calc.cols.push_back(slot);
      }
    }
    return !ok;
  });
  if(!ok || calc.cols.empty()) return warp_pa_no(__LINE__), -1;
  plan->calcs.push_back(std::move(calc));
  return (int)plan->calcs.size() - 1;
}

/* ---------------------------------------------------------------------- */
/* the compilation of a general program                                   */
/* ---------------------------------------------------------------------- */

struct warp_pa_type {
  int kind = PA_INT;       // PA_INT, PA_DEC, PA_REAL
  int scale = 0;
  int digits = 0;          // digits before the point, at most
  bool plain = false;      // every value has exactly `scale` digits after the point in MySQL
};

struct warp_pa_general {
  warp_pa_plan *plan;
  warp_pa_prog *prog;
  int depth = 0;           // values on the stack
  int lazy = 0;            // in a part that MySQL does not evaluate for every row

  bool push(const warp_pa_gop &op, int operands) {
    depth += 1 - operands;
    if(depth > WARP_PA_STACK) return warp_pa_no(__LINE__);
    prog->gops.push_back(op);
    return true;
  }

  void use(int slot) {
    if(std::find(prog->cols.begin(), prog->cols.end(), slot) == prog->cols.end()) prog->cols.push_back(slot);
  }

  bool compile(Item *item, warp_pa_type *type) {
    const size_t gops = prog->gops.size(), pcols = prog->cols.size(), pcalcs = prog->calcs.size();
    const size_t ncols = plan->cols.size(), ncalcs = plan->calcs.size();
    const int old_depth = depth, old_lazy = lazy;
    if(native(item, type)) return true;
    prog->gops.resize(gops);
    prog->cols.resize(pcols);
    prog->calcs.resize(pcalcs);
    plan->cols.resize(ncols);
    plan->calcs.resize(ncalcs);
    depth = old_depth;
    lazy = old_lazy;
    return calculated(item, type);
  }

  /* a part of the expression that MySQL evaluates.  A decimal may have more
     digits than its type says: it is only calculated as a whole. */
  bool calculated(Item *item, warp_pa_type *type) {
    if(!warp_pa_is_number(item) || item->result_type() == DECIMAL_RESULT) return warp_pa_no(__LINE__);
    if(lazy > 0 && !warp_pa_is_quiet(item)) return warp_pa_no(__LINE__);
    const bool real = item->result_type() == REAL_RESULT;
    warp_pa_gop op;
    op.kind = warp_pa_gop::CALC;
    op.slot = warp_pa_add_calc(plan, item, real ? PA_REAL : PA_INT);
    if(op.slot < 0) return false;
    if(std::find(prog->calcs.begin(), prog->calcs.end(), op.slot) == prog->calcs.end()) {
      prog->calcs.push_back(op.slot);
    }
    op.real = real;
    type->kind = real ? PA_REAL : PA_INT;
    type->scale = 0;
    type->digits = 20;
    type->plain = true;
    return push(op, 0);
  }

  bool constant(Item *item, warp_pa_type *type) {
    warp_pa_gop op;
    op.kind = warp_pa_gop::CONSTANT;
    if(item->type() == Item::NULL_ITEM) {
      op.null = true;
      *type = warp_pa_type();
      return push(op, 0);
    }
    if(!warp_pa_is_number(item)) return warp_pa_no(__LINE__);
    type->plain = true;
    type->scale = 0;
    type->digits = 0;
    switch(item->result_type()) {
      case INT_RESULT: {
        const longlong v = item->val_int();
        op.value = item->unsigned_flag ? (warp_i128)(ulonglong)v : (warp_i128)v;
        type->kind = PA_INT;
        for(warp_i128 rest = op.value; rest != 0; rest /= 10) ++type->digits;
        break;
      }
      case REAL_RESULT:
        op.dvalue = item->val_real();
        op.real = true;
        type->kind = PA_REAL;
        break;
      default: {
        my_decimal buffer;
        my_decimal *dec = item->val_decimal(&buffer);
        if(dec == nullptr || item->null_value) {
          op.null = true;
          break;
        }
        warp_i128 whole, part;
        if(dec->frac > 18 || dec->intg > 18 || !warp_pa_split_decimal(dec, &whole, &part)) {
          return warp_pa_no(__LINE__);
        }
        type->kind = PA_DEC;
        type->scale = dec->frac;
        type->digits = dec->intg;
        op.value = whole * warp_pa_pow10(dec->frac) + part / warp_pa_pow10(WARP_PA_PART_SCALE - dec->frac);
      }
    }
    if(item->null_value) op.null = true;
    if(plan->thd->is_error()) return warp_pa_no(__LINE__);
    return push(op, 0);
  }

  /* two operands of a common scale (or both in double) */
  static bool common(const warp_pa_type &a, const warp_pa_type &b, warp_pa_gop *op, warp_pa_type *type) {
    if(a.kind == PA_REAL || b.kind == PA_REAL) {
      op->real = true;
      op->real_a = a.kind == PA_REAL;
      op->real_b = b.kind == PA_REAL;
      op->scale_a = a.scale;
      op->scale_b = b.scale;
      type->kind = PA_REAL;
      type->scale = 0;
      return true;
    }
    type->kind = a.kind == PA_DEC || b.kind == PA_DEC ? PA_DEC : PA_INT;
    type->scale = std::max(a.scale, b.scale);
    type->digits = std::max(a.digits, b.digits);
    type->plain = a.plain && b.plain && a.scale == b.scale;
    op->shift_a = warp_pa_pow10(type->scale - a.scale);
    op->shift_b = warp_pa_pow10(type->scale - b.scale);
    return type->digits + type->scale <= 37 || warp_pa_no(__LINE__);
  }

  bool compare(warp_pa_gop::Kind kind, const warp_pa_type &a, const warp_pa_type &b, Item *x, Item *y,
               warp_pa_type *type) {
    warp_pa_gop op;
    op.kind = kind;
    warp_pa_type both;
    if(!common(a, b, &op, &both)) return false;
    /* numbers with a number of digits after the point are equal for MySQL if
       they are nearly equal */
    if(op.real && x->decimals < DECIMAL_NOT_SPECIFIED && y->decimals < DECIMAL_NOT_SPECIFIED) {
      return warp_pa_no(__LINE__);
    }
    truth(type);
    return push(op, 2);
  }

  static void truth(warp_pa_type *type) {
    type->kind = PA_INT;
    type->scale = 0;
    type->digits = 1;
    type->plain = true;
  }

  /* a comparison: numbers, or a column of strings with a constant */
  bool comparison(Item_func *func, warp_pa_gop::Kind kind, Item *x, Item *y, warp_pa_type *type) {
    if(warp_pa_is_number(x) && warp_pa_is_number(y)) {
      warp_pa_type a, b;
      return compile(x, &a) && compile(y, &b) && compare(kind, a, b, x, y, type);
    }
    Item *column = x->real_item(), *value = y;
    if(column->type() != Item::FIELD_ITEM) {
      column = y->real_item();
      value = x;
      if(kind == warp_pa_gop::LT) kind = warp_pa_gop::GT;
      else if(kind == warp_pa_gop::LE) kind = warp_pa_gop::GE;
      else if(kind == warp_pa_gop::GT) kind = warp_pa_gop::LT;
      else if(kind == warp_pa_gop::GE) kind = warp_pa_gop::LE;
    }
    if(column->type() != Item::FIELD_ITEM || !value->basic_const_item() || value->type() == Item::NULL_ITEM ||
       value->result_type() != STRING_RESULT || is_temporal_type(value->data_type())) {
      return warp_pa_no(__LINE__);
    }
    Field *field = down_cast<Item_field *>(column)->field;
    if(field == nullptr || field->table != plan->table) return warp_pa_no(__LINE__);
    const int slot = warp_pa_add_col(plan, field);
    const CHARSET_INFO *cs = func->compare_collation();
    if(slot < 0 || plan->cols[slot].kind != PA_STR || cs == nullptr || plan->cols[slot].cs != cs) {
      return warp_pa_no(__LINE__);
    }
    String buffer;
    String *text = value->val_str(&buffer);
    if(text == nullptr) return warp_pa_no(__LINE__);
    String converted;
    uint errors = 0;
    if(converted.copy(text->ptr(), text->length(), text->charset(), cs, &errors) || errors != 0) {
      return warp_pa_no(__LINE__);
    }
    warp_pa_gop op;
    op.kind = warp_pa_gop::STRING;
    op.compare = kind;
    op.slot = slot;
    op.text.assign(converted.ptr(), converted.length());
    op.cs = cs;
    use(slot);
    truth(type);
    return push(op, 0);
  }

  bool negate(bool negated, warp_pa_type *type) {
    if(!negated) return true;
    warp_pa_gop op;
    op.kind = warp_pa_gop::NOT;
    truth(type);
    return push(op, 1);
  }

  /* the value of a CASE, IF or COALESCE is one of its operands: they get a
     common scale */
  bool select(warp_pa_gop::Kind kind, int operands, const warp_pa_type &a, const warp_pa_type &b,
              warp_pa_type *type) {
    warp_pa_gop op;
    op.kind = kind;
    return common(a, b, &op, type) && push(op, operands);
  }

  /* the type of a value of a CASE: NULL has every type */
  bool value(Item *item, warp_pa_type *type) {
    if(item->type() != Item::NULL_ITEM && !warp_pa_is_number(item)) return warp_pa_no(__LINE__);
    return compile(item, type);
  }

  bool native(Item *item, warp_pa_type *type) {
    Item *real = item->real_item();
    if(real->type() == Item::FIELD_ITEM) {
      Field *field = down_cast<Item_field *>(real)->field;
      if(field == nullptr || field->table != plan->table) return warp_pa_no(__LINE__);
      const int slot = warp_pa_add_col(plan, field);
      if(slot < 0) return false;
      const warp_pa_col &col = plan->cols[slot];
      if(col.kind != PA_INT && col.kind != PA_DEC && col.kind != PA_REAL) return warp_pa_no(__LINE__);
      warp_pa_gop op;
      op.kind = warp_pa_gop::COLUMN;
      op.slot = slot;
      op.real = col.kind == PA_REAL;
      use(slot);
      type->kind = col.kind;
      type->scale = col.kind == PA_DEC ? col.scale : 0;
      type->digits = col.kind == PA_DEC
                         ? (int)static_cast<Field_new_decimal *>(field)->precision - col.scale
                         : field->real_type() == MYSQL_TYPE_TINY ? 3 : field->real_type() == MYSQL_TYPE_SHORT ? 5
                         : field->real_type() == MYSQL_TYPE_INT24 ? 8 : field->real_type() == MYSQL_TYPE_LONG ? 10 : 20;
      type->plain = true;
      return push(op, 0);
    }
    if(real->basic_const_item()) return constant(real, type);
    if(real->type() == Item::COND_ITEM) {
      Item_cond *cond = down_cast<Item_cond *>(real);
      warp_pa_gop op;
      if(cond->functype() == Item_func::COND_AND_FUNC) op.kind = warp_pa_gop::AND;
      else if(cond->functype() == Item_func::COND_OR_FUNC) op.kind = warp_pa_gop::OR;
      else return warp_pa_no(__LINE__);
      List_iterator_fast<Item> it(*cond->argument_list());
      bool first = true;
      for(Item *part = it++; part != nullptr; part = it++) {
        warp_pa_type t;
        if(!first) ++lazy;
        if(!warp_pa_is_number(part) || !compile(part, &t)) return false;
        if(!first) --lazy;
        warp_pa_gop is;
        is.kind = warp_pa_gop::TRUTH;
        is.real = t.kind == PA_REAL;
        if(!push(is, 1)) return false;
        if(!first && !push(op, 2)) return false;
        first = false;
      }
      truth(type);
      return !first;
    }
    if(real->type() != Item::FUNC_ITEM) return warp_pa_no(__LINE__);
    Item_func *func = down_cast<Item_func *>(real);
    Item **args = func->arguments();
    switch(func->functype()) {
      case Item_func::EQ_FUNC: return comparison(func, warp_pa_gop::EQ, args[0], args[1], type);
      case Item_func::NE_FUNC: return comparison(func, warp_pa_gop::NE, args[0], args[1], type);
      case Item_func::LT_FUNC: return comparison(func, warp_pa_gop::LT, args[0], args[1], type);
      case Item_func::LE_FUNC: return comparison(func, warp_pa_gop::LE, args[0], args[1], type);
      case Item_func::GT_FUNC: return comparison(func, warp_pa_gop::GT, args[0], args[1], type);
      case Item_func::GE_FUNC: return comparison(func, warp_pa_gop::GE, args[0], args[1], type);
      case Item_func::BETWEEN: {
        warp_pa_gop op;
        op.kind = warp_pa_gop::AND;
        if(!comparison(func, warp_pa_gop::GE, args[0], args[1], type) ||
           !comparison(func, warp_pa_gop::LE, args[0], args[2], type) || !push(op, 2)) {
          return false;
        }
        truth(type);
        return negate(down_cast<Item_func_between *>(func)->negated, type);
      }
      case Item_func::IN_FUNC: {
        if(func->argument_count() > 33) return warp_pa_no(__LINE__);
        warp_pa_gop op;
        op.kind = warp_pa_gop::OR;
        for(uint k = 1; k < func->argument_count(); ++k) {
          if(!args[k]->basic_const_item() || !comparison(func, warp_pa_gop::EQ, args[0], args[k], type) ||
             (k > 1 && !push(op, 2))) {
            return false;
          }
        }
        truth(type);
        return negate(down_cast<Item_func_in *>(func)->negated, type);
      }
      case Item_func::NOT_FUNC: {
        warp_pa_type t;
        if(!warp_pa_is_number(args[0]) || !compile(args[0], &t)) return false;
        warp_pa_gop is;
        is.kind = warp_pa_gop::TRUTH;
        is.real = t.kind == PA_REAL;
        return push(is, 1) && negate(true, type);
      }
      case Item_func::ISNULL_FUNC:
      case Item_func::ISNOTNULL_FUNC: {
        warp_pa_type t;
        if(!warp_pa_is_number(args[0]) || !compile(args[0], &t)) return false;
        warp_pa_gop op;
        op.kind = warp_pa_gop::ISNULL;
        truth(type);
        return push(op, 1) && negate(func->functype() == Item_func::ISNOTNULL_FUNC, type);
      }
      case Item_func::IF_FUNC: {
        warp_pa_type c, a, b;
        if(!warp_pa_is_number(args[0]) || !compile(args[0], &c)) return false;
        warp_pa_gop is;
        is.kind = warp_pa_gop::TRUTH;
        is.real = c.kind == PA_REAL;
        if(!push(is, 1)) return false;
        ++lazy;
        if(!value(args[1], &a) || !value(args[2], &b)) return false;
        --lazy;
        return select(warp_pa_gop::SELECT, 3, a, b, type) && has_type(func, type);
      }
      case Item_func::CASE_FUNC: {
        Item_func_case *c = down_cast<Item_func_case *>(func);
        if(c->get_first_expr_num() != -1) return warp_pa_no(__LINE__);
        const bool has_else = c->get_else_expr_num() != -1;
        const uint pairs = (func->argument_count() - (has_else ? 1 : 0)) / 2;
        if(pairs > 8) return warp_pa_no(__LINE__);
        /* (condition, value) ..., else: selected from the last to the first */
        std::vector<warp_pa_type> types(pairs);
        for(uint k = 0; k < pairs; ++k) {
          warp_pa_type t;
          if(k > 0) ++lazy;
          if(!warp_pa_is_number(args[2 * k]) || !compile(args[2 * k], &t)) return false;
          if(k > 0) --lazy;
          warp_pa_gop is;
          is.kind = warp_pa_gop::TRUTH;
          is.real = t.kind == PA_REAL;
          if(!push(is, 1)) return false;
          ++lazy;
          if(!value(args[2 * k + 1], &types[k])) return false;
          --lazy;
        }
        warp_pa_type rest;
        if(has_else) {
          ++lazy;
          if(!value(args[func->argument_count() - 1], &rest)) return false;
          --lazy;
        } else {
          warp_pa_gop op;
          op.kind = warp_pa_gop::CONSTANT;
          op.null = true;
          if(!push(op, 0)) return false;
        }
        for(uint k = pairs; k-- > 0;) {
          warp_pa_type t;
          if(!select(warp_pa_gop::SELECT, 3, types[k], rest, &t)) return false;
          rest = t;
        }
        *type = rest;
        return has_type(func, type);
      }
      default:
        break;
    }
    if(dynamic_cast<Item_func_coalesce *>(func) != nullptr) {
      warp_pa_type all;
      if(!value(args[0], &all)) return false;
      for(uint k = 1; k < func->argument_count(); ++k) {
        warp_pa_type t, both;
        ++lazy;
        if(!value(args[k], &t)) return false;
        --lazy;
        if(!select(warp_pa_gop::COALESCE, 2, all, t, &both)) return false;
        all = both;
      }
      *type = all;
      return has_type(func, type);
    }
    return arithmetic(func, type);
  }

  /* the values of a CASE are integers if MySQL says so */
  static bool has_type(Item_func *func, const warp_pa_type *type) {
    switch(func->result_type()) {
      case INT_RESULT: return type->kind == PA_INT || warp_pa_no(__LINE__);
      case DECIMAL_RESULT: return type->kind != PA_REAL || warp_pa_no(__LINE__);
      case REAL_RESULT: return type->kind == PA_REAL || warp_pa_no(__LINE__);
      default: return warp_pa_no(__LINE__);
    }
  }

  bool arithmetic(Item_func *func, warp_pa_type *type) {
    warp_pa_gop op;
    if(dynamic_cast<Item_func_plus *>(func) != nullptr) op.kind = warp_pa_gop::ADD;
    else if(dynamic_cast<Item_func_minus *>(func) != nullptr) op.kind = warp_pa_gop::SUB;
    else if(dynamic_cast<Item_func_mul *>(func) != nullptr) op.kind = warp_pa_gop::MUL;
    else if(dynamic_cast<Item_func_div *>(func) != nullptr) op.kind = warp_pa_gop::DIV;
    else if(dynamic_cast<Item_func_mod *>(func) != nullptr) op.kind = warp_pa_gop::MOD;
    else return warp_pa_no(__LINE__);
    if(func->argument_count() != 2 || !warp_pa_is_number(func)) return warp_pa_no(__LINE__);
    Item **args = func->arguments();
    if(!warp_pa_is_number(args[0]) || !warp_pa_is_number(args[1])) return warp_pa_no(__LINE__);
    warp_pa_type a, b;
    if(!compile(args[0], &a) || !compile(args[1], &b)) return false;
    if(func->result_type() == REAL_RESULT) {
      op.real = true;
      op.real_a = a.kind == PA_REAL;
      op.real_b = b.kind == PA_REAL;
      op.scale_a = a.scale;
      op.scale_b = b.scale;
      type->kind = PA_REAL;
      type->scale = 0;
      return op.kind != warp_pa_gop::MOD ? push(op, 2) : warp_pa_no(__LINE__);
    }
    if(a.kind == PA_REAL || b.kind == PA_REAL) return warp_pa_no(__LINE__);
    if(func->result_type() == INT_RESULT) {
      if(a.kind != PA_INT || b.kind != PA_INT || op.kind == warp_pa_gop::DIV) return warp_pa_no(__LINE__);
      op.bigint = true;
      op.is_unsigned = func->unsigned_flag;
      type->kind = PA_INT;
      type->scale = 0;
      type->digits = 20;
      type->plain = true;
      return push(op, 2);
    }
    type->kind = PA_DEC;
    switch(op.kind) {
      case warp_pa_gop::MUL:
        type->scale = a.scale + b.scale;
        type->digits = a.digits + b.digits;
        type->plain = a.plain && b.plain;
        if(type->scale > 30) return warp_pa_no(__LINE__);
        break;
      case warp_pa_gop::DIV: {
        /* MySQL cuts the quotient after a number of digits that is a multiple of
           nine (do_div_mod in mysys/decimal.cc) and rounds it to the digits of
           the type (Item_func_numhybrid::val_decimal) */
        if(!a.plain || !b.plain) return warp_pa_no(__LINE__);
        const auto up = [](int n) { return (n + 8) / 9 * 9; };
        const int fa = up(a.scale), fb = up(b.scale);
        const int more = std::max(0, (int)plan->thd->variables.div_precincrement - (fa - a.scale) - (fb - b.scale));
        const int cut = up(fa + fb + more);
        type->scale = func->decimals;
        type->digits = a.digits + b.scale;
        type->plain = false;   // 0 / x has no digits after the point
        if(type->scale > WARP_PA_PART_SCALE || cut < type->scale) return warp_pa_no(__LINE__);
        /* one more digit tells how to round, if there is one */
        op.round = cut > type->scale;
        const int digits = type->scale + (op.round ? 1 : 0) - a.scale + b.scale;
        if(digits < 0 || a.digits + a.scale + digits > 38) return warp_pa_no(__LINE__);
        op.shift_a = warp_pa_pow10(digits);
        break;
      }
      case warp_pa_gop::MOD:
        return warp_pa_no(__LINE__);
      default:
        type->scale = std::max(a.scale, b.scale);
        type->digits = std::max(a.digits, b.digits) + 1;
        type->plain = a.plain && b.plain;
        op.shift_a = warp_pa_pow10(type->scale - a.scale);
        op.shift_b = warp_pa_pow10(type->scale - b.scale);
    }
    if(type->digits + type->scale > 38) return warp_pa_no(__LINE__);
    return push(op, 2);
  }
};

#endif /* WARP_PA_EXPR_H */
