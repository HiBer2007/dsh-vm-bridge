// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#include "agent/client.hpp"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

#include "backends/common.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "util/credentials.hpp"
#include "util/error.hpp"
#include "util/png.hpp"
#include "util/text.hpp"

namespace vmb::agent_client {

namespace {

std::string url_encode(const std::string& value) {
  std::ostringstream out;
  out << std::uppercase << std::hex;
  for (const char c : value) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if ((byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
        (byte >= '0' && byte <= '9') || byte == '-' || byte == '_' || byte == '.' ||
        byte == '~') {
      out << static_cast<char>(byte);
    } else {
      out << '%' << (byte < 16 ? "0" : "") << static_cast<int>(byte);
    }
  }
  return out.str();
}

struct Url {
  bool https = false;
  std::wstring host;
  std::wstring base_path;
  INTERNET_PORT port = 0;
};

Url parse_base(const std::string& base_url) {
  const std::wstring wide = text::to_wide(base_url);
  URL_COMPONENTS components{};
  components.dwStructSize = sizeof(components);
  wchar_t host[512] = {};
  wchar_t path[4096] = {};
  components.lpszHostName = host;
  components.dwHostNameLength = static_cast<DWORD>(std::size(host));
  components.lpszUrlPath = path;
  components.dwUrlPathLength = static_cast<DWORD>(std::size(path));
  if (::WinHttpCrackUrl(wide.c_str(), static_cast<DWORD>(wide.size()), 0, &components) == 0) {
    fail(ErrorCode::InvalidArgument, "Invalid guest agent URL: " + base_url,
         {{"url", base_url}});
  }
  if (components.nScheme != INTERNET_SCHEME_HTTP &&
      components.nScheme != INTERNET_SCHEME_HTTPS) {
    fail(ErrorCode::InvalidArgument, "Guest agent URL must use http or https: " + base_url,
         {{"url", base_url}});
  }
  Url url;
  url.https = components.nScheme == INTERNET_SCHEME_HTTPS;
  url.host = host;
  url.port = components.nPort;
  url.base_path = path;
  while (!url.base_path.empty() && url.base_path.back() == L'/') url.base_path.pop_back();
  return url;
}

struct Handle {
  HINTERNET h = nullptr;
  Handle() = default;
  explicit Handle(HINTERNET handle) : h(handle) {}
  ~Handle() {
    if (h != nullptr) ::WinHttpCloseHandle(h);
  }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
};

struct Response {
  DWORD status = 0;
  std::string body;
};

Response request(const Config& config, const std::string& method, const std::string& path,
                 const std::string& body = {}, const std::string& content_type = {}) {
  const Url url = parse_base(config.base_url);
  std::string full_path = text::to_utf8(url.base_path) + path;
  if (full_path.empty() || full_path.front() != '/') full_path.insert(full_path.begin(), '/');
  const std::wstring wmethod = text::to_wide(method);
  const std::wstring wpath = text::to_wide(full_path);
  Handle session(::WinHttpOpen(L"vmbridge/0.1", WINHTTP_ACCESS_TYPE_NO_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
  if (session.h == nullptr) {
    fail(ErrorCode::BackendError, "WinHttpOpen failed for guest agent",
         {{"last_error", ::GetLastError()}});
  }
  (void)::WinHttpSetTimeouts(session.h, 5000, 5000, 30000, 120000);
  Handle connection(::WinHttpConnect(session.h, url.host.c_str(), url.port, 0));
  if (connection.h == nullptr) {
    fail(ErrorCode::BackendError, "Cannot connect to guest agent at " + config.base_url,
         {{"last_error", ::GetLastError()}});
  }
  Handle req(::WinHttpOpenRequest(connection.h, wmethod.c_str(), wpath.c_str(), nullptr,
                                  WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                  url.https ? WINHTTP_FLAG_SECURE : 0));
  if (req.h == nullptr) {
    fail(ErrorCode::BackendError, "WinHttpOpenRequest failed for guest agent",
         {{"last_error", ::GetLastError()}});
  }
  std::string header = "Authorization: Bearer " + config.token + "\r\nAccept: application/json\r\n";
  if (!content_type.empty()) header += "Content-Type: " + content_type + "\r\n";
  const std::wstring wheader = text::to_wide(header);
  const bool has_body = method != "GET" && method != "HEAD";
  if (::WinHttpSendRequest(req.h, wheader.c_str(), static_cast<DWORD>(wheader.size()),
                           has_body && !body.empty() ? const_cast<char*>(body.data())
                                                     : WINHTTP_NO_REQUEST_DATA,
                           has_body ? static_cast<DWORD>(body.size()) : 0,
                           has_body ? static_cast<DWORD>(body.size()) : 0, 0) == 0) {
    fail(ErrorCode::BackendError, "Guest agent request failed to send",
         {{"path", path}, {"last_error", ::GetLastError()}});
  }
  if (::WinHttpReceiveResponse(req.h, nullptr) == 0) {
    fail(ErrorCode::BackendError, "Guest agent response failed",
         {{"path", path}, {"last_error", ::GetLastError()}});
  }
  Response response;
  DWORD status_size = sizeof(response.status);
  if (::WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &response.status, &status_size,
                            WINHTTP_NO_HEADER_INDEX) == 0) {
    fail(ErrorCode::BackendError, "Cannot read guest agent HTTP status",
         {{"last_error", ::GetLastError()}});
  }
  for (;;) {
    DWORD available = 0;
    if (::WinHttpQueryDataAvailable(req.h, &available) == 0) break;
    if (available == 0) break;
    std::string chunk(available, '\0');
    DWORD read = 0;
    if (::WinHttpReadData(req.h, chunk.data(), available, &read) == 0) break;
    chunk.resize(read);
    response.body += chunk;
  }
  if (response.status < 200 || response.status >= 300) {
    Json error = Json::object();
    try {
      const Json parsed = Json::parse(response.body);
      if (parsed.is_object() && parsed.contains("error")) error = parsed["error"];
    } catch (...) {
    }
    const std::string code = error.value("code", std::string());
    const std::string message = error.value("message", response.body);
    const ErrorCode mapped =
        (code == "DESKTOP_UNAVAILABLE" || code == "UNSUPPORTED_INPUT")
            ? ErrorCode::BackendUnsupported
            : ErrorCode::BackendError;
    fail(mapped, "Guest agent error (" + std::to_string(response.status) + "): " + message,
         {{"status", response.status}, {"agent_error", error}});
  }
  return response;
}

Json parse_json(const std::string& text, const char* what) {
  try {
    return Json::parse(text);
  } catch (...) {
    fail(ErrorCode::BackendError, std::string("Guest agent returned malformed JSON for ") + what,
         {{"response", text}});
  }
}

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    fail(ErrorCode::BackendError, "Cannot read local file for guest agent",
         {{"path", path_to_utf8(path)}});
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

}  // namespace

std::optional<Config> resolve(const Store& store, const Paths& paths, const VmRecord& vm) {
  std::string endpoint;
  try {
    const Json config = Json::parse(vm.config);
    if (config.is_object() && config.contains("extra") && config["extra"].is_object()) {
      const Json& extra = config["extra"];
      if (extra.contains("guest_agent") && extra["guest_agent"].is_string()) {
        endpoint = extra["guest_agent"].get<std::string>();
      }
    }
  } catch (...) {
  }
  if (endpoint.empty()) endpoint = store.meta_get("guest_agent.endpoint");
  while (!endpoint.empty() && endpoint.back() == '/') endpoint.pop_back();
  std::string token;
  if (const auto stored = credentials::load(paths, "guest_agent.token"); stored.has_value()) {
    token = *stored;
  }
  if (token.empty()) token = probe::environment_utf8(L"VMBRIDGE_AGENT_TOKEN");
  if (endpoint.empty() || token.empty()) return std::nullopt;
  return Config{endpoint, token};
}

rfb::ScreenFrame screenshot(const Config& config) {
  const Response response = request(config, "GET", "/screen");
  const auto temp = std::filesystem::temp_directory_path() /
                    ("vmbridge-agent-" + text::new_id(8) + ".png");
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
      fail(ErrorCode::BackendError, "Cannot create guest agent screenshot temp file",
           {{"path", path_to_utf8(temp)}});
    }
    out.write(response.body.data(), static_cast<std::streamsize>(response.body.size()));
  }
  try {
    rfb::ScreenFrame frame = png::read_png(temp);
    std::error_code ec;
    std::filesystem::remove(temp, ec);
    return frame;
  } catch (...) {
    std::error_code ec;
    std::filesystem::remove(temp, ec);
    throw;
  }
}

