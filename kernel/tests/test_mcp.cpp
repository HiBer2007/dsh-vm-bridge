// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "mcp/tools.hpp"
#include "util/args.hpp"
#include "util/error.hpp"

using namespace vmb;

TEST_CASE("mcp: the catalog exposes the documented tool set") {
  const auto& tools = mcp::catalog();
  CHECK(tools.size() == 23);

  std::set<std::string> names;
  for (const auto& tool : tools) {
    CHECK_FALSE(tool.name.empty());
    CHECK(tool.name.rfind("vm_", 0) == 0);
    CHECK_FALSE(tool.description.empty());
    CHECK(names.insert(tool.name).second);  // no duplicates
  }

  for (const char* expected : {"vm_create", "vm_list", "vm_get", "vm_start", "vm_stop",
                               "vm_shutdown", "vm_delete", "vm_configure",
                               "vm_screen_capture", "vm_input_send", "vm_connect_info",
                               "vm_preset_query", "vm_preset_get", "vm_preset_register",
                               "vm_preset_remove", "vm_auth_request", "vm_backend_use",
                               "vm_backend_status",
                               "vm_backend_operations", "vm_backend_call",
                               "vm_audit_list", "vm_privilege_status",
                               "vm_privilege_elevate"}) {
    CHECK_MESSAGE(names.count(expected) == 1, expected);
  }
}

TEST_CASE("mcp: every tool demands a purpose and closes its schema") {
  for (const auto& tool : mcp::catalog()) {
    const Json& schema = tool.input_schema;
    REQUIRE(schema.is_object());
    CHECK(schema["type"] == "object");
    CHECK(schema["additionalProperties"] == false);

    REQUIRE(schema.contains("properties"));
    const Json& properties = schema["properties"];
    REQUIRE(properties.contains("purpose"));
    CHECK(properties["purpose"]["maxLength"] == 120);
    CHECK(properties["purpose"]["minLength"] == 1);

    REQUIRE(schema.contains("required"));
    bool requires_purpose = false;
    for (const auto& field : schema["required"]) {
      if (field.get<std::string>() == "purpose") requires_purpose = true;
    }
    CHECK_MESSAGE(requires_purpose, tool.name);
  }
}

TEST_CASE("mcp: tool names are stable and unknown tools are null") {
  CHECK(mcp::find_tool("vm_create") != nullptr);
  CHECK(mcp::find_tool("vm_privilege_elevate") != nullptr);
  CHECK(mcp::find_tool("vm_nope") == nullptr);
}

TEST_CASE("mcp: parameter names translate to CLI flags") {
  const Json params = Json{{"name", "demo"},
                           {"purpose", "smoke"},
                           {"start", true},
                           {"tags", Json::array({"a", "b"})},
                           {"expire_at", "+2h"},
                           {"disposition", "sandbox"},
                           {"cpu", 4}};
  const auto tokens = mcp::argv_from_params(params, {"vm", "create"});
  REQUIRE(tokens.size() >= 2);
  CHECK(tokens[0] == "vm");
  CHECK(tokens[1] == "create");

  const Args args = Args::parse(tokens, 0, common_switch_names());
  CHECK(args.positionals().size() == 2);
  CHECK(args.get("name") == "demo");
  CHECK(args.get("purpose") == "smoke");
  CHECK(args.get("expire-at") == "+2h");
  CHECK(args.get("disposition") == "sandbox");
  CHECK(args.get_int("cpu", 0) == 4);
  CHECK(args.flag("start"));
  CHECK(args.all("tag") == std::vector<std::string>{"a", "b"});
}

TEST_CASE("mcp: aliases map onto the CLI vocabulary") {
  const Json params = Json{{"vm_id", "abc"}, {"confirm", true}, {"purpose", "p"}};
  const auto tokens = mcp::argv_from_params(params, {"preset", "remove"});
  const Args args = Args::parse(tokens, 0, common_switch_names());
  CHECK(args.get("vm") == "abc");
  CHECK(args.flag("yes"));
}

TEST_CASE("mcp: session backend selection maps to backend use") {
  const auto select = mcp::argv_from_params(
      Json{{"backend", "hyperv"}, {"purpose", "use hyperv in this session"}},
      {"backend", "use"});
  const Args selected = Args::parse(select, 0, common_switch_names());
  CHECK(selected.positionals() == std::vector<std::string>{"backend", "use"});
  CHECK(selected.get("backend") == "hyperv");

  const auto clear = mcp::argv_from_params(
      Json{{"clear", true}, {"purpose", "follow the global backend"}},
      {"backend", "use"});
  const Args cleared = Args::parse(clear, 0, common_switch_names());
  CHECK(cleared.flag("clear"));
}

TEST_CASE("mcp: backend extra options flatten into repeated --extra flags") {
  const Json params = Json{
      {"purpose", "create with backend options"},
      {"extra", Json{{"guest_os", "windows11-64"}, {"vhv", true}, {"legacy", false}}}};
  const auto tokens = mcp::argv_from_params(params, {"vm", "create"});
  const Args args = Args::parse(tokens, 0, common_switch_names());
  const auto extra = args.all("extra");
  CHECK(std::find(extra.begin(), extra.end(), "guest_os=windows11-64") != extra.end());
  CHECK(std::find(extra.begin(), extra.end(), "vhv") != extra.end());
  CHECK(std::find(extra.begin(), extra.end(), "legacy=false") != extra.end());
}

TEST_CASE("mcp: false booleans and nulls are omitted") {
  const Json params = Json{{"purpose", "p"}, {"force", false}, {"iso", nullptr}};
  const auto tokens = mcp::argv_from_params(params, {"vm", "stop"});
  const Args args = Args::parse(tokens, 0, common_switch_names());
  CHECK_FALSE(args.has("force"));
  CHECK_FALSE(args.has("iso"));
  CHECK(args.get("purpose") == "p");
}

TEST_CASE("mcp: purpose is mandatory, bounded and trimmed") {
  CHECK_NOTHROW(mcp::require_purpose(Json{{"purpose", "start the test VM"}}));

  CHECK_THROWS_AS(mcp::require_purpose(Json::object()), Error);
  CHECK_THROWS_AS(mcp::require_purpose(Json{{"purpose", ""}}), Error);
  CHECK_THROWS_AS(mcp::require_purpose(Json{{"purpose", "   "}}), Error);
  CHECK_THROWS_AS(mcp::require_purpose(Json{{"purpose", 42}}), Error);
  CHECK_THROWS_AS(mcp::require_purpose(Json{{"purpose", std::string(121, 'x')}}), Error);
}

TEST_CASE("mcp: unsupported protocol versions negotiate down to the newest") {
  const auto& versions = mcp::supported_protocol_versions();
  REQUIRE_FALSE(versions.empty());
  CHECK(versions.front() == "2025-06-18");
  CHECK(std::find(versions.begin(), versions.end(), "2024-11-05") != versions.end());
}
