// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <filesystem>
#include <memory>
#include <string>

#include "core/paths.hpp"
#include "core/store.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

using namespace vmb;

namespace {

// Creates a throwaway state directory for one test case.
struct TempStore {
  std::filesystem::path dir;
  std::unique_ptr<Store> store;

  TempStore() {
    dir = std::filesystem::temp_directory_path() /
          ("vmbridge-test-" + text::new_id(8));
    std::filesystem::create_directories(dir);
    store = std::make_unique<Store>(dir / "state.db");
  }

  ~TempStore() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

VmRecord make_vm(const std::string& name, const std::string& owner,
                 const std::string& disposition = "persistent",
                 const std::string& expire_at = "") {
  VmRecord vm;
  vm.id = text::new_id(12);
  vm.backend = "mock";
  vm.backend_ref = "ref-" + vm.id;
  vm.name = name;
  vm.owner_session = owner;
  vm.disposition = disposition;
  vm.expire_at = expire_at;
  vm.state = "off";
  vm.config = R"({"cpu":2,"mem_mb":2048})";
  vm.tags = "dev,tools";
  vm.created_at = text::now_iso8601();
  vm.updated_at = vm.created_at;
  return vm;
}

}  // namespace

TEST_CASE("store: meta round-trip and defaults") {
  TempStore temp;
  CHECK(temp.store->meta_get("active_backend", "hyperv") == "hyperv");
  temp.store->meta_set("active_backend", "mock");
  CHECK(temp.store->meta_get("active_backend", "hyperv") == "mock");
  CHECK(temp.store->meta_has("active_backend"));
  CHECK_FALSE(temp.store->meta_has("missing.key"));
}

TEST_CASE("store: vm insert, get, update and delete") {
  TempStore temp;
  VmRecord vm = make_vm("demo", "session-a");
  temp.store->vm_insert(vm);

  VmRecord loaded;
  REQUIRE(temp.store->vm_get(vm.id, &loaded));
  CHECK(loaded.name == "demo");
  CHECK(loaded.owner_session == "session-a");

  CHECK(temp.store->vm_set_state(vm.id, "running", "start for test"));
  REQUIRE(temp.store->vm_get(vm.id, &loaded));
  CHECK(loaded.state == "running");
  CHECK(loaded.last_purpose == "start for test");

  CHECK(temp.store->vm_delete(vm.id));
  CHECK_FALSE(temp.store->vm_get(vm.id, &loaded));
}

TEST_CASE("store: vm listing scopes by owner") {
  TempStore temp;
  temp.store->vm_insert(make_vm("a1", "session-a"));
  temp.store->vm_insert(make_vm("a2", "session-a", "sandbox", "+2h"));
  temp.store->vm_insert(make_vm("b1", "session-b"));

  VmQuery mine;
  mine.owner_session = "session-a";
  CHECK(temp.store->vm_list(mine).size() == 2);

  VmQuery all;
  all.all_owners = true;
  CHECK(temp.store->vm_list(all).size() == 3);

  VmQuery sandbox_only;
  sandbox_only.owner_session = "session-a";
  sandbox_only.disposition = "sandbox";
  CHECK(temp.store->vm_list(sandbox_only).size() == 1);
}

TEST_CASE("store: vm filters by tag and text") {
  TempStore temp;
  temp.store->vm_insert(make_vm("alpha", "s"));
  VmRecord beta = make_vm("beta", "s");
  beta.tags = "prod";
  temp.store->vm_insert(beta);

  VmQuery tagged;
  tagged.owner_session = "s";
  tagged.tag = "dev";
  CHECK(temp.store->vm_list(tagged).size() == 1);

  VmQuery text;
  text.owner_session = "s";
  text.text = "bet";
  const auto rows = temp.store->vm_list(text);
  REQUIRE(rows.size() == 1);
  CHECK(rows[0].name == "beta");
}

TEST_CASE("store: grants decide cross-session access") {
  TempStore temp;
  CHECK_FALSE(temp.store->grant_active("owner", "guest", "vm1"));

  GrantRecord grant;
  grant.id = text::new_id(8);
  grant.owner_session = "owner";
  grant.grantee_session = "guest";
  grant.vm_id = "vm1";
  grant.until = "";
  grant.created_at = text::now_iso8601();
  temp.store->grant_insert(grant);

  CHECK(temp.store->grant_active("owner", "guest", "vm1"));
  CHECK_FALSE(temp.store->grant_active("owner", "guest", "vm2"));
  CHECK(temp.store->grant_active("owner", "owner", "vm1"));  // owner always

  CHECK(temp.store->grant_revoke(grant.id));
  CHECK_FALSE(temp.store->grant_active("owner", "guest", "vm1"));
}

TEST_CASE("store: expired grants stop working") {
  TempStore temp;
  GrantRecord grant;
  grant.id = text::new_id(8);
  grant.owner_session = "owner";
  grant.grantee_session = "guest";
  grant.until = "2000-01-01T00:00:00Z";
  grant.created_at = text::now_iso8601();
  temp.store->grant_insert(grant);
  CHECK_FALSE(temp.store->grant_active("owner", "guest", "any"));
}

TEST_CASE("store: preset filters cover the eight documented dimensions") {
  TempStore temp;
  auto add = [&](const std::string& id, const std::string& ns, const std::string& name,
                 const std::string& os, const std::string& arch, const std::string& tags,
                 std::int64_t size, const std::string& compat) {
    PresetRecord preset;
    preset.id = id;
    preset.namespace_name = ns;
    preset.name = name;
    preset.title = "Preset " + name;
    preset.summary = "one line";
    preset.detail = "# detail\nwith markdown";
    preset.os = os;
    preset.arch = arch;
    preset.tags = tags;
    preset.format = "vhdx";
    preset.size_bytes = size;
    preset.backend_compat = compat;
    preset.created_at = text::now_iso8601();
    temp.store->preset_insert(preset);
  };

  add("tools:win11", "tools", "win11", "windows", "x64", "dev,browser", 1000, "hyperv,qemu");
  add("tools:ubuntu", "tools", "ubuntu", "linux", "x64", "dev,cli", 500, "qemu,pve");
  add("games:win10", "games", "win10", "windows", "x64", "game", 2000, "hyperv");

  PresetQuery q;
  q.ns = "tools";
  CHECK(temp.store->preset_list(q).size() == 2);

  q = {};
  q.name_like = "win";
  CHECK(temp.store->preset_list(q).size() == 2);

  q = {};
  q.os = "windows";
  CHECK(temp.store->preset_list(q).size() == 2);

  q = {};
  q.arch = "x64";
  CHECK(temp.store->preset_list(q).size() == 3);

  q = {};
  q.tag = "dev";
  CHECK(temp.store->preset_list(q).size() == 2);

  q = {};
  q.backend_compat = "qemu";
  CHECK(temp.store->preset_list(q).size() == 2);

  q = {};
  q.min_size = 1500;
  CHECK(temp.store->preset_list(q).size() == 1);

  q = {};
  q.max_size = 600;
  CHECK(temp.store->preset_list(q).size() == 1);

  q = {};
  q.text = "markdown";
  CHECK(temp.store->preset_list(q).size() == 3);

  q = {};
  q.sort = "size_desc";
  const auto sorted = temp.store->preset_list(q);
  REQUIRE(sorted.size() == 3);
  CHECK(sorted[0].size_bytes == 2000);
}

TEST_CASE("store: preset references are counted and removal works") {
  TempStore temp;
  PresetRecord preset;
  preset.id = "tools:base";
  preset.namespace_name = "tools";
  preset.name = "base";
  preset.title = "Base";
  preset.summary = "s";
  preset.detail = "d";
  preset.created_at = text::now_iso8601();
  temp.store->preset_insert(preset);

  CHECK(temp.store->preset_exists("tools:base"));
  CHECK(temp.store->vm_count_by_preset("tools:base") == 0);

  VmRecord vm = make_vm("on-preset", "s");
  vm.preset_id = "tools:base";
  temp.store->vm_insert(vm);
  CHECK(temp.store->vm_count_by_preset("tools:base") == 1);

  CHECK(temp.store->preset_remove("tools:base"));
  CHECK_FALSE(temp.store->preset_exists("tools:base"));
}

TEST_CASE("store: audit trail is ordered and filterable") {
  TempStore temp;
  temp.store->audit_add("s1", "vm1", "vm.create", "first", Json{{"x", 1}}, Json{{"ok", true}},
                        Json{{"required", "none"}});
  temp.store->audit_add("s2", "vm2", "vm.start", "second", Json::object(),
                        Json{{"error", "NO_GRANT"}}, Json::object());

  const auto all = temp.store->audit_list("", "", 10);
  REQUIRE(all.size() == 2);
  CHECK(all[0].op == "vm.start");  // newest first

  const auto s1 = temp.store->audit_list("s1", "", 10);
  REQUIRE(s1.size() == 1);
  CHECK(s1[0].purpose == "first");

  const auto vm2 = temp.store->audit_list("", "vm2", 10);
  REQUIRE(vm2.size() == 1);
  CHECK(vm2[0].result.find("NO_GRANT") != std::string::npos);
}
