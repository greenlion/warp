/* ALTER TABLE in place: columns are added, dropped and moved without copying
   the table.

   The columns of a WARP table are files in the directories of its
   partitions, named after the position of the column in the table: c3 is
   the fourth column, n3 its NULL markers (if the column can be NULL), and
   c3.sp, c3.idx and so on are the other files of the column.  The metadata
   of a partition (-part.txt) lists the columns.  So

   - a column that is added is a new file in every partition, with the same
     value for every row: the default of the column, or NULL
   - a column that is dropped is files that are removed
   - the columns after the one that is added or dropped have another
     position, their files are renamed

   and the metadata of every partition, and of the table, is written again.

   The work is done in two steps.

   Build (ha_warp::inplace_alter_table).  The files of the new columns are
   written to every partition under a name that nothing reads:

     ~alter~~c5        the file c5 of the new column

   The table is read and written by the other connections meanwhile, with
   its old definition: the server holds a metadata lock that allows that.
   The rows that are written meanwhile have no value in the new files, the
   commit adds them.  The purge and the merge of partitions leave the table
   alone (warp_altering_tables).

   Commit (ha_warp::commit_inplace_alter_table).  The server holds the
   exclusive metadata lock: no statement uses the table.  The files of the
   new columns of the partitions that were written to after they were built
   are written again.  Then, in every directory,

   A. the files that change are given a name that says what they were and
      what they become:

        ~alter~c5~c6      the file c5, which becomes c6
        ~alter~c4~        the file c4, which is removed
        ~alter~~c5        a new file c5
        ~alter~-part.txt~ the old metadata
        ~alter~~-part.txt the new metadata

   B. the files get their new names, the new metadata first.  The files that
      are removed, and the old metadata, keep the name that A gave them.

   The commit record is written to the log (see below), and

   C. the files that are removed, and the old metadata, are deleted.

   Until the commit record is written every directory can be put back as it
   was, whatever was done to it, by looking at the names of its files and at
   the new positions of the columns, which the log has
   (warp_alter_finish_dir).  After it, only C is left to do.

   The log.  The ALTER has a transaction id and a transaction log,
   <id>.txlog in the data directory, like the transactions that change
   rows.  Its first record (alter_marker) names the table and has the new
   positions of its columns; it is written before anything else is.  The
   commit record (alter_commit_marker) follows when every file has its new
   name, and the log is removed when the change is complete or undone.  An
   ALTER that fails or is killed is undone by the statement.  When the
   server starts, the logs that it finds are those of the statements that
   did not end (warp_alter_recover_log): an ALTER without a commit record is
   undone, the files that an ALTER with a commit record left are deleted.

   The engine does not have atomic DDL: the data dictionary of the server is
   changed after the engine committed.  A server that stops between the two
   has the new files and the old definition of the table. */
#ifndef WARP_ALTER_H
#define WARP_ALTER_H

#include <filesystem>
#include <fstream>
#include <sstream>
#include "sql/create_field.h"

static const char *const warp_alter_prefix = "~alter~";
static const size_t warp_alter_prefix_len = 7;

/* The positions of the columns of a table before and after the ALTER */
struct warp_alter_positions {
  /* the new position of every column of the table, -1 if it is dropped */
  std::vector<int> new_position;
  /* the old position of every column of the new definition, -1 if it is
     added */
  std::vector<int> old_position;

  void set(const std::vector<int> &positions, uint32_t new_count) {
    new_position = positions;
    old_position.assign(new_count, -1);
    for(size_t k = 0; k < new_position.size(); ++k) {
      const int to = new_position[k];
      if(to >= 0 && (size_t)to < old_position.size()) old_position[to] = (int)k;
    }
  }
  /* is a file of the column at this position of the new definition a file
     that the ALTER put there (a new column, or one that had another
     position)? */
  bool is_target(uint64_t position) const {
    return position < old_position.size() && old_position[position] != (int)position;
  }
};

struct warp_alter_ctx {
  std::string data_dir;
  /* next to the data directory, FastBit does not see it as a partition */
  std::string stage_dir;
  std::string log_name;
  int log_fd = -1;
  warp_alter_positions positions;
  /* the columns that are added, by their new position */
  std::vector<uint> added;
  /* the metadata of the new definition of the table: the file of an empty
     table, and what follows its header (the columns) */
  std::string table_meta;
  std::string columns_meta;
  std::string column_count;
  /* a partition of one row with the values of the new columns */
  std::unique_ptr<ibis::part> seed;
  /* the directories with the files of the new columns, by the number of
     rows that they have */
  std::map<uint64_t, std::string> built;
  /* the partitions that have the files of the new columns, and for how
     many rows */
  std::map<std::string, uint64_t> staged;
  bool registered = false;
};

