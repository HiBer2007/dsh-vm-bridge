// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#include "agent/input.hpp"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <optional>

namespace vmb::agent {

namespace {

constexpr int kMaxEventsPerRequest = 256;
constexpr int kMaxTextBytes = 64 * 1024;
constexpr int kMaxWheelSteps = 1000;
constexpr int kMaxCoordinateMagnitude = 1000000;

struct KeySpec {
  WORD vk = 0;
  bool extended = false;
  bool shift = false;
};

struct Modifier {
  WORD vk = 0;
  bool extended = false;
};

enum class EventKind { Move, Click, Wheel, Text, Key, Combo };

struct PreparedEvent {
  EventKind kind = EventKind::Move;
  int x = 0;
  int y = 0;
  bool has_xy = false;
  int dx = 0;
  int dy = 0;
  WORD button_down = 0;
  WORD button_up = 0;
  std::string button_name = "left";
  bool double_click = false;
  std::u16string text;
  KeySpec key;
  std::vector<Modifier> modifiers;
  std::string display;  // original key name or combo
};

std::string lower_ascii(std::string_view text) {
  std::string out(text);
  for (auto& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

std::string trim_ascii_copy(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
                         text[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                         text[end - 1] == '\r' || text[end - 1] == '\n')) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

std::optional<KeySpec> key_from_char(wchar_t character) {
  if (character >= L'a' && character <= L'z') {
    return KeySpec{static_cast<WORD>(L'A' + (character - L'a')), false, false};
  }
  if (character >= L'0' && character <= L'9') {
    return KeySpec{static_cast<WORD>(character), false, false};
  }
  if (character >= 0x21 && character <= 0x7E) {
    const SHORT scan = ::VkKeyScanW(character);
    if (scan == -1) return std::nullopt;
    const BYTE vk = LOBYTE(scan);
    const BYTE state = HIBYTE(scan);
    // Ctrl/Alt (AltGr) requirements are not representable for a single key.
    if ((state & ~1u) != 0) return std::nullopt;
    return KeySpec{static_cast<WORD>(vk), false, (state & 1u) != 0};
  }
  return std::nullopt;
}

std::optional<KeySpec> lookup_key(const std::string& trimmed_raw) {
  std::string name = lower_ascii(trimmed_raw);
  if (name.empty()) return std::nullopt;
  if (name.size() == 1) return key_from_char(static_cast<wchar_t>(name[0]));

  struct Named {
    const char* name;
    WORD vk;
    bool extended;
  };
  static constexpr Named kNames[] = {
      {"enter", VK_RETURN, false},     {"return", VK_RETURN, false},
      {"tab", VK_TAB, false},          {"esc", VK_ESCAPE, false},
      {"escape", VK_ESCAPE, false},    {"backspace", VK_BACK, false},
      {"back", VK_BACK, false},        {"delete", VK_DELETE, true},
      {"del", VK_DELETE, true},        {"insert", VK_INSERT, true},
      {"ins", VK_INSERT, true},        {"space", VK_SPACE, false},
      {"spacebar", VK_SPACE, false},   {"home", VK_HOME, true},
      {"end", VK_END, true},           {"left", VK_LEFT, true},
      {"leftarrow", VK_LEFT, true},    {"up", VK_UP, true},
      {"uparrow", VK_UP, true},        {"right", VK_RIGHT, true},
      {"rightarrow", VK_RIGHT, true},  {"down", VK_DOWN, true},
      {"downarrow", VK_DOWN, true},    {"pageup", VK_PRIOR, true},
      {"pgup", VK_PRIOR, true},        {"prior", VK_PRIOR, true},
      {"pagedown", VK_NEXT, true},     {"pgdn", VK_NEXT, true},
      {"next", VK_NEXT, true},         {"pause", VK_PAUSE, false},
      {"capslock", VK_CAPITAL, false}, {"caps", VK_CAPITAL, false},
      {"numlock", VK_NUMLOCK, true},   {"scrolllock", VK_SCROLL, false},
      {"scroll", VK_SCROLL, false},    {"printscreen", VK_SNAPSHOT, true},
      {"prtsc", VK_SNAPSHOT, true},    {"print", VK_SNAPSHOT, true},
      {"snapshot", VK_SNAPSHOT, true}, {"apps", VK_APPS, true},
      {"menu", VK_APPS, true},         {"contextmenu", VK_APPS, true},
      {"ctrl", VK_CONTROL, false},     {"control", VK_CONTROL, false},
      {"lctrl", VK_LCONTROL, false},   {"rctrl", VK_RCONTROL, true},
      {"shift", VK_SHIFT, false},      {"lshift", VK_LSHIFT, false},
      {"rshift", VK_RSHIFT, false},    {"alt", VK_MENU, false},
      {"lalt", VK_LMENU, false},       {"ralt", VK_RMENU, true},
      {"win", VK_LWIN, true},          {"meta", VK_LWIN, true},
      {"super", VK_LWIN, true},        {"lwin", VK_LWIN, true},
      {"rwin", VK_RWIN, true},         {"mute", VK_VOLUME_MUTE, true},
      {"volumeup", VK_VOLUME_UP, true}, {"volumedown", VK_VOLUME_DOWN, true},
      {"minus", VK_OEM_MINUS, false},  {"equal", VK_OEM_PLUS, false},
      {"equals", VK_OEM_PLUS, false},  {"comma", VK_OEM_COMMA, false},
      {"period", VK_OEM_PERIOD, false}, {"dot", VK_OEM_PERIOD, false},
      {"slash", VK_OEM_2, false},      {"backslash", VK_OEM_5, false},
      {"semicolon", VK_OEM_1, false},  {"apostrophe", VK_OEM_7, false},
      {"quote", VK_OEM_7, false},      {"grave", VK_OEM_3, false},
      {"backtick", VK_OEM_3, false},   {"leftbracket", VK_OEM_4, false},
      {"bracketleft", VK_OEM_4, false}, {"rightbracket", VK_OEM_6, false},
      {"bracketright", VK_OEM_6, false},
  };
  for (const auto& entry : kNames) {
    if (name == entry.name) return KeySpec{entry.vk, entry.extended, false};
  }
  if (name.size() >= 2 && name[0] == 'f' &&
      std::all_of(name.begin() + 1, name.end(),
                  [](unsigned char c) { return std::isdigit(c) != 0; })) {
    if (name.size() <= 3) {
      const int index = std::atoi(name.c_str() + 1);
      if (index >= 1 && index <= 24) {
        return KeySpec{static_cast<WORD>(VK_F1 + index - 1), false, false};
      }
    }
    return std::nullopt;
  }
  if (name.rfind("numpad", 0) == 0 && name.size() == 7 && name[6] >= '0' && name[6] <= '9') {
    return KeySpec{static_cast<WORD>(VK_NUMPAD0 + (name[6] - '0')), false, false};
  }
  return std::nullopt;
}

std::optional<Modifier> lookup_modifier(const std::string& raw) {
  const std::string name = lower_ascii(trim_ascii_copy(raw));
  if (name == "ctrl" || name == "control") return Modifier{VK_CONTROL, false};
  if (name == "alt") return Modifier{VK_MENU, false};
  if (name == "shift") return Modifier{VK_SHIFT, false};
  if (name == "win" || name == "meta" || name == "super" || name == "lwin") {
    return Modifier{VK_LWIN, true};
  }
  return std::nullopt;
}

INPUT keyboard_input(WORD vk, WORD scan, DWORD flags) {
  INPUT input{};
  input.type = INPUT_KEYBOARD;
  input.ki.wVk = vk;
  input.ki.wScan = scan;
  input.ki.dwFlags = flags;
  input.ki.time = 0;
  input.ki.dwExtraInfo = 0;
  return input;
}

void push_virtual_key(std::vector<INPUT>& inputs, WORD vk, bool extended, bool up) {
  DWORD flags = up ? KEYEVENTF_KEYUP : 0;
  if (extended) flags |= KEYEVENTF_EXTENDEDKEY;
  const WORD scan = static_cast<WORD>(::MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
  inputs.push_back(keyboard_input(vk, scan, flags));
}

void push_unicode_unit(std::vector<INPUT>& inputs, char16_t unit) {
  inputs.push_back(keyboard_input(0, static_cast<WORD>(unit), KEYEVENTF_UNICODE));
  inputs.push_back(
      keyboard_input(0, static_cast<WORD>(unit), KEYEVENTF_UNICODE | KEYEVENTF_KEYUP));
}

INPUT mouse_input(DWORD flags, DWORD mouse_data = 0) {
  INPUT input{};
  input.type = INPUT_MOUSE;
  input.mi.dx = 0;
  input.mi.dy = 0;
  input.mi.mouseData = mouse_data;
  input.mi.dwFlags = flags;
  input.mi.time = 0;
  input.mi.dwExtraInfo = 0;
  return input;
}

void send_inputs(const std::vector<INPUT>& inputs, std::size_t already_sent = 0) {
  std::size_t sent = 0;
  while (sent < inputs.size()) {
    const UINT batch = static_cast<UINT>(std::min<std::size_t>(inputs.size() - sent, 128));
    const UINT inserted =
        ::SendInput(batch, const_cast<INPUT*>(inputs.data() + sent), sizeof(INPUT));
    if (inserted == 0) {
      const DWORD error = ::GetLastError();
      std::string message =
          "SendInput failed: " + win32_error_message(error) +
          ". The interactive desktop may be locked, on the secure desktop, "
          "disconnected, or the foreground window may run at a higher integrity level.";
      fail_agent(500, "INPUT_FAILED", message,
                 {{"win32_error", static_cast<int>(error)},
                  {"inserted", already_sent + sent},
                  {"requested", already_sent + inputs.size()}});
    }
    sent += inserted;
  }
}

void move_cursor(int x, int y) {
  if (::SetCursorPos(x, y) == 0) {
    const DWORD error = ::GetLastError();
    fail_agent(500, "INPUT_FAILED",
               "SetCursorPos failed: " + win32_error_message(error) +
                   ". The interactive desktop may be locked, on the secure desktop "
                   "or disconnected.",
               {{"stage", "SetCursorPos"},
                {"win32_error", static_cast<int>(error)},
                {"x", x},
                {"y", y}});
  }
}

// ---- JSON field helpers ---------------------------------------------------
int int_field(const Json& object, const char* name, bool required, int fallback) {
  const auto it = object.find(name);
  if (it == object.end() || it->is_null()) {
    if (required) {
      fail_agent(400, "INVALID_ARGUMENT",
                 std::string("Field '") + name + "' is required and must be an integer",
                 {{"field", name}});
    }
    return fallback;
  }
  if (!it->is_number_integer()) {
    fail_agent(400, "INVALID_ARGUMENT",
               std::string("Field '") + name + "' must be an integer", {{"field", name}});
  }
  std::int64_t value = 0;
  if (it->is_number_unsigned()) {
    const std::uint64_t raw = it->get<std::uint64_t>();
    if (raw > static_cast<std::uint64_t>(INT_MAX)) {
      fail_agent(400, "INVALID_ARGUMENT",
                 std::string("Field '") + name + "' is out of range", {{"field", name}});
    }
    value = static_cast<std::int64_t>(raw);
  } else {
    value = it->get<std::int64_t>();
    if (value < INT_MIN || value > INT_MAX) {
      fail_agent(400, "INVALID_ARGUMENT",
                 std::string("Field '") + name + "' is out of range", {{"field", name}});
    }
  }
  return static_cast<int>(value);
}

bool bool_field(const Json& object, const char* name, bool fallback) {
  const auto it = object.find(name);
  if (it == object.end() || it->is_null()) return fallback;
  if (!it->is_boolean()) {
    fail_agent(400, "INVALID_ARGUMENT",
               std::string("Field '") + name + "' must be a boolean", {{"field", name}});
  }
  return it->get<bool>();
}

std::string string_field(const Json& object, const char* name, bool required) {
  const auto it = object.find(name);
  if (it == object.end() || it->is_null()) {
    if (required) {
      fail_agent(400, "INVALID_ARGUMENT",
                 std::string("Field '") + name + "' is required and must be a string",
                 {{"field", name}});
    }
    return {};
  }
  if (!it->is_string()) {
    fail_agent(400, "INVALID_ARGUMENT",
               std::string("Field '") + name + "' must be a string", {{"field", name}});
  }
  return it->get<std::string>();
}

void check_coordinate(int value, const char* name) {
  if (value < -kMaxCoordinateMagnitude || value > kMaxCoordinateMagnitude) {
    fail_agent(400, "INVALID_ARGUMENT",
               std::string("Field '") + name + "' is outside the supported coordinate range",
               {{"field", name}, {"value", value}, {"limit", kMaxCoordinateMagnitude}});
  }
}

PreparedEvent prepare_event(const Json& object) {
  if (!object.is_object()) {
    fail_agent(400, "INVALID_ARGUMENT", "Each input event must be a JSON object");
  }
  const std::string kind = lower_ascii(trim_ascii_copy(string_field(object, "kind", true)));
  PreparedEvent event;
  if (kind == "move") {
    event.kind = EventKind::Move;
    event.x = int_field(object, "x", true, 0);
    event.y = int_field(object, "y", true, 0);
    check_coordinate(event.x, "x");
    check_coordinate(event.y, "y");
    return event;
  }
  if (kind == "click") {
    event.kind = EventKind::Click;
    const bool has_x = object.contains("x") && !object["x"].is_null();
    const bool has_y = object.contains("y") && !object["y"].is_null();
    if (has_x != has_y) {
      fail_agent(400, "INVALID_ARGUMENT",
                 "Fields 'x' and 'y' must be provided together for a click",
                 {{"field", "x,y"}});
    }
    if (has_x) {
      event.has_xy = true;
      event.x = int_field(object, "x", true, 0);
      event.y = int_field(object, "y", true, 0);
      check_coordinate(event.x, "x");
      check_coordinate(event.y, "y");
    }
    event.button_name = lower_ascii(trim_ascii_copy(string_field(object, "button", false)));
    if (event.button_name.empty()) event.button_name = "left";
    if (event.button_name == "left") {
      event.button_down = MOUSEEVENTF_LEFTDOWN;
      event.button_up = MOUSEEVENTF_LEFTUP;
    } else if (event.button_name == "right") {
      event.button_down = MOUSEEVENTF_RIGHTDOWN;
      event.button_up = MOUSEEVENTF_RIGHTUP;
    } else if (event.button_name == "middle") {
      event.button_down = MOUSEEVENTF_MIDDLEDOWN;
      event.button_up = MOUSEEVENTF_MIDDLEUP;
    } else {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'button' must be left, right or middle",
                 {{"field", "button"}, {"value", event.button_name}});
    }
    event.double_click = bool_field(object, "double", false);
    return event;
  }
  if (kind == "wheel") {
    event.kind = EventKind::Wheel;
    event.dx = int_field(object, "dx", false, 0);
    event.dy = int_field(object, "dy", false, 0);
    if (event.dx == 0 && event.dy == 0) {
      fail_agent(400, "INVALID_ARGUMENT", "A wheel event needs a non-zero dx or dy",
                 {{"field", "dx,dy"}});
    }
    if (std::abs(event.dx) > kMaxWheelSteps || std::abs(event.dy) > kMaxWheelSteps) {
      fail_agent(400, "INVALID_ARGUMENT",
                 "Wheel steps are limited to +/-" + std::to_string(kMaxWheelSteps) +
                     " per axis",
                 {{"limit", kMaxWheelSteps}});
    }
    return event;
  }
  if (kind == "text") {
    event.kind = EventKind::Text;
    const std::string text = string_field(object, "text", true);
    if (text.empty()) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'text' must not be empty",
                 {{"field", "text"}});
    }
    if (text.size() > static_cast<std::size_t>(kMaxTextBytes)) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'text' is too long",
                 {{"field", "text"}, {"limit_bytes", kMaxTextBytes}});
    }
    const std::optional<std::wstring> wide = utf8_to_wide(text);
    if (!wide.has_value()) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'text' is not valid UTF-8",
                 {{"field", "text"}});
    }
    event.text.reserve(wide->size());
    for (const wchar_t unit : *wide) {
      if (unit == L'\0') {
        fail_agent(400, "INVALID_ARGUMENT", "Field 'text' contains a NUL character",
                   {{"field", "text"}});
      }
      event.text.push_back(static_cast<char16_t>(unit));
    }
    return event;
  }
  if (kind == "key") {
    event.kind = EventKind::Key;
    const std::string raw = trim_ascii_copy(string_field(object, "key", true));
    if (raw.empty()) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'key' must not be empty",
                 {{"field", "key"}});
    }
    const std::optional<KeySpec> key = lookup_key(raw);
    if (!key.has_value()) {
      fail_agent(422, "UNSUPPORTED_INPUT",
                 "The key '" + raw + "' cannot be injected by this agent",
                 {{"kind", "key"}, {"key", raw}, {"unsupported", "key"}});
    }
    event.key = *key;
    event.display = raw;
    return event;
  }
  if (kind == "combo") {
    event.kind = EventKind::Combo;
    const std::string raw = trim_ascii_copy(string_field(object, "combo", true));
    if (raw.empty()) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'combo' must not be empty",
                 {{"field", "combo"}});
    }
    std::vector<std::string> parts;
    std::size_t start = 0;
    for (;;) {
      const std::size_t plus = raw.find('+', start);
      const std::string part = trim_ascii_copy(
          raw.substr(start, plus == std::string::npos ? std::string::npos : plus - start));
      if (part.empty()) {
        fail_agent(400, "INVALID_ARGUMENT",
                   "Invalid combo '" + raw + "': expected parts like ctrl+shift+a",
                   {{"field", "combo"}, {"combo", raw}});
      }
      parts.push_back(part);
      if (plus == std::string::npos) break;
      start = plus + 1;
    }
    if (parts.size() < 2) {
      fail_agent(400, "INVALID_ARGUMENT",
                 "A combo needs at least one modifier and a key, for example ctrl+c",
                 {{"field", "combo"}, {"combo", raw}});
    }
    bool has_ctrl = false;
    bool has_alt = false;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
      const std::optional<Modifier> modifier = lookup_modifier(parts[i]);
      if (!modifier.has_value()) {
        fail_agent(422, "UNSUPPORTED_INPUT",
                   "Unsupported combo modifier '" + parts[i] + "'",
                   {{"kind", "combo"},
                    {"combo", raw},
                    {"unsupported", "modifier"},
                    {"part", parts[i]}});
      }
      if (modifier->vk == VK_CONTROL) has_ctrl = true;
      if (modifier->vk == VK_MENU) has_alt = true;
      const bool duplicate =
          std::any_of(event.modifiers.begin(), event.modifiers.end(),
                      [&](const Modifier& existing) { return existing.vk == modifier->vk; });
      if (!duplicate) event.modifiers.push_back(*modifier);
    }
    const std::string& key_name = parts.back();
    const std::optional<KeySpec> key = lookup_key(key_name);
    if (!key.has_value()) {
      fail_agent(422, "UNSUPPORTED_INPUT",
                 "The combo key '" + key_name + "' cannot be injected by this agent",
                 {{"kind", "combo"},
                  {"combo", raw},
                  {"unsupported", "key"},
                  {"part", key_name}});
    }
    if (has_ctrl && has_alt && key->vk == VK_DELETE) {
      fail_agent(422, "UNSUPPORTED_INPUT",
                 "Ctrl+Alt+Delete is the secure attention sequence and cannot be injected "
                 "with SendInput",
                 {{"kind", "combo"},
                  {"combo", raw},
                  {"unsupported", "secure_attention_sequence"}});
    }
    event.key = *key;
    event.display = raw;
    return event;
  }
  fail_agent(400, "INVALID_ARGUMENT",
             "Unsupported input kind '" + kind +
                 "'; expected move, click, wheel, text, key or combo",
             {{"field", "kind"}, {"value", kind}});
}

