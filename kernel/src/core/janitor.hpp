// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include "core/context.hpp"
#include "util/json.hpp"

namespace vmb {

// Result of one expiry sweep. Both the one-shot `janitor` command and the lazy
// sweep that runs before VM commands report through this shape.
struct SweepOutcome {
  int examined = 0;
  int destroyed = 0;
  int failed = 0;
  int grants_purged = 0;
  Json details = Json::array();

  Json to_json() const;
};

// Deletes every sandbox VM whose `expire_at` has passed and purges expired
// grants. Sweeping covers all owners on purpose: expiry cleanup is a system
// duty, not a per-session one. `dry_run` reports without touching anything.
SweepOutcome sweep_expired(Context& ctx, bool dry_run = false);

}  // namespace vmb