/* the directories of the partitions of a table */
static std::vector<std::string> warp_alter_partition_dirs(const std::string &data_dir) {
  std::vector<std::string> dirs;
  std::error_code ec;
  for(const auto &entry : std::filesystem::directory_iterator(data_dir, ec)) {
    uint64_t number;
    std::error_code ec2;
    if(entry.is_directory(ec2) &&
       warp_partition_number(entry.path().filename().c_str(), number)) {
      dirs.push_back(data_dir + "/" + entry.path().filename().string());
    }
  }
  std::sort(dirs.begin(), dirs.end());
  return dirs;
}

static bool warp_alter_read_file(const std::string &file, std::string &out) {
  std::ifstream in(file, std::ios::binary);
  if(!in) return false;
  std::ostringstream content;
  content << in.rdbuf();
  out = content.str();
  return !in.bad();
}

/* writes a file and makes it durable */
static bool warp_alter_write_file(const std::string &file, const std::string &content) {
  const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0660);
  if(fd < 0) return false;
  size_t done = 0;
  bool ok = true;
  while(ok && done < content.size()) {
    const ssize_t n = ::write(fd, content.data() + done, content.size() - done);
    if(n <= 0) {
      ok = false;
    } else {
      done += (size_t)n;
    }
  }
  if(ok && fsync(fd) != 0) ok = false;
  ::close(fd);
  return ok;
}

/* The metadata of a partition is a header, which ends with the line
   END HEADER, and the columns.  Returns the header (with that line) and
   what follows it. */
static bool warp_alter_split_meta(const std::string &meta, std::string &header,
                                  std::string &columns) {
  const size_t at = meta.find("END HEADER");
  if(at == std::string::npos) return false;
  size_t end = meta.find('\n', at);
  end = end == std::string::npos ? meta.size() : end + 1;
  header = meta.substr(0, end);
  columns = meta.substr(end);
  return true;
}

/* the value of a line "name = value" of the header, empty if there is none */
static std::string warp_alter_header_value(const std::string &header, const char *name) {
  const std::string key = std::string("\n") + name + " = ";
  const size_t at = header.find(key);
  if(at == std::string::npos) return std::string();
  const size_t begin = at + key.size();
  const size_t end = header.find('\n', begin);
  return header.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
}

static bool warp_alter_set_header_value(std::string &header, const char *name,
                                        const std::string &value) {
  const std::string key = std::string("\n") + name + " = ";
  const size_t at = header.find(key);
  if(at == std::string::npos) return false;
  const size_t begin = at + key.size();
  size_t end = header.find('\n', begin);
  if(end == std::string::npos) end = header.size();
  header.replace(begin, end - begin, value);
  return true;
}

/* the rows of a partition, from its metadata.  The caller holds the lock of
   the partition. */
static bool warp_alter_partition_rows(const std::string &part_dir, uint64_t &rows) {
  std::string meta, header, columns;
  if(!warp_alter_read_file(part_dir + "/-part.txt", meta) ||
     !warp_alter_split_meta(meta, header, columns)) {
    return false;
  }
  const std::string value = warp_alter_header_value(header, "Number_of_rows");
  if(value.empty()) return false;
  rows = strtoull(value.c_str(), nullptr, 10);
  return true;
}

/* A file of a column: c or n, the position of the column, and nothing or a
   dot and the rest of the name (c12, n3, c12.sp, c12.idx).  Returns the
   position and where the rest of the name starts. */
static bool warp_alter_column_file(const std::string &name, uint64_t &position,
                                   size_t &rest) {
  if(name.size() < 2 || (name[0] != 'c' && name[0] != 'n') ||
     name[1] < '0' || name[1] > '9') {
    return false;
  }
  size_t i = 1;
  position = 0;
  while(i < name.size() && name[i] >= '0' && name[i] <= '9') {
    position = position * 10 + (uint64_t)(name[i] - '0');
    ++i;
  }
  if(i < name.size() && name[i] != '.') return false;
  rest = i;
  return true;
}

/* the old and the new name of a file that the ALTER named, ~alter~old~new */
static bool warp_alter_parse_name(const std::string &name, std::string &from,
                                  std::string &to) {
  if(name.compare(0, warp_alter_prefix_len, warp_alter_prefix) != 0) return false;
  const size_t sep = name.find('~', warp_alter_prefix_len);
  if(sep == std::string::npos) return false;
  from = name.substr(warp_alter_prefix_len, sep - warp_alter_prefix_len);
  to = name.substr(sep + 1);
  return true;
}

static void warp_alter_sync_dir(const std::string &dir) {
  const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if(fd >= 0) {
    if(fsync(fd) != 0) {
      sql_print_error("WARP: could not sync %s: %s", dir.c_str(), strerror(errno));
    }
    ::close(fd);
  }
}

enum warp_alter_finish {
  /* B: the files get their new names */
  WARP_ALTER_APPLY,
  /* C: the files that the ALTER removed are deleted */
  WARP_ALTER_CLEAN,
  /* the directory is put back as it was */
  WARP_ALTER_UNDO
};

