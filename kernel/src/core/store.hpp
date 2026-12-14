// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "util/json.hpp"
#include "util/sqlite.hpp"

namespace vmb {

struct VmRecord {
  std::string id;
  std::string backend;
  std::string backend_ref;
  std::string name;
  std::string owner_session;
  std::string disposition;  // sandbox | persistent
  std::string expire_at;    // ISO-8601 UTC, empty for persistent
  std::string state;        // off | running | paused | saved | unknown
  std::string config;       // JSON text: cpu, mem_mb, disk_gb, iso, net, extra
  std::string preset_id;
  std::string tags;         // comma separated
  std::string created_at;
  std::string updated_at;
  std::string last_purpose;
};

struct PresetRecord {
  std::string id;  // namespace:name
  std::string namespace_name;
  std::string name;
  std::string title;
  std::string summary;
  std::string detail;
  std::string os;
  std::string arch;
  std::string tags;
  std::string format;
  std::int64_t size_bytes = 0;
  std::string file_path;
  std::string sha256;
  std::string backend_compat;
  std::string version;
  std::string created_at;
  bool read_only = true;
};

struct GrantRecord {
  std::string id;
  std::string owner_session;
  std::string grantee_session;
  std::string vm_id;  // empty = every VM of the owner
  std::string until;  // ISO-8601 UTC, empty = no expiry
  std::string granted_by;
  std::string note;
  std::string created_at;
};

struct AuditRecord {
  std::int64_t id = 0;
  std::string ts;
  std::string session;
  std::string vm_id;
  std::string op;
  std::string purpose;
  std::string args;
  std::string result;
  std::string privilege;
};

struct VmQuery {
  std::string owner_session;
  bool all_owners = false;
  std::string backend;
  std::string state;
  std::string disposition;
  std::string tag;
  std::string text;
  std::string preset_id;
  int limit = 0;  // 0 = unlimited
  std::string order = "created_desc";  // created_desc | created_asc | name | updated_desc
};

struct PresetQuery {
  std::string ns;
  std::string name_like;
  std::string tag;
  std::string os;
  std::string arch;
  std::string backend_compat;
  std::string text;
  std::int64_t min_size = -1;
  std::int64_t max_size = -1;
  std::string sort = "created_desc";  // created_desc | created_asc | name | size_desc | size_asc
  int limit = 0;
};

class Store {
 public:
  explicit Store(const std::filesystem::path& db_path);

  // -- meta ----------------------------------------------------------------
  std::string meta_get(const std::string& key, const std::string& fallback = {}) const;
  void meta_set(const std::string& key, const std::string& value);
  bool meta_has(const std::string& key) const;

  // -- vms -----------------------------------------------------------------
  void vm_insert(const VmRecord& vm);
  bool vm_get(const std::string& id, VmRecord* out) const;
  bool vm_update(const VmRecord& vm);
  bool vm_set_state(const std::string& id, const std::string& state,
                    const std::string& purpose);
  bool vm_delete(const std::string& id);
  std::vector<VmRecord> vm_list(const VmQuery& query) const;
  std::int64_t vm_count_by_preset(const std::string& preset_id) const;
  std::int64_t vm_count(const std::string& owner_session, const std::string& disposition) const;

  // -- presets -------------------------------------------------------------
  void preset_insert(const PresetRecord& preset);
  bool preset_get(const std::string& id, PresetRecord* out) const;
  bool preset_exists(const std::string& id) const;
  bool preset_remove(const std::string& id);
  std::vector<PresetRecord> preset_list(const PresetQuery& query) const;

  // -- grants --------------------------------------------------------------
  void grant_insert(const GrantRecord& grant);
  bool grant_active(const std::string& owner_session, const std::string& grantee_session,
                    const std::string& vm_id) const;
  std::vector<GrantRecord> grant_list(const std::string& owner_session) const;
  bool grant_revoke(const std::string& id);
  std::int64_t grant_purge_expired();

  // -- audit ---------------------------------------------------------------
  std::int64_t audit_add(const std::string& session, const std::string& vm_id,
                         const std::string& op, const std::string& purpose, const Json& args,
                         const Json& result, const Json& privilege);
  std::vector<AuditRecord> audit_list(const std::string& session, const std::string& vm_id,
                                      int limit) const;

  // -- pending elevation requests ------------------------------------------
  // Recorded when a command is refused with PERMISSION_INSUFFICIENT so that
  // `privilege elevate --op-ref <ref>` can replay exactly that operation under
  // an elevated token. One-shot: consumed by the elevate call.
  void privilege_request_add(const std::string& ref, const std::string& session,
                             const std::string& op, const Json& payload);
  bool privilege_request_get(const std::string& ref, std::string* session, std::string* op,
                             Json* payload) const;
  bool privilege_request_remove(const std::string& ref);
  int privilege_request_purge(int max_age_seconds);

  // -- helpers -------------------------------------------------------------
  std::string now() const;
  Db& db() { return db_; }

 private:
  void ensure_schema();

  Db db_;
};

Json vm_record_to_json(const VmRecord& vm);
Json preset_record_to_json(const PresetRecord& preset);
Json grant_record_to_json(const GrantRecord& grant);
Json audit_record_to_json(const AuditRecord& record);

// Parses a stored JSON text column, tolerating malformed legacy rows.
Json parse_json_text(const std::string& text, const Json& fallback = Json::object());
std::string dump_json_text(const Json& value);

}  // namespace vmb
