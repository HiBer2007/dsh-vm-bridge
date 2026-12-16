// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#pragma once

// Winsock2 must be included before windows.h.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace vmb::agent {

using Json = nlohmann::json;

inline constexpr const char* kAgentName = "vmbr-agent";
inline constexpr const char* kAgentVersion = "0.1.0";
inline constexpr int kProtocolVersion = 1;

inline constexpr std::uint16_t kDefaultPort = 48231;
inline constexpr std::uint64_t kMaxJsonBodyBytes = 1024 * 1024;        // 1 MiB
inline constexpr std::uint64_t kDefaultMaxUploadBytes = 64ull * 1024 * 1024;  // 64 MiB
inline constexpr std::size_t kMaxHeaderBytes = 32 * 1024;
inline constexpr std::size_t kMaxOutputBytes = 4 * 1024 * 1024;       // per stream
inline constexpr int kDefaultExecTimeoutMs = 30000;
inline constexpr int kMaxExecTimeoutMs = 600000;
inline constexpr int kDefaultMaxConnections = 64;

using Headers = std::vector<std::pair<std::string, std::string>>;

// Error that maps directly onto the stable JSON error envelope
// {ok:false,error:{code,message,...extra}} with an HTTP status code.
struct AgentError : std::runtime_error {
  int status = 500;
  std::string code = "INTERNAL";
  Json extra = Json::object();
  Headers headers;

  AgentError(int http_status, std::string error_code, std::string message,
             Json details = Json::object(), Headers response_headers = {});
};

[[noreturn]] void fail_agent(int status, std::string code, std::string message,
                             Json extra = Json::object());

struct AgentConfig {
  std::string bind = "127.0.0.1";
  std::uint16_t port = kDefaultPort;
  std::string token;
  std::filesystem::path base_dir;
  std::uint64_t max_upload_bytes = kDefaultMaxUploadBytes;
};

struct AgentContext {
  AgentConfig config;
  std::chrono::steady_clock::time_point started_at =
      std::chrono::steady_clock::now();
};

// ---- UTF-8 / UTF-16 / Win32 helpers (common.cpp) --------------------------
std::string wide_to_utf8(std::wstring_view text);
bool utf8_to_wide(std::string_view text, std::wstring& out);
std::optional<std::wstring> utf8_to_wide(std::string_view text);
std::string path_to_utf8(const std::filesystem::path& path);
std::string json_dump(const Json& value);
std::string current_user_name();
int current_session_id();
std::string win32_error_message(DWORD error);
bool constant_time_equal(std::string_view a, std::string_view b);

// Stable API error envelope used by every JSON endpoint.
Json make_error_json(const std::string& code, const std::string& message,
                     const Json& extra = Json::object());

}  // namespace vmb::agent