static bool warp_alter_unlink(const std::string &file) {
  if(unlink(file.c_str()) != 0 && errno != ENOENT) {
    sql_print_error("WARP: could not remove %s: %s", file.c_str(), strerror(errno));
    return false;
  }
  return true;
}

static bool warp_alter_rename(const std::string &dir, const std::string &from,
                              const std::string &to) {
  if(rename((dir + "/" + from).c_str(), (dir + "/" + to).c_str()) != 0) {
    sql_print_error("WARP: could not rename %s/%s to %s: %s", dir.c_str(), from.c_str(),
                    to.c_str(), strerror(errno));
    return false;
  }
  return true;
}

/* the names of the files of a directory that the ALTER named (~alter~...),
   or of the other files */
static std::vector<std::string> warp_alter_list(const std::string &dir, bool named) {
  std::vector<std::string> names;
  std::error_code ec;
  for(const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
    std::error_code ec2;
    if(!entry.is_regular_file(ec2)) continue;
    const std::string name = entry.path().filename().string();
    if((name.compare(0, warp_alter_prefix_len, warp_alter_prefix) == 0) == named) {
      names.push_back(name);
    }
  }
  return names;
}

/* Does one of the steps of an ALTER, or undoes all of them, in a directory
   (of a partition, or the data directory of a table), see the top of the
   file.  Every one of them can be done again after it was interrupted.
   Returns false if a file could not be renamed or removed. */
static bool warp_alter_finish_dir(const std::string &dir, warp_alter_finish what,
                                  const warp_alter_positions &positions) {
  const std::string old_meta = std::string(warp_alter_prefix) + "-part.txt~";
  const std::string new_meta = std::string(warp_alter_prefix) + "~-part.txt";
  struct stat st;
  bool ok = true;
  if(what == WARP_ALTER_APPLY) {
    /* The new metadata first, and it is on disk before a file has its new
       name: a directory with the new metadata and the old one is a
       directory in which every file that changes was named (A is
       complete), which is what the undo relies on. */
    if(stat((dir + "/" + new_meta).c_str(), &st) == 0) {
      if(!warp_alter_rename(dir, new_meta, "-part.txt")) return false;
      warp_alter_sync_dir(dir);
    }
    for(const std::string &name : warp_alter_list(dir, true)) {
      std::string from, to;
      if(warp_alter_parse_name(name, from, to) && !to.empty() &&
         !warp_alter_rename(dir, name, to)) {
        ok = false;
      }
    }
    warp_alter_sync_dir(dir);
    return ok;
  }
  if(what == WARP_ALTER_UNDO &&
     stat((dir + "/" + old_meta).c_str(), &st) == 0 &&
     stat((dir + "/-part.txt").c_str(), &st) == 0) {
    /* B was started: the new metadata goes away, and the files that have
       their new name get the name that A gave them back (the files of a new
       column are deleted) */
    if(!warp_alter_unlink(dir + "/-part.txt")) ok = false;
    for(const std::string &name : warp_alter_list(dir, false)) {
      uint64_t position;
      size_t rest;
      if(!warp_alter_column_file(name, position, rest) || !positions.is_target(position)) {
        continue;
      }
      const int old_position = positions.old_position[position];
      if(old_position < 0) {
        if(!warp_alter_unlink(dir + "/" + name)) ok = false;
      } else if(!warp_alter_rename(dir, name,
                                   std::string(warp_alter_prefix) + name[0] +
                                   std::to_string(old_position) + name.substr(rest) +
                                   "~" + name)) {
        ok = false;
      }
    }
    warp_alter_sync_dir(dir);
  }
  const std::vector<std::string> names = warp_alter_list(dir, true);
  if(names.empty()) return ok;
  for(const std::string &name : names) {
    std::string from, to;
    const bool parsed = warp_alter_parse_name(name, from, to);
    /* undo: the old name.  clean: what has no new name is deleted (a file
       that still has one gets it) */
    const std::string &target = what == WARP_ALTER_UNDO ? from : to;
    if(!parsed || target.empty() ||
       /* a file that was still being written */
       (target.size() > 4 && target.compare(target.size() - 4, 4, ".tmp") == 0)) {
      if(!warp_alter_unlink(dir + "/" + name)) ok = false;
    } else if(!warp_alter_rename(dir, name, target)) {
      ok = false;
    }
  }
  warp_alter_sync_dir(dir);
  return ok;
}

/* does a step of an ALTER, or undoes them, in all the directories of a
   table */
static bool warp_alter_finish_table(const std::string &data_dir, warp_alter_finish what,
                                    const warp_alter_positions &positions) {
  bool ok = true;
  struct stat st;
  if(stat(data_dir.c_str(), &st) != 0) return true;
  for(const std::string &dir : warp_alter_partition_dirs(data_dir)) {
    if(!warp_alter_finish_dir(dir, what, positions)) ok = false;
  }
  if(!warp_alter_finish_dir(data_dir, what, positions)) ok = false;
  return ok;
}

