// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <chrono>
#include <string>

#include "util/text.hpp"

using namespace vmb::text;

TEST_CASE("text: trim and case") {
  CHECK(trim("  hello \t\n") == "hello");
  CHECK(trim("") == "");
  CHECK(to_lower("AbC") == "abc");
  CHECK(iequals("Sandbox", "sandbox"));
}

TEST_CASE("text: predicates and splitting") {
  CHECK(starts_with("local-cli:user", "local-cli"));
  CHECK(ends_with("2026-12-14T00:00:00Z", "Z"));
  CHECK_FALSE(starts_with("abc", "b"));
  CHECK(split("a,b,,c", ',') == std::vector<std::string>{"a", "b", "", "c"});
  CHECK(join({"a", "b"}, ",") == "a,b");
  CHECK(replace_all("a-b-c", "-", "_") == "a_b_c");
}

TEST_CASE("text: relative durations parse to future instants") {
  const auto plus_two_hours = parse_instant("+2h");
  REQUIRE(plus_two_hours.has_value());

  const auto now = parse_instant(now_iso8601());
  REQUIRE(now.has_value());
  CHECK(*plus_two_hours > *now);
  CHECK(*plus_two_hours - *now <= 2 * 3600 + 5);
  CHECK(*plus_two_hours - *now >= 2 * 3600 - 5);
}

TEST_CASE("text: absolute instants round-trip") {
  const auto parsed = parse_instant("2026-12-14T20:00:00Z");
  REQUIRE(parsed.has_value());
  CHECK(to_iso8601(*parsed) == "2026-12-14T20:00:00Z");
}

TEST_CASE("text: malformed instants are rejected") {
  CHECK_FALSE(parse_instant("").has_value());
  CHECK_FALSE(parse_instant("2026-12-14 20:00:00").has_value());  // no T / no Z
  CHECK_FALSE(parse_instant("2026-12-14T20:00:00").has_value());  // no Z
  CHECK_FALSE(parse_instant("+2x").has_value());
  CHECK_FALSE(parse_instant("2026-13-01T00:00:00Z").has_value());
}

TEST_CASE("text: seconds_until sign") {
  CHECK(seconds_until("2000-01-01T00:00:00Z") < 0);
  const auto in_two_hours = to_iso8601(*parse_instant("+2h") + *parse_instant(now_iso8601()));
  CHECK(seconds_until(in_two_hours) > 0);
}

TEST_CASE("text: ids are unique hex") {
  const std::string a = new_id(12);
  const std::string b = new_id(12);
  CHECK(a.size() == 12);
  CHECK(b.size() == 12);
  CHECK(a != b);
  bool all_hex = true;
  for (char c : a) {
    const bool is_digit = c >= '0' && c <= '9';
    const bool is_lower_hex = c >= 'a' && c <= 'f';
    if (!is_digit && !is_lower_hex) all_hex = false;
  }
  CHECK(all_hex);
}
