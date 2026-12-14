// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "util/sqlite.hpp"

#include <utility>

#include "util/error.hpp"

namespace vmb {

namespace {
[[noreturn]] void throw_sqlite(sqlite3* db, const std::string& what) {
  const char* msg = db != nullptr ? sqlite3_errmsg(db) : "sqlite error";
  fail(ErrorCode::Internal, what + ": " + (msg ? msg : "unknown"),
       {{"sqlite", msg ? msg : "unknown"}});
}
}  // namespace

// ---------------------------------------------------------------------------
// Stmt
// ---------------------------------------------------------------------------

Stmt::Stmt(Db& db, const std::string& sql) : db_(&db) {
  const int rc = sqlite3_prepare_v2(db.raw(), sql.c_str(), -1, &stmt_, nullptr);
  if (rc != SQLITE_OK) throw_sqlite(db.raw(), "prepare failed");
}

Stmt::~Stmt() {
  if (stmt_ != nullptr) sqlite3_finalize(stmt_);
}

Stmt::Stmt(Stmt&& other) noexcept
    : stmt_(std::exchange(other.stmt_, nullptr)), db_(std::exchange(other.db_, nullptr)) {}

Stmt& Stmt::operator=(Stmt&& other) noexcept {
  if (this != &other) {
    if (stmt_ != nullptr) sqlite3_finalize(stmt_);
    stmt_ = std::exchange(other.stmt_, nullptr);
    db_ = std::exchange(other.db_, nullptr);
  }
  return *this;
}

void Stmt::require_valid(const char* what) const {
  if (stmt_ == nullptr) fail(ErrorCode::Internal, std::string("sqlite statement is not valid: ") + what);
}

Stmt& Stmt::bind(int index, const std::string& value) {
  require_valid("bind text");
  const int rc = sqlite3_bind_text(stmt_, index, value.c_str(),
                                   static_cast<int>(value.size()), SQLITE_TRANSIENT);
  if (rc != SQLITE_OK) throw_sqlite(db_ ? db_->raw() : nullptr, "bind text failed");
  return *this;
}

Stmt& Stmt::bind(int index, const char* value) {
  return bind(index, std::string(value ? value : ""));
}

Stmt& Stmt::bind(int index, std::int64_t value) {
  require_valid("bind integer");
  const int rc = sqlite3_bind_int64(stmt_, index, value);
  if (rc != SQLITE_OK) throw_sqlite(db_ ? db_->raw() : nullptr, "bind integer failed");
  return *this;
}

Stmt& Stmt::bind_null(int index) {
  require_valid("bind null");
  const int rc = sqlite3_bind_null(stmt_, index);
  if (rc != SQLITE_OK) throw_sqlite(db_ ? db_->raw() : nullptr, "bind null failed");
  return *this;
}

bool Stmt::step() {
  require_valid("step");
  const int rc = sqlite3_step(stmt_);
  if (rc == SQLITE_ROW) return true;
  if (rc == SQLITE_DONE) return false;
  throw_sqlite(db_ ? db_->raw() : nullptr, "step failed");
}

void Stmt::reset() {
  if (stmt_ == nullptr) return;
  sqlite3_reset(stmt_);
  sqlite3_clear_bindings(stmt_);
}

bool Stmt::is_null(int column) const {
  require_valid("is_null");
  return sqlite3_column_type(stmt_, column) == SQLITE_NULL;
}

std::string Stmt::text(int column) const {
  require_valid("text");
  const unsigned char* raw = sqlite3_column_text(stmt_, column);
  if (raw == nullptr) return {};
  const int bytes = sqlite3_column_bytes(stmt_, column);
  return std::string(reinterpret_cast<const char*>(raw), static_cast<std::size_t>(bytes));
}

std::int64_t Stmt::integer(int column) const {
  require_valid("integer");
  return sqlite3_column_int64(stmt_, column);
}

int Stmt::column_count() const {
  require_valid("column_count");
  return sqlite3_column_count(stmt_);
}

// ---------------------------------------------------------------------------
// Db
// ---------------------------------------------------------------------------

Db::Db(const std::string& utf8_path) : path_(utf8_path) {
  const int rc = sqlite3_open_v2(utf8_path.c_str(), &db_,
                                 SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                     SQLITE_OPEN_FULLMUTEX,
                                 nullptr);
  if (rc != SQLITE_OK) {
    const std::string msg = db_ != nullptr ? sqlite3_errmsg(db_) : "open failed";
    if (db_ != nullptr) {
      sqlite3_close(db_);
      db_ = nullptr;
    }
    fail(ErrorCode::Internal, "cannot open state database: " + msg,
         {{"path", utf8_path}, {"sqlite", msg}});
  }
  sqlite3_busy_timeout(db_, 5000);
  exec("PRAGMA journal_mode=WAL");
  exec("PRAGMA synchronous=NORMAL");
  exec("PRAGMA foreign_keys=ON");
}

Db::~Db() {
  if (db_ != nullptr) sqlite3_close(db_);
}

void Db::exec(const std::string& sql) {
  char* errmsg = nullptr;
  const int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &errmsg);
  if (rc != SQLITE_OK) {
    const std::string msg = errmsg != nullptr ? errmsg : "exec failed";
    if (errmsg != nullptr) sqlite3_free(errmsg);
    fail(ErrorCode::Internal, "sqlite exec failed: " + msg,
         {{"sqlite", msg}, {"statement", sql.substr(0, 200)}});
  }
}

Stmt Db::prepare(const std::string& sql) { return Stmt(*this, sql); }

void Db::begin() { exec("BEGIN IMMEDIATE"); }
void Db::commit() { exec("COMMIT"); }

void Db::rollback() noexcept {
  char* errmsg = nullptr;
  sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, &errmsg);
  if (errmsg != nullptr) sqlite3_free(errmsg);
}

std::int64_t Db::last_insert_rowid() const { return sqlite3_last_insert_rowid(db_); }
int Db::changes() const { return sqlite3_changes(db_); }

}  // namespace vmb
