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

  Backend* backend(const std::string& override_id = {}) {
    if (!override_id.empty()) {
      Backend* backend = registry->find(override_id);
      if (backend == nullptr) {
        fail(ErrorCode::InvalidArgument, "Unknown backend: " + override_id,
             {{"backend", override_id}});
      }
      return backend;
    }
    return registry->active();
  }

  BackendEnv env() { return BackendEnv{&paths, store.get()}; }
};

}  // namespace vmb
