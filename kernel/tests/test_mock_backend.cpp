// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <filesystem>
#include <memory>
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
