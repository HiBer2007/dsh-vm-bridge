// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vmb::text {

std::string trim(std::string_view s);
std::string to_lower(std::string_view s);
bool starts_with(std::string_view s, std::string_view prefix);
bool ends_with(std::string_view s, std::string_view suffix);
bool iequals(std::string_view a, std::string_view b);

std::vector<std::string> split(std::string_view s, char sep);
std::string join(const std::vector<std::string>& parts, std::string_view sep);
std::string replace_all(std::string input, std::string_view from, std::string_view to);

// UTF-8 <-> UTF-16 conversion (Windows wide APIs).
std::wstring to_wide(const std::string& utf8);
std::string to_utf8(const std::wstring& wide);

// Converts bytes produced by a legacy console program (system ANSI code page,
// e.g. GBK output from `net localgroup`) into UTF-8. Returns the input when it
// already is valid UTF-8.
std::string from_ansi(const std::string& bytes);
bool is_valid_utf8(const std::string& text);

// ISO-8601 UTC timestamp with second precision, e.g. 2026-12-14T06:14:20Z.
std::string now_iso8601();
std::string to_iso8601(std::int64_t unix_seconds);

// Parses an ISO-8601 instant ("2026-12-14T06:14:20Z", trailing Z required) or
// a relative duration ("+2h", "+30m", "+45s", "+1d"). Returns unix seconds.
std::optional<std::int64_t> parse_instant(std::string_view s);

// Seconds from now until the given instant; negative when already past.
std::int64_t seconds_until(std::string_view iso8601);

// 12 lowercase hex characters, cryptographically irrelevant but collision-safe
// enough for local identifiers.
std::string new_id(std::size_t length = 12);

// Truncates to at most `max_bytes` without splitting a UTF-8 sequence.
std::string truncate_utf8(std::string_view s, std::size_t max_bytes);

// Byte length of a UTF-8 string (code points are not counted).
std::size_t utf8_length(std::string_view s);

}  // namespace vmb::text