/* The log of an ALTER: alter_marker, the length of the name of the data
   directory of the table and the name, the number of columns of the table
   and their new positions, and the number of columns of the new definition.
   It is on disk before the ALTER changes anything. */
static bool warp_alter_open_log(warp_alter_ctx *ctx) {
  ctx->log_name = std::to_string(warp_state->get_next_trx_id()) + ".txlog";
  ctx->log_fd = ::open(ctx->log_name.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0660);
  if(ctx->log_fd < 0) return false;
  const uint32_t length = (uint32_t)ctx->data_dir.size();
  std::string record(1, alter_marker);
  record.append((const char *)&length, sizeof(length));
  record.append(ctx->data_dir);
  const uint32_t old_count = (uint32_t)ctx->positions.new_position.size();
  record.append((const char *)&old_count, sizeof(old_count));
  for(int to : ctx->positions.new_position) {
    const int32_t value = to;
    record.append((const char *)&value, sizeof(value));
  }
  const uint32_t new_count = (uint32_t)ctx->positions.old_position.size();
  record.append((const char *)&new_count, sizeof(new_count));
  if(::write(ctx->log_fd, record.data(), record.size()) != (ssize_t)record.size() ||
     fsync(ctx->log_fd) != 0) {
    return false;
  }
  warp_alter_sync_dir(".");
  return true;
}

/* every file has its new name: the change is not undone from now on */
static bool warp_alter_log_commit(warp_alter_ctx *ctx) {
  return ctx->log_fd >= 0 &&
         ::write(ctx->log_fd, &alter_commit_marker, 1) == 1 &&
         fsync(ctx->log_fd) == 0;
}

static void warp_alter_close_log(warp_alter_ctx *ctx) {
  if(ctx->log_fd >= 0) {
    ::close(ctx->log_fd);
    ctx->log_fd = -1;
  }
  if(!ctx->log_name.empty()) {
    if(unlink(ctx->log_name.c_str()) != 0 && errno != ENOENT) {
      sql_print_error("WARP: could not remove transaction log %s", ctx->log_name.c_str());
    }
    ctx->log_name.clear();
  }
}

/* Called when the server starts, before the transaction logs are removed:
   the ALTERs that the logs describe did not end.  They are undone, or what
   they left is deleted if they were committed. */
static void warp_alter_recover_log(const char *log_name) {
  FILE *log = fopen(log_name, "rb");
  if(log == NULL) return;
  char marker = 0;
  uint32_t length = 0;
  uint32_t old_count = 0;
  uint32_t new_count = 0;
  std::string data_dir;
  std::vector<int> new_position;
  bool is_alter = fread(&marker, 1, 1, log) == 1 && marker == alter_marker &&
                  fread(&length, sizeof(length), 1, log) == 1 && length > 0 &&
                  length < 65536;
  if(is_alter) {
    data_dir.resize(length);
    is_alter = fread(&data_dir[0], 1, length, log) == length &&
               fread(&old_count, sizeof(old_count), 1, log) == 1 && old_count <= 65536;
  }
  for(uint32_t k = 0; is_alter && k < old_count; ++k) {
    int32_t to = -1;
    is_alter = fread(&to, sizeof(to), 1, log) == 1;
    new_position.push_back(to);
  }
  if(is_alter) {
    is_alter = fread(&new_count, sizeof(new_count), 1, log) == 1 && new_count <= 65536;
  }
  if(!is_alter) {
    /* the log of a transaction, or a log that was not written whole: the
       ALTER had not changed anything */
    fclose(log);
    return;
  }
  const bool committed = fread(&marker, 1, 1, log) == 1 && marker == alter_commit_marker;
  fclose(log);
  warp_alter_positions positions;
  positions.set(new_position, new_count);
  const bool ok = warp_alter_finish_table(
      data_dir, committed ? WARP_ALTER_CLEAN : WARP_ALTER_UNDO, positions);
  std::error_code ec;
  std::filesystem::remove_all(data_dir + ".alter", ec);
  if(ok) {
    sql_print_information("WARP: the ALTER TABLE of %s that did not end was %s",
                          data_dir.c_str(), committed ? "completed" : "undone");
  } else {
    sql_print_error("WARP: the ALTER TABLE of %s that did not end could not be %s",
                    data_dir.c_str(), committed ? "completed" : "undone");
  }
}

/* The values of a column of the seed partition (one row), for the rows of a
   partition */
