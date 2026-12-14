// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <string>

#include "core/privilege.hpp"
#include "util/error.hpp"

using namespace vmb;

namespace {
TokenInfo admin_token() {
  TokenInfo token;
  token.is_admin = true;
  token.in_admin_group = true;
  token.elevation_type = 2;  // TokenElevationTypeFull
  token.user = "tester";
  return token;
}

TokenInfo plain_token() {
  TokenInfo token;
  token.is_admin = false;
  token.in_admin_group = false;
  // TOKEN_ELEVATION_TYPE: Default = 1, Full = 2, Limited = 3.
  token.elevation_type = 3;  // TokenElevationTypeLimited
  token.user = "tester";
  return token;
}
}  // namespace

TEST_CASE("privilege: level names are stable wire values") {
  CHECK(std::string(privilege_name(PrivilegeLevel::None)) == "none");
  CHECK(std::string(privilege_name(PrivilegeLevel::Admin)) == "admin");
}

TEST_CASE("privilege: satisfaction rules") {
  CHECK(satisfies(PrivilegeLevel::None, plain_token()));
  CHECK_FALSE(satisfies(PrivilegeLevel::Admin, plain_token()));
  CHECK(satisfies(PrivilegeLevel::Admin, admin_token()));
}

TEST_CASE("privilege: enforcement passes when satisfied") {
  CHECK_NOTHROW(enforce_privilege(PrivilegeLevel::Admin, admin_token(), "vm.create", "why",
                                 {}));
  CHECK_NOTHROW(enforce_privilege(PrivilegeLevel::None, plain_token(), "vm.list", "", {}));
}

TEST_CASE("privilege: enforcement throws a structured PERMISSION_INSUFFICIENT") {
  const TokenInfo token = plain_token();
  try {
    enforce_privilege(PrivilegeLevel::Admin, token, "vm.create", "needs admin",
                      elevation_options(PrivilegeLevel::Admin, token, true));
    FAIL("expected PERMISSION_INSUFFICIENT");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::PermissionInsufficient);
    const Json& extra = error.extra();
    CHECK(extra["needs"] == "admin");
    CHECK(extra["current"] == "none");
    CHECK(extra["op"] == "vm.create");
    REQUIRE(extra.contains("options"));
    REQUIRE(extra["options"].is_array());
    // uac-self is always offered; delegate only in DSH mode.
    bool has_uac = false;
    bool has_delegate = false;
    for (const auto& option : extra["options"]) {
      const std::string id = option["id"].get<std::string>();
      if (id == "uac-self") has_uac = true;
      if (id == "delegate") has_delegate = true;
    }
    CHECK(has_uac);
    CHECK(has_delegate);
  }
}

TEST_CASE("privilege: delegate route is absent outside DSH mode") {
  const TokenInfo token = plain_token();
  const auto options = elevation_options(PrivilegeLevel::Admin, token, false);
  bool has_delegate = false;
  for (const auto& option : options) {
    if (option.id == "delegate") has_delegate = true;
  }
  CHECK_FALSE(has_delegate);
  CHECK_FALSE(options.empty());
}

TEST_CASE("privilege: satisfied needs offer no elevation route") {
  const auto options = elevation_options(PrivilegeLevel::Admin, admin_token(), true);
  CHECK(options.empty());
}

TEST_CASE("privilege: token json is machine readable") {
  const Json admin = token_to_json(admin_token());
  CHECK(admin["is_admin"] == true);
  CHECK(admin["level"] == "admin");
  CHECK(admin["elevation_type"] == "full");

  const Json plain = token_to_json(plain_token());
  CHECK(plain["is_admin"] == false);
  CHECK(plain["level"] == "none");
  CHECK(plain["elevation_type"] == "limited");
}

TEST_CASE("privilege: real token probe reports a coherent level") {
  const TokenInfo token = current_token();
  // Whatever the test host runs as, the derived level must agree with is_admin.
  const bool expected = satisfies(PrivilegeLevel::Admin, token);
  CHECK(expected == token.is_admin);
}
