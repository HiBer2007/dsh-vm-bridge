// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <string>

#include "util/args.hpp"
#include "util/json.hpp"

namespace vmb {

class Store;
struct VmRecord;

// Session identity is the visibility boundary: an agent only sees the VMs its
// session created, unless the owner grants access.
constexpr const char* kLocalSessionPrefix = "local-cli";

// Resolution order: --session, VMBRIDGE_SESSION, `local-cli` plus the Windows
// user name so a bare CLI invocation is still a stable, isolated scope.
std::string resolve_session_id(const Args& args);

bool is_local_session(const std::string& session);

// True when `session` may see `vm`: its owner, or covered by an active grant.
bool can_access(const Store& store, const std::string& session, const VmRecord& vm);

// Throws NO_GRANT with the owner and the request hint when access is denied.
void require_access(const Store& store, const std::string& session, const VmRecord& vm,
                    const std::string& op);

Json access_denied_payload(const VmRecord& vm, const std::string& session,
                           const std::string& op);

}  // namespace vmb