static bool warp_alter_fill_column(const ibis::column *col, uint32_t rows,
                                   ibis::tablex *writer) {
  ibis::bitvector one;
  one.set(1, 1);
  const char *name = col->name();
#define WARP_ALTER_FILL(TYPE, SELECT)                                        \
  {                                                                          \
    std::unique_ptr<ibis::array_t<TYPE>> v(col->SELECT(one));                \
    if(!v || v->size() != 1) return false;                                   \
    std::vector<TYPE> all(rows, (*v)[0]);                                    \
    return writer->append(name, 0, rows, all.data()) == 0;                   \
  }
  switch(col->type()) {
    case ibis::BYTE:
      WARP_ALTER_FILL(signed char, selectBytes)
    case ibis::UBYTE:
      WARP_ALTER_FILL(unsigned char, selectUBytes)
    case ibis::SHORT:
      WARP_ALTER_FILL(int16_t, selectShorts)
    case ibis::USHORT:
      WARP_ALTER_FILL(uint16_t, selectUShorts)
    case ibis::INT:
      WARP_ALTER_FILL(int32_t, selectInts)
    case ibis::UINT:
      WARP_ALTER_FILL(uint32_t, selectUInts)
    case ibis::LONG:
      WARP_ALTER_FILL(int64_t, selectLongs)
    case ibis::ULONG:
      WARP_ALTER_FILL(uint64_t, selectULongs)
    case ibis::FLOAT:
      WARP_ALTER_FILL(float, selectFloats)
    case ibis::DOUBLE:
      WARP_ALTER_FILL(double, selectDoubles)
    case ibis::TEXT:
    case ibis::CATEGORY: {
      std::unique_ptr<std::vector<std::string>> v(col->selectStrings(one));
      if(!v || v->size() != 1) return false;
      std::vector<std::string> all(rows, (*v)[0]);
      return writer->append(name, 0, rows, &all) == 0;
    }
    default:
      return false;
  }
#undef WARP_ALTER_FILL
}

/* The directory with the files of the new columns for a partition of that
   many rows, which is made if there is none.  Empty if it could not be
   made. */
static std::string warp_alter_build(warp_alter_ctx *ctx, uint64_t rows) {
  const auto found = ctx->built.find(rows);
  if(found != ctx->built.end()) return found->second;
  const std::string dir = ctx->stage_dir + "/n" + std::to_string(rows);
  try {
    std::unique_ptr<ibis::tablex> writer(ibis::tablex::create());
    std::vector<const ibis::column *> cols;
    for(uint position : ctx->added) {
      for(const char *kind : {"c", "n"}) {
        const std::string name = kind + std::to_string(position);
        const ibis::column *col = ctx->seed->getColumn(name.c_str());
        if(col == nullptr) {
          /* a column that can not be NULL has no NULL markers */
          if(kind[0] == 'n') continue;
          return std::string();
        }
        if(writer->addColumn(col->name(), col->type(), col->description(),
                             col->indexSpec()) != 0) {
          return std::string();
        }
        cols.push_back(col);
      }
    }
    for(const ibis::column *col : cols) {
      if(!warp_alter_fill_column(col, (uint32_t)rows, writer.get())) {
        return std::string();
      }
    }
    writer->setPartitionMax((uint32_t)rows);
    if(writer->write(dir.c_str(), "alter") != (int)rows) {
      return std::string();
    }
  } catch(...) {
    return std::string();
  }
  ctx->built[rows] = dir;
  return dir;
}

/* Puts the files of the new columns, for that many rows, in the directory
   of a partition: ~alter~~c5 for the file c5.  The files that are there for
   another number of rows are replaced. */
static bool warp_alter_stage_partition(warp_alter_ctx *ctx, const std::string &part_dir,
                                       uint64_t rows) {
  const auto staged = ctx->staged.find(part_dir);
  if(staged != ctx->staged.end() && staged->second == rows) return true;
  /* the files of another number of rows */
  if(staged != ctx->staged.end()) {
    std::error_code ec;
    for(const auto &entry : std::filesystem::directory_iterator(part_dir, ec)) {
      const std::string name = entry.path().filename().string();
      std::string from, to;
      if(warp_alter_parse_name(name, from, to) && from.empty() && to != "-part.txt") {
        std::error_code ec2;
        std::filesystem::remove(entry.path(), ec2);
      }
    }
    ctx->staged.erase(part_dir);
  }
  /* a partition without rows has no files */
  if(rows > 0 && !ctx->added.empty()) {
    const std::string built = warp_alter_build(ctx, rows);
    if(built.empty()) return false;
    std::error_code ec;
    for(const auto &entry : std::filesystem::directory_iterator(built, ec)) {
      const std::string name = entry.path().filename().string();
      uint64_t position;
      size_t rest;
      if(!warp_alter_column_file(name, position, rest)) continue;
      /* The file is copied (the files of a partition are appended to later)
         under a name that the syncer of warp_sync_commit = OFF leaves alone,
         and is durable when it has its name */
      const std::string target = part_dir + "/" + warp_alter_prefix + "~" + name;
      const std::string tmp = target + ".tmp";
      std::error_code ec2;
      std::filesystem::copy_file(entry.path(), tmp,
                                 std::filesystem::copy_options::overwrite_existing, ec2);
      if(ec2 || ibis::zfile::makeDurable(tmp.c_str()) < 0 ||
         rename(tmp.c_str(), target.c_str()) != 0) {
        return false;
      }
    }
    if(ec) return false;
  }
  ctx->staged[part_dir] = rows;
  return true;
}

