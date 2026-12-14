// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "core/presets.hpp"

#include <windows.h>
#include <aclapi.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>

#include "core/paths.hpp"
#include "util/error.hpp"
#include "util/hash.hpp"
#include "util/text.hpp"

namespace vmb {

namespace {

// Safe characters for the two id segments: letters, digits, dot, dash, underscore.
bool valid_segment(const std::string& segment) {
  if (segment.empty() || segment.size() > 64) return false;
  for (const char c : segment) {
    const bool ok = std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' ||
                    c == '-' || c == '_';
    if (!ok) return false;
  }
  return true;
}

std::string normalize_format(std::string format, const std::string& source_path) {
  format = text::to_lower(text::trim(format));
  if (!format.empty()) {
    if (!format.empty() && format.front() == '.') format.erase(format.begin());
    return format;
  }
  const std::string extension =
      text::to_lower(path_from_utf8(source_path).extension().string());
  if (extension.empty()) return "img";
  return extension.front() == '.' ? extension.substr(1) : extension;
}

std::string join_csv(const std::vector<std::string>& values) {
  std::vector<std::string> cleaned;
  for (const auto& value : values) {
    const std::string trimmed = text::trim(value);
    if (!trimmed.empty()) cleaned.push_back(trimmed);
  }
  return text::join(cleaned, ",");
}

}  // namespace

namespace {

// S-1-1-0 (Everyone / World) allocated directly: resolving it by name breaks on
// non-English Windows installations.
struct WorldSid {
  PSID sid = nullptr;
  WorldSid() {
    SID_IDENTIFIER_AUTHORITY authority = SECURITY_WORLD_SID_AUTHORITY;
    ::AllocateAndInitializeSid(&authority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0, &sid);
  }
  ~WorldSid() {
    if (sid != nullptr) ::FreeSid(sid);
  }
  WorldSid(const WorldSid&) = delete;
  WorldSid& operator=(const WorldSid&) = delete;
};

EXPLICIT_ACCESSW make_world_access(DWORD mask, ACCESS_MODE mode) {
  EXPLICIT_ACCESSW access{};
  access.grfAccessPermissions = mask;
  access.grfAccessMode = mode;
  access.grfInheritance = NO_INHERITANCE;
  access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
  access.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
  access.Trustee.ptstrName = static_cast<LPWSTR>(nullptr);
  return access;
}

}  // namespace

std::optional<ParsedPresetId> parse_preset_id(const std::string& id) {
  const std::size_t colon = id.find(':');
  if (colon == std::string::npos) return std::nullopt;
  const std::string ns = id.substr(0, colon);
  const std::string name = id.substr(colon + 1);
  if (!valid_segment(ns) || !valid_segment(name)) return std::nullopt;
  return ParsedPresetId{ns, name};
}

void validate_preset_input(const PresetInput& input) {
  Json missing = Json::array();
  if (text::trim(input.id).empty()) {
    missing.push_back("id");
  } else if (!parse_preset_id(input.id).has_value()) {
    fail(ErrorCode::PresetRequiredFields,
         "Preset id must look like `namespace:name` with [A-Za-z0-9._-] segments, got '" +
             input.id + "'",
         {{"field", "id"}, {"value", input.id}});
  }
  if (text::trim(input.title).empty()) missing.push_back("title");
  if (text::trim(input.summary).empty()) missing.push_back("summary");
  if (text::trim(input.detail).empty()) missing.push_back("detail");
  if (text::trim(input.source_path).empty()) missing.push_back("source_path");

  if (!missing.empty()) {
    fail(ErrorCode::PresetRequiredFields,
         "Preset registration requires id, title, summary, detail and an image file",
         {{"missing", missing},
          {"hint",
           "id is `namespace:name`; summary is one line; detail explains what the image "
           "contains, how to log in and what it is for"}});
  }
}

std::filesystem::path preset_storage_dir(const Paths& paths) {
  return paths.images_dir / "presets";
}

std::filesystem::path preset_storage_path(const Paths& paths, const std::string& id,
                                          const std::string& format) {
  std::string flat = id;
  std::replace(flat.begin(), flat.end(), ':', '_');
  return preset_storage_dir(paths) / (flat + "." + normalize_format(format, id));
}

bool make_read_only(const std::filesystem::path& path) {
  // Attribute first, then the DACL: the deny ACE also covers
  // FILE_WRITE_ATTRIBUTES, so once it is in place the READONLY attribute can no
  // longer be set (removal therefore restores the DACL first, in the reverse
  // order).
  const DWORD attributes = ::GetFileAttributesW(path.wstring().c_str());
  if (attributes != INVALID_FILE_ATTRIBUTES) {
    ::SetFileAttributesW(path.wstring().c_str(), attributes | FILE_ATTRIBUTE_READONLY);
  }

  PSECURITY_DESCRIPTOR descriptor = nullptr;
  PACL existing_acl = nullptr;
  const DWORD status = ::GetNamedSecurityInfoW(
      const_cast<LPWSTR>(path.wstring().c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
      nullptr, nullptr, &existing_acl, nullptr, &descriptor);
  if (status != ERROR_SUCCESS) return false;

  WorldSid world;
  if (world.sid == nullptr) {
    ::LocalFree(descriptor);
    return false;
  }

  // Deny only the write-class rights. FILE_GENERIC_WRITE would also include
  // READ_CONTROL, and denying that makes ordinary read opens fail with
  // ERROR_ACCESS_DENIED — which would break verification and cloning.
  const DWORD deny_mask = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
                          FILE_WRITE_ATTRIBUTES | DELETE;
  EXPLICIT_ACCESSW access = make_world_access(deny_mask, DENY_ACCESS);
  access.Trustee.ptstrName = static_cast<LPWSTR>(world.sid);

  PACL updated_acl = nullptr;
  bool acl_applied = false;
  const DWORD acl_status = ::SetEntriesInAclW(1, &access, existing_acl, &updated_acl);
  if (acl_status == ERROR_SUCCESS && updated_acl != nullptr) {
    const DWORD set_status = ::SetNamedSecurityInfoW(
        const_cast<LPWSTR>(path.wstring().c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, updated_acl, nullptr);
    acl_applied = set_status == ERROR_SUCCESS;
    ::LocalFree(updated_acl);
  }
  if (descriptor != nullptr) ::LocalFree(descriptor);
  return acl_applied;
}

bool clear_read_only(const std::filesystem::path& path) {
  // Order matters: the deny ACE also covers FILE_WRITE_ATTRIBUTES, so the
  // READONLY attribute cannot be cleared until the DACL is restored first.
  WorldSid world;
  if (world.sid == nullptr) return false;

  EXPLICIT_ACCESSW grant = make_world_access(GENERIC_ALL, GRANT_ACCESS);
  grant.Trustee.ptstrName = static_cast<LPWSTR>(world.sid);

  PACL updated_acl = nullptr;
  if (::SetEntriesInAclW(1, &grant, nullptr, &updated_acl) != ERROR_SUCCESS ||
      updated_acl == nullptr) {
    return false;
  }
  const DWORD acl_status = ::SetNamedSecurityInfoW(
      const_cast<LPWSTR>(path.wstring().c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
      nullptr, nullptr, updated_acl, nullptr);
  ::LocalFree(updated_acl);
  if (acl_status != ERROR_SUCCESS) return false;

  const DWORD attributes = ::GetFileAttributesW(path.wstring().c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) return true;
  if ((attributes & FILE_ATTRIBUTE_READONLY) == 0) return true;
  return ::SetFileAttributesW(path.wstring().c_str(),
                              attributes & ~FILE_ATTRIBUTE_READONLY) != 0;
}

bool verify_preset_file(const PresetRecord& preset, std::string* error) {
  if (preset.file_path.empty()) {
    if (error != nullptr) *error = "preset has no image file";
    return false;
  }
  const auto path = path_from_utf8(preset.file_path);
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    if (error != nullptr) *error = "preset image file is missing: " + preset.file_path;
    return false;
  }
  const auto size = static_cast<std::int64_t>(std::filesystem::file_size(path, ec));
  if (ec) {
    if (error != nullptr) *error = "cannot stat preset image: " + ec.message();
    return false;
  }
  if (preset.size_bytes > 0 && size != preset.size_bytes) {
    if (error != nullptr) {
      *error = "preset image size changed (expected " + std::to_string(preset.size_bytes) +
               " bytes, found " + std::to_string(size) + ")";
    }
    return false;
  }
  if (!preset.sha256.empty()) {
    const std::string digest = hash::sha256_file(path);
    if (digest.empty()) {
      if (error != nullptr) *error = "cannot hash preset image";
      return false;
    }
    if (digest != preset.sha256) {
      if (error != nullptr) {
        *error = "preset image checksum mismatch (expected " + preset.sha256 + ", found " +
                 digest + ")";
      }
      return false;
    }
  }
  return true;
}

PresetRecord register_preset(Store& store, const Paths& paths, const PresetInput& input) {
  validate_preset_input(input);

  const auto parsed = parse_preset_id(input.id);
  if (!parsed.has_value()) {
    fail(ErrorCode::PresetRequiredFields, "Invalid preset id: " + input.id,
         {{"field", "id"}, {"value", input.id}});
  }
  if (store.preset_exists(input.id)) {
    fail(ErrorCode::AlreadyExists, "Preset already exists: " + input.id,
         {{"preset_id", input.id}});
  }

  const auto source = path_from_utf8(input.source_path);
  std::error_code ec;
  if (!std::filesystem::exists(source, ec) || !std::filesystem::is_regular_file(source, ec)) {
    fail(ErrorCode::NotFound, "Preset source image not found: " + input.source_path,
         {{"path", input.source_path}});
  }

  const std::string format = normalize_format(input.format, input.source_path);
  const auto target = preset_storage_path(paths, input.id, format);

  std::filesystem::create_directories(target.parent_path(), ec);
  if (ec) {
    fail(ErrorCode::Internal, "Cannot create preset storage directory",
         {{"path", path_to_utf8(target.parent_path())}, {"reason", ec.message()}});
  }

  // Import by copy; sealing a VM exports to a temp file, so a copy is uniform.
  std::filesystem::copy_file(source, target,
                             std::filesystem::copy_options::overwrite_existing, ec);
  if (ec) {
    fail(ErrorCode::Internal, "Cannot copy the preset image into the store",
         {{"source", input.source_path},
          {"target", path_to_utf8(target)},
          {"reason", ec.message()}});
  }

  PresetRecord record;
  record.id = input.id;
  record.namespace_name = parsed->ns;
  record.name = parsed->name;
  record.title = text::trim(input.title);
  record.summary = text::trim(input.summary);
  record.detail = input.detail;
  record.os = text::to_lower(text::trim(input.os));
  record.arch = text::to_lower(text::trim(input.arch));
  record.tags = join_csv(input.tags);
  record.format = format;
  record.size_bytes = static_cast<std::int64_t>(std::filesystem::file_size(target, ec));
  record.file_path = path_to_utf8(target);
  record.sha256 = hash::sha256_file(target);
  record.backend_compat = join_csv(input.backend_compat);
  record.version = text::trim(input.version);
  record.created_at = store.now();
  record.read_only = true;

  if (record.sha256.empty()) {
    std::filesystem::remove(target, ec);
    fail(ErrorCode::Internal, "Cannot hash the copied preset image",
         {{"path", record.file_path}});
  }

  make_read_only(target);

  // Keep the stored digest in sync with what actually landed on disk.
  std::string verify_error;
  if (!verify_preset_file(record, &verify_error)) {
    clear_read_only(target);
    std::filesystem::remove(target, ec);
    fail(ErrorCode::Internal,
         "Preset image failed its post-copy verification: " + verify_error,
         {{"preset_id", record.id}, {"path", record.file_path}});
  }

  store.preset_insert(record);
  return record;
}

bool remove_preset(Store& store, const Paths& paths, const std::string& id) {
  PresetRecord preset;
  if (!store.preset_get(id, &preset)) return false;

  std::error_code ec;
  if (!preset.file_path.empty()) {
    const auto path = path_from_utf8(preset.file_path);
    clear_read_only(path);
    std::filesystem::remove(path, ec);
    if (std::filesystem::exists(path, ec)) {
      fail(ErrorCode::Conflict, "Cannot delete the preset image file",
           {{"preset_id", id}, {"path", preset.file_path}});
    }
  }
  (void)paths;
  return store.preset_remove(id);
}

}  // namespace vmb