Json execute_event(const PreparedEvent& event) {
  Json result = Json::object();
  result["ok"] = true;
  switch (event.kind) {
    case EventKind::Move: {
      move_cursor(event.x, event.y);
      result["kind"] = "move";
      result["x"] = event.x;
      result["y"] = event.y;
      break;
    }
    case EventKind::Click: {
      if (event.has_xy) move_cursor(event.x, event.y);
      std::vector<INPUT> inputs;
      const int clicks = event.double_click ? 2 : 1;
      inputs.reserve(static_cast<std::size_t>(clicks) * 2);
      for (int i = 0; i < clicks; ++i) {
        inputs.push_back(mouse_input(event.button_down));
        inputs.push_back(mouse_input(event.button_up));
      }
      send_inputs(inputs);
      result["kind"] = "click";
      result["button"] = event.button_name;
      result["double"] = event.double_click;
      if (event.has_xy) {
        result["x"] = event.x;
        result["y"] = event.y;
      }
      break;
    }
    case EventKind::Wheel: {
      std::vector<INPUT> inputs;
      const int vertical = std::abs(event.dy);
      const int horizontal = std::abs(event.dx);
      inputs.reserve(static_cast<std::size_t>(vertical + horizontal));
      const DWORD up_data = static_cast<DWORD>(static_cast<int>(WHEEL_DELTA));
      const DWORD down_data = static_cast<DWORD>(-static_cast<int>(WHEEL_DELTA));
      for (int i = 0; i < vertical; ++i) {
        inputs.push_back(mouse_input(MOUSEEVENTF_WHEEL, event.dy > 0 ? up_data : down_data));
      }
      for (int i = 0; i < horizontal; ++i) {
        inputs.push_back(
            mouse_input(MOUSEEVENTF_HWHEEL, event.dx > 0 ? up_data : down_data));
      }
      send_inputs(inputs);
      result["kind"] = "wheel";
      result["dx"] = event.dx;
      result["dy"] = event.dy;
      break;
    }
    case EventKind::Text: {
      std::vector<INPUT> inputs;
      inputs.reserve(event.text.size() * 4);
      for (std::size_t i = 0; i < event.text.size(); ++i) {
        const char16_t unit = event.text[i];
        if (unit == u'\r') {
          if (i + 1 < event.text.size() && event.text[i + 1] == u'\n') continue;
          push_virtual_key(inputs, VK_RETURN, false, false);
          push_virtual_key(inputs, VK_RETURN, false, true);
        } else if (unit == u'\n') {
          push_virtual_key(inputs, VK_RETURN, false, false);
          push_virtual_key(inputs, VK_RETURN, false, true);
        } else if (unit == u'\t') {
          push_virtual_key(inputs, VK_TAB, false, false);
          push_virtual_key(inputs, VK_TAB, false, true);
        } else {
          push_unicode_unit(inputs, unit);
        }
      }
      send_inputs(inputs);
      result["kind"] = "text";
      result["count"] = event.text.size();
      break;
    }
    case EventKind::Key: {
      std::vector<INPUT> inputs;
      if (event.key.shift) push_virtual_key(inputs, VK_SHIFT, false, false);
      push_virtual_key(inputs, event.key.vk, event.key.extended, false);
      push_virtual_key(inputs, event.key.vk, event.key.extended, true);
      if (event.key.shift) push_virtual_key(inputs, VK_SHIFT, false, true);
      send_inputs(inputs);
      result["kind"] = "key";
      result["key"] = event.display;
      break;
    }
    case EventKind::Combo: {
      std::vector<INPUT> inputs;
      for (const Modifier& modifier : event.modifiers) {
        push_virtual_key(inputs, modifier.vk, modifier.extended, false);
      }
      bool shift_held = std::any_of(
          event.modifiers.begin(), event.modifiers.end(),
          [](const Modifier& modifier) { return modifier.vk == VK_SHIFT; });
      const bool add_shift = event.key.shift && !shift_held;
      if (add_shift) push_virtual_key(inputs, VK_SHIFT, false, false);
      push_virtual_key(inputs, event.key.vk, event.key.extended, false);
      push_virtual_key(inputs, event.key.vk, event.key.extended, true);
      if (add_shift) push_virtual_key(inputs, VK_SHIFT, false, true);
      for (auto it = event.modifiers.rbegin(); it != event.modifiers.rend(); ++it) {
        push_virtual_key(inputs, it->vk, it->extended, true);
      }
      send_inputs(inputs);
      result["kind"] = "combo";
      result["combo"] = event.display;
      break;
    }
  }
  return result;
}

}  // namespace

