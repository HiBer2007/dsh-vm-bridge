// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "rfb/keysym.hpp"

#include <algorithm>
#include <cctype>

#include "util/text.hpp"

namespace vmb::rfb {

std::optional<std::uint32_t> keysym_for_char(char c) {
  if (c >= 0x20 && c <= 0x7E) return static_cast<std::uint32_t>(c);
  switch (c) {
    case '\r':
    case '\n': return kKeyReturn;
    case '\t': return kKeyTab;
    case '\b': return kKeyBackspace;
    case 0x1B: return kKeyEscape;
    default: return std::nullopt;
  }
}

std::optional<std::uint32_t> keysym_for_name(const std::string& raw) {
  const std::string name = text::to_lower(text::trim(raw));
  if (name.empty()) return std::nullopt;
  if (name.size() == 1) return keysym_for_char(name[0]);

  if (name == "enter" || name == "return") return kKeyReturn;
  if (name == "tab") return kKeyTab;
  if (name == "esc" || name == "escape") return kKeyEscape;
  if (name == "backspace") return kKeyBackspace;
  if (name == "delete" || name == "del") return kKeyDelete;
  if (name == "space") return static_cast<std::uint32_t>(' ');
  if (name == "home") return kKeyHome;
  if (name == "end") return kKeyEnd;
  if (name == "left") return kKeyLeft;
  if (name == "up") return kKeyUp;
  if (name == "right") return kKeyRight;
  if (name == "down") return kKeyDown;
  if (name == "pageup" || name == "pgup") return kKeyPageUp;
  if (name == "pagedown" || name == "pgdn") return kKeyPageDown;
  if (name == "ctrl" || name == "control") return kKeyControlLeft;
  if (name == "alt") return kKeyAltLeft;
  if (name == "shift") return kKeyShiftLeft;
  if (name == "win" || name == "meta" || name == "super") return kKeyMetaLeft;

  if (name.size() >= 2 && name[0] == 'f' &&
      std::all_of(name.begin() + 1, name.end(),
                  [](unsigned char c) { return std::isdigit(c) != 0; })) {
    const int index = std::stoi(name.substr(1));
    if (index >= 1 && index <= 12) return 0xFFBEu + static_cast<std::uint32_t>(index - 1);
  }
  return std::nullopt;
}

std::optional<ComboParts> parse_combo(const std::string& combo) {
  const std::string trimmed = text::trim(combo);
  if (trimmed.empty()) return std::nullopt;

  std::vector<std::string> parts = text::split(trimmed, '+');
  if (parts.empty()) return std::nullopt;

  ComboParts parsed;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    const std::string part = text::trim(parts[i]);
    if (part.empty()) return std::nullopt;
    if (i + 1 == parts.size()) {
      parsed.key = part;
    } else {
      parsed.modifiers.push_back(part);
    }
  }
  if (parsed.key.empty()) return std::nullopt;
  return parsed;
}

}  // namespace vmb::rfb
