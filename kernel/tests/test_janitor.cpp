// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <filesystem>
#include <memory>
#include <string>

#include "core/backends.hpp"
#include "core/context.hpp"
#include "core/janitor.hpp"
#include "core/paths.hpp"
#include "core/session.hpp"
#include "core/store.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

using namespace vmb;

namespace {

struct SweepFixture {
  std::filesystem::path dir;
  Context ctx;

  SweepFixture() {
    dir = std::filesystem::temp_directory_path() / ("vmbridge-sweep-" + text::new_id(8));
    std::filesystem::create_directories(dir);
    ctx.paths = Paths::resolve(path_to_utf8(dir));
    ctx.paths.ensure_directories();
    ctx.store = std::make_unique<Store>(ctx.paths.state_db);
    ctx.registry = std::make_unique<BackendRegistry>(&ctx.paths, ctx.store.get());
    ctx.session = "session-owner";
    ctx.explicit_session = true;
    ctx.token.is_admin = true;
  }

  ~SweepFixture() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }

  // Inserts a VM record and (for mock) the backend record file, so destroy()
  // has something real to remove.
  VmRecord add_vm(const std::string& name, const std::string& disposition,
                  const std::string& expire_at, const std::string& state = "off") {
    VmRecord vm;
    vm.id = text::new_id(12);
    vm.backend = "mock";
    vm.name = name;
    vm.owner_session = "session-owner";
    vm.disposition = disposition;
    vm.expire_at = expire_at;
    vm.state = state;
    vm.created_at = ctx.store->now();
    vm.updated_at = vm.created_at;
    vm.config = "{}";

    Backend* backend = ctx.registry->find("mock");
    REQUIRE(backend != nullptr);
    BackendEnv env = ctx.env();
    VmSpec spec;
    spec.name = name;
    vm.backend_ref = backend->create(env, spec);
    ctx.store->vm_insert(vm);
    return vm;
  }
};

std::string past_instant(int seconds_ago) {
  const auto now = *text::parse_instant(text::now_iso8601());
  return text::to_iso8601(now - seconds_ago);
}

std::string future_instant(int seconds_ahead) {
  const auto now = *text::parse_instant(text::now_iso8601());
  return text::to_iso8601(now + seconds_ahead);
}

}  // namespace

TEST_CASE("janitor: expired sandbox is destroyed and removed") {
  SweepFixture fixture;
  const VmRecord vm = fixture.add_vm("expired", "sandbox", past_instant(60));
  CHECK(std::filesystem::exists(fixture.ctx.paths.mock_dir / (vm.backend_ref + ".json")));

  const SweepOutcome outcome = sweep_expired(fixture.ctx);

  CHECK(outcome.examined == 1);
  CHECK(outcome.destroyed == 1);
  CHECK(outcome.failed == 0);
  CHECK_FALSE(fixture.ctx.store->vm_get(vm.id, nullptr));
  CHECK_FALSE(std::filesystem::exists(fixture.ctx.paths.mock_dir / (vm.backend_ref + ".json")));
}

TEST_CASE("janitor: a sandbox that has not expired survives") {
  SweepFixture fixture;
  const VmRecord vm = fixture.add_vm("alive", "sandbox", future_instant(3600));

  const SweepOutcome outcome = sweep_expired(fixture.ctx);

  CHECK(outcome.examined == 0);
  CHECK(outcome.destroyed == 0);
  CHECK(fixture.ctx.store->vm_get(vm.id, nullptr));
}

TEST_CASE("janitor: persistent VMs are never swept, even with a stale expire_at") {
  SweepFixture fixture;
  // Defensive: a persistent record should not carry expire_at, but if it does the
  // sweep must ignore it rather than destroy a non-disposable VM.
  const VmRecord vm = fixture.add_vm("keep", "persistent", past_instant(600));

  const SweepOutcome outcome = sweep_expired(fixture.ctx);

  CHECK(outcome.examined == 0);
  CHECK(outcome.destroyed == 0);
  CHECK(fixture.ctx.store->vm_get(vm.id, nullptr));
}

TEST_CASE("janitor: running sandbox is stopped before destruction") {
  SweepFixture fixture;
  const VmRecord vm = fixture.add_vm("running", "sandbox", past_instant(5), "running");

  const SweepOutcome outcome = sweep_expired(fixture.ctx);

  CHECK(outcome.destroyed == 1);
  CHECK_FALSE(fixture.ctx.store->vm_get(vm.id, nullptr));
}

TEST_CASE("janitor: dry run reports without destroying") {
  SweepFixture fixture;
  const VmRecord vm = fixture.add_vm("dried", "sandbox", past_instant(30));

  const SweepOutcome outcome = sweep_expired(fixture.ctx, /*dry_run=*/true);

  CHECK(outcome.examined == 1);
  CHECK(outcome.destroyed == 0);
  REQUIRE(outcome.details.size() == 1);
  CHECK(outcome.details[0]["action"] == "would-expire");
  CHECK(fixture.ctx.store->vm_get(vm.id, nullptr));
  CHECK(std::filesystem::exists(fixture.ctx.paths.mock_dir / (vm.backend_ref + ".json")));
}

TEST_CASE("janitor: sweep is idempotent") {
  SweepFixture fixture;
  fixture.add_vm("once", "sandbox", past_instant(10));

  const SweepOutcome first = sweep_expired(fixture.ctx);
  const SweepOutcome second = sweep_expired(fixture.ctx);

  CHECK(first.destroyed == 1);
  CHECK(second.examined == 0);
  CHECK(second.destroyed == 0);
}

TEST_CASE("janitor: sweeping every owner, not only the caller") {
  SweepFixture fixture;
  VmRecord foreign = fixture.add_vm("foreign", "sandbox", past_instant(20));
  foreign.owner_session = "someone-else";
  fixture.ctx.store->vm_update(foreign);

  const SweepOutcome outcome = sweep_expired(fixture.ctx);
  CHECK(outcome.destroyed == 1);
  CHECK_FALSE(fixture.ctx.store->vm_get(foreign.id, nullptr));
}

TEST_CASE("janitor: expired grants are purged") {
  SweepFixture fixture;
  GrantRecord grant;
  grant.id = text::new_id(8);
  grant.owner_session = "session-owner";
  grant.grantee_session = "guest";
  grant.until = "2000-01-01T00:00:00Z";
  grant.created_at = fixture.ctx.store->now();
  fixture.ctx.store->grant_insert(grant);

  const SweepOutcome outcome = sweep_expired(fixture.ctx);
  CHECK(outcome.grants_purged == 1);
  CHECK_FALSE(fixture.ctx.store->grant_active("session-owner", "guest", "any"));
}

TEST_CASE("janitor: expiry audit entry names the sandbox") {
  SweepFixture fixture;
  const VmRecord vm = fixture.add_vm("audited", "sandbox", past_instant(15));
  sweep_expired(fixture.ctx);

  const auto records = fixture.ctx.store->audit_list("", vm.id, 10);
  REQUIRE(records.size() == 1);
  CHECK(records[0].op == "sandbox.expire");
  CHECK(records[0].result.find("destroyed") != std::string::npos);
}
