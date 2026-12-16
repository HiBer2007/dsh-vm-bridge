// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
//
// vmbr-agent: guest-side HTTP JSON agent (screenshot, input, exec, files).
// Single self-contained executable; no third-party runtime dependencies.

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "agent/capture.hpp"
#include "agent/common.hpp"
#include "agent/http.hpp"

namespace vmb::agent {
namespace {
std::atomic<bool> g_shutdown{false};
std::atomic<SOCKET> g_listen_socket{INVALID_SOCKET};
std::atomic<int> g_active_connections{0};
}  // namespace

bool shutdown_requested() {
  return g_shutdown.load();
}
}  // namespace vmb::agent

namespace {

using namespace vmb::agent;

const char* kUsage =
    "vmbr-agent 0.1.0 - guest-side HTTP JSON agent for vmbridge\n"
    "\n"
    "Usage:\n"
    "  vmbr-agent --token <token> [options]\n"
    "  vmbr-agent --screen-test <png-path>\n"
    "  vmbr-agent --help | --version\n"
    "\n"
    "Options:\n"
    "  --token <token>        Shared bearer token. Required unless VMBRIDGE_AGENT_TOKEN\n"
    "                         is set; an empty or missing token refuses to start.\n"
    "  --port <N>             TCP port (0 picks a free port; default VMBRIDGE_AGENT_PORT\n"
    "                         or 48231).\n"
    "  --bind <addr>          IPv4 address or 'localhost' to bind (default\n"
    "                         VMBRIDGE_AGENT_BIND or 127.0.0.1; use 0.0.0.0 to expose\n"
    "                         on the network, not recommended without a firewall).\n"
    "  --base-dir <path>      Root directory for relative /upload and /download paths\n"
    "                         (default VMBRIDGE_AGENT_BASE_DIR or the working directory).\n"
    "  --max-upload-mb <N>    Upload body limit in MiB, 1..4096 (default\n"
    "                         VMBRIDGE_AGENT_MAX_UPLOAD_MB or 64).\n"
    "  --screen-test <path>   Capture one screenshot to <path>, print a JSON result and\n"
    "                         exit (0 ok, 3 DESKTOP_UNAVAILABLE, 1 other failure).\n"
    "  --help, -h             Show this help.\n"
    "  --version              Print the version.\n"
    "\n"
    "Endpoints: GET /health, GET /info, GET /screen, GET /download?path=...,\n"
    "POST /input, POST /exec, POST /upload?path=...[&overwrite=0|1].\n"
    "See src/agent/README.md for request/response details.\n";

BOOL WINAPI console_handler(DWORD event) {
  switch (event) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT: {
      g_shutdown.store(true);
      const SOCKET listener = g_listen_socket.exchange(INVALID_SOCKET);
      if (listener != INVALID_SOCKET) ::closesocket(listener);
      return TRUE;
    }
    default:
      return FALSE;
  }
}

std::optional<std::string> environment_utf8(const wchar_t* name) {
  const DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
  if (needed == 0) return std::nullopt;
  std::wstring buffer(static_cast<std::size_t>(needed), L'\0');
  const DWORD written = ::GetEnvironmentVariableW(name, buffer.data(), needed);
  if (written == 0) return std::string();
  buffer.resize(written);
  return wide_to_utf8(buffer);
}

bool parse_unsigned(const std::string& text, std::uint64_t maximum, std::uint64_t& value) {
  if (text.empty() || text.size() > 20) return false;
  std::uint64_t result = 0;
  for (const char ch : text) {
    if (ch < '0' || ch > '9') return false;
    const std::uint64_t digit = static_cast<std::uint64_t>(ch - '0');
    if (result > (maximum - digit) / 10) return false;
    result = result * 10 + digit;
  }
  value = result;
  return true;
}

int fail_usage(const std::string& message) {
  std::fprintf(stderr, "vmbr-agent: %s\nTry 'vmbr-agent --help'.\n", message.c_str());
  return 2;
}

