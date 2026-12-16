// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

#include "backends/common.hpp"
#include "core/backends.hpp"
#include "core/paths.hpp"
#include "core/session.hpp"
#include "core/store.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

using namespace vmb;

namespace {

struct MockFixture {
  std::filesystem::path dir;
  Paths paths;
  std::unique_ptr<Store> store;
  std::unique_ptr<Backend> backend;
  BackendEnv env;

  MockFixture() {
    dir = std::filesystem::temp_directory_path() / ("vmbridge-mock-" + text::new_id(8));
    std::filesystem::create_directories(dir);
    paths = Paths::resolve(path_to_utf8(dir));
    paths.ensure_directories();
    store = std::make_unique<Store>(paths.state_db);
    backend = make_mock_backend();
    env.paths = &paths;
    env.store = store.get();
    backend->bind(env);
  }

  ~MockFixture() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

VmSpec make_spec(const std::string& name) {
  VmSpec spec;
  spec.name = name;
  spec.cpu = 2;
  spec.mem_mb = 2048;
  spec.disk_gb = 40;
  return spec;
}

}  // namespace

TEST_CASE("mock backend: declares working capabilities") {
  MockFixture fixture;
  CHECK(fixture.backend->id() == "mock");
  CHECK(fixture.backend->implemented());
  std::string reason;
  CHECK(fixture.backend->available(&reason));
  const Capabilities caps = fixture.backend->capabilities();
  CHECK(caps.create);
  CHECK(caps.configure);
  CHECK(caps.snapshot);
  CHECK(caps.sandbox_disks);
  CHECK(caps.screenshot == ScreenshotLevel::Full);
  CHECK(caps.input == InputLevel::Full);
}

TEST_CASE("mock backend: create persists state across processes") {
  MockFixture fixture;
  const std::string ref = fixture.backend->create(fixture.env, make_spec("demo"));
  CHECK_FALSE(ref.empty());
  CHECK(std::filesystem::exists(fixture.paths.mock_dir / (ref + ".json")));

  const VmRuntimeState state = fixture.backend->state(fixture.env, ref);
  CHECK(state.state == "off");
}

TEST_CASE("mock backend: power transitions") {
  MockFixture fixture;
  const std::string ref = fixture.backend->create(fixture.env, make_spec("demo"));

  fixture.backend->power(fixture.env, ref, "start");
  CHECK(fixture.backend->state(fixture.env, ref).state == "running");

  fixture.backend->power(fixture.env, ref, "pause");
  CHECK(fixture.backend->state(fixture.env, ref).state == "paused");

  fixture.backend->power(fixture.env, ref, "resume");
  CHECK(fixture.backend->state(fixture.env, ref).state == "running");

  fixture.backend->power(fixture.env, ref, "shutdown");
  CHECK(fixture.backend->state(fixture.env, ref).state == "off");

  CHECK_THROWS_AS(fixture.backend->power(fixture.env, ref, "explode"), Error);
}

TEST_CASE("mock backend: configure and destroy") {
  MockFixture fixture;
  const std::string ref = fixture.backend->create(fixture.env, make_spec("demo"));

  fixture.backend->configure(fixture.env, ref, Json{{"cpu", 8}});
  CHECK(std::filesystem::exists(fixture.paths.mock_dir / (ref + ".json")));

  fixture.backend->destroy(fixture.env, ref);
  CHECK_FALSE(std::filesystem::exists(fixture.paths.mock_dir / (ref + ".json")));
  CHECK_THROWS_AS(fixture.backend->state(fixture.env, ref), Error);
}

TEST_CASE("mock backend: unknown ref reports BACKEND_ERROR") {
  MockFixture fixture;
  try {
    fixture.backend->state(fixture.env, "does-not-exist");
    FAIL("expected an error");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::BackendError);
  }
}

TEST_CASE("snapshot names use the portable 2-40 character config-id form") {
  CHECK(valid_snapshot_name("ab"));
  CHECK(valid_snapshot_name("snap-1"));
  CHECK(valid_snapshot_name("Snapshot_01"));
  CHECK(valid_snapshot_name(std::string(40, 'a')));
  CHECK_FALSE(valid_snapshot_name(""));
  CHECK_FALSE(valid_snapshot_name("a"));
  CHECK_FALSE(valid_snapshot_name("1snap"));
  CHECK_FALSE(valid_snapshot_name("_snap"));
  CHECK_FALSE(valid_snapshot_name("snap.1"));
  CHECK_FALSE(valid_snapshot_name("snap 1"));
  CHECK_FALSE(valid_snapshot_name(std::string(41, 'a')));
}