/* A (see the top of the file): the files of a directory that change get the
   names that say what they become, and the new metadata is written. */
static bool warp_alter_prepare_dir(warp_alter_ctx *ctx, const std::string &dir,
                                   const std::string &new_meta) {
  if(!warp_alter_write_file(dir + "/" + warp_alter_prefix + "~-part.txt", new_meta)) {
    return false;
  }
  std::vector<std::string> names;
  std::error_code ec;
  for(const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
    std::error_code ec2;
    if(entry.is_regular_file(ec2)) names.push_back(entry.path().filename().string());
  }
  if(ec) return false;
  for(const std::string &name : names) {
    std::string target;
    uint64_t position;
    size_t rest;
    if(warp_alter_column_file(name, position, rest) &&
       position < ctx->positions.new_position.size()) {
      const int to = ctx->positions.new_position[position];
      if(to < 0) {
        target = std::string(warp_alter_prefix) + name + "~";
      } else if((uint64_t)to != position) {
        target = std::string(warp_alter_prefix) + name + "~" + name[0] +
                 std::to_string(to) + name.substr(rest);
      }
    }
    if(!target.empty() &&
       rename((dir + "/" + name).c_str(), (dir + "/" + target).c_str()) != 0) {
      sql_print_error("WARP: could not rename %s/%s: %s", dir.c_str(), name.c_str(),
                      strerror(errno));
      return false;
    }
  }
  /* the old metadata last: a directory without metadata is a directory in
     which every file that changes was named */
  if(!warp_alter_rename(dir, "-part.txt", std::string(warp_alter_prefix) + "-part.txt~")) {
    return false;
  }
  warp_alter_sync_dir(dir);
  return true;
}

/* the ALTER is over: its log, its files and its registration go away */
static void warp_alter_end(warp_alter_ctx *ctx) {
  if(ctx == nullptr) return;
  if(ctx->seed) {
    ctx->seed.reset();
  }
  ibis::fileManager::instance().flushDir(ctx->stage_dir.c_str());
  std::error_code ec;
  std::filesystem::remove_all(ctx->stage_dir, ec);
  warp_alter_close_log(ctx);
  if(ctx->registered) {
    std::lock_guard<std::mutex> guard(warp_rewrite_mtx);
    warp_altering_tables.erase(ctx->data_dir);
    ctx->registered = false;
  }
}

/* Are the columns of the table changed in a way that is done in place?
   The columns that are added have the same value in every row. */
static bool warp_alter_columns_supported(TABLE *altered_table,
                                         Alter_inplace_info *ha_alter_info) {
  /* a date that is not valid as the value of the rows that exist */
  if(ha_alter_info->error_if_not_empty) return false;
  uint position = 0;
  for(const Create_field &def : ha_alter_info->alter_info->create_list) {
    if(position >= altered_table->s->fields) return false;
    Field *field = altered_table->field[position];
    ++position;
    if(def.field != nullptr) continue;
    /* a value for every row: the copy of the table makes them */
    if(field->is_gcol() || field->is_flag_set(AUTO_INCREMENT_FLAG) ||
       field->has_insert_default_general_value_expression() ||
       field->has_insert_default_datetime_value_expression()) {
      return false;
    }
    switch(field->real_type()) {
      case MYSQL_TYPE_GEOMETRY:
      case MYSQL_TYPE_NULL:
        return false;
      default:
        break;
    }
  }
  return position == altered_table->s->fields;
}

/* for the tests, see warp_alter_pause: waits as long as the variable has
   this value, or until the statement is killed */