std::string json_line(const Json& value) {
  return json_dump(value) + "\n";
}

int screen_test_once(const std::string& raw_path) {
  if (raw_path.empty()) {
    std::fputs(json_line(make_error_json("INVALID_ARGUMENT",
                                         "--screen-test requires a non-empty output path"))
                   .c_str(),
               stdout);
    return 1;
  }
  const std::optional<std::wstring> wide = utf8_to_wide(raw_path);
  if (!wide.has_value() || wide->empty() || wide->find(L'\0') != std::wstring::npos) {
    std::fputs(json_line(make_error_json("INVALID_ARGUMENT",
                                         "--screen-test path is not valid UTF-8"))
                   .c_str(),
               stdout);
    return 1;
  }
  enable_dpi_awareness();
  try {
    const ScreenPng png = capture_screen_png();
    const std::filesystem::path output(*wide);
    HANDLE handle = ::CreateFileW(output.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      const DWORD error = ::GetLastError();
      Json body = make_error_json("FILE_WRITE_FAILED",
                                  "Cannot write the screenshot file: " +
                                      win32_error_message(error),
                                  {{"path", raw_path}, {"win32_error", static_cast<int>(error)}});
      std::fputs(json_line(body).c_str(), stdout);
      return 1;
    }
    std::size_t offset = 0;
    bool ok = true;
    DWORD error = 0;
    while (offset < png.bytes.size()) {
      DWORD written = 0;
      const DWORD chunk = static_cast<DWORD>(
          std::min<std::size_t>(png.bytes.size() - offset, 1u << 20));
      if (::WriteFile(handle, png.bytes.data() + offset, chunk, &written, nullptr) == 0 ||
          written == 0) {
        error = ::GetLastError();
        ok = false;
        break;
      }
      offset += written;
    }
    ::CloseHandle(handle);
    if (!ok) {
      Json body = make_error_json("FILE_WRITE_FAILED",
                                  "Failed to write the screenshot file: " +
                                      win32_error_message(error),
                                  {{"path", raw_path}, {"win32_error", static_cast<int>(error)}});
      std::fputs(json_line(body).c_str(), stdout);
      return 1;
    }
    Json result = Json::object();
    result["ok"] = true;
    result["path"] = raw_path;
    result["width"] = png.width;
    result["height"] = png.height;
    result["origin_x"] = png.origin_x;
    result["origin_y"] = png.origin_y;
    result["bytes"] = png.bytes.size();
    std::fputs(json_line(result).c_str(), stdout);
    std::fflush(stdout);
    return 0;
  } catch (const AgentError& error) {
    std::fputs(json_line(make_error_json(error.code, error.what(), error.extra)).c_str(),
               stdout);
    std::fflush(stdout);
    return error.status == 503 ? 3 : 1;
  } catch (const std::exception& error) {
    std::fputs(json_line(make_error_json("INTERNAL", error.what())).c_str(), stdout);
    std::fflush(stdout);
    return 1;
  }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  std::vector<std::string> arguments;
  arguments.reserve(static_cast<std::size_t>(argc));
  for (int i = 0; i < argc; ++i) arguments.push_back(wide_to_utf8(argv[i]));

  // Parse "--name=value" into two entries so both forms work.
  std::vector<std::string> tokens;
  tokens.reserve(arguments.size());
  for (std::size_t i = 0; i < arguments.size(); ++i) {
    if (i == 0) {
      tokens.push_back(arguments[i]);
      continue;
    }
    const std::string& argument = arguments[i];
    if (argument.rfind("--", 0) == 0) {
      const std::size_t equal = argument.find('=');
      if (equal != std::string::npos) {
        tokens.push_back(argument.substr(0, equal));
        tokens.push_back(argument.substr(equal + 1));
        continue;
      }
    }
    tokens.push_back(argument);
  }

  for (std::size_t i = 1; i < tokens.size(); ++i) {
    if (tokens[i] == "--help" || tokens[i] == "-h") {
      std::fputs(kUsage, stdout);
      return 0;
    }
    if (tokens[i] == "--version") {
      std::printf("%s %s\n", kAgentName, kAgentVersion);
      return 0;
    }
  }

  std::optional<std::string> cli_port;
  std::optional<std::string> cli_bind;
  std::optional<std::string> cli_token;
  std::optional<std::string> cli_base_dir;
  std::optional<std::string> cli_max_upload_mb;
  std::optional<std::string> screen_test_path;

  for (std::size_t i = 1; i < tokens.size(); ++i) {
    const std::string& option = tokens[i];
    const auto take_value = [&]() -> std::optional<std::string> {
      if (i + 1 >= tokens.size()) return std::nullopt;
      return tokens[++i];
    };
    if (option == "--port") {
      const auto value = take_value();
      if (!value.has_value()) return fail_usage("option --port requires a value");
      cli_port = *value;
    } else if (option == "--bind") {
      const auto value = take_value();
      if (!value.has_value()) return fail_usage("option --bind requires a value");
      cli_bind = *value;
    } else if (option == "--token") {
      const auto value = take_value();
      if (!value.has_value()) return fail_usage("option --token requires a value");
      cli_token = *value;
    } else if (option == "--base-dir") {
      const auto value = take_value();
      if (!value.has_value()) return fail_usage("option --base-dir requires a value");
      cli_base_dir = *value;
    } else if (option == "--max-upload-mb") {
      const auto value = take_value();
      if (!value.has_value()) return fail_usage("option --max-upload-mb requires a value");
      cli_max_upload_mb = *value;
    } else if (option == "--screen-test") {
      const auto value = take_value();
      if (!value.has_value()) return fail_usage("option --screen-test requires a value");
      screen_test_path = *value;
    } else {
      return fail_usage("unknown or unexpected argument: " + option);
    }
  }

  if (screen_test_path.has_value()) return screen_test_once(*screen_test_path);

  // ---- resolve configuration ----------------------------------------------
  std::string port_text = "48231";
  if (const auto env = environment_utf8(L"VMBRIDGE_AGENT_PORT");
      env.has_value() && !env->empty()) {
    port_text = *env;
  }
  if (cli_port.has_value()) port_text = *cli_port;
  std::uint64_t port_value = 0;
  if (!parse_unsigned(port_text, 65535, port_value)) {
    return fail_usage("invalid port '" + port_text + "' (expected 0..65535)");
  }

  std::string bind_text = "127.0.0.1";
  if (const auto env = environment_utf8(L"VMBRIDGE_AGENT_BIND");
      env.has_value() && !env->empty()) {
    bind_text = *env;
  }
  if (cli_bind.has_value()) bind_text = *cli_bind;
  if (iequals_ascii(bind_text, "localhost")) bind_text = "127.0.0.1";
  IN_ADDR bind_address{};
  if (::inet_pton(AF_INET, bind_text.c_str(), &bind_address) != 1) {
    return fail_usage("invalid --bind address '" + bind_text +
                      "' (expected an IPv4 address such as 127.0.0.1 or 0.0.0.0)");
  }
  char normalized_bind[INET_ADDRSTRLEN] = {};
  ::inet_ntop(AF_INET, &bind_address, normalized_bind, sizeof(normalized_bind));

  // Token: CLI wins, then environment. An empty or missing token never starts
  // the server: fail closed.
  std::optional<std::string> token = environment_utf8(L"VMBRIDGE_AGENT_TOKEN");
  if (cli_token.has_value()) token = *cli_token;
  if (!token.has_value() || token->empty()) {
    std::fputs(
        "vmbr-agent: refusing to start without an agent token. Pass --token <token> or "
        "set VMBRIDGE_AGENT_TOKEN.\n",
        stderr);
    return 2;
  }
  if (token->find_first_of(std::string("\r\n\0", 3)) != std::string::npos) {
    return fail_usage("the agent token must not contain NUL or newline characters");
  }

  std::string base_text = ".";
  if (const auto env = environment_utf8(L"VMBRIDGE_AGENT_BASE_DIR");
      env.has_value() && !env->empty()) {
    base_text = *env;
  }
  if (cli_base_dir.has_value()) base_text = *cli_base_dir;
  if (base_text.empty()) return fail_usage("--base-dir must not be empty");
  const std::optional<std::wstring> base_wide = utf8_to_wide(base_text);
  if (!base_wide.has_value()) return fail_usage("--base-dir is not valid UTF-8");
  std::error_code ec;
  std::filesystem::path base_path(*base_wide);
  if (!base_path.is_absolute()) {
    base_path = std::filesystem::absolute(base_path, ec);
    if (ec) return fail_usage("cannot resolve --base-dir: " + ec.message());
  }
  base_path = base_path.lexically_normal();
  const DWORD base_attributes = ::GetFileAttributesW(base_path.c_str());
  if (base_attributes != INVALID_FILE_ATTRIBUTES &&
      (base_attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
    return fail_usage("--base-dir must be a directory: " + base_text);
  }

  std::string max_upload_text = "64";
  if (const auto env = environment_utf8(L"VMBRIDGE_AGENT_MAX_UPLOAD_MB");
      env.has_value() && !env->empty()) {
    max_upload_text = *env;
  }
  if (cli_max_upload_mb.has_value()) max_upload_text = *cli_max_upload_mb;
  std::uint64_t max_upload_mb = 0;
  if (!parse_unsigned(max_upload_text, 4096, max_upload_mb) || max_upload_mb < 1) {
    return fail_usage("invalid --max-upload-mb '" + max_upload_text +
                      "' (expected 1..4096)");
  }

  AgentContext context;
  context.config.bind = normalized_bind;
  context.config.port = static_cast<std::uint16_t>(port_value);
  context.config.token = *token;
  context.config.base_dir = base_path;
  context.config.max_upload_bytes = max_upload_mb * 1024ull * 1024ull;
  context.started_at = std::chrono::steady_clock::now();

  enable_dpi_awareness();

  // ---- Winsock lifecycle ---------------------------------------------------
  WSADATA winsock{};
  const int startup = ::WSAStartup(MAKEWORD(2, 2), &winsock);
  if (startup != 0) {
    std::fprintf(stderr, "vmbr-agent: WSAStartup failed: %s\n",
                 win32_error_message(static_cast<DWORD>(startup)).c_str());
    return 1;
  }
  struct WsaCleanup {
    ~WsaCleanup() { ::WSACleanup(); }
  } wsa_cleanup;

  SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == INVALID_SOCKET) {
    std::fprintf(stderr, "vmbr-agent: socket() failed: %s\n",
                 win32_error_message(static_cast<DWORD>(::WSAGetLastError())).c_str());
    return 1;
  }
  struct SocketGuard {
    SOCKET value = INVALID_SOCKET;
    ~SocketGuard() {
      if (value != INVALID_SOCKET) ::closesocket(value);
    }
  };
  SocketGuard listener_guard{listener};
  // Exclusive bind: never silently share a port with another agent.
  const BOOL exclusive = TRUE;
  (void)::setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                     reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr = bind_address;
  address.sin_port = ::htons(static_cast<u_short>(context.config.port));
  if (::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
    const int error = ::WSAGetLastError();
    std::fprintf(stderr, "vmbr-agent: cannot bind %s:%u: %s\n", normalized_bind,
                 static_cast<unsigned>(context.config.port),
                 win32_error_message(static_cast<DWORD>(error)).c_str());
    return 1;
  }
  if (::listen(listener, SOMAXCONN) != 0) {
    const int error = ::WSAGetLastError();
    std::fprintf(stderr, "vmbr-agent: listen() failed: %s\n",
                 win32_error_message(static_cast<DWORD>(error)).c_str());
    return 1;
  }

  sockaddr_in bound{};
  int bound_length = sizeof(bound);
  if (::getsockname(listener, reinterpret_cast<sockaddr*>(&bound), &bound_length) == 0) {
    context.config.port = ::ntohs(bound.sin_port);
  }
  g_listen_socket.store(listener);
  ::SetConsoleCtrlHandler(console_handler, TRUE);

  // Startup line on stdout is stable and machine-readable: the tests parse the
  // port from it when they pass --port 0.
  std::printf("%s listening on %s:%u\n", kAgentName, normalized_bind,
              static_cast<unsigned>(context.config.port));
  std::fflush(stdout);
  if (normalized_bind != std::string("127.0.0.1")) {
    std::fprintf(stderr,
                 "vmbr-agent: warning: bound to %s (not loopback); restrict access with "
                 "a host firewall and a strong token\n",
                 normalized_bind);
  }

  while (!g_shutdown.load()) {
    sockaddr_in peer{};
    int peer_length = sizeof(peer);
    SOCKET client = ::accept(listener, reinterpret_cast<sockaddr*>(&peer), &peer_length);
    if (client == INVALID_SOCKET) {
      const int error = ::WSAGetLastError();
      if (g_shutdown.load() || g_listen_socket.load() == INVALID_SOCKET) break;
      if (error == WSAEINTR || error == WSAENOTSOCK) break;
      if (error == WSAECONNRESET || error == WSAECONNABORTED || error == WSAEWOULDBLOCK) {
        continue;
      }
      std::fprintf(stderr, "vmbr-agent: accept() failed: %s\n",
                   win32_error_message(static_cast<DWORD>(error)).c_str());
      ::Sleep(50);
      continue;
    }

    const int active = g_active_connections.fetch_add(1) + 1;
    if (active > kDefaultMaxConnections) {
      g_active_connections.fetch_sub(1);
      const std::string busy_body =
          "{\"ok\":false,\"error\":{\"code\":\"BUSY\",\"message\":\"Too many concurrent "
          "connections\"}}";
      const std::string busy =
          "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json; "
          "charset=utf-8\r\nContent-Length: " +
          std::to_string(busy_body.size()) +
          "\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n" + busy_body;
      (void)::send(client, busy.data(), static_cast<int>(busy.size()), 0);
      ::closesocket(client);
      continue;
    }

    DWORD receive_timeout = 15000;
    DWORD send_timeout = 30000;
    (void)::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                       reinterpret_cast<const char*>(&receive_timeout), sizeof(receive_timeout));
    (void)::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                       reinterpret_cast<const char*>(&send_timeout), sizeof(send_timeout));
    const BOOL no_delay = TRUE;
    (void)::setsockopt(client, IPPROTO_TCP, TCP_NODELAY,
                       reinterpret_cast<const char*>(&no_delay), sizeof(no_delay));
    try {
      std::thread([client, &context]() {
        handle_connection(client, context);
        (void)::shutdown(client, SD_SEND);
        ::closesocket(client);
        g_active_connections.fetch_sub(1);
      }).detach();
    } catch (const std::exception& error) {
      g_active_connections.fetch_sub(1);
      ::closesocket(client);
      std::fprintf(stderr, "vmbr-agent: cannot spawn connection thread: %s\n", error.what());
    }
  }

  const SOCKET leftover_listener = g_listen_socket.exchange(INVALID_SOCKET);
  if (leftover_listener != INVALID_SOCKET) {
    listener_guard.value = INVALID_SOCKET;
    ::closesocket(leftover_listener);
  }
  listener_guard.value = INVALID_SOCKET;
  ::SetConsoleCtrlHandler(console_handler, FALSE);
  return 0;
}
