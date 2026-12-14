// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include "util/args.hpp"
#include "util/error.hpp"

using vmb::Args;

TEST_CASE("args: options, switches and positionals") {
  const std::vector<std::string> argv = {"vm",     "create", "--name", "demo",
                                         "--cpu",  "4",      "--start", "--tag", "a",
                                         "--tag",  "b"};
  const Args args = Args::parse(argv, 0, vmb::common_switch_names());

  REQUIRE(args.positionals().size() == 2);
  CHECK(args.positionals()[0] == "vm");
  CHECK(args.positionals()[1] == "create");
  CHECK(args.get("name") == "demo");
  CHECK(args.get_int("cpu", 0) == 4);
  CHECK(args.flag("start"));
  CHECK(args.all("tag") == std::vector<std::string>{"a", "b"});
}

TEST_CASE("args: --name=value form") {
  const Args args = Args::parse({"--id=abc123", "--disposition=sandbox"}, 0,
                                vmb::common_switch_names());
  CHECK(args.get("id") == "abc123");
  CHECK(args.get("disposition") == "sandbox");
}

TEST_CASE("args: switch does not swallow a following positional") {
  // This is the ambiguity the switch whitelist exists to resolve.
  const Args args = Args::parse({"stop", "--force", "abc123"}, 0, vmb::common_switch_names());
  CHECK(args.flag("force"));
  REQUIRE(args.positionals().size() == 2);
  CHECK(args.positionals()[1] == "abc123");
  CHECK_FALSE(args.maybe("force").has_value());
}

TEST_CASE("args: missing value is rejected") {
  CHECK_THROWS_AS(Args::parse({"--name"}, 0, vmb::common_switch_names()), vmb::Error);
}

TEST_CASE("args: unknown short option is rejected") {
  CHECK_THROWS_AS(Args::parse({"-x"}, 0, vmb::common_switch_names()), vmb::Error);
}

TEST_CASE("args: non-integer where integer expected") {
  const Args args = Args::parse({"--cpu", "lots"}, 0, vmb::common_switch_names());
  CHECK_THROWS_AS(args.get_int("cpu", 0), vmb::Error);
}

TEST_CASE("args: set_option supports positional lifting") {
  Args args = Args::parse({"start"}, 0, vmb::common_switch_names());
  CHECK_FALSE(args.has("id"));
  args.set_option("id", "abc");
  CHECK(args.get("id") == "abc");
}
