// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "core/privilege.hpp"

#include <windows.h>

#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb {

const char* privilege_name(PrivilegeLevel level) noexcept {
  switch (level) {
    case PrivilegeLevel::None: return "none";
    case PrivilegeLevel::Admin: return "admin";
  }
  return "none";
}

namespace {
bool g_fake_token_suppressed = false;
}  // namespace

namespace {
std::string env_utf8(const wchar_t* name) {
  DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
  if (needed == 0) return {};
  std::wstring buffer(needed, L'\0');
  const DWORD written = ::GetEnvironmentVariableW(name, buffer.data(), needed);
  if (written == 0) return {};
  buffer.resize(written);
  return text::to_utf8(buffer);
}

std::string current_user_name() {
  wchar_t buffer[256] = {};
  DWORD size = static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
  if (::GetUserNameW(buffer, &size) != 0) return text::to_utf8(std::wstring(buffer, size - 1));
  return {};
}
}  // namespace

TokenInfo current_token() {
  TokenInfo info;
  info.user = current_user_name();

  HANDLE token = nullptr;
  if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == 0) {
    return info;
  }

  DWORD returned = 0;
  TOKEN_ELEVATION elevation{};
  if (::GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &returned) !=
      0) {
    info.is_admin = elevation.TokenIsElevated != 0;
  }

  TOKEN_ELEVATION_TYPE elevation_type = TokenElevationTypeDefault;
  if (::GetTokenInformation(token, TokenElevationType, &elevation_type,
                            sizeof(elevation_type), &returned) != 0) {
    info.elevation_type = static_cast<int>(elevation_type);
  }

  ::CloseHandle(token);

  // Membership in the local Administrators group. On an un-elevated split
  // token the group is deny-only, so this reports the *effective* membership
  // while `is_admin` reports whether the token is actually elevated.
  SID_IDENTIFIER_AUTHORITY authority = SECURITY_NT_AUTHORITY;
  PSID admin_sid = nullptr;
  if (::AllocateAndInitializeSid(&authority, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                 DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0,
                                 &admin_sid) != 0) {
    BOOL member = FALSE;
    if (::CheckTokenMembership(nullptr, admin_sid, &member) != 0) {
      info.in_admin_group = member != FALSE;
    }
    ::FreeSid(admin_sid);
  }

  // Test hook: lets the smoke suite exercise the PERMISSION_INSUFFICIENT branch
  // and the elevation round-trip on a developer session that is already
  // elevated. Never set by production code paths; documented in the README.
  const std::string fake = env_utf8(L"VMBRIDGE_FAKE_TOKEN");
  if (!g_fake_token_suppressed && (fake == "none" || fake == "admin")) {
    info.is_admin = fake == "admin";
    info.in_admin_group = fake == "admin";
    info.elevation_type = fake == "admin" ? TokenElevationTypeFull
                                          : TokenElevationTypeLimited;
  }

  return info;
}

void set_fake_token_suppressed(bool suppressed) { g_fake_token_suppressed = suppressed; }

Json token_to_json(const TokenInfo& token) {
  Json out = Json::object();
  out["is_admin"] = token.is_admin;
  out["in_admin_group"] = token.in_admin_group;
  out["user"] = token.user;
  switch (token.elevation_type) {
    case TokenElevationTypeDefault: out["elevation_type"] = "default"; break;
    case TokenElevationTypeFull: out["elevation_type"] = "full"; break;
    case TokenElevationTypeLimited: out["elevation_type"] = "limited"; break;
    default: out["elevation_type"] = "unknown"; break;
  }
  out["level"] = token.is_admin ? "admin" : "none";
  return out;
}

bool satisfies(PrivilegeLevel need, const TokenInfo& token) {
  switch (need) {
    case PrivilegeLevel::None: return true;
    case PrivilegeLevel::Admin: return token.is_admin;
  }
  return true;
}

std::vector<ElevationOption> elevation_options(PrivilegeLevel need, const TokenInfo& token,
                                               bool dsh_mode) {
  std::vector<ElevationOption> options;
  if (satisfies(need, token)) return options;

  options.push_back({"uac-self",
                     "Re-run this exact operation through a UAC prompt "
                     "(`vmbridge privilege elevate --mode uac-self --op-ref <ref>`).",
                     true});
  if (dsh_mode) {
    options.push_back({"delegate",
                       "Route the operation through the DSH execution-privilege channel, "
                       "which runs the kernel under an elevated worker.",
                       true});
  }
  if (need == PrivilegeLevel::Admin && !token.in_admin_group) {
    options.push_back({"group",
                       "One-time setup: add the current user to the local "
                       "Hyper-V Administrators group so future operations need no UAC prompt.",
                       true});
  }
  return options;
}

Json elevation_options_to_json(const std::vector<ElevationOption>& options) {
  Json out = Json::array();
  for (const auto& option : options) {
    Json entry = Json::object();
    entry["id"] = option.id;
    entry["description"] = option.description;
    entry["available"] = option.available;
    out.push_back(std::move(entry));
  }
  return out;
}

void enforce_privilege(PrivilegeLevel need, const TokenInfo& token, const std::string& op,
                       const std::string& why,
                       const std::vector<ElevationOption>& options) {
  if (satisfies(need, token)) return;

  Json extra = Json::object();
  extra["needs"] = privilege_name(need);
  extra["current"] = token.is_admin ? "admin" : "none";
  extra["op"] = op;
  extra["why"] = why;
  extra["options"] = elevation_options_to_json(options);
  extra["elevate_hint"] = "vmbridge privilege elevate --mode uac-self --op-ref <op_ref>";
  fail(ErrorCode::PermissionInsufficient,
       "Operation '" + op + "' requires " + privilege_name(need) +
           " privileges: " + why,
       extra);
}

}  // namespace vmb
