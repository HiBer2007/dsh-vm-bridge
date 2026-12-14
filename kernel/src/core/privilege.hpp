// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <string>
#include <vector>

#include "util/json.hpp"

namespace vmb {

// Every backend operation declares the token level it needs. The kernel checks
// this *before* touching the platform and returns PERMISSION_INSUFFICIENT with
// the available elevation routes instead of failing halfway through an
// operation.
enum class PrivilegeLevel {
  None = 0,
  Admin = 1,
};

const char* privilege_name(PrivilegeLevel level) noexcept;

struct TokenInfo {
  bool is_admin = false;
  bool in_admin_group = false;
  int elevation_type = 0;  // TOKEN_ELEVATION_TYPE
  std::string user;        // DOMAIN\user when resolvable
};

TokenInfo current_token();
Json token_to_json(const TokenInfo& token);

bool satisfies(PrivilegeLevel need, const TokenInfo& token);

struct ElevationOption {
  std::string id;           // uac-self | delegate | group
  std::string description;  // localized, human readable
  bool available = true;
};

// Elevation routes offered when a check fails. `dsh_mode` adds the delegate
// route that is only meaningful inside the DSH plugin.
std::vector<ElevationOption> elevation_options(PrivilegeLevel need, const TokenInfo& token,
                                               bool dsh_mode);

// Throws Error(PermissionInsufficient) unless `need` is satisfied. The error
// payload carries `needs`, `op`, `why` and `options`, which is what the model
// reasons over when it decides how to elevate.
void enforce_privilege(PrivilegeLevel need, const TokenInfo& token, const std::string& op,
                       const std::string& why,
                       const std::vector<ElevationOption>& options);

Json elevation_options_to_json(const std::vector<ElevationOption>& options);

// Test hook. When suppressed, VMBRIDGE_FAKE_TOKEN is ignored. The `privilege
// elevate` launcher sets this for the elevated child so a simulated non-admin
// parent cannot make the genuinely elevated child simulate itself as non-admin.
void set_fake_token_suppressed(bool suppressed);

}  // namespace vmb
