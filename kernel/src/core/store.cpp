// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "core/store.hpp"

#include <sstream>
#include <variant>

#include "core/paths.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb {

Json parse_json_text(const std::string& text, const Json& fallback) {
  if (text.empty()) return fallback;
  try {
    return Json::parse(text);
  } catch (...) {
    return fallback;
  }
}

std::string dump_json_text(const Json& value) {
  try {
    return value.dump();
  } catch (...) {
    return "{}";
  }
}

namespace {
std::optional<std::int64_t> grant_expiry(const std::string& until) {
  if (until.empty()) return std::nullopt;
  return text::parse_instant(until);
}
}  // namespace

Store::Store(const std::filesystem::path& db_path)
    : db_(path_to_utf8(db_path)) {
  ensure_schema();
}

void Store::ensure_schema() {
  db_.exec(R"sql(
CREATE TABLE IF NOT EXISTS meta (
  key   TEXT PRIMARY KEY,
  value TEXT NOT NULL DEFAULT ''
);
CREATE TABLE IF NOT EXISTS vms (
  id            TEXT PRIMARY KEY,
  backend       TEXT NOT NULL,
  backend_ref   TEXT NOT NULL DEFAULT '',
  name          TEXT NOT NULL,
  owner_session TEXT NOT NULL,
  disposition   TEXT NOT NULL,
  expire_at     TEXT NOT NULL DEFAULT '',
  state         TEXT NOT NULL DEFAULT 'off',
  config        TEXT NOT NULL DEFAULT '{}',
  preset_id     TEXT NOT NULL DEFAULT '',
  tags          TEXT NOT NULL DEFAULT '',
  created_at    TEXT NOT NULL,
  updated_at    TEXT NOT NULL,
  last_purpose  TEXT NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS idx_vms_owner ON vms(owner_session);
CREATE INDEX IF NOT EXISTS idx_vms_disposition ON vms(disposition);
CREATE INDEX IF NOT EXISTS idx_vms_state ON vms(state);
CREATE INDEX IF NOT EXISTS idx_vms_preset ON vms(preset_id);

CREATE TABLE IF NOT EXISTS presets (
  id             TEXT PRIMARY KEY,
  namespace_name TEXT NOT NULL,
  name           TEXT NOT NULL,
  title          TEXT NOT NULL,
  summary        TEXT NOT NULL,
  detail         TEXT NOT NULL,
  os             TEXT NOT NULL DEFAULT '',
  arch           TEXT NOT NULL DEFAULT '',
  tags           TEXT NOT NULL DEFAULT '',
  format         TEXT NOT NULL DEFAULT '',
  size_bytes     INTEGER NOT NULL DEFAULT 0,
  file_path      TEXT NOT NULL DEFAULT '',
  sha256         TEXT NOT NULL DEFAULT '',
  backend_compat TEXT NOT NULL DEFAULT '',
  version        TEXT NOT NULL DEFAULT '',
  created_at     TEXT NOT NULL,
  read_only      INTEGER NOT NULL DEFAULT 1
);
CREATE INDEX IF NOT EXISTS idx_presets_ns ON presets(namespace_name);

CREATE TABLE IF NOT EXISTS grants (
  id             TEXT PRIMARY KEY,
  owner_session  TEXT NOT NULL,
  grantee_session TEXT NOT NULL,
  vm_id          TEXT NOT NULL DEFAULT '',
  until          TEXT NOT NULL DEFAULT '',
  granted_by     TEXT NOT NULL DEFAULT '',
  note           TEXT NOT NULL DEFAULT '',
  created_at     TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_grants_grantee ON grants(grantee_session);

CREATE TABLE IF NOT EXISTS audit (
  id        INTEGER PRIMARY KEY AUTOINCREMENT,
  ts        TEXT NOT NULL,
  session   TEXT NOT NULL,
  vm_id     TEXT NOT NULL DEFAULT '',
  op        TEXT NOT NULL,
  purpose   TEXT NOT NULL DEFAULT '',
  args      TEXT NOT NULL DEFAULT '{}',
  result    TEXT NOT NULL DEFAULT '{}',
  privilege TEXT NOT NULL DEFAULT '{}'
);
CREATE INDEX IF NOT EXISTS idx_audit_ts ON audit(ts);
CREATE INDEX IF NOT EXISTS idx_audit_session ON audit(session);

CREATE TABLE IF NOT EXISTS backend_profile (
  id             TEXT PRIMARY KEY,
  type           TEXT NOT NULL,
  mode           TEXT NOT NULL DEFAULT 'local',
  endpoint       TEXT NOT NULL DEFAULT '',
  credential_ref TEXT NOT NULL DEFAULT '',
  extra          TEXT NOT NULL DEFAULT '{}',
  is_active      INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS privilege_requests (
  ref       TEXT PRIMARY KEY,
  session   TEXT NOT NULL,
  op        TEXT NOT NULL,
  args      TEXT NOT NULL DEFAULT '{}',
  created_at TEXT NOT NULL
);
)sql");
}

// ---------------------------------------------------------------------------
// meta
// ---------------------------------------------------------------------------

std::string Store::meta_get(const std::string& key, const std::string& fallback) const {
  Stmt stmt(const_cast<Db&>(db_), "SELECT value FROM meta WHERE key = ?");
  stmt.bind(1, key);
  if (!stmt.step()) return fallback;
  return stmt.text(0);
}

void Store::meta_set(const std::string& key, const std::string& value) {
  Stmt stmt(db_,
            "INSERT INTO meta(key, value) VALUES(?, ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value");
  stmt.bind(1, key).bind(2, value);
  stmt.step();
}

bool Store::meta_has(const std::string& key) const {
  Stmt stmt(const_cast<Db&>(db_), "SELECT 1 FROM meta WHERE key = ? LIMIT 1");
  stmt.bind(1, key);
  return stmt.step();
}

// ---------------------------------------------------------------------------
// vms
// ---------------------------------------------------------------------------

void Store::vm_insert(const VmRecord& vm) {
  Stmt stmt(db_,
            "INSERT INTO vms(id, backend, backend_ref, name, owner_session, disposition, "
            "expire_at, state, config, preset_id, tags, created_at, updated_at, last_purpose) "
            "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
  stmt.bind(1, vm.id)
      .bind(2, vm.backend)
      .bind(3, vm.backend_ref)
      .bind(4, vm.name)
      .bind(5, vm.owner_session)
      .bind(6, vm.disposition)
      .bind(7, vm.expire_at)
      .bind(8, vm.state)
      .bind(9, vm.config.empty() ? std::string("{}") : vm.config)
      .bind(10, vm.preset_id)
      .bind(11, vm.tags)
      .bind(12, vm.created_at)
      .bind(13, vm.updated_at)
      .bind(14, vm.last_purpose);
  stmt.step();
}

namespace {
VmRecord read_vm_row(Stmt& stmt) {
  VmRecord vm;
  vm.id = stmt.text(0);
  vm.backend = stmt.text(1);
  vm.backend_ref = stmt.text(2);
  vm.name = stmt.text(3);
  vm.owner_session = stmt.text(4);
  vm.disposition = stmt.text(5);
  vm.expire_at = stmt.text(6);
  vm.state = stmt.text(7);
  vm.config = stmt.text(8);
  vm.preset_id = stmt.text(9);
  vm.tags = stmt.text(10);
  vm.created_at = stmt.text(11);
  vm.updated_at = stmt.text(12);
  vm.last_purpose = stmt.text(13);
  return vm;
}
constexpr const char* kVmColumns =
    "id, backend, backend_ref, name, owner_session, disposition, expire_at, state, "
    "config, preset_id, tags, created_at, updated_at, last_purpose";
}  // namespace

bool Store::vm_get(const std::string& id, VmRecord* out) const {
  Stmt stmt(const_cast<Db&>(db_),
            std::string("SELECT ") + kVmColumns + " FROM vms WHERE id = ?");
  stmt.bind(1, id);
  if (!stmt.step()) return false;
  if (out != nullptr) *out = read_vm_row(stmt);
  return true;
}

bool Store::vm_update(const VmRecord& vm) {
  Stmt stmt(db_,
            "UPDATE vms SET backend = ?, backend_ref = ?, name = ?, disposition = ?, "
            "expire_at = ?, state = ?, config = ?, preset_id = ?, tags = ?, updated_at = ?, "
            "last_purpose = ? WHERE id = ?");
  stmt.bind(1, vm.backend)
      .bind(2, vm.backend_ref)
      .bind(3, vm.name)
      .bind(4, vm.disposition)
      .bind(5, vm.expire_at)
      .bind(6, vm.state)
      .bind(7, vm.config.empty() ? std::string("{}") : vm.config)
      .bind(8, vm.preset_id)
      .bind(9, vm.tags)
      .bind(10, vm.updated_at)
      .bind(11, vm.last_purpose)
      .bind(12, vm.id);
  stmt.step();
  return db_.changes() > 0;
}

bool Store::vm_set_state(const std::string& id, const std::string& state,
                         const std::string& purpose) {
  Stmt stmt(db_,
            "UPDATE vms SET state = ?, updated_at = ?, "
            "last_purpose = CASE WHEN ? = '' THEN last_purpose ELSE ? END WHERE id = ?");
  stmt.bind(1, state).bind(2, now()).bind(3, purpose).bind(4, purpose).bind(5, id);
  stmt.step();
  return db_.changes() > 0;
}

bool Store::vm_delete(const std::string& id) {
  Stmt stmt(db_, "DELETE FROM vms WHERE id = ?");
  stmt.bind(1, id);
  stmt.step();
  return db_.changes() > 0;
}

std::vector<VmRecord> Store::vm_list(const VmQuery& query) const {
  std::string sql = std::string("SELECT ") + kVmColumns + " FROM vms WHERE 1=1";
  std::vector<std::string> binds;

  auto add = [&](const std::string& clause, const std::string& value) {
    sql += " AND " + clause;
    binds.push_back(value);
  };

  if (!query.all_owners && !query.owner_session.empty()) {
    add("owner_session = ?", query.owner_session);
  }
  if (!query.backend.empty()) add("backend = ?", query.backend);
  if (!query.state.empty()) add("state = ?", query.state);
  if (!query.disposition.empty()) add("disposition = ?", query.disposition);
  if (!query.preset_id.empty()) add("preset_id = ?", query.preset_id);
  if (!query.tag.empty()) {
    sql += " AND instr(',' || tags || ',', ?) > 0";
    binds.push_back("," + query.tag + ",");
  }
  if (!query.text.empty()) {
    sql += " AND (lower(name) LIKE ? OR lower(tags) LIKE ? OR lower(config) LIKE ?)";
    const std::string like = "%" + text::to_lower(query.text) + "%";
    binds.push_back(like);
    binds.push_back(like);
    binds.push_back(like);
  }

  if (query.order == "name") {
    sql += " ORDER BY name COLLATE NOCASE ASC";
  } else if (query.order == "created_asc") {
    sql += " ORDER BY created_at ASC";
  } else if (query.order == "updated_desc") {
    sql += " ORDER BY updated_at DESC";
  } else {
    sql += " ORDER BY created_at DESC";
  }
  if (query.limit > 0) {
    sql += " LIMIT ?";
  }

  Stmt stmt(const_cast<Db&>(db_), sql);
  for (std::size_t i = 0; i < binds.size(); ++i) {
    stmt.bind(static_cast<int>(i + 1), binds[i]);
  }
  if (query.limit > 0) {
    stmt.bind(static_cast<int>(binds.size() + 1), static_cast<std::int64_t>(query.limit));
  }

  std::vector<VmRecord> out;
  while (stmt.step()) out.push_back(read_vm_row(stmt));
  return out;
}

std::int64_t Store::vm_count_by_preset(const std::string& preset_id) const {
  Stmt stmt(const_cast<Db&>(db_), "SELECT COUNT(*) FROM vms WHERE preset_id = ?");
  stmt.bind(1, preset_id);
  return stmt.step() ? stmt.integer(0) : 0;
}

std::int64_t Store::vm_count(const std::string& owner_session,
                             const std::string& disposition) const {
  std::string sql = "SELECT COUNT(*) FROM vms WHERE 1=1";
  if (!owner_session.empty()) sql += " AND owner_session = ?";
  if (!disposition.empty()) sql += " AND disposition = ?";
  Stmt stmt(const_cast<Db&>(db_), sql);
  int index = 1;
  if (!owner_session.empty()) stmt.bind(index++, owner_session);
  if (!disposition.empty()) stmt.bind(index++, disposition);
  return stmt.step() ? stmt.integer(0) : 0;
}

// ---------------------------------------------------------------------------
// presets
// ---------------------------------------------------------------------------

void Store::preset_insert(const PresetRecord& preset) {
  Stmt stmt(db_,
            "INSERT INTO presets(id, namespace_name, name, title, summary, detail, os, arch, "
            "tags, format, size_bytes, file_path, sha256, backend_compat, version, created_at, "
            "read_only) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
  stmt.bind(1, preset.id)
      .bind(2, preset.namespace_name)
      .bind(3, preset.name)
      .bind(4, preset.title)
      .bind(5, preset.summary)
      .bind(6, preset.detail)
      .bind(7, preset.os)
      .bind(8, preset.arch)
      .bind(9, preset.tags)
      .bind(10, preset.format)
      .bind(11, preset.size_bytes)
      .bind(12, preset.file_path)
      .bind(13, preset.sha256)
      .bind(14, preset.backend_compat)
      .bind(15, preset.version)
      .bind(16, preset.created_at)
      .bind(17, static_cast<std::int64_t>(preset.read_only ? 1 : 0));
  stmt.step();
}

namespace {
PresetRecord read_preset_row(Stmt& stmt) {
  PresetRecord preset;
  preset.id = stmt.text(0);
  preset.namespace_name = stmt.text(1);
  preset.name = stmt.text(2);
  preset.title = stmt.text(3);
  preset.summary = stmt.text(4);
  preset.detail = stmt.text(5);
  preset.os = stmt.text(6);
  preset.arch = stmt.text(7);
  preset.tags = stmt.text(8);
  preset.format = stmt.text(9);
  preset.size_bytes = stmt.integer(10);
  preset.file_path = stmt.text(11);
  preset.sha256 = stmt.text(12);
  preset.backend_compat = stmt.text(13);
  preset.version = stmt.text(14);
  preset.created_at = stmt.text(15);
  preset.read_only = stmt.integer(16) != 0;
  return preset;
}
constexpr const char* kPresetColumns =
    "id, namespace_name, name, title, summary, detail, os, arch, tags, format, size_bytes, "
    "file_path, sha256, backend_compat, version, created_at, read_only";
}  // namespace

bool Store::preset_get(const std::string& id, PresetRecord* out) const {
  Stmt stmt(const_cast<Db&>(db_),
            std::string("SELECT ") + kPresetColumns + " FROM presets WHERE id = ?");
  stmt.bind(1, id);
  if (!stmt.step()) return false;
  if (out != nullptr) *out = read_preset_row(stmt);
  return true;
}

bool Store::preset_exists(const std::string& id) const {
  return preset_get(id, nullptr);
}

bool Store::preset_remove(const std::string& id) {
  Stmt stmt(db_, "DELETE FROM presets WHERE id = ?");
  stmt.bind(1, id);
  stmt.step();
  return db_.changes() > 0;
}

std::vector<PresetRecord> Store::preset_list(const PresetQuery& query) const {
  using BindValue = std::variant<std::string, std::int64_t>;

  std::string sql = std::string("SELECT ") + kPresetColumns + " FROM presets WHERE 1=1";
  std::vector<BindValue> binds;

  auto add = [&](const std::string& clause, BindValue value) {
    sql += " AND " + clause;
    binds.push_back(std::move(value));
  };

  if (!query.ns.empty()) add("namespace_name = ?", query.ns);
  if (!query.name_like.empty()) {
    add("lower(name) LIKE ?", "%" + text::to_lower(query.name_like) + "%");
  }
  if (!query.os.empty()) add("lower(os) = ?", text::to_lower(query.os));
  if (!query.arch.empty()) add("lower(arch) = ?", text::to_lower(query.arch));
  if (!query.tag.empty()) {
    sql += " AND instr(',' || tags || ',', ?) > 0";
    binds.emplace_back("," + query.tag + ",");
  }
  if (!query.backend_compat.empty()) {
    sql += " AND (backend_compat = '' OR instr(',' || backend_compat || ',', ?) > 0)";
    binds.emplace_back("," + query.backend_compat + ",");
  }
  if (!query.text.empty()) {
    sql += " AND (lower(title) LIKE ? OR lower(summary) LIKE ? OR lower(detail) LIKE ? "
           "OR lower(tags) LIKE ?)";
    const std::string like = "%" + text::to_lower(query.text) + "%";
    for (int i = 0; i < 4; ++i) binds.emplace_back(like);
  }
  if (query.min_size >= 0) add("size_bytes >= ?", query.min_size);
  if (query.max_size >= 0) add("size_bytes <= ?", query.max_size);

  if (query.sort == "name") {
    sql += " ORDER BY name COLLATE NOCASE ASC";
  } else if (query.sort == "created_asc") {
    sql += " ORDER BY created_at ASC";
  } else if (query.sort == "size_desc") {
    sql += " ORDER BY size_bytes DESC";
  } else if (query.sort == "size_asc") {
    sql += " ORDER BY size_bytes ASC";
  } else {
    sql += " ORDER BY created_at DESC";
  }
  if (query.limit > 0) sql += " LIMIT ?";

  Stmt stmt(const_cast<Db&>(db_), sql);
  for (std::size_t i = 0; i < binds.size(); ++i) {
    const int index = static_cast<int>(i + 1);
    if (const auto* text_value = std::get_if<std::string>(&binds[i]); text_value != nullptr) {
      stmt.bind(index, *text_value);
    } else {
      stmt.bind(index, std::get<std::int64_t>(binds[i]));
    }
  }
  if (query.limit > 0) {
    stmt.bind(static_cast<int>(binds.size() + 1), static_cast<std::int64_t>(query.limit));
  }

  std::vector<PresetRecord> out;
  while (stmt.step()) out.push_back(read_preset_row(stmt));
  return out;
}

// ---------------------------------------------------------------------------
// grants
// ---------------------------------------------------------------------------

void Store::grant_insert(const GrantRecord& grant) {
  Stmt stmt(db_,
            "INSERT INTO grants(id, owner_session, grantee_session, vm_id, until, granted_by, "
            "note, created_at) VALUES(?,?,?,?,?,?,?,?)");
  stmt.bind(1, grant.id)
      .bind(2, grant.owner_session)
      .bind(3, grant.grantee_session)
      .bind(4, grant.vm_id)
      .bind(5, grant.until)
      .bind(6, grant.granted_by)
      .bind(7, grant.note)
      .bind(8, grant.created_at);
  stmt.step();
}

bool Store::grant_active(const std::string& owner_session, const std::string& grantee_session,
                         const std::string& vm_id) const {
  if (owner_session.empty() || grantee_session.empty()) return false;
  if (owner_session == grantee_session) return true;

  Stmt stmt(const_cast<Db&>(db_),
            "SELECT vm_id, until FROM grants WHERE owner_session = ? AND grantee_session = ?");
  stmt.bind(1, owner_session).bind(2, grantee_session);
  while (stmt.step()) {
    const std::string granted_vm = stmt.text(0);
    const std::string until = stmt.text(1);
    if (!granted_vm.empty() && granted_vm != vm_id) continue;
    const auto expiry = grant_expiry(until);
    if (expiry.has_value()) {
      const auto now = text::parse_instant(text::now_iso8601());
      if (now.has_value() && *now >= *expiry) continue;  // expired
    }
    return true;
  }
  return false;
}

std::vector<GrantRecord> Store::grant_list(const std::string& owner_session) const {
  std::string sql =
      "SELECT id, owner_session, grantee_session, vm_id, until, granted_by, note, created_at "
      "FROM grants";
  if (!owner_session.empty()) sql += " WHERE owner_session = ?";
  sql += " ORDER BY created_at DESC";
  Stmt stmt(const_cast<Db&>(db_), sql);
  if (!owner_session.empty()) stmt.bind(1, owner_session);

  std::vector<GrantRecord> out;
  while (stmt.step()) {
    GrantRecord grant;
    grant.id = stmt.text(0);
    grant.owner_session = stmt.text(1);
    grant.grantee_session = stmt.text(2);
    grant.vm_id = stmt.text(3);
    grant.until = stmt.text(4);
    grant.granted_by = stmt.text(5);
    grant.note = stmt.text(6);
    grant.created_at = stmt.text(7);
    out.push_back(std::move(grant));
  }
  return out;
}

bool Store::grant_revoke(const std::string& id) {
  Stmt stmt(db_, "DELETE FROM grants WHERE id = ?");
  stmt.bind(1, id);
  stmt.step();
  return db_.changes() > 0;
}

std::int64_t Store::grant_purge_expired() {
  const std::string stamp = now();
  Stmt stmt(db_, "DELETE FROM grants WHERE until != '' AND until <= ?");
  stmt.bind(1, stamp);
  stmt.step();
  return db_.changes();
}

// ---------------------------------------------------------------------------
// audit
// ---------------------------------------------------------------------------

std::int64_t Store::audit_add(const std::string& session, const std::string& vm_id,
                              const std::string& op, const std::string& purpose,
                              const Json& args, const Json& result, const Json& privilege) {
  Stmt stmt(db_,
            "INSERT INTO audit(ts, session, vm_id, op, purpose, args, result, privilege) "
            "VALUES(?,?,?,?,?,?,?,?)");
  stmt.bind(1, now())
      .bind(2, session)
      .bind(3, vm_id)
      .bind(4, op)
      .bind(5, purpose)
      .bind(6, dump_json_text(args))
      .bind(7, dump_json_text(result))
      .bind(8, dump_json_text(privilege));
  stmt.step();
  return db_.last_insert_rowid();
}

std::vector<AuditRecord> Store::audit_list(const std::string& session, const std::string& vm_id,
                                           int limit) const {
  std::string sql =
      "SELECT id, ts, session, vm_id, op, purpose, args, result, privilege FROM audit WHERE 1=1";
  if (!session.empty()) sql += " AND session = ?";
  if (!vm_id.empty()) sql += " AND vm_id = ?";
  sql += " ORDER BY id DESC";
  if (limit > 0) sql += " LIMIT ?";

  Stmt stmt(const_cast<Db&>(db_), sql);
  int index = 1;
  if (!session.empty()) stmt.bind(index++, session);
  if (!vm_id.empty()) stmt.bind(index++, vm_id);
  if (limit > 0) stmt.bind(index++, static_cast<std::int64_t>(limit));

  std::vector<AuditRecord> out;
  while (stmt.step()) {
    AuditRecord record;
    record.id = stmt.integer(0);
    record.ts = stmt.text(1);
    record.session = stmt.text(2);
    record.vm_id = stmt.text(3);
    record.op = stmt.text(4);
    record.purpose = stmt.text(5);
    record.args = stmt.text(6);
    record.result = stmt.text(7);
    record.privilege = stmt.text(8);
    out.push_back(std::move(record));
  }
  return out;
}

std::string Store::now() const { return text::now_iso8601(); }

// ---------------------------------------------------------------------------
// pending elevation requests
// ---------------------------------------------------------------------------

void Store::privilege_request_add(const std::string& ref, const std::string& session,
                                  const std::string& op, const Json& payload) {
  Stmt stmt(db_,
            "INSERT OR REPLACE INTO privilege_requests(ref, session, op, args, created_at) "
            "VALUES(?,?,?,?,?)");
  stmt.bind(1, ref).bind(2, session).bind(3, op).bind(4, dump_json_text(payload)).bind(
      5, now());
  stmt.step();
}

bool Store::privilege_request_get(const std::string& ref, std::string* session,
                                  std::string* op, Json* payload) const {
  Stmt stmt(const_cast<Db&>(db_),
            "SELECT session, op, args FROM privilege_requests WHERE ref = ?");
  stmt.bind(1, ref);
  if (!stmt.step()) return false;
  if (session != nullptr) *session = stmt.text(0);
  if (op != nullptr) *op = stmt.text(1);
  if (payload != nullptr) *payload = parse_json_text(stmt.text(2));
  return true;
}

bool Store::privilege_request_remove(const std::string& ref) {
  Stmt stmt(db_, "DELETE FROM privilege_requests WHERE ref = ?");
  stmt.bind(1, ref);
  stmt.step();
  return db_.changes() > 0;
}

int Store::privilege_request_purge(int max_age_seconds) {
  const std::int64_t cutoff =
      *text::parse_instant(now()) - static_cast<std::int64_t>(max_age_seconds);
  Stmt stmt(db_, "DELETE FROM privilege_requests WHERE created_at < ?");
  stmt.bind(1, text::to_iso8601(cutoff));
  stmt.step();
  return db_.changes();
}

// ---------------------------------------------------------------------------
// JSON views
// ---------------------------------------------------------------------------

Json vm_record_to_json(const VmRecord& vm) {
  Json out = Json::object();
  out["id"] = vm.id;
  out["name"] = vm.name;
  out["backend"] = vm.backend;
  out["state"] = vm.state;
  out["disposition"] = vm.disposition;
  out["owner_session"] = vm.owner_session;
  out["preset_id"] = vm.preset_id.empty() ? Json(nullptr) : Json(vm.preset_id);
  out["expire_at"] = vm.expire_at.empty() ? Json(nullptr) : Json(vm.expire_at);

  std::int64_t remaining = 0;
  bool expired = false;
  if (!vm.expire_at.empty()) {
    remaining = text::seconds_until(vm.expire_at);
    expired = remaining <= 0;
  }
  out["remaining_seconds"] = vm.expire_at.empty() ? Json(nullptr) : Json(remaining);
  out["expired"] = expired;

  Json tags = Json::array();
  for (const auto& tag : text::split(vm.tags, ',')) {
    if (!tag.empty()) tags.push_back(tag);
  }
  out["tags"] = std::move(tags);

  out["config"] = parse_json_text(vm.config);
  out["created_at"] = vm.created_at;
  out["updated_at"] = vm.updated_at;
  out["last_purpose"] = vm.last_purpose;
  return out;
}

Json preset_record_to_json(const PresetRecord& preset) {
  Json out = Json::object();
  out["id"] = preset.id;
  out["namespace"] = preset.namespace_name;
  out["name"] = preset.name;
  out["title"] = preset.title;
  out["summary"] = preset.summary;
  out["detail"] = preset.detail;
  out["os"] = preset.os;
  out["arch"] = preset.arch;
  Json tags = Json::array();
  for (const auto& tag : text::split(preset.tags, ',')) {
    if (!tag.empty()) tags.push_back(tag);
  }
  out["tags"] = std::move(tags);
  Json compat = Json::array();
  for (const auto& backend : text::split(preset.backend_compat, ',')) {
    if (!backend.empty()) compat.push_back(backend);
  }
  out["backend_compat"] = std::move(compat);
  out["format"] = preset.format;
  out["size_bytes"] = preset.size_bytes;
  out["file_path"] = preset.file_path;
  out["sha256"] = preset.sha256;
  out["version"] = preset.version;
  out["created_at"] = preset.created_at;
  out["read_only"] = preset.read_only;
  return out;
}

Json grant_record_to_json(const GrantRecord& grant) {
  Json out = Json::object();
  out["id"] = grant.id;
  out["owner_session"] = grant.owner_session;
  out["grantee_session"] = grant.grantee_session;
  out["vm_id"] = grant.vm_id.empty() ? Json(nullptr) : Json(grant.vm_id);
  out["until"] = grant.until.empty() ? Json(nullptr) : Json(grant.until);
  out["granted_by"] = grant.granted_by;
  out["note"] = grant.note;
  out["created_at"] = grant.created_at;
  bool expired = false;
  if (!grant.until.empty()) {
    const auto expiry = text::parse_instant(grant.until);
    const auto now = text::parse_instant(text::now_iso8601());
    if (expiry.has_value() && now.has_value()) expired = *now >= *expiry;
  }
  out["expired"] = expired;
  return out;
}

Json audit_record_to_json(const AuditRecord& record) {
  Json out = Json::object();
  out["id"] = record.id;
  out["ts"] = record.ts;
  out["session"] = record.session;
  out["vm_id"] = record.vm_id.empty() ? Json(nullptr) : Json(record.vm_id);
  out["op"] = record.op;
  out["purpose"] = record.purpose;
  out["args"] = parse_json_text(record.args);
  out["result"] = parse_json_text(record.result);
  out["privilege"] = parse_json_text(record.privilege);
  return out;
}

}  // namespace vmb
