// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "core/janitor.hpp"

#include <filesystem>
#include <vector>

#include "core/backends.hpp"
#include "core/store.hpp"
#include "util/text.hpp"

namespace vmb {

Json SweepOutcome::to_json() const {
  Json out = Json::object();
  out["examined"] = examined;
  out["destroyed"] = destroyed;
  out["failed"] = failed;
  out["grants_purged"] = grants_purged;
  out["details"] = details;
  return out;
}

SweepOutcome sweep_expired(Context& ctx, bool dry_run) {
  SweepOutcome outcome;

  VmQuery query;
  query.all_owners = true;
  query.disposition = "sandbox";
  const std::vector<VmRecord> candidates = ctx.store->vm_list(query);

  for (const VmRecord& vm : candidates) {
    if (vm.expire_at.empty()) continue;
    if (text::seconds_until(vm.expire_at) > 0) continue;

    ++outcome.examined;

    if (dry_run) {
      Json detail = Json::object();
      detail["vm_id"] = vm.id;
      detail["name"] = vm.name;
      detail["expire_at"] = vm.expire_at;
      detail["owner_session"] = vm.owner_session;
      detail["action"] = "would-expire";
      outcome.details.push_back(std::move(detail));
      continue;
    }

    Json detail = Json::object();
    detail["vm_id"] = vm.id;
    detail["name"] = vm.name;
    detail["expire_at"] = vm.expire_at;
    detail["owner_session"] = vm.owner_session;

    Backend* backend = ctx.registry->find(vm.backend);
    std::string error_text;
    if (backend != nullptr && backend->implemented()) {
      // Graceful first, then force: the VM is being discarded either way.
      try {
        if (vm.state == "running" || vm.state == "paused") {
          backend->power(ctx.env(), vm.backend_ref, "shutdown");
        }
      } catch (const Error& error) {
        detail["shutdown_error"] = error.what();
      }
      try {
        backend->destroy(ctx.env(), vm.backend_ref);
      } catch (const Error& error) {
        error_text = error.what();
      }
    } else {
      detail["backend_note"] = "backend is not implemented; removing the record only";
    }

    if (error_text.empty()) {
      std::error_code ignored;
      std::filesystem::remove_all(ctx.paths.images_dir / "vms" / vm.id, ignored);
      ctx.store->vm_delete(vm.id);
      ++outcome.destroyed;
      detail["action"] = "destroyed";
    } else {
      ++outcome.failed;
      detail["action"] = "failed";
      detail["error"] = error_text;
    }

    ctx.store->audit_add(ctx.session, vm.id, "sandbox.expire", "", Json::object(), detail,
                         Json{{"required", "none"}});
    outcome.details.push_back(std::move(detail));
  }

  outcome.grants_purged = static_cast<int>(ctx.store->grant_purge_expired());
  return outcome;
}

}  // namespace vmb
