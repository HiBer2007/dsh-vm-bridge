// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace vmb::rfb {

// X11 keysym values used by RFB KeyEvent messages.
constexpr std::uint32_t kKeyBackspace = 0xFF08;
constexpr std::uint32_t kKeyTab = 0xFF09;
constexpr std::uint32_t kKeyReturn = 0xFF0D;
constexpr std::uint32_t kKeyEscape = 0xFF1B;
constexpr std::uint32_t kKeyDelete = 0xFFFF;
constexpr std::uint32_t kKeyHome = 0xFF50;
constexpr std::uint32_t kKeyLeft = 0xFF51;
constexpr std::uint32_t kKeyUp = 0xFF52;
constexpr std::uint32_t kKeyRight = 0xFF53;
constexpr std::uint32_t kKeyDown = 0xFF54;
constexpr std::uint32_t kKeyPageUp = 0xFF55;
constexpr std::uint32_t kKeyPageDown = 0xFF56;
constexpr std::uint32_t kKeyEnd = 0xFF57;
constexpr std::uint32_t kKeyShiftLeft = 0xFFE1;
constexpr std::uint32_t kKeyControlLeft = 0xFFE3;
constexpr std::uint32_t kKeyMetaLeft = 0xFFE7;
constexpr std::uint32_t kKeyAltLeft = 0xFFE9;

// Maps one printable ASCII character (or \n, \t, \r) to its keysym.
std::optional<std::uint32_t> keysym_for_char(char c);

// Maps a friendly key name ("enter", "esc", "f5", "left", "ctrl", ...) to keysym.
std::optional<std::uint32_t> keysym_for_name(const std::string& name);

// Splits "ctrl+alt+del" into modifiers and a final key name.
struct ComboParts {
  std::vector<std::string> modifiers;
  std::string key;
};
std::optional<ComboParts> parse_combo(const std::string& combo);

}  // namespace vmb::rfb