void send_input(const Config& config, const InputEvent& event) {
  const std::string body = input_event_to_json(event).dump();
  const Response response =
      request(config, "POST", "/input", body, "application/json");
  (void)parse_json(response.body, "input");
}

Json info(const Config& config) {
  const Response response = request(config, "GET", "/info");
  return parse_json(response.body, "info");
}

Json exec(const Config& config, const std::string& command,
          const std::vector<std::string>& args, const std::string& cwd, int timeout_ms) {
  Json payload = Json::object();
  payload["command"] = command;
  payload["args"] = args;
  if (!cwd.empty()) payload["cwd"] = cwd;
  if (timeout_ms > 0) payload["timeout_ms"] = timeout_ms;
  const Response response =
      request(config, "POST", "/exec", payload.dump(), "application/json");
  return parse_json(response.body, "exec");
}

Json upload(const Config& config, const std::string& guest_path, const std::string& bytes,
            bool overwrite) {
  const std::string path = "/upload?path=" + url_encode(guest_path) +
                           "&overwrite=" + (overwrite ? "1" : "0");
  const Response response =
      request(config, "POST", path, bytes, "application/octet-stream");
  return parse_json(response.body, "upload");
}

std::string download(const Config& config, const std::string& guest_path) {
  const Response response =
      request(config, "GET", "/download?path=" + url_encode(guest_path));
  return response.body;
}

}  // namespace vmb::agent_client