Json perform_input(const Json& request) {
  if (!request.is_object()) {
    fail_agent(400, "INVALID_ARGUMENT", "Request body must be a JSON object");
  }
  std::vector<PreparedEvent> prepared;
  bool batch = false;
  if (const auto it = request.find("events"); it != request.end()) {
    batch = true;
    if (!it->is_array()) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'events' must be an array of input events",
                 {{"field", "events"}});
    }
    if (it->size() > static_cast<std::size_t>(kMaxEventsPerRequest)) {
      fail_agent(400, "INVALID_ARGUMENT", "Too many input events in one request",
                 {{"field", "events"}, {"limit", kMaxEventsPerRequest}});
    }
    prepared.reserve(it->size());
    for (std::size_t index = 0; index < it->size(); ++index) {
      try {
        prepared.push_back(prepare_event((*it)[index]));
      } catch (AgentError& error) {
        if (error.extra.is_object()) error.extra["index"] = index;
        throw;
      }
    }
  } else {
    prepared.push_back(prepare_event(request));
  }

  if (batch) {
    Json results = Json::array();
    for (const PreparedEvent& event : prepared) results.push_back(execute_event(event));
    Json response = Json::object();
    response["ok"] = true;
    response["delivered"] = prepared.size();
    response["results"] = std::move(results);
    return response;
  }
  Json result = execute_event(prepared.front());
  result["delivered"] = 1;
  return result;
}

}  // namespace vmb::agent