TEST_CASE("mock backend: snapshot lifecycle persists and restores VM state") {
  MockFixture fixture;
  const std::string ref = fixture.backend->create(fixture.env, make_spec("demo"));
  fixture.backend->configure(fixture.env, ref, Json{{"cpu", 4}, {"mem_mb", 4096}});
  fixture.backend->power(fixture.env, ref, "start");

  const SnapshotInfo created =
      fixture.backend->snapshot_create(fixture.env, ref, "baseline", "before change");
  CHECK(created.name == "baseline");
  CHECK(created.description == "before change");
  CHECK_FALSE(created.created_at.empty());
  CHECK(created.state == "running");

  auto listed = fixture.backend->snapshot_list(fixture.env, ref);
  REQUIRE(listed.size() == 1);
  CHECK(listed[0].name == "baseline");
  CHECK(listed[0].description == "before change");
  CHECK(listed[0].state == "running");
  CHECK_FALSE(listed[0].created_at.empty());

  // The snapshot table lives in the on-disk VM record, not in process memory.
  auto reopened = make_mock_backend();
  reopened->bind(fixture.env);
  CHECK(reopened->snapshot_list(fixture.env, ref).size() == 1);

  try {
    fixture.backend->snapshot_create(fixture.env, ref, "baseline", "again");
    FAIL("expected ALREADY_EXISTS");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::AlreadyExists);
  }
  try {
    fixture.backend->snapshot_create(fixture.env, ref, "bad name", "");
    FAIL("expected INVALID_ARGUMENT");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::InvalidArgument);
  }

  fixture.backend->configure(fixture.env, ref, Json{{"cpu", 8}, {"mem_mb", 1024}});
  fixture.backend->power(fixture.env, ref, "pause");
  const SnapshotInfo restored = fixture.backend->snapshot_restore(fixture.env, ref, "baseline");
  CHECK(restored.name == "baseline");
  CHECK(fixture.backend->state(fixture.env, ref).state == "running");

  std::ifstream in(fixture.paths.mock_dir / (ref + ".json"), std::ios::binary);
  REQUIRE(in.good());
  std::ostringstream buffer;
  buffer << in.rdbuf();
  const Json record = Json::parse(buffer.str());
  CHECK(record["state"] == "running");
  // VM configuration metadata belongs to the kernel store; the mock snapshot
  // restores the backend-owned runtime state.
  CHECK(record["cpu"] == 8);
  CHECK(record["mem_mb"] == 1024);
  CHECK(record["snapshots"].size() == 1);

  fixture.backend->snapshot_delete(fixture.env, ref, "baseline");
  CHECK(fixture.backend->snapshot_list(fixture.env, ref).empty());
  try {
    fixture.backend->snapshot_restore(fixture.env, ref, "baseline");
    FAIL("expected NOT_FOUND");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::NotFound);
  }
  try {
    fixture.backend->snapshot_delete(fixture.env, ref, "baseline");
    FAIL("expected NOT_FOUND");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::NotFound);
  }
}

TEST_CASE("session scoping: owner sees, stranger does not, grant opens") {
  MockFixture fixture;
  VmRecord vm;
  vm.id = "vm-1";
  vm.backend = "mock";
  vm.backend_ref = "ref-1";
  vm.name = "scoped";
  vm.owner_session = "session-a";
  vm.disposition = "persistent";
  vm.state = "off";
  vm.created_at = text::now_iso8601();
  vm.updated_at = vm.created_at;
  fixture.store->vm_insert(vm);

  CHECK(can_access(*fixture.store, "session-a", vm));
  CHECK_FALSE(can_access(*fixture.store, "session-b", vm));

  try {
    require_access(*fixture.store, "session-b", vm, "start");
    FAIL("expected NO_GRANT");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::NoGrant);
    CHECK(error.extra()["owner_session"] == "session-a");
    CHECK(error.extra().contains("hint"));
  }

  GrantRecord grant;
  grant.id = text::new_id(8);
  grant.owner_session = "session-a";
  grant.grantee_session = "session-b";
  grant.vm_id = "vm-1";
  grant.created_at = text::now_iso8601();
  fixture.store->grant_insert(grant);

  CHECK(can_access(*fixture.store, "session-b", vm));
  CHECK_NOTHROW(require_access(*fixture.store, "session-b", vm, "start"));
}

TEST_CASE("session: local session ids are recognised") {
  CHECK(is_local_session("local-cli:tester"));
  CHECK_FALSE(is_local_session("dsh:abc123"));
}
