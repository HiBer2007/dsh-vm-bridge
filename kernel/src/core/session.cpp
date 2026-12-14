// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "core/session.hpp"

#include <windows.h>

#include "core/store.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb {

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

std::string user_name() {
  wchar_t buffer[256] = {};
  DWORD size = static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
  if (::GetUserNameW(buffer, &size) != 0) return text::to_utf8(std::wstring(buffer, size - 1));
  return "user";
}
}  // namespace

std::string resolve_session_id(const Args& args) {
  if (const auto explicit_id = args.maybe("session"); explicit_id && !explicit_id->empty()) {
    return *explicit_id;
  }
  const std::string from_env = env_utf8(L"VMBRIDGE_SESSION");
  if (!from_env.empty()) return from_env;
  return std::string(kLocalSessionPrefix) + ":" + text::to_lower(user_name());
}

bool is_local_session(const std::string& session) {
  return text::starts_with(session, kLocalSessionPrefix);
}

bool can_access(const Store& store, const std::string& session, const VmRecord& vm) {
  if (vm.owner_session == session) return true;
  return store.grant_active(vm.owner_session, session, vm.id);
}

Json access_denied_payload(const VmRecord& vm, const std::string& session,
                           const std::string& op) {
  Json out = Json::object();
  out["vm_id"] = vm.id;
  out["owner_session"] = vm.owner_session;
  out["session"] = session;
  out["op"] = op;
  out["hint"] =
      "This VM belongs to another session. Ask the owner to grant access "
      "(`vmbridge auth grant --to " +
      session + " --vm " + vm.id + "`) or run it from the owning session.";
  return out;
}

void require_access(const Store& store, const std::string& session, const VmRecord& vm,
                    const std::string& op) {
  if (can_access(store, session, vm)) return;
  fail(ErrorCode::NoGrant,
       "Session '" + session + "' may not access VM " + vm.id + " owned by '" +
           vm.owner_session + "'",
       access_denied_payload(vm, session, op));
}

}  // namespace vmb
