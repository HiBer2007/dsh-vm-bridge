// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#include "agent/common.hpp"

#include <algorithm>
#include <iterator>

namespace vmb::agent {

AgentError::AgentError(int http_status, std::string error_code, std::string message,
                       Json details, Headers response_headers)
    : std::runtime_error(message),
      status(http_status),
      code(std::move(error_code)),
      extra(std::move(details)),
      headers(std::move(response_headers)) {
  if (!extra.is_object()) extra = Json::object();
}

void fail_agent(int status, std::string code, std::string message, Json extra) {
  throw AgentError(status, std::move(code), std::move(message), std::move(extra));
}

std::string wide_to_utf8(std::wstring_view text) {
  if (text.empty()) return {};
  if (text.size() > static_cast<std::size_t>(INT_MAX)) return {};
  const int length = static_cast<int>(text.size());
  const int needed = ::WideCharToMultiByte(CP_UTF8, 0, text.data(), length, nullptr, 0,
                                           nullptr, nullptr);
  if (needed <= 0) return {};
  std::string out(static_cast<std::size_t>(needed), '\0');
  if (::WideCharToMultiByte(CP_UTF8, 0, text.data(), length, out.data(), needed, nullptr,
                            nullptr) <= 0) {
    return {};
  }
  return out;
}

bool utf8_to_wide(std::string_view text, std::wstring& out) {
  if (text.empty()) {
    out.clear();
    return true;
  }
  if (text.size() > static_cast<std::size_t>(INT_MAX)) return false;
  const int length = static_cast<int>(text.size());
  const int needed = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length,
                                           nullptr, 0);
  if (needed <= 0) return false;
  out.resize(static_cast<std::size_t>(needed));
  return ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, out.data(),
                               needed) > 0;
}

std::optional<std::wstring> utf8_to_wide(std::string_view text) {
  std::wstring out;
  if (!utf8_to_wide(text, out)) return std::nullopt;
  return out;
}

std::string path_to_utf8(const std::filesystem::path& path) {
  const std::u8string value = path.u8string();
  return std::string(value.begin(), value.end());
}

std::string json_dump(const Json& value) {
  // Invalid UTF-8 can never produce an invalid JSON document: replace stray
  // bytes instead of throwing inside the response path.
  return value.dump(-1, ' ', false, Json::error_handler_t::replace);
}

std::string current_user_name() {
  std::wstring buffer(257, L'\0');
  DWORD size = static_cast<DWORD>(buffer.size());
  if (::GetUserNameW(buffer.data(), &size) == 0) return "unknown";
  if (size > 0 && buffer[size - 1] == L'\0') --size;
  buffer.resize(size);
  return wide_to_utf8(buffer);
}

int current_session_id() {
  DWORD session = 0xFFFFFFFFu;
  if (::ProcessIdToSessionId(::GetCurrentProcessId(), &session) == 0) return -1;
  return static_cast<int>(session);
}

std::string win32_error_message(DWORD error) {
  wchar_t* buffer = nullptr;
  const DWORD length = ::FormatMessageW(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, error, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US),
      reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
  if (length == 0 || buffer == nullptr) {
    return "Win32 error " + std::to_string(error);
  }
  std::wstring message(buffer, length);
  ::LocalFree(buffer);
  while (!message.empty() && (message.back() == L'\r' || message.back() == L'\n' ||
                              message.back() == L' ' || message.back() == L'.')) {
    message.pop_back();
  }
  return wide_to_utf8(message) + " (Win32 error " + std::to_string(error) + ")";
}

bool constant_time_equal(std::string_view a, std::string_view b) {
  // Compare over the longer length so neither content nor length leaks through
  // an early exit. volatile keeps the accumulator from being optimised away.
  const std::size_t length = std::max(a.size(), b.size());
  volatile unsigned char diff =
      static_cast<volatile unsigned char>((a.size() == b.size()) ? 0 : 1);
  for (std::size_t i = 0; i < length; ++i) {
    const unsigned char left = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
    const unsigned char right = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
    diff = static_cast<volatile unsigned char>(diff | (left ^ right));
  }
  return diff == 0;
}

Json make_error_json(const std::string& code, const std::string& message,
                     const Json& extra) {
  Json error = extra.is_object() ? extra : Json::object();
  error["code"] = code;
  error["message"] = message;
  Json body = Json::object();
  body["ok"] = false;
  body["error"] = std::move(error);
  return body;
}

}  // namespace vmb::agent
