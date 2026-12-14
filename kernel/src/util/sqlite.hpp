// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <sqlite3.h>

#include <cstdint>
#include <string>

namespace vmb {

class Db;

// RAII wrapper around sqlite3_stmt with positional binding helpers.
class Stmt {
 public:
  Stmt(Db& db, const std::string& sql);
  ~Stmt();

  Stmt(const Stmt&) = delete;
  Stmt& operator=(const Stmt&) = delete;
  Stmt(Stmt&& other) noexcept;
  Stmt& operator=(Stmt&& other) noexcept;

  Stmt& bind(int index, const std::string& value);
  Stmt& bind(int index, const char* value);
  Stmt& bind(int index, std::int64_t value);
  Stmt& bind_null(int index);

  // Advances to the next row. Returns false when the statement is done.
  bool step();
  void reset();

  bool is_null(int column) const;
  std::string text(int column) const;
  std::int64_t integer(int column) const;
  int column_count() const;

  sqlite3_stmt* raw() const { return stmt_; }

 private:
  void require_valid(const char* what) const;

  sqlite3_stmt* stmt_ = nullptr;
  Db* db_ = nullptr;
};

// Thin owner of a sqlite3 connection opened in WAL mode.
class Db {
 public:
  explicit Db(const std::string& utf8_path);
  ~Db();

  Db(const Db&) = delete;
  Db& operator=(const Db&) = delete;

  void exec(const std::string& sql);
  Stmt prepare(const std::string& sql);

  void begin();
  void commit();
  void rollback() noexcept;

  std::int64_t last_insert_rowid() const;
  int changes() const;

  sqlite3* raw() const { return db_; }
  const std::string& path() const { return path_; }

 private:
  sqlite3* db_ = nullptr;
  std::string path_;
};

// Scoped transaction: rolls back unless commit() is called.
class Tx {
 public:
  explicit Tx(Db& db) : db_(db) { db_.begin(); }
  ~Tx() {
    if (!done_) db_.rollback();
  }
  Tx(const Tx&) = delete;
  Tx& operator=(const Tx&) = delete;

  void commit() {
    db_.commit();
    done_ = true;
  }

 private:
  Db& db_;
  bool done_ = false;
};

}  // namespace vmb