static void warp_alter_pause(THD *thd, uint value, const char *state) {
  if(my_alter_pause != value) return;
  const char *old_info = thd_proc_info(thd, state);
  for(int waited = 0; my_alter_pause == value && waited < 600 * 20; ++waited) {
    if(thd_killed(thd)) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  thd_proc_info(thd, old_info);
}

bool ha_warp::prepare_inplace_alter_table(TABLE *altered_table,
                                          Alter_inplace_info *ha_alter_info,
                                          const dd::Table *, dd::Table *) {
  static const Alter_inplace_info::HA_ALTER_FLAGS column_changes =
      Alter_inplace_info::ADD_STORED_BASE_COLUMN |
      Alter_inplace_info::DROP_STORED_COLUMN |
      Alter_inplace_info::ALTER_STORED_COLUMN_ORDER;
  if((ha_alter_info->handler_flags & column_changes) == 0) {
    /* the indexes are declarations, nothing to do */
    return false;
  }
  if(alter_ctx != nullptr) {
    warp_alter_end(alter_ctx);
    delete alter_ctx;
    alter_ctx = nullptr;
  }
  std::unique_ptr<warp_alter_ctx> ctx(new warp_alter_ctx);
  ctx->data_dir = share->data_dir_name;
  ctx->stage_dir = ctx->data_dir + ".alter";

  /* the new positions of the columns */
  std::vector<int> new_position(table->s->fields, -1);
  uint position = 0;
  for(const Create_field &def : ha_alter_info->alter_info->create_list) {
    if(def.field != nullptr) {
      const uint old_position = def.field->field_index();
      if(old_position < new_position.size()) {
        new_position[old_position] = (int)position;
      }
    } else {
      ctx->added.push_back(position);
    }
    ++position;
  }
  ctx->positions.set(new_position, position);

  const char *failure = nullptr;
  {
    /* a purge or a merge that runs ends first, none starts from now on */
    std::lock_guard<std::mutex> guard(warp_rewrite_mtx);
    if(warp_altering_tables.count(ctx->data_dir) != 0) {
      my_error(ER_INTERNAL_ERROR, MYF(0), "WARP: the table is already being altered");
      return true;
    }
    try {
      warp_purge_recover(ctx->data_dir);
    } catch(...) {
    }
    warp_altering_tables.insert(ctx->data_dir);
    ctx->registered = true;
  }
  if(!warp_alter_open_log(ctx.get())) {
    failure = "WARP: could not write the transaction log of the ALTER TABLE";
  }

  /* The metadata of the new definition, and a partition of one row with the
     default values of the columns: both are written the way the rows of the
     table are, by a writer of the new definition. */
  if(failure == nullptr) {
    std::error_code ec;
    std::filesystem::remove_all(ctx->stage_dir, ec);
    ha_warp definition(ht, altered_table->s);
    definition.share = share;
    try {
      if(mkdir(ctx->stage_dir.c_str(), S_IRWXU | S_IXOTH) != 0) {
        failure = "WARP: could not create the directory of the ALTER TABLE";
      } else if(definition.create_writer(altered_table)) {
        /* create_writer has reported the column that is not supported */
        definition.share = nullptr;
        warp_alter_end(ctx.get());
        return true;
      } else if(!definition.writer->writeMetaData(ctx->stage_dir.c_str())) {
        failure = "WARP: could not write the metadata of the ALTER TABLE";
      } else if(!ctx->added.empty()) {
        memcpy(altered_table->record[0], altered_table->s->default_values,
               altered_table->s->reclength);
        my_bitmap_map *old_map =
            tmp_use_all_columns(altered_table, altered_table->read_set);
        String row;
        for(Field **field = altered_table->field; *field; field++) {
          warp_encode_field(*field, row);
        }
        tmp_restore_column_map(altered_table->read_set, old_map);
        /* the row id and the transaction of the row, which is not used */
        row.append("0,0");
        const std::string seed_dir = ctx->stage_dir + "/seed";
        if(definition.writer->appendRow(row.c_ptr(), ",") < 0 ||
           definition.writer->write(seed_dir.c_str(), "seed") != 1) {
          failure = "WARP: could not write the values of the new columns";
        } else {
          ctx->seed.reset(new ibis::part(seed_dir.c_str()));
          if(ctx->seed->nRows() != 1) {
            failure = "WARP: could not read the values of the new columns";
          }
        }
      }
    } catch(...) {
      failure = "WARP: out of memory preparing the ALTER TABLE";
    }
    if(definition.writer != NULL) {
      try {
        definition.writer->clearData();
      } catch(...) {
      }
      delete definition.writer;
      definition.writer = NULL;
    }
    definition.share = nullptr;
  }
  std::string header;
  if(failure == nullptr &&
     (!warp_alter_read_file(ctx->stage_dir + "/-part.txt", ctx->table_meta) ||
      !warp_alter_split_meta(ctx->table_meta, header, ctx->columns_meta) ||
      (ctx->column_count = warp_alter_header_value(header, "Number_of_columns")).empty())) {
    failure = "WARP: could not read the metadata of the ALTER TABLE";
  }
  if(failure != nullptr) {
    warp_alter_end(ctx.get());
    my_error(ER_INTERNAL_ERROR, MYF(0), failure);
    return true;
  }
  alter_ctx = ctx.release();
  return false;
}

bool ha_warp::inplace_alter_table(TABLE *, Alter_inplace_info *,
                                  const dd::Table *, dd::Table *) {
  warp_alter_ctx *ctx = alter_ctx;
  if(ctx == nullptr) return false;
  THD *thd = table->in_use;
  /* The files of the new columns, for the rows that the partitions have
     now.  The table is read and written meanwhile. */
  if(!ctx->added.empty()) {
    for(const std::string &part_dir : warp_alter_partition_dirs(ctx->data_dir)) {
      if(thd_killed(thd)) {
        my_error(ER_QUERY_INTERRUPTED, MYF(0));
        return true;
      }
      uint64_t rows = 0;
      {
        warp_partition_read_lock data_lock(part_dir);
        /* a partition that is being created has no metadata yet, its files
           are made by the commit */
        if(!warp_alter_partition_rows(part_dir, rows)) continue;
      }
      if(!warp_alter_stage_partition(ctx, part_dir, rows)) {
        my_error(ER_INTERNAL_ERROR, MYF(0),
                 ("WARP: could not write the new columns of " + part_dir).c_str());
        return true;
      }
    }
  }
  warp_alter_pause(thd, 1, "WARP: ALTER TABLE is paused");
  if(thd_killed(thd)) {
    my_error(ER_QUERY_INTERRUPTED, MYF(0));
    return true;
  }
  return false;
}

bool ha_warp::commit_inplace_alter_table(TABLE *, Alter_inplace_info *,
                                         bool commit, const dd::Table *,
                                         dd::Table *) {
  warp_alter_ctx *ctx = alter_ctx;
  if(ctx == nullptr) return false;
  alter_ctx = nullptr;
  std::unique_ptr<warp_alter_ctx> owner(ctx);

  if(!commit) {
    /* only the files of the new columns are there, nothing reads them */
    warp_alter_finish_table(ctx->data_dir, WARP_ALTER_UNDO, ctx->positions);
    warp_alter_end(ctx);
    return false;
  }

  std::string failure;
  {
    /* no statement uses the table (the exclusive metadata lock), and the
       background work that reads and writes partitions waits */
    warp_table_write_lock table_lock(ctx->data_dir.c_str());
    const std::vector<std::string> part_dirs = warp_alter_partition_dirs(ctx->data_dir);
    /* the partitions that were written to after their files were made, and
       the ones that are new */
    for(const std::string &part_dir : part_dirs) {
      uint64_t rows = 0;
      if(!warp_alter_partition_rows(part_dir, rows)) {
        failure = "WARP: could not read the metadata of " + part_dir;
        break;
      }
      if(!warp_alter_stage_partition(ctx, part_dir, rows)) {
        failure = "WARP: could not write the new columns of " + part_dir;
        break;
      }
    }
    /* A: the files get the names that say what they become */
    if(failure.empty()) {
      for(const std::string &part_dir : part_dirs) {
        std::string meta, header, columns;
        if(!warp_alter_read_file(part_dir + "/-part.txt", meta) ||
           !warp_alter_split_meta(meta, header, columns) ||
           !warp_alter_set_header_value(header, "Number_of_columns", ctx->column_count) ||
           !warp_alter_prepare_dir(ctx, part_dir, header + ctx->columns_meta)) {
          failure = "WARP: could not prepare the files of " + part_dir;
          break;
        }
      }
    }
    if(failure.empty() && !warp_alter_prepare_dir(ctx, ctx->data_dir, ctx->table_meta)) {
      failure = "WARP: could not prepare the files of " + ctx->data_dir;
    }
    /* B: the files get their new names */
    if(failure.empty() &&
       !warp_alter_finish_table(ctx->data_dir, WARP_ALTER_APPLY, ctx->positions)) {
      failure = "WARP: could not rename the files of " + ctx->data_dir;
    }
    if(failure.empty()) {
      warp_alter_pause(table->in_use, 2, "WARP: ALTER TABLE is paused before its commit record");
    }
    /* the commit record: the change is not undone any more */
    if(failure.empty() && !warp_alter_log_commit(ctx)) {
      failure = "WARP: could not write the transaction log of the ALTER TABLE";
    }
    if(!failure.empty()) {
      if(!warp_alter_finish_table(ctx->data_dir, WARP_ALTER_UNDO, ctx->positions)) {
        sql_print_error("WARP: the ALTER TABLE of %s could not be undone, it is undone "
                        "when the server starts", ctx->data_dir.c_str());
        /* the log stays */
        ctx->log_name.clear();
      }
    } else if(!warp_alter_finish_table(ctx->data_dir, WARP_ALTER_CLEAN, ctx->positions)) {
      /* C: the files that were removed are deleted */
      sql_print_error("WARP: files of the ALTER TABLE of %s could not be removed, they "
                      "are removed when the server starts", ctx->data_dir.c_str());
      ctx->log_name.clear();
    }
    /* the FastBit cache is kept by file name, and the files have other
       names now */
    ibis::fileManager::instance().flushDir(ctx->data_dir.c_str());
  }
  warp_alter_end(ctx);
  forget_partitions(share->table_name.c_str());
  if(!failure.empty()) {
    my_error(ER_INTERNAL_ERROR, MYF(0), failure.c_str());
    return true;
  }
  return false;
}

#endif /* WARP_ALTER_H */
