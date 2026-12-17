// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <memory>
#include <string>

#include "core/backends.hpp"
#include "core/paths.hpp"
#include "core/privilege.hpp"
#include "core/store.hpp"
#include "util/error.hpp"
#include "util/json.hpp"

namespace vmb {

// Everything one CLI/MCP invocation needs. One process serves one session.
struct Context {
  Paths paths;
  std::unique_ptr<Store> store;
  std::unique_ptr<BackendRegistry> registry;
  std::string session;
  bool explicit_session = false;
  bool user_context = false;  // a human at the console, not an agent session
  bool dsh_mode = false;      // spawned by the DSH plugin (delegate elevation route)
  TokenInfo token;

  // A session may pick its own default backend without changing the
  // installation-wide choice. The override lives in the existing meta table
  // under a session-qualified key, so old databases keep working unchanged.
  std::string sessionBackendId() const {
    if (session.empty() || store == nullptr) return {};
    return store->meta_get("session_backend:" + session);
  }

  std::string globalBackendId() const {
    std::string wanted = store != nullptr ? store->meta_get("active_backend") : std::string();
    if (wanted.empty()) wanted = kDefaultBackend;
    return wanted;
  }

  // Explicit operation override > session default > global setup > built-in
  // default. `source` names the layer that won so status and UI can explain
  // why this backend is effective for the current session.
  Backend* backend(const std::string& override_id = {}, std::string* source = nullptr) {
    std::string wanted = override_id;
    std::string from = "override";
    if (wanted.empty()) {
      wanted = sessionBackendId();
      from = "session";
    }
    if (wanted.empty()) {
      wanted = store != nullptr ? store->meta_get("active_backend") : std::string();
      if (!wanted.empty()) {
        from = "global";
      } else {
        wanted = kDefaultBackend;
        from = "default";
      }
    }
    Backend* found = registry->find(wanted);
    if (found == nullptr) {
      const std::string message = from == "session"
          ? "Unknown backend selected for this session: " + wanted
          : "Unknown backend: " + wanted;
      fail(ErrorCode::InvalidArgument, message, {{"backend", wanted}, {"source", from}});
    }
    if (source != nullptr) *source = from;
    return found;
  }

  BackendEnv env() { return BackendEnv{&paths, store.get()}; }
};

}  // namespace vmb
