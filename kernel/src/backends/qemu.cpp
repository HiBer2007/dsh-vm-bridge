// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// QEMU backend: qcow2 disks and backing-file clones via qemu-img, one detached
// qemu-system-x86_64 process per VM, RFB for screen capture/input and QMP for
// pause/resume/powerdown. Screen and input reuse the kernel's own RFB client.

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <thread>

#include "backends/common.hpp"
#include "backends/qemu.hpp"
#include "backends/vnc.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "rfb/socket.hpp"
#include "util/error.hpp"
#include "util/net.hpp"
#include "util/process.hpp"
#include "util/text.hpp"

namespace vmb::qemu {

std::string escape_option(const std::string& value) {
  std::string out;
  out.reserve(value.size() + 4);
  for (const char c : value) {
    if (c == ',') out.push_back(',');
    out.push_back(c);
  }
  return out;
}

std::vector<std::string> build_arguments(const LaunchSpec& spec) {
  std::vector<std::string> args;
  args.push_back("-name");
  args.push_back(escape_option(spec.name.empty() ? std::string("vmbridge") : spec.name));
  args.push_back("-m");
  args.push_back(std::to_string(std::max(128, spec.mem_mb)));
  args.push_back("-smp");
  args.push_back(std::to_string(std::max(1, spec.cpu)));
  if (spec.whpx) {
    args.push_back("-accel");
    args.push_back("whpx");
  }
  args.push_back("-drive");
  args.push_back("file=" + escape_option(spec.disk) + ",format=" +
                 escape_option(spec.disk_format.empty() ? std::string("qcow2")
                                                         : spec.disk_format) +
                 ",if=" +
                 escape_option(spec.disk_interface.empty() ? std::string("ide")
                                                           : spec.disk_interface));
  if (!spec.iso.empty()) {
    args.push_back("-cdrom");
    args.push_back(spec.iso);
  }
  args.push_back("-nic");
  args.push_back(spec.net == "none" ? "none" : "user,model=e1000");
  const int display = spec.vnc_port - 5900;
  args.push_back("-vnc");
  args.push_back("127.0.0.1:" + std::to_string(display));
  if (spec.qmp_port > 0) {
    args.push_back("-qmp");
    args.push_back("tcp:127.0.0.1:" + std::to_string(spec.qmp_port) +
                   ",server=on,wait=off");
  }
  // -vnc IS the display backend: it opens no local window, while a separate
  // `-display none` would leave the VNC server without a console to export.
  args.push_back("-monitor");
  args.push_back("none");
  args.push_back("-serial");
  args.push_back("none");
  return args;
}

std::string build_command_line(const std::string& executable, const LaunchSpec& spec) {
  return quote_argument(executable) + " " + join_arguments(build_arguments(spec));
}

// ---------------------------------------------------------------------------
// Remote mode helpers (pure functions).
//
// A remote VM is still recorded locally, but the qcow2 disk and QEMU process
// live on a POSIX host reached through the Windows OpenSSH client. VNC and QMP
// are bound to loopback on that host and reached through `ssh -L` forwards.
// ---------------------------------------------------------------------------

struct RemoteEndpoint {
  std::string user;
  std::string host;
  std::string target;  // [user@]host; IPv6 hosts are bracketed
  int port = 0;        // 0 means the SSH default
  bool valid = false;
  std::string error;
};

// Accepted endpoint forms:
//   host, user@host, user@host:port, ssh://host, ssh://host:port,
//   ssh://user@host, ssh://user@host:port
// Bracketed IPv6 literals are accepted as well. No DNS lookup is performed.
RemoteEndpoint parse_remote_endpoint(const std::string& input) {
  RemoteEndpoint ep;
  const auto reject = [&](const std::string& why) {
    ep.valid = false;
    ep.error = why;
    return ep;
  };

  std::string value = text::trim(input);
  if (value.empty()) return reject("SSH endpoint is empty");
  if (value.size() >= 6 && text::to_lower(value.substr(0, 6)) == "ssh://") {
    value.erase(0, 6);
  }
  if (value.empty()) return reject("SSH endpoint has no host name");
  for (const unsigned char c : value) {
    if (c <= 0x20 || c == 0x7f) {
      return reject("SSH endpoint contains whitespace or control characters");
    }
  }
  if (value.find_first_of("/?#\\") != std::string::npos) {
    return reject(
        "SSH endpoint contains unsupported characters (expected "
        "[ssh://][user@]host[:port])");
  }

  std::string user;
  std::string hostport = value;
  const std::size_t at = value.find('@');
  if (at != std::string::npos) {
    if (value.find('@', at + 1) != std::string::npos) {
      return reject("SSH endpoint contains more than one '@'");
    }
    user = value.substr(0, at);
    hostport = value.substr(at + 1);
    if (user.empty()) return reject("SSH endpoint is missing the user name before '@'");
    for (const unsigned char c : user) {
      if (!(std::isalnum(c) != 0 || c == '.' || c == '_' || c == '-')) {
        return reject("SSH user name contains unsupported characters");
      }
    }
  }
  if (hostport.empty()) return reject("SSH endpoint is missing the host name");

  std::string host;
  std::string port_text;
  bool has_port_separator = false;
  if (hostport.front() == '[') {
    const std::size_t close = hostport.find(']');
    if (close == std::string::npos) {
      return reject("SSH endpoint has an unterminated bracketed IPv6 address");
    }
    host = hostport.substr(1, close - 1);
    const std::string rest = hostport.substr(close + 1);
    if (!rest.empty()) {
      if (rest.front() != ':') {
        return reject("SSH endpoint has unexpected text after the IPv6 address");
      }
      has_port_separator = true;
      port_text = rest.substr(1);
    }
  } else {
    const std::size_t first_colon = hostport.find(':');
    if (first_colon != std::string::npos) {
      if (hostport.find(':', first_colon + 1) != std::string::npos) {
        return reject("IPv6 host addresses must be enclosed in brackets");
      }
      host = hostport.substr(0, first_colon);
      has_port_separator = true;
      port_text = hostport.substr(first_colon + 1);
    } else {
      host = hostport;
    }
  }
  if (host.empty()) return reject("SSH endpoint is missing the host name");
  if (host.front() == '-') return reject("SSH host name must not start with '-'");
  if (host.size() > 255) return reject("SSH host name is too long");
  if (host.find(':') != std::string::npos) {
    for (const unsigned char c : host) {
      if (!(std::isxdigit(c) != 0 || c == ':' || c == '.')) {
        return reject("SSH IPv6 address contains unsupported characters");
      }
    }
  } else {
    for (const unsigned char c : host) {
      if (!(std::isalnum(c) != 0 || c == '.' || c == '-' || c == '_')) {
        return reject("SSH host name contains unsupported characters");
      }
    }
    if (host.front() == '.') return reject("SSH host name must not start with '.'");
  }

  int port = 0;
  if (has_port_separator) {
    if (port_text.empty() || port_text.size() > 5) {
      return reject("SSH port must be a number between 1 and 65535");
    }
    for (const unsigned char c : port_text) {
      if (std::isdigit(c) == 0) {
        return reject("SSH port must be a number between 1 and 65535");
      }
    }
    port = static_cast<int>(std::stoul(port_text));
    if (port < 1 || port > 65535) {
      return reject("SSH port must be a number between 1 and 65535");
    }
  }

  ep.user = user;
  ep.host = host;
  ep.port = port;
  ep.target = (user.empty() ? std::string() : user + "@") +
              (host.find(':') != std::string::npos ? "[" + host + "]" : host);
  ep.valid = true;
  ep.error.clear();
  return ep;
}

bool parse_ssh_endpoint(const std::string& endpoint, std::string* target, int* port,
                        std::string* error) {
  const RemoteEndpoint parsed = parse_remote_endpoint(endpoint);
  if (!parsed.valid) {
    if (error != nullptr) *error = parsed.error;
    return false;
  }
  if (target != nullptr) *target = parsed.target;
  if (port != nullptr) *port = parsed.port;
  if (error != nullptr) error->clear();
  return true;
}

// Quotes one literal word for a POSIX shell. Single quotes make every byte
// literal; a literal single quote is emitted as '\''.
std::string posix_shell_quote(const std::string& value) {
  std::string out;
  out.reserve(value.size() + 2);
  out.push_back('\'');
  for (const char c : value) {
    if (c == '\'') {
      out.append("'\\''");
    } else {
      out.push_back(c);
    }
  }
  out.push_back('\'');
  return out;
}

// A Windows (local) path in the ISO field is almost certainly a mistake in
// remote mode: this backend never uploads an ISO. Colons after a drive letter,
// backslashes and slash-form UNC prefixes are treated as local-looking.
bool looks_like_windows_local_path(const std::string& path) {
  if (path.empty()) return false;
  if (path.find('\\') != std::string::npos) return true;
  if (path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 &&
      path[1] == ':') {
    return true;
  }
  return path.size() >= 2 && path[0] == '/' && path[1] == '/';
}

std::string join_posix_arguments(const std::vector<std::string>& arguments) {
  std::string out;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    if (index != 0) out.push_back(' ');
    out += posix_shell_quote(arguments[index]);
  }
  return out;
}

std::string ssh_remote_shell_command(const std::string& script) {
  return "sh -c " + posix_shell_quote(script);
}

std::vector<std::string> ssh_connection_options(int port) {
  std::vector<std::string> args{
      "-o", "BatchMode=yes",
      "-o", "ConnectTimeout=10",
      "-o", "StrictHostKeyChecking=accept-new",
      "-o", "LogLevel=ERROR",
      "-o", "ServerAliveInterval=15",
      "-o", "ServerAliveCountMax=3",
  };
  if (port > 0) {
    args.push_back("-p");
    args.push_back(std::to_string(port));
  }
  return args;
}

std::string build_ssh_command_line(const std::string& ssh_executable,
                                   const std::string& target, int port,
                                   const std::string& script) {
  std::vector<std::string> args{"-T"};
  const std::vector<std::string> options = ssh_connection_options(port);
  args.insert(args.end(), options.begin(), options.end());
  args.push_back(target);
  args.push_back(ssh_remote_shell_command(script));
  return quote_argument(ssh_executable) + " " + join_arguments(args);
}

std::string build_ssh_tunnel_command_line(const std::string& ssh_executable,
                                          const std::string& target, int port,
                                          int local_vnc_port, int remote_vnc_port,
                                          int local_qmp_port, int remote_qmp_port) {
  std::vector<std::string> args{"-N", "-T", "-o", "ExitOnForwardFailure=yes"};
  const std::vector<std::string> options = ssh_connection_options(port);
  args.insert(args.end(), options.begin(), options.end());
  args.push_back("-L");
  args.push_back("127.0.0.1:" + std::to_string(local_vnc_port) + ":127.0.0.1:" +
                 std::to_string(remote_vnc_port));
  args.push_back("-L");
  args.push_back("127.0.0.1:" + std::to_string(local_qmp_port) + ":127.0.0.1:" +
                 std::to_string(remote_qmp_port));
  args.push_back(target);
  return quote_argument(ssh_executable) + " " + join_arguments(args);
}

}  // namespace vmb::qemu

namespace vmb {

namespace {

struct Tools {
  std::wstring system;
  std::wstring image;
};

bool find_tools(Tools* tools, std::string* reason) {
  const auto try_dir = [&](const std::string& dir_utf8) {
    const auto dir = path_from_utf8(dir_utf8);
    const auto system = dir / "qemu-system-x86_64.exe";
    const auto image = dir / "qemu-img.exe";
    if (probe::file_exists(system.wstring()) && probe::file_exists(image.wstring())) {
      tools->system = system.wstring();
      tools->image = image.wstring();
      return true;
    }
    return false;
  };

  const std::string configured = probe::environment_utf8(L"VMBRIDGE_QEMU_DIR");
  if (!configured.empty() && try_dir(configured)) {
    if (reason != nullptr) reason->clear();
    return true;
  }
  // MSYS2 installs QEMU under its environment prefix; the UCRT64 repository is
  // where the current package lives. Both binaries sit next to their DLLs, so
  // the standard loader search finds the dependencies without a PATH change.
  for (const char* fixed : {"C:\\msys64\\ucrt64\\bin", "C:\\msys64\\clang64\\bin",
                            "C:\\msys64\\mingw64\\bin"}) {
    if (try_dir(fixed)) {
      if (reason != nullptr) reason->clear();
      return true;
    }
  }

  std::wstring system;
  if (probe::find_executable(L"qemu-system-x86_64", &system)) {
    const std::wstring dir = std::filesystem::path(system).parent_path().wstring();
    if (try_dir(text::to_utf8(dir))) {
      if (reason != nullptr) reason->clear();
      return true;
    }
  }
  if (probe::program_files_candidate(L"qemu\\qemu-system-x86_64.exe", &system)) {
    const std::wstring dir = std::filesystem::path(system).parent_path().wstring();
    if (try_dir(text::to_utf8(dir))) {
      if (reason != nullptr) reason->clear();
      return true;
    }
  }
  if (reason != nullptr) {
    *reason =
        "qemu-system-x86_64.exe and qemu-img.exe were not found together on PATH, "
        "in Program Files\\qemu, under C:\\msys64, or in VMBRIDGE_QEMU_DIR";
  }
  return false;
}

std::filesystem::path qemu_root(const BackendEnv& env) {
  return env.paths->images_dir / "qemu";
}

std::filesystem::path vm_dir(const BackendEnv& env, const std::string& ref) {
  return qemu_root(env) / ref;
}

std::filesystem::path record_path(const BackendEnv& env, const std::string& ref) {
  return vm_dir(env, ref) / "vm.json";
}

std::string absolute_utf8(const std::filesystem::path& path) {
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(path, ec);
  return path_to_utf8(ec ? path : absolute);
}

Json load_record(const BackendEnv& env, const std::string& ref) {
  const auto path = record_path(env, ref);
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    fail(ErrorCode::BackendError, "QEMU VM record is missing: " + ref,
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  try {
    const Json document = Json::parse(buffer.str());
    if (!document.is_object()) throw std::runtime_error("not an object");
    return document;
  } catch (const std::exception&) {
    fail(ErrorCode::BackendError, "QEMU VM record is corrupt: " + ref, {{"ref", ref}});
  }
}

void save_record(const BackendEnv& env, const std::string& ref, Json& document) {
  const auto path = record_path(env, ref);
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    fail(ErrorCode::BackendError, "Cannot write the QEMU VM record",
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  document["updated_at"] = text::now_iso8601();
  out << document.dump(2);
}

std::string read_tail(const std::filesystem::path& path, std::size_t max_bytes) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  std::ostringstream buffer;
  buffer << in.rdbuf();
  std::string text = buffer.str();
  if (text.size() > max_bytes) text.erase(0, text.size() - max_bytes);
  return text;
}

std::string run_tool(const std::wstring& executable, const std::vector<std::string>& args,
                     int timeout_ms = 60000) {
  const std::string command_line =
      quote_argument(text::to_utf8(executable)) + " " + join_arguments(args);
  const ProcessResult result = run_process(command_line, {}, {}, timeout_ms);
  if (!result.launched) {
    fail(ErrorCode::BackendError,
         "Could not start " + text::to_utf8(std::filesystem::path(executable).filename()),
         {{"command", command_line}, {"last_error", result.last_error}});
  }
  if (result.timed_out) {
    fail(ErrorCode::BackendError, "QEMU tool timed out: " + command_line,
         {{"command", command_line}});
  }
  if (result.exit_code != 0) {
    fail(ErrorCode::BackendError,
         "QEMU tool failed: " + command_line,
         {{"command", command_line},
          {"exit_code", result.exit_code},
          {"stdout", text::from_ansi(result.stdout_text)},
          {"stderr", text::from_ansi(result.stderr_text)}});
  }
  return text::from_ansi(result.stdout_text);
}

int vnc_port(const Json& record) { return record.value("vnc_port", 5900); }

std::string qmp_execute(int port, const std::string& command, int attempts = 1,
                        const Json& arguments = Json::object()) {
  Error last_error(ErrorCode::BackendError, "QMP is unreachable");
  for (int attempt = 0; attempt < std::max(1, attempts); ++attempt) {
    try {
      rfb::Socket socket;
      socket.connect_to("127.0.0.1", port, 1500);
      std::string pending;
      const auto read_line = [&]() -> std::string {
        for (;;) {
          const auto newline = pending.find('\n');
          if (newline != std::string::npos) {
            std::string line = pending.substr(0, newline);
            pending.erase(0, newline + 1);
            return text::trim(line);
          }
          char chunk[512];
          const std::size_t got = socket.recv_some(chunk, sizeof(chunk), 3000);
          if (got == 0) {
            fail(ErrorCode::BackendError, "QMP connection closed unexpectedly");
          }
          pending.append(chunk, got);
        }
      };

      const auto send = [&](const Json& payload) {
        const std::string text = payload.dump() + "\r\n";
        socket.send_all(text.data(), text.size());
      };

      const auto read_response = [&](const std::string& what) -> Json {
        // QMP may interleave asynchronous events with the command response;
        // skip anything that is neither `return` nor `error`.
        for (int lines = 0; lines < 64; ++lines) {
          const std::string line = read_line();
          if (line.empty()) continue;
          Json response;
          try {
            response = Json::parse(line);
          } catch (...) {
            fail(ErrorCode::BackendError, "QMP returned a non-JSON response",
                 {{"response", line}, {"command", what}});
          }
          if (!response.is_object()) continue;
          if (response.contains("return") || response.contains("error")) return response;
        }
        fail(ErrorCode::BackendError, "QMP sent no response for " + what,
             {{"command", what}});
      };

      (void)read_line();  // greeting
      send(Json{{"execute", "qmp_capabilities"}});
      const Json negotiated = read_response("qmp_capabilities");
      if (negotiated.contains("error")) {
        fail(ErrorCode::BackendError, "QMP capabilities negotiation failed",
             {{"qmp_error", negotiated["error"]}});
      }

      Json payload = Json::object();
      payload["execute"] = command;
      if (arguments.is_object() && !arguments.empty()) payload["arguments"] = arguments;
      send(payload);
      const Json response = read_response(command);
      if (response.contains("error")) {
        fail(ErrorCode::BackendError,
             "QMP command failed: " + command,
             {{"command", command}, {"qmp_error", response["error"].value("desc", "")}});
      }
      return response.dump();
    } catch (const Error& error) {
      last_error = error;
      if (attempt + 1 < std::max(1, attempts)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
      }
    }
  }
  throw last_error;
}

std::string qmp_human(int port, const std::string& command_line, int attempts = 1) {
  Json arguments = Json::object();
  arguments["command-line"] = command_line;
  const Json response = Json::parse(
      qmp_execute(port, "human-monitor-command", attempts, arguments));
  if (!response.contains("return")) {
    fail(ErrorCode::BackendError, "QEMU monitor command returned no result: " + command_line,
         {{"command", command_line}});
  }
  std::string output;
  if (response["return"].is_string()) {
    output = response["return"].get<std::string>();
  } else {
    output = response["return"].dump();
  }
  if (output.find("Error:") != std::string::npos ||
      output.find("error:") != std::string::npos) {
    fail(ErrorCode::BackendError, "QEMU monitor command failed: " + command_line,
         {{"command", command_line}, {"hmp_output", output}});
  }
  return output;
}

bool looks_like_qemu_date(const std::string& token) {
  return token.size() == 10 && token[4] == '-' && token[7] == '-' &&
         std::isdigit(static_cast<unsigned char>(token[0])) &&
         std::isdigit(static_cast<unsigned char>(token[1])) &&
         std::isdigit(static_cast<unsigned char>(token[2])) &&
         std::isdigit(static_cast<unsigned char>(token[3])) &&
         std::isdigit(static_cast<unsigned char>(token[5])) &&
         std::isdigit(static_cast<unsigned char>(token[6])) &&
         std::isdigit(static_cast<unsigned char>(token[8])) &&
         std::isdigit(static_cast<unsigned char>(token[9]));
}

bool looks_like_qemu_time(const std::string& token) {
  return token.size() == 8 && token[2] == ':' && token[5] == ':' &&
         std::isdigit(static_cast<unsigned char>(token[0])) &&
         std::isdigit(static_cast<unsigned char>(token[1])) &&
         std::isdigit(static_cast<unsigned char>(token[3])) &&
         std::isdigit(static_cast<unsigned char>(token[4])) &&
         std::isdigit(static_cast<unsigned char>(token[6])) &&
         std::isdigit(static_cast<unsigned char>(token[7]));
}

std::vector<SnapshotInfo> qemu_list_snapshots(const Json& record, int qmp_port) {
  const std::string output = qmp_human(qmp_port, "info snapshots", 4);
  const Json metadata =
      record.contains("snapshots") && record["snapshots"].is_object()
          ? record["snapshots"]
          : Json::object();
  std::vector<SnapshotInfo> out;
  std::istringstream lines(output);
  std::string line;
  while (std::getline(lines, line)) {
    line = text::trim(line);
    if (line.empty()) continue;
    if (text::starts_with(line, "List of") || text::starts_with(line, "There is") ||
        text::starts_with(line, "ID")) {
      continue;
    }
    std::istringstream row(line);
    std::vector<std::string> tokens;
    std::string token;
    while (row >> token) tokens.push_back(token);
    if (tokens.size() < 5) continue;
    const std::string& id = tokens[0];
    const bool numeric_id =
        id != "--" && std::all_of(id.begin(), id.end(), [](unsigned char c) {
          return std::isdigit(c) != 0;
        });
    if (id != "--" && !numeric_id) continue;

    std::size_t date_index = 0;
    for (std::size_t index = 2; index + 1 < tokens.size(); ++index) {
      if (looks_like_qemu_date(tokens[index]) && looks_like_qemu_time(tokens[index + 1])) {
        date_index = index;
        break;
      }
    }
    if (date_index == 0) continue;

    SnapshotInfo info;
    info.name = tokens[1];
    info.created_at = tokens[date_index] + "T" + tokens[date_index + 1];

    Json extra = Json::object();
    if (numeric_id) extra["qemu_snapshot_id"] = id;
    std::string size;
    for (std::size_t index = 2; index < date_index; ++index) {
      if (!size.empty()) size.push_back(' ');
      size += tokens[index];
    }
    if (!size.empty()) extra["size"] = size;
    if (date_index + 2 < tokens.size()) extra["vm_clock"] = tokens[date_index + 2];
    if (date_index + 3 < tokens.size()) extra["icount"] = tokens[date_index + 3];
    extra["date"] = tokens[date_index] + " " + tokens[date_index + 1];
    info.extra = extra;

    if (metadata.contains(info.name) && metadata[info.name].is_object()) {
      const Json& meta = metadata[info.name];
      info.description = meta.value("description", std::string());
      const std::string created = meta.value("created_at", std::string());
      if (!created.empty()) info.created_at = created;
      info.state = meta.value("state", std::string());
    }
    out.push_back(std::move(info));
  }
  return out;
}

qemu::LaunchSpec launch_spec_from_record(const Json& record) {
  qemu::LaunchSpec spec;
  spec.name = record.value("name", std::string("vmbridge"));
  spec.disk = record.value("disk_path", std::string());
  spec.disk_format = record.value("disk_format", std::string("qcow2"));
  spec.disk_interface = record.value("disk_interface", std::string("ide"));
  spec.iso = record.value("iso", std::string());
  spec.net = record.value("net", std::string("nat"));
  spec.cpu = record.value("cpu", 2);
  spec.mem_mb = record.value("mem_mb", 2048);
  spec.vnc_port = record.value("vnc_port", 5900);
  spec.qmp_port = record.value("qmp_port", 0);
  spec.whpx = record.value("whpx", false);
  return spec;
}

std::string detect_disk_format(const std::wstring& image_tool,
                               const std::string& disk_path) {
  const std::string extension =
      text::to_lower(path_from_utf8(disk_path).extension().string());
  if (extension == ".qcow2" || extension == ".qcow") return "qcow2";
  if (extension == ".vmdk") return "vmdk";
  if (extension == ".vdi") return "vdi";
  if (extension == ".vhdx") return "vhdx";
  if (extension == ".raw" || extension == ".img" || extension == ".bin") return "raw";
  try {
    const std::string output =
        run_tool(image_tool, {"info", "--output=json", disk_path}, 30000);
    const Json info = Json::parse(output);
    const std::string format = info.value("format", std::string());
    return format.empty() ? "raw" : format;
  } catch (const std::exception&) {
    return "raw";
  }
}

Json load_live_snapshot_record(const BackendEnv& env, const std::string& ref,
                               std::string* live_state = nullptr) {
  Json record = load_record(env, ref);
  const auto pid = record.value("pid", 0u);
  if (pid == 0 || !process_alive(pid)) {
    fail(ErrorCode::Conflict,
         "The QEMU VM is not running; start it before managing qcow2 snapshots "
         "(snapshots are created through the QMP monitor)",
         {{"ref", ref}, {"state", "off"}});
  }
  if (record.value("qmp_port", 0) <= 0) {
    fail(ErrorCode::BackendError, "QEMU VM record has no QMP port", {{"ref", ref}});
  }
  if (live_state != nullptr) {
    *live_state =
        record.value("state", std::string("running")) == "paused" ? "paused" : "running";
  }
  return record;
}

// ---------------------------------------------------------------------------
// Remote mode (ssh.exe + a POSIX host running qemu-system-x86_64/qemu-img).
// ---------------------------------------------------------------------------

std::string configured_endpoint(const BackendEnv& env) {
  if (env.store == nullptr) return {};
  return text::trim(env.store->meta_get("qemu.endpoint"));
}

bool find_ssh_executable(std::string* path, std::string* reason) {
  if (path != nullptr) path->clear();
  // Test/diagnostic hook: point at another SSH-compatible executable. It is
  // only consulted instead of searching for the Windows OpenSSH client.
  const std::string override_path =
      text::trim(probe::environment_utf8(L"VMBRIDGE_QEMU_SSH"));
  if (!override_path.empty()) {
    std::error_code ec;
    const auto candidate = path_from_utf8(override_path);
    if (std::filesystem::is_regular_file(candidate, ec)) {
      if (path != nullptr) *path = absolute_utf8(candidate);
      return true;
    }
    if (override_path.find_first_of("\\/") == std::string::npos) {
      std::wstring found;
      if (probe::find_executable(text::to_wide(override_path).c_str(), &found)) {
        if (path != nullptr) *path = text::to_utf8(found);
        return true;
      }
    }
    if (reason != nullptr) {
      *reason = "VMBRIDGE_QEMU_SSH does not point to an executable file: " +
                override_path;
    }
    return false;
  }
  std::wstring found;
  if (probe::find_executable(L"ssh", &found)) {
    if (path != nullptr) *path = text::to_utf8(found);
    return true;
  }
  for (const wchar_t* fixed :
       {L"C:\\Windows\\System32\\OpenSSH\\ssh.exe",
        L"C:\\Program Files\\OpenSSH\\ssh.exe",
        L"C:\\Program Files\\Git\\usr\\bin\\ssh.exe"}) {
    if (probe::file_exists(fixed)) {
      if (path != nullptr) *path = text::to_utf8(fixed);
      return true;
    }
  }
  if (reason != nullptr) {
    *reason =
        "ssh.exe was not found on PATH or in C:\\Windows\\System32\\OpenSSH; install "
        "the Windows OpenSSH Client or set VMBRIDGE_QEMU_SSH";
  }
  return false;
}

struct RemoteContext {
  std::string ssh;
  qemu::RemoteEndpoint endpoint;
};

RemoteContext make_remote_context(const std::string& endpoint_text,
                                  bool from_record) {
  const qemu::RemoteEndpoint endpoint = qemu::parse_remote_endpoint(endpoint_text);
  if (!endpoint.valid) {
    if (from_record) {
      fail(ErrorCode::BackendError,
           "QEMU VM record has an invalid SSH endpoint: " + endpoint.error,
           {{"endpoint", endpoint_text}});
    }
    fail(ErrorCode::InvalidArgument,
         "Invalid QEMU SSH endpoint: " + endpoint.error,
         {{"endpoint", endpoint_text}});
  }
  std::string ssh;
  std::string reason;
  if (!find_ssh_executable(&ssh, &reason)) {
    fail(ErrorCode::BackendUnavailable,
         "The SSH client required for QEMU remote mode is not available: " + reason,
         {{"backend", "qemu"}, {"reason", reason}, {"available", false}});
  }
  return RemoteContext{ssh, endpoint};
}

RemoteContext remote_record_context(const Json& record) {
  return make_remote_context(record.value("endpoint", std::string()), true);
}

// POSIX absolute path, already normalized enough to be safe in records and in
// destructive commands. '.'/'..'/empty components and control characters are
// rejected so a remote directory can never escape the recorded VM directory.
bool valid_remote_path(const std::string& path) {
  if (path.empty() || path.front() != '/') return false;
  for (const unsigned char c : path) {
    if (c < 0x20 || c == 0x7f) return false;
  }
  if (path == "/") return true;
  if (path.back() == '/') return false;
  std::size_t start = 1;
  while (start < path.size()) {
    const std::size_t slash = path.find('/', start);
    const std::string component =
        slash == std::string::npos ? path.substr(start)
                                   : path.substr(start, slash - start);
    if (component.empty() || component == "." || component == "..") return false;
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  return true;
}

std::string normalize_remote_base(std::string path) {
  while (path.size() > 1 && path.back() == '/') path.pop_back();
  return path;
}

std::string remote_join(const std::string& base, const std::string& child) {
  if (base.empty() || base == "/") return "/" + child;
  return base + "/" + child;
}

std::string expand_remote_tilde(const std::string& path, const std::string& home) {
  if (path == "~") return home;
  if (path.size() >= 2 && path[0] == '~' && path[1] == '/') {
    return remote_join(home, path.substr(2));
  }
  return path;
}

std::string expand_remote_root(const std::string& configured, const std::string& home,
                               std::string* error) {
  const std::string raw = text::trim(configured);
  std::string result;
  if (raw.empty()) {
    result = remote_join(home, ".local/share/vmbridge");
  } else if (raw == "~" || (raw.size() >= 2 && raw[0] == '~' && raw[1] == '/')) {
    result = expand_remote_tilde(raw, home);
  } else if (raw.front() == '/') {
    result = raw;
  } else if (raw.front() == '~') {
    if (error != nullptr) {
      *error = "qemu.remote_root must be an absolute POSIX path or start with '~/'";
    }
    return {};
  } else {
    result = remote_join(home, raw);
  }
  result = normalize_remote_base(result);
  if (!valid_remote_path(result)) {
    if (error != nullptr) {
      *error =
          "qemu.remote_root must be an absolute, normalized POSIX directory "
          "without '.' or '..' components";
    }
    return {};
  }
  return result;
}

struct RemoteToolCandidates {
  std::string image;
  std::string system;
};

RemoteToolCandidates remote_tool_candidates(const BackendEnv& env,
                                            const std::string& home) {
  std::string configured =
      env.store != nullptr ? text::trim(env.store->meta_get("qemu.remote_bin"))
                           : std::string();
  if (configured.empty()) return {"qemu-img", "qemu-system-x86_64"};
  if (qemu::looks_like_windows_local_path(configured)) {
    fail(ErrorCode::InvalidArgument,
         "qemu.remote_bin must be a directory on the remote POSIX host, not a "
         "Windows local path",
         {{"qemu.remote_bin", configured}});
  }
  std::string directory = expand_remote_tilde(configured, home);
  if (directory.empty() || directory.front() != '/') {
    directory = remote_join(home, directory);
  }
  directory = normalize_remote_base(directory);
  if (!valid_remote_path(directory)) {
    fail(ErrorCode::InvalidArgument,
         "qemu.remote_bin must be an absolute remote directory (or start with '~/')",
         {{"qemu.remote_bin", configured}});
  }
  return RemoteToolCandidates{remote_join(directory, "qemu-img"),
                              remote_join(directory, "qemu-system-x86_64")};
}

ProcessResult run_ssh_script(const RemoteContext& ctx, const std::string& script,
                             int timeout_ms) {
  const std::string command = qemu::build_ssh_command_line(
      ctx.ssh, ctx.endpoint.target, ctx.endpoint.port, script);
  return run_process(command, {}, {}, timeout_ms);
}

std::string ssh_output(const ProcessResult& result) {
  return text::trim(text::from_ansi(result.stdout_text));
}

std::string ssh_error_output(const ProcessResult& result) {
  return text::trim(text::from_ansi(result.stderr_text));
}

void throw_ssh_failure(const ProcessResult& result, const std::string& what,
                       const std::string& script) {
  if (!result.launched) {
    fail(ErrorCode::BackendError,
         "Could not start the local ssh.exe while " + what + " (Win32 error " +
             std::to_string(result.last_error) + ")",
         {{"what", what}, {"last_error", result.last_error}});
  }
  if (result.timed_out) {
    fail(ErrorCode::BackendError,
         "The SSH command timed out while " + what,
         {{"what", what},
          {"stdout", ssh_output(result)},
          {"stderr", ssh_error_output(result)}});
  }
  fail(ErrorCode::BackendError,
       "The remote SSH command failed while " + what,
       {{"what", what},
        {"exit_code", result.exit_code},
        {"stdout", ssh_output(result)},
        {"stderr", ssh_error_output(result)},
        {"remote_script", script}});
}

std::string run_ssh_checked(const RemoteContext& ctx, const std::string& script,
                            int timeout_ms, const std::string& what) {
  const std::string command = qemu::build_ssh_command_line(
      ctx.ssh, ctx.endpoint.target, ctx.endpoint.port, script);
  const ProcessResult result = run_process(command, {}, {}, timeout_ms);
  if (!result.launched || result.timed_out || result.exit_code != 0) {
    throw_ssh_failure(result, what, script);
  }
  return ssh_output(result);
}

std::string remote_home(const RemoteContext& ctx) {
  std::string home =
      run_ssh_checked(ctx, "printf '%s' \"$HOME\"", 15000,
                      "reading the remote user's home directory");
  home = normalize_remote_base(home);
  if (!valid_remote_path(home)) {
    fail(ErrorCode::BackendError,
         "The remote host did not report an absolute POSIX $HOME directory",
         {{"remote_home", home}});
  }
  return home;
}

std::string resolve_remote_tool(const RemoteContext& ctx,
                                const std::string& candidate,
                                const std::string& display_name) {
  const std::string quoted = qemu::posix_shell_quote(candidate);
  const std::string missing =
      qemu::posix_shell_quote("remote QEMU tool not found or not executable: " +
                              candidate);
  const std::string script =
      "if [ -f " + quoted + " ] && [ -x " + quoted + " ]; then printf '%s' " +
      quoted + "\n" +
      "elif command -v " + quoted + " >/dev/null 2>&1; then command -v " +
      quoted + "\n" +
      "else printf '%s\\n' " + missing + " >&2; exit 127; fi";
  const std::string output =
      run_ssh_checked(ctx, script, 20000, "locating remote " + display_name);
  if (output.find('\n') != std::string::npos || !valid_remote_path(output)) {
    fail(ErrorCode::BackendError,
         "Could not resolve the remote " + display_name +
             " to an absolute executable path",
         {{"candidate", candidate}, {"output", output}});
  }
  return output;
}

std::string remote_log_tail(const RemoteContext& ctx, const std::string& path,
                            std::size_t max_bytes) {
  if (!valid_remote_path(path)) return {};
  try {
    const std::string command =
        "tail -n 60 " + qemu::posix_shell_quote(path) + " 2>/dev/null || true";
    const std::string output = run_ssh_checked(ctx, command, 10000,
                                               "reading the remote QEMU log");
    if (output.size() <= max_bytes) return output;
    return output.substr(output.size() - max_bytes);
  } catch (const std::exception&) {
    return {};
  }
}

enum class RemoteProcessState { Alive, Dead, Unknown };

RemoteProcessState remote_process_state(const RemoteContext& ctx,
                                        std::uint32_t pid) {
  if (pid <= 1) return RemoteProcessState::Dead;
  const std::string script = "if kill -0 " + std::to_string(pid) +
                             " 2>/dev/null; then printf alive; else printf dead; fi";
  const std::string command = qemu::build_ssh_command_line(
      ctx.ssh, ctx.endpoint.target, ctx.endpoint.port, script);
  const ProcessResult result = run_process(command, {}, {}, 15000);
  if (!result.launched || result.timed_out || result.exit_code != 0) {
    return RemoteProcessState::Unknown;
  }
  const std::string output = ssh_output(result);
  if (output == "alive") return RemoteProcessState::Alive;
  if (output == "dead") return RemoteProcessState::Dead;
  return RemoteProcessState::Unknown;
}

ProcessResult remote_signal(const RemoteContext& ctx, std::uint32_t pid,
                            bool force) {
  const std::string script = "kill -" + std::string(force ? "KILL" : "TERM") +
                             " " + std::to_string(pid) + " 2>/dev/null || true";
  const std::string command = qemu::build_ssh_command_line(
      ctx.ssh, ctx.endpoint.target, ctx.endpoint.port, script);
  return run_process(command, {}, {}, 15000);
}

bool wait_remote_dead(const RemoteContext& ctx, std::uint32_t pid,
                      int timeout_ms) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  for (;;) {
    if (remote_process_state(ctx, pid) == RemoteProcessState::Dead) return true;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return false;
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    std::this_thread::sleep_for(
        std::chrono::milliseconds(std::min<long long>(200, std::max<long long>(1, remaining))));
  }
}

// Sends TERM (then KILL after grace) or KILL directly, and only reports success
// once a fresh `kill -0` check confirms that the remote process is gone.
bool remote_terminate(const RemoteContext& ctx, std::uint32_t pid, bool force,
                      int grace_ms) {
  if (pid <= 1) return true;
  RemoteProcessState state = remote_process_state(ctx, pid);
  if (state == RemoteProcessState::Dead) return true;
  if (!force && state == RemoteProcessState::Alive) {
    (void)remote_signal(ctx, pid, false);
    if (wait_remote_dead(ctx, pid, grace_ms)) return true;
  }
  (void)remote_signal(ctx, pid, true);
  if (wait_remote_dead(ctx, pid, 2500)) return true;
  return remote_process_state(ctx, pid) == RemoteProcessState::Dead;
}

struct RemotePortChoice {
  int vnc = 6000;  // remote loopback port, display 100 -> 5900 + 100
  int qmp = 47000;
};

RemotePortChoice pick_remote_ports(std::mt19937_64& rng) {
  std::uniform_int_distribution<int> display(100, 199);
  std::uniform_int_distribution<int> qmp(47000, 49999);
  return RemotePortChoice{5900 + display(rng), qmp(rng)};
}

std::uint32_t parse_remote_pid(const std::string& stdout_text) {
  std::istringstream lines(text::from_ansi(stdout_text));
  std::string line;
  std::string last;
  while (std::getline(lines, line)) {
    line = text::trim(line);
    if (!line.empty()) last = line;
  }
  if (last.empty() || last.size() > 9) return 0;
  for (const unsigned char c : last) {
    if (std::isdigit(c) == 0) return 0;
  }
  const unsigned long value = std::stoul(last);
  if (value < 2 || value > 0x7fffffffUL) return 0;
  return static_cast<std::uint32_t>(value);
}

bool valid_remote_vm_dir(const std::string& path, const std::string& ref) {
  if (!valid_remote_path(path) || path == "/") return false;
  if (ref.empty() || ref.size() > 64) return false;
  for (const unsigned char c : ref) {
    if (!(std::isalnum(c) != 0 || c == '_' || c == '-')) return false;
  }
  const std::size_t ref_slash = path.rfind('/');
  if (ref_slash == std::string::npos || path.substr(ref_slash + 1) != ref) {
    return false;
  }
  const std::string parent = path.substr(0, ref_slash);
  const std::size_t parent_slash = parent.rfind('/');
  if (parent_slash == std::string::npos) return false;
  return parent.substr(parent_slash + 1) == "qemu";
}

std::string remote_version(const BackendEnv& env, const std::string& endpoint_text) {
  try {
    const RemoteContext ctx = make_remote_context(endpoint_text, false);
    const std::string home = remote_home(ctx);
    const RemoteToolCandidates candidates = remote_tool_candidates(env, home);
    std::string output = run_ssh_checked(
        ctx, qemu::posix_shell_quote(candidates.system) + " --version", 15000,
        "reading the remote QEMU version");
    const std::size_t newline = output.find('\n');
    if (newline != std::string::npos) output.erase(newline);
    return text::trim(output);
  } catch (const std::exception&) {
    return {};
  }
}

std::string create_remote(const BackendEnv& env, const VmSpec& spec,
                          const std::string& endpoint_text) {
  bool wants_preset = !spec.preset_id.empty();
  if (spec.extra.is_object()) {
    if (spec.extra.contains("preset_id") && spec.extra["preset_id"].is_string() &&
        !spec.extra["preset_id"].get<std::string>().empty()) {
      wants_preset = true;
    }
    if (spec.extra.contains("disk_path")) wants_preset = true;
  }
  if (wants_preset) {
    fail(ErrorCode::BackendUnsupported,
         "QEMU remote mode cannot clone presets or attach a local disk_path; "
         "preset images are not uploaded to the remote host",
         {{"backend", "qemu"},
          {"endpoint", endpoint_text},
          {"code", "BACKEND_UNSUPPORTED"}});
  }
  if (spec.extra.is_object() && spec.extra.value("whpx", false)) {
    fail(ErrorCode::BackendUnsupported,
         "WHPX is a Windows-local QEMU accelerator and is not available in remote mode",
         {{"backend", "qemu"}, {"option", "whpx"}});
  }
  if (spec.net != "nat" && spec.net != "none") {
    fail(ErrorCode::InvalidArgument, "--net must be nat or none",
         {{"net", spec.net}});
  }
  if (spec.disk_gb <= 0) {
    fail(ErrorCode::InvalidArgument, "disk size must be positive",
         {{"disk_gb", spec.disk_gb}});
  }
  for (const unsigned char c : spec.iso) {
    if (c < 0x20 || c == 0x7f) {
      fail(ErrorCode::InvalidArgument,
           "The remote ISO path must not contain control characters",
           {{"iso", spec.iso}});
    }
  }
  if (!spec.iso.empty() && qemu::looks_like_windows_local_path(spec.iso)) {
    fail(ErrorCode::InvalidArgument,
         "The remote QEMU ISO must be a path on the remote POSIX host; local "
         "Windows ISO paths are not uploaded in remote mode",
         {{"iso", spec.iso}});
  }

  const RemoteContext ctx = make_remote_context(endpoint_text, false);
  const std::string ref = text::new_id(12);
  const auto dir = vm_dir(env, ref);
  std::string remote_dir;
  bool maybe_remote_dir = false;
  try {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
      fail(ErrorCode::BackendError, "Cannot create the QEMU VM directory",
           {{"path", path_to_utf8(dir)}, {"reason", ec.message()}});
    }

    const std::string home = remote_home(ctx);
    const std::string configured_root =
        env.store != nullptr ? text::trim(env.store->meta_get("qemu.remote_root"))
                             : std::string();
    std::string root_error;
    const std::string root = expand_remote_root(configured_root, home, &root_error);
    if (root.empty()) {
      fail(ErrorCode::InvalidArgument, root_error, {{"qemu.remote_root", configured_root}});
    }
    remote_dir = remote_join(root, "qemu/" + ref);
    if (!valid_remote_path(remote_dir) || remote_dir == "/") {
      fail(ErrorCode::BackendError,
           "The computed remote VM directory is not a safe absolute POSIX path",
           {{"remote_dir", remote_dir}});
    }
    const std::string configured_bin =
        env.store != nullptr ? text::trim(env.store->meta_get("qemu.remote_bin"))
                             : std::string();
    const RemoteToolCandidates candidates = remote_tool_candidates(env, home);
    const std::string remote_image =
        resolve_remote_tool(ctx, candidates.image, "qemu-img");
    const std::string remote_qemu =
        resolve_remote_tool(ctx, candidates.system, "qemu-system-x86_64");

    std::string iso = spec.iso;
    if (!iso.empty() && iso.front() == '~') {
      iso = expand_remote_tilde(iso, home);
    }
    if (!iso.empty() && !valid_remote_path(iso)) {
      fail(ErrorCode::InvalidArgument,
           "The remote QEMU ISO must be an absolute POSIX path on the remote host "
           "(or start with '~/')",
           {{"iso", spec.iso}});
    }

    maybe_remote_dir = true;
    (void)run_ssh_checked(
        ctx, "umask 022\nmkdir -p " + qemu::posix_shell_quote(remote_dir), 20000,
        "creating the remote VM directory");
    const std::string disk = remote_join(remote_dir, "disk.qcow2");
    (void)run_ssh_checked(
        ctx,
        qemu::posix_shell_quote(remote_image) + " create -f qcow2 " +
            qemu::posix_shell_quote(disk) + " " + std::to_string(spec.disk_gb) + "G",
        120000, "creating the remote qcow2 disk with qemu-img");

    const int vnc = net::pick_free_loopback_port(5900, 5999);
    int qmp = net::pick_free_loopback_port(45000, 45999);
    if (qmp == vnc) qmp = net::pick_free_loopback_port(46000, 46999);
    std::mt19937_64 rng((static_cast<std::uint64_t>(std::random_device{}()) << 32) ^
                        static_cast<std::uint64_t>(std::random_device{}()));
    const RemotePortChoice remote_ports = pick_remote_ports(rng);

    const std::string tunnel_log = path_to_utf8(dir / "tunnel.log");
    const std::string tunnel_error_log = path_to_utf8(dir / "tunnel.err.log");
    Json record = Json::object();
    record["ref"] = ref;
    record["name"] = spec.name;
    record["state"] = "off";
    record["pid"] = 0;
    record["tunnel_pid"] = 0;
    record["remote_pid"] = 0;
    record["remote"] = true;
    record["endpoint"] = text::trim(endpoint_text);
    record["remote_dir"] = remote_dir;
    record["remote_root"] = root;
    record["remote_home"] = home;
    record["remote_bin"] = configured_bin;
    record["remote_image"] = remote_image;
    record["remote_qemu"] = remote_qemu;
    record["disk_path"] = disk;
    record["disk_format"] = "qcow2";
    record["disk_interface"] = spec.extra.value("virtio", false) ? "virtio" : "ide";
    record["iso"] = iso;
    record["cpu"] = spec.cpu;
    record["mem_mb"] = spec.mem_mb;
    record["disk_gb"] = spec.disk_gb;
    record["net"] = spec.net;
    record["vnc_port"] = vnc;
    record["qmp_port"] = qmp;
    record["vnc_local_port"] = vnc;
    record["qmp_local_port"] = qmp;
    record["vnc_remote_port"] = remote_ports.vnc;
    record["qmp_remote_port"] = remote_ports.qmp;
    record["whpx"] = false;
    record["preset_id"] = "";
    record["log_path"] = tunnel_log;
    record["tunnel_log_path"] = tunnel_log;
    record["tunnel_error_log_path"] = tunnel_error_log;
    record["remote_log_path"] = remote_join(remote_dir, "qemu.log");
    record["created_at"] = text::now_iso8601();
    save_record(env, ref, record);
    return ref;
  } catch (...) {
    if (maybe_remote_dir && !remote_dir.empty()) {
      try {
        (void)run_ssh_script(
            ctx, "rm -rf " + qemu::posix_shell_quote(remote_dir), 20000);
      } catch (const std::exception&) {
      }
    }
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
    throw;
  }
}

std::string qmp_runtime_status(int port) {
  const Json response = Json::parse(qmp_execute(port, "query-status", 1));
  if (!response.contains("return") || !response["return"].is_object()) {
    fail(ErrorCode::BackendError, "QMP query-status returned no status object");
  }
  return response["return"].value("status", std::string());
}

void start_remote(const BackendEnv& env, const std::string& ref, Json record) {
  const RemoteContext ctx = remote_record_context(record);
  const std::uint32_t tunnel_pid = record.value("pid", 0u);
  const std::uint32_t old_remote_pid = record.value("remote_pid", 0u);
  bool tunnel_alive = tunnel_pid != 0 && process_alive(tunnel_pid);

  if (tunnel_alive && old_remote_pid > 1) {
    switch (remote_process_state(ctx, old_remote_pid)) {
      case RemoteProcessState::Alive:
        if (record.value("state", std::string()) == "paused") {
          fail(ErrorCode::Conflict, "The QEMU VM is paused; use resume instead",
               {{"ref", ref}});
        }
        record["state"] = "running";
        save_record(env, ref, record);
        return;
      case RemoteProcessState::Unknown:
        fail(ErrorCode::BackendError,
             "Cannot determine whether the previous remote QEMU process is still "
             "running; refusing to start a second instance",
             {{"ref", ref},
              {"remote_pid", old_remote_pid},
              {"endpoint", record.value("endpoint", std::string())}});
      case RemoteProcessState::Dead:
        terminate_process(tunnel_pid, 2000);
        tunnel_alive = false;
        break;
    }
  } else if (tunnel_alive) {
    // An SSH tunnel without a tracked remote process is stale.
    terminate_process(tunnel_pid, 2000);
    tunnel_alive = false;
  } else if (old_remote_pid > 1) {
    const RemoteProcessState state = remote_process_state(ctx, old_remote_pid);
    if (state == RemoteProcessState::Alive) {
      if (!remote_terminate(ctx, old_remote_pid, false, 1500)) {
        fail(ErrorCode::BackendError,
             "The previous remote QEMU process is still running and could not be stopped",
             {{"ref", ref}, {"remote_pid", old_remote_pid}});
      }
    } else if (state == RemoteProcessState::Unknown) {
      fail(ErrorCode::BackendError,
           "Cannot determine whether the previous remote QEMU process is still "
           "running; refusing to start a second instance",
           {{"ref", ref},
            {"remote_pid", old_remote_pid},
            {"endpoint", record.value("endpoint", std::string())}});
    }
  }
  (void)tunnel_alive;

  record["pid"] = 0;
  record["tunnel_pid"] = 0;
  record["remote_pid"] = 0;
  record["state"] = "off";
  save_record(env, ref, record);

  const std::string remote_dir = record.value("remote_dir", std::string());
  const std::string remote_qemu = record.value("remote_qemu", std::string());
  const std::string remote_log = remote_join(remote_dir, "qemu.log");
  const std::string disk = record.value("disk_path", std::string());
  if (!valid_remote_path(remote_dir) || remote_dir == "/" ||
      !valid_remote_path(remote_qemu) || !valid_remote_path(disk)) {
    fail(ErrorCode::BackendError,
         "The remote QEMU VM record does not contain safe remote paths",
         {{"ref", ref}});
  }
  const std::string iso = record.value("iso", std::string());
  if (!iso.empty() && !valid_remote_path(iso)) {
    fail(ErrorCode::BackendError,
         "The remote QEMU VM ISO is not an absolute path on the remote host",
         {{"ref", ref}, {"iso", iso}});
  }

  const auto dir = vm_dir(env, ref);
  const std::string tunnel_out = path_to_utf8(dir / "tunnel.log");
  const std::string tunnel_err = path_to_utf8(dir / "tunnel.err.log");
  std::mt19937_64 rng((static_cast<std::uint64_t>(std::random_device{}()) << 32) ^
                      static_cast<std::uint64_t>(std::random_device{}()));
  Error last_error(ErrorCode::BackendError,
                   "The remote QEMU process could not be started over SSH");

  for (int attempt = 0; attempt < 3; ++attempt) {
    const RemotePortChoice remote_ports = pick_remote_ports(rng);
    const int local_vnc = net::pick_free_loopback_port(5900, 5999);
    int local_qmp = net::pick_free_loopback_port(45000, 45999);
    if (local_qmp == local_vnc) {
      local_qmp = net::pick_free_loopback_port(46000, 46999);
    }

    qemu::LaunchSpec spec = launch_spec_from_record(record);
    spec.disk = disk;
    spec.whpx = false;
    spec.vnc_port = remote_ports.vnc;
    spec.qmp_port = remote_ports.qmp;
    const std::vector<std::string> qemu_args = qemu::build_arguments(spec);
    const std::string qemu_command =
        qemu::posix_shell_quote(remote_qemu) + " " +
        qemu::join_posix_arguments(qemu_args);
    std::string launch;
    launch += "cd " + qemu::posix_shell_quote(remote_dir) + " || exit 70\n";
    launch += "if [ ! -x " + qemu::posix_shell_quote(remote_qemu) +
              " ]; then printf '%s\\n' " +
              qemu::posix_shell_quote("Remote qemu-system-x86_64 is missing or not "
                                      "executable: " + remote_qemu) +
              " >&2; exit 127; fi\n";
    launch += "if [ ! -f " + qemu::posix_shell_quote(disk) +
              " ]; then printf '%s\\n' " +
              qemu::posix_shell_quote("Remote QEMU disk image is missing: " + disk) +
              " >&2; exit 66; fi\n";
    if (!iso.empty()) {
      launch += "if [ ! -f " + qemu::posix_shell_quote(iso) +
                " ]; then printf '%s\\n' " +
                qemu::posix_shell_quote("Remote ISO image is missing: " + iso) +
                " >&2; exit 66; fi\n";
    }
    launch += ": > qemu.log\n";
    launch +=
        "if command -v nohup >/dev/null 2>&1; then\n"
        "  nohup " +
        qemu_command +
        " >>qemu.log 2>&1 < /dev/null &\n"
        "else\n"
        "  " +
        qemu_command +
        " >>qemu.log 2>&1 < /dev/null &\n"
        "fi\n"
        "printf '%s\\n' \"$!\"\n";

    const ProcessResult launched = run_ssh_script(ctx, launch, 20000);
    if (!launched.launched || launched.timed_out || launched.exit_code != 0) {
      throw_ssh_failure(launched, "starting the remote QEMU process", launch);
    }
    const std::uint32_t remote_pid = parse_remote_pid(launched.stdout_text);
    if (remote_pid < 2) {
      fail(ErrorCode::BackendError,
           "Could not parse the remote QEMU process id from the SSH output",
           {{"ref", ref},
            {"stdout", ssh_output(launched)},
            {"stderr", ssh_error_output(launched)}});
    }

    std::uint32_t tunnel_pid_attempt = 0;
    try {
      const std::string tunnel_command = qemu::build_ssh_tunnel_command_line(
          ctx.ssh, ctx.endpoint.target, ctx.endpoint.port, local_vnc,
          remote_ports.vnc, local_qmp, remote_ports.qmp);
      const DetachedSpawn tunnel =
          spawn_detached(tunnel_command, path_to_utf8(dir), tunnel_out, tunnel_err);
      if (!tunnel.launched) {
        fail(ErrorCode::BackendError,
             "Could not start the local ssh.exe tunnel (Win32 error " +
                 std::to_string(tunnel.last_error) + ")",
             {{"ref", ref}, {"last_error", tunnel.last_error}});
      }
      tunnel_pid_attempt = tunnel.pid;
      bool ready = false;
      for (int poll = 0; poll < 50; ++poll) {
        if (!process_alive(tunnel_pid_attempt)) break;
        try {
          (void)qmp_execute(local_qmp, "query-status", 1);
          ready = true;
          break;
        } catch (const Error&) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
      }
      if (!ready) {
        fail(ErrorCode::BackendError,
             "The remote QEMU process did not become reachable through the SSH tunnel",
             {{"ref", ref},
              {"endpoint", record.value("endpoint", std::string())},
              {"remote_pid", remote_pid},
              {"tunnel_pid", tunnel_pid_attempt},
              {"local_vnc_port", local_vnc},
              {"local_qmp_port", local_qmp},
              {"remote_vnc_port", remote_ports.vnc},
              {"remote_qmp_port", remote_ports.qmp},
              {"tunnel_log", tunnel_out},
              {"tunnel_error_log", tunnel_err},
              {"tunnel_log_tail", read_tail(path_from_utf8(tunnel_out), 2000)},
              {"tunnel_error_tail", read_tail(path_from_utf8(tunnel_err), 2000)},
              {"remote_log_path", remote_log},
              {"remote_log_tail", remote_log_tail(ctx, remote_log, 3000)}});
      }

      record["pid"] = tunnel_pid_attempt;
      record["tunnel_pid"] = tunnel_pid_attempt;
      record["remote_pid"] = remote_pid;
      record["state"] = "running";
      record["vnc_port"] = local_vnc;
      record["qmp_port"] = local_qmp;
      record["vnc_local_port"] = local_vnc;
      record["qmp_local_port"] = local_qmp;
      record["vnc_remote_port"] = remote_ports.vnc;
      record["qmp_remote_port"] = remote_ports.qmp;
      record["log_path"] = tunnel_out;
      record["tunnel_log_path"] = tunnel_out;
      record["tunnel_error_log_path"] = tunnel_err;
      record["remote_log_path"] = remote_log;
      save_record(env, ref, record);
      return;
    } catch (const Error& error) {
      last_error = error;
      if (tunnel_pid_attempt != 0) terminate_process(tunnel_pid_attempt, 3000);
      (void)remote_terminate(ctx, remote_pid, false, 1200);
      if (attempt + 1 < 3) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
      }
    }
  }
  throw last_error;
}

void stop_remote(const BackendEnv& env, const std::string& ref, Json record,
                 bool force) {
  const RemoteContext ctx = remote_record_context(record);
  const std::uint32_t tunnel_pid = record.value("pid", 0u);
  const std::uint32_t remote_pid = record.value("remote_pid", 0u);
  const bool tunnel_alive = tunnel_pid != 0 && process_alive(tunnel_pid);

  if (tunnel_alive && record.value("qmp_port", 0) > 0) {
    try {
      (void)qmp_execute(record.value("qmp_port", 0), "quit", 1);
    } catch (const Error&) {
      // QEMU may close QMP before the reply arrives; the liveness checks below
      // are authoritative.
    }
  }

  bool confirmed = true;
  if (remote_pid > 1) {
    confirmed = remote_terminate(ctx, remote_pid, force, force ? 300 : 1500);
  }
  bool tunnel_stopped = true;
  if (tunnel_alive) {
    tunnel_stopped = terminate_process(tunnel_pid, 4000) || !process_alive(tunnel_pid);
  }

  if (!confirmed || !tunnel_stopped) {
    record["state"] = "unknown";
    if (tunnel_stopped) {
      record["pid"] = 0;
      record["tunnel_pid"] = 0;
    } else {
      record["pid"] = tunnel_pid;
      record["tunnel_pid"] = tunnel_pid;
    }
    save_record(env, ref, record);
    fail(ErrorCode::BackendError,
         "The remote QEMU VM could not be confirmed stopped; it may still be running",
         {{"ref", ref},
          {"remote_pid", remote_pid},
          {"remote_stopped", confirmed},
          {"tunnel_stopped", tunnel_stopped},
          {"endpoint", record.value("endpoint", std::string())}});
  }

  record["state"] = "off";
  record["pid"] = 0;
  record["tunnel_pid"] = 0;
  record["remote_pid"] = 0;
  save_record(env, ref, record);
}

VmRuntimeState state_remote(const BackendEnv& env, const std::string& ref,
                            Json record) {
  const RemoteContext ctx = remote_record_context(record);
  const std::uint32_t tunnel_pid = record.value("pid", 0u);
  const std::uint32_t remote_pid = record.value("remote_pid", 0u);
  const bool tunnel_alive = tunnel_pid != 0 && process_alive(tunnel_pid);
  bool changed = false;
  const auto set_uint = [&](const char* key, std::uint32_t value) {
    if (record.value(key, 0u) != value) {
      record[key] = value;
      changed = true;
    }
  };
  const auto set_string = [&](const char* key, const std::string& value) {
    if (record.value(key, std::string()) != value) {
      record[key] = value;
      changed = true;
    }
  };

  std::string next = "off";
  std::string qmp_status;
  if (tunnel_alive) {
    try {
      qmp_status = qmp_runtime_status(record.value("qmp_port", 0));
      if (qmp_status == "paused") {
        next = "paused";
      } else if (qmp_status == "running") {
        next = "running";
      } else {
        next = "unknown";
      }
    } catch (const Error&) {
      const RemoteProcessState remote_state =
          remote_process_state(ctx, remote_pid);
      if (remote_state == RemoteProcessState::Dead) {
        terminate_process(tunnel_pid, 3000);
        next = "off";
      } else {
        // Either the remote process is still alive but QMP is not answering,
        // or SSH itself cannot tell us. Never guess "off" in that case.
        next = "unknown";
      }
    }
  } else {
    const RemoteProcessState remote_state =
        remote_process_state(ctx, remote_pid);
    if (remote_state == RemoteProcessState::Alive) {
      if (remote_terminate(ctx, remote_pid, false, 1200)) {
        next = "off";
      } else {
        next = "unknown";
      }
    } else if (remote_state == RemoteProcessState::Dead) {
      next = "off";
    } else {
      next = "unknown";
    }
  }

  if (next == "off") {
    set_uint("pid", 0);
    set_uint("tunnel_pid", 0);
    set_uint("remote_pid", 0);
  } else if (next == "unknown" && !tunnel_alive) {
    set_uint("pid", 0);
    set_uint("tunnel_pid", 0);
    // Keep remote_pid: a live or unreachable remote process may still exist.
  }
  set_string("state", next);
  if (changed) save_record(env, ref, record);

  VmRuntimeState runtime;
  runtime.state = next;
  const std::uint32_t final_pid = record.value("pid", 0u);
  const bool final_tunnel_alive = final_pid != 0 && process_alive(final_pid);
  runtime.detail = Json{{"ref", ref},
                        {"remote", true},
                        {"pid", final_tunnel_alive ? Json(final_pid) : Json(0)},
                        {"tunnel_pid", final_tunnel_alive ? Json(final_pid) : Json(0)},
                        {"remote_pid", record.value("remote_pid", 0u)},
                        {"endpoint", record.value("endpoint", std::string())},
                        {"remote_dir", record.value("remote_dir", std::string())},
                        {"vnc_port", record.value("vnc_port", 0)},
                        {"qmp_port", record.value("qmp_port", 0)},
                        {"vnc_remote_port", record.value("vnc_remote_port", 0)},
                        {"qmp_remote_port", record.value("qmp_remote_port", 0)},
                        {"log_path", record.value("log_path", std::string())},
                        {"remote_log_path",
                         record.value("remote_log_path", std::string())},
                        {"qmp_status", qmp_status.empty() ? Json(nullptr)
                                                          : Json(qmp_status)}};
  return runtime;
}

void power_remote(const BackendEnv& env, const std::string& ref, Json record,
                  const std::string& action) {
  if (action == "start") {
    start_remote(env, ref, std::move(record));
    return;
  }
  if (action == "stop" || action == "force-stop") {
    stop_remote(env, ref, record, action == "force-stop");
    return;
  }

  const std::uint32_t tunnel_pid = record.value("pid", 0u);
  const bool alive = tunnel_pid != 0 && process_alive(tunnel_pid);
  if (action == "pause" || action == "resume" || action == "shutdown") {
    if (!alive) {
      if (action == "shutdown") {
        const VmRuntimeState runtime = state_remote(env, ref, record);
        if (runtime.state == "unknown") {
          fail(ErrorCode::BackendError,
               "The remote QEMU VM is not reachable and its state is unknown",
               {{"ref", ref}});
        }
        return;
      }
      fail(ErrorCode::Conflict, "The QEMU VM is not running", {{"ref", ref}});
    }
    const int qmp_port = record.value("qmp_port", 0);
    if (qmp_port <= 0) {
      fail(ErrorCode::BackendError, "QEMU VM record has no QMP port", {{"ref", ref}});
    }
    if (action == "pause") {
      (void)qmp_execute(qmp_port, "stop", 20);
      record["state"] = "paused";
      save_record(env, ref, record);
      return;
    }
    if (action == "resume") {
      (void)qmp_execute(qmp_port, "cont", 20);
      record["state"] = "running";
      save_record(env, ref, record);
      return;
    }
    (void)qmp_execute(qmp_port, "system_powerdown", 20);
    return;
  }
  fail(ErrorCode::InvalidArgument, "Unsupported QEMU power action: " + action,
       {{"action", action}});
}

void configure_remote(const BackendEnv& env, const std::string& ref, Json record,
                      const Json& changes) {
  const VmRuntimeState runtime = state_remote(env, ref, record);
  if (runtime.state != "off") {
    fail(ErrorCode::Conflict, "Stop the QEMU VM before configuring it",
         {{"ref", ref},
          {"state", runtime.state},
          {"hint", "vmbridge vm stop " + ref}});
  }
  record = load_record(env, ref);
  for (const auto& [key, value] : changes.items()) {
    if (key == "name" && value.is_string()) {
      record["name"] = value;
    } else if (key == "cpu" && value.is_number_integer()) {
      if (value.get<int>() <= 0) {
        fail(ErrorCode::InvalidArgument, "cpu must be positive",
             {{"cpu", value.get<int>()}});
      }
      record["cpu"] = value;
    } else if (key == "mem_mb" && value.is_number_integer()) {
      if (value.get<int>() < 128) {
        fail(ErrorCode::InvalidArgument, "mem_mb must be at least 128",
             {{"mem_mb", value.get<int>()}});
      }
      record["mem_mb"] = value;
    } else if (key == "disk_gb" && value.is_number_integer()) {
      const int requested = value.get<int>();
      const int current = record.value("disk_gb", 0);
      if (requested <= 0) {
        fail(ErrorCode::InvalidArgument, "disk_gb must be positive",
             {{"disk_gb", requested}});
      }
      if (requested < current) {
        fail(ErrorCode::BackendUnsupported, "QEMU disks can grow but not shrink",
             {{"current_gb", current}, {"requested_gb", requested}});
      }
      if (requested > current) {
        const RemoteContext ctx = remote_record_context(record);
        const std::string image = record.value("remote_image", std::string());
        const std::string disk = record.value("disk_path", std::string());
        if (!valid_remote_path(image) || !valid_remote_path(disk)) {
          fail(ErrorCode::BackendError,
               "The remote QEMU VM record is missing safe qemu-img/disk paths",
               {{"ref", ref}});
        }
        (void)run_ssh_checked(
            ctx,
            qemu::posix_shell_quote(image) + " resize " +
                qemu::posix_shell_quote(disk) + " " + std::to_string(requested) + "G",
            600000, "resizing the remote qcow2 disk with qemu-img");
      }
      record["disk_gb"] = requested;
    } else if (key == "net" && value.is_string()) {
      record["net"] = value;
    } else {
      fail(ErrorCode::BackendUnsupported,
           "QEMU backend cannot change '" + key + "'",
           {{"backend", "qemu"}, {"option", key}});
    }
  }
  save_record(env, ref, record);
}

void destroy_remote(const BackendEnv& env, const std::string& ref, Json record) {
  stop_remote(env, ref, record, false);
  record = load_record(env, ref);
  const std::string remote_dir = record.value("remote_dir", std::string());
  if (!valid_remote_vm_dir(remote_dir, ref)) {
    fail(ErrorCode::BackendError,
         "Refusing to remove an unrecognized remote QEMU VM directory",
         {{"ref", ref}, {"remote_dir", remote_dir}});
  }
  const RemoteContext ctx = remote_record_context(record);
  (void)run_ssh_checked(
      ctx, "rm -rf " + qemu::posix_shell_quote(remote_dir), 30000,
      "removing the remote QEMU VM directory");
  std::error_code ec;
  const auto dir = vm_dir(env, ref);
  std::filesystem::remove_all(dir, ec);
  if (ec && std::filesystem::exists(dir)) {
    fail(ErrorCode::BackendError, "Cannot remove the QEMU VM directory",
         {{"ref", ref}, {"path", path_to_utf8(dir)}, {"reason", ec.message()}});
  }
}

class QemuBackend final : public Backend {
 public:
  std::string id() const override { return "qemu"; }
  std::string display_key() const override { return "backend.qemu"; }
  std::vector<std::string> modes() const override { return {"local", "remote"}; }
  bool implemented() const override { return true; }

  bool available(std::string* reason) const override {
    const std::string endpoint = configured_endpoint(env_);
    if (!endpoint.empty()) {
      const qemu::RemoteEndpoint parsed = qemu::parse_remote_endpoint(endpoint);
      if (!parsed.valid) {
        if (reason != nullptr) {
          *reason = "qemu.endpoint is not a valid SSH endpoint: " + parsed.error;
        }
        return false;
      }
      std::string ssh;
      std::string ssh_reason;
      if (!find_ssh_executable(&ssh, &ssh_reason)) {
        if (reason != nullptr) *reason = ssh_reason;
        return false;
      }
      if (reason != nullptr) reason->clear();
      return true;
    }
    Tools tools;
    return find_tools(&tools, reason);
  }

  std::string version() const override {
    const std::string endpoint = configured_endpoint(env_);
    if (!endpoint.empty()) return remote_version(env_, endpoint);
    Tools tools;
    if (!find_tools(&tools, nullptr)) return {};
    try {
      const ProcessResult result = run_process(
          quote_argument(text::to_utf8(tools.system)) + " --version", {}, {}, 10000);
      if (!result.launched || result.exit_code != 0) return {};
      const std::string output = text::from_ansi(result.stdout_text);
      const auto newline = output.find('\n');
      return text::trim(newline == std::string::npos ? output : output.substr(0, newline));
    } catch (const std::exception&) {
      return {};
    }
  }

  Capabilities capabilities() const override {
    const bool remote = !configured_endpoint(env_).empty();
    Capabilities caps;
    caps.create = true;
    caps.configure = true;
    caps.snapshot = true;
    caps.remote_connect = true;
    caps.sandbox_disks = !remote;
    caps.screenshot = ScreenshotLevel::Full;
    caps.input = InputLevel::Full;
    caps.preset_style = remote ? "none" : "qcow2-backing";
    if (remote) {
      caps.extra = Json{
          {"note",
           "remote mode uses the local Windows ssh.exe to run qemu-system-x86_64 "
           "and qemu-img on a POSIX host; VNC and QMP are forwarded to 127.0.0.1 "
           "through an SSH tunnel; ISO paths and disks live on the remote host; "
           "presets, backing-file clones and disk export are not available "
           "remotely; --extra virtio selects a virtio disk; snapshots are qcow2 "
           "internal snapshots managed over QMP through the tunnel"}};
    } else {
      caps.extra = Json{
          {"note",
           "one local qemu-system-x86_64 process per VM; VNC is bound to "
           "127.0.0.1 with no password; --extra whpx requests WHPX, --extra "
           "virtio uses a virtio disk instead of IDE; snapshots are qcow2 "
           "internal snapshots managed over QMP while the VM is running or paused"}};
    }
    return caps;
  }

  PrivilegeLevel required_privilege(const std::string& op) const override {
    (void)op;
    return PrivilegeLevel::None;
  }

  std::string export_format() const override { return "qcow2"; }
  bool supports_preset_export() const override {
    return configured_endpoint(env_).empty();
  }

  std::string create(const BackendEnv& env, const VmSpec& spec) override {
    const std::string endpoint = configured_endpoint(env);
    if (!endpoint.empty()) return create_remote(env, spec, endpoint);
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "QEMU is not available on this host: " + reason,
           {{"backend", id()}, {"reason", reason}, {"available", false}});
    }
    if (!spec.iso.empty() &&
        !std::filesystem::is_regular_file(path_from_utf8(spec.iso))) {
      fail(ErrorCode::NotFound, "ISO image not found: " + spec.iso, {{"iso", spec.iso}});
    }
    if (spec.net != "nat" && spec.net != "none") {
      fail(ErrorCode::InvalidArgument, "--net must be nat or none", {{"net", spec.net}});
    }

    const std::string ref = text::new_id(12);
    const auto dir = vm_dir(env, ref);
    try {
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);
      if (ec) {
        fail(ErrorCode::BackendError, "Cannot create the QEMU VM directory",
             {{"path", path_to_utf8(dir)}, {"reason", ec.message()}});
      }

      std::string disk_path;
      if (spec.extra.contains("disk_path") && spec.extra["disk_path"].is_string()) {
        disk_path = spec.extra["disk_path"].get<std::string>();
        if (!std::filesystem::is_regular_file(path_from_utf8(disk_path))) {
          fail(ErrorCode::BackendError, "Preset child disk is missing: " + disk_path,
               {{"ref", ref}, {"disk_path", disk_path}});
        }
      } else {
        const auto disk = dir / "disk.qcow2";
        disk_path = absolute_utf8(disk);
        run_tool(tools.image,
                 {"create", "-f", "qcow2", disk_path, std::to_string(spec.disk_gb) + "G"});
      }

      const int vnc = net::pick_free_loopback_port(5900, 5999);
      int qmp = net::pick_free_loopback_port(45000, 45999);
      if (qmp == vnc) qmp = net::pick_free_loopback_port(46000, 46999);

      Json record = Json::object();
      record["ref"] = ref;
      record["name"] = spec.name;
      record["state"] = "off";
      record["pid"] = 0;
      record["disk_path"] = disk_path;
      record["disk_format"] = "qcow2";
      record["disk_interface"] = spec.extra.value("virtio", false) ? "virtio" : "ide";
      record["iso"] = spec.iso;
      record["cpu"] = spec.cpu;
      record["mem_mb"] = spec.mem_mb;
      record["disk_gb"] = spec.disk_gb;
      record["net"] = spec.net;
      record["vnc_port"] = vnc;
      record["qmp_port"] = qmp;
      record["whpx"] = spec.extra.value("whpx", false);
      record["preset_id"] = spec.preset_id;
      record["log_path"] = path_to_utf8(dir / "qemu.log");
      record["created_at"] = text::now_iso8601();
      save_record(env, ref, record);
      return ref;
    } catch (...) {
      std::error_code ignored;
      std::filesystem::remove_all(dir, ignored);
      throw;
    }
  }

  void destroy(const BackendEnv& env, const std::string& ref) override {
    Json record;
    bool has_record = false;
    if (std::filesystem::exists(record_path(env, ref))) {
      record = load_record(env, ref);
      has_record = true;
    }
    if (has_record && record.value("remote", false)) {
      destroy_remote(env, ref, record);
      return;
    }
    if (has_record) {
      const auto pid = record.value("pid", 0u);
      if (pid != 0 && process_alive(pid)) terminate_process(pid, 4000);
    }
    std::error_code ec;
    const auto dir = vm_dir(env, ref);
    std::filesystem::remove_all(dir, ec);
    if (ec && std::filesystem::exists(dir)) {
      fail(ErrorCode::BackendError, "Cannot remove the QEMU VM directory",
           {{"ref", ref}, {"path", path_to_utf8(dir)}, {"reason", ec.message()}});
    }
  }

  void power(const BackendEnv& env, const std::string& ref,
             const std::string& action) override {
    Json record = load_record(env, ref);
    if (record.value("remote", false)) {
      power_remote(env, ref, std::move(record), action);
      return;
    }
    const auto pid = record.value("pid", 0u);
    const bool alive = pid != 0 && process_alive(pid);

    if (action == "start") {
      if (alive) {
        if (record.value("state", std::string()) == "paused") {
          fail(ErrorCode::Conflict, "The QEMU VM is paused; use resume instead",
               {{"ref", ref}});
        }
        record["state"] = "running";
        save_record(env, ref, record);
        return;
      }
      Tools tools;
      std::string reason;
      if (!find_tools(&tools, &reason)) {
        fail(ErrorCode::BackendUnavailable, "QEMU is not available on this host: " + reason,
             {{"backend", id()}, {"reason", reason}, {"available", false}});
      }
      const auto disk = path_from_utf8(record.value("disk_path", std::string()));
      if (!std::filesystem::is_regular_file(disk)) {
        fail(ErrorCode::BackendError, "QEMU disk image is missing",
             {{"ref", ref}, {"disk_path", path_to_utf8(disk)}});
      }
      const std::string log_path = path_to_utf8(vm_dir(env, ref) / "qemu.log");
      const qemu::LaunchSpec spec = launch_spec_from_record(record);
      const std::string command_line =
          qemu::build_command_line(text::to_utf8(tools.system), spec);
      const DetachedSpawn spawned = spawn_detached(
          command_line, path_to_utf8(vm_dir(env, ref)), log_path, log_path);
      if (!spawned.launched) {
        fail(ErrorCode::BackendError,
             "Could not start qemu-system-x86_64 (Win32 error " +
                 std::to_string(spawned.last_error) + ")",
             {{"ref", ref}, {"last_error", spawned.last_error}});
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(800));
      if (!process_alive(spawned.pid)) {
        const std::string log_text =
            read_tail(path_from_utf8(log_path), 3000);
        fail(ErrorCode::BackendError,
             "qemu-system-x86_64 exited immediately; see the log for details",
             {{"ref", ref},
              {"log", log_path},
              {"log_tail", log_text},
              {"command", command_line}});
      }
      record["pid"] = spawned.pid;
      record["state"] = "running";
      record["log_path"] = log_path;
      save_record(env, ref, record);
      return;
    }

    if (action == "pause") {
      if (!alive) {
        fail(ErrorCode::Conflict, "The QEMU VM is not running", {{"ref", ref}});
      }
      (void)qmp_execute(record.value("qmp_port", 0), "stop", 20);
      record["state"] = "paused";
      save_record(env, ref, record);
      return;
    }

    if (action == "resume") {
      if (!alive) {
        fail(ErrorCode::Conflict, "The QEMU VM is not running", {{"ref", ref}});
      }
      (void)qmp_execute(record.value("qmp_port", 0), "cont", 20);
      record["state"] = "running";
      save_record(env, ref, record);
      return;
    }

    if (action == "shutdown") {
      if (!alive) {
        record["state"] = "off";
        record["pid"] = 0;
        save_record(env, ref, record);
        return;
      }
      (void)qmp_execute(record.value("qmp_port", 0), "system_powerdown", 20);
      return;
    }

    if (action == "stop" || action == "force-stop") {
      if (alive) terminate_process(pid, 4000);
      record["state"] = "off";
      record["pid"] = 0;
      save_record(env, ref, record);
      return;
    }

    fail(ErrorCode::InvalidArgument, "Unsupported QEMU power action: " + action,
         {{"action", action}});
  }

  VmRuntimeState state(const BackendEnv& env, const std::string& ref) override {
    Json record = load_record(env, ref);
    if (record.value("remote", false)) return state_remote(env, ref, std::move(record));
    const auto pid = record.value("pid", 0u);
    const bool alive = pid != 0 && process_alive(pid);
    std::string next = "off";
    if (alive) {
      next = record.value("state", std::string()) == "paused" ? "paused" : "running";
    }
    if (record.value("state", std::string()) != next) {
      record["state"] = next;
      if (!alive) record["pid"] = 0;
      save_record(env, ref, record);
    }
    VmRuntimeState runtime;
    runtime.state = next;
    runtime.detail = Json{{"ref", ref},
                          {"pid", alive ? Json(pid) : Json(0)},
                          {"vnc_port", record.value("vnc_port", 0)},
                          {"qmp_port", record.value("qmp_port", 0)},
                          {"log_path", record.value("log_path", std::string())}};
    return runtime;
  }

  void configure(const BackendEnv& env, const std::string& ref,
                 const Json& changes) override {
    Json record = load_record(env, ref);
    if (record.value("remote", false)) {
      configure_remote(env, ref, std::move(record), changes);
      return;
    }
    const auto pid = record.value("pid", 0u);
    if (pid != 0 && process_alive(pid)) {
      fail(ErrorCode::Conflict, "Stop the QEMU VM before configuring it",
           {{"ref", ref}, {"hint", "vmbridge vm stop " + ref}});
    }
    for (const auto& [key, value] : changes.items()) {
      if (key == "name" && value.is_string()) {
        record["name"] = value;
      } else if (key == "cpu" && value.is_number_integer()) {
        if (value.get<int>() <= 0) {
          fail(ErrorCode::InvalidArgument, "cpu must be positive",
               {{"cpu", value.get<int>()}});
        }
        record["cpu"] = value;
      } else if (key == "mem_mb" && value.is_number_integer()) {
        if (value.get<int>() < 128) {
          fail(ErrorCode::InvalidArgument, "mem_mb must be at least 128",
               {{"mem_mb", value.get<int>()}});
        }
        record["mem_mb"] = value;
      } else if (key == "disk_gb" && value.is_number_integer()) {
        const int requested = value.get<int>();
        const int current = record.value("disk_gb", 0);
        if (requested <= 0) {
          fail(ErrorCode::InvalidArgument, "disk_gb must be positive",
               {{"disk_gb", requested}});
        }
        if (requested < current) {
          fail(ErrorCode::BackendUnsupported,
               "QEMU disks can grow but not shrink",
               {{"current_gb", current}, {"requested_gb", requested}});
        }
        if (requested > current) {
          Tools tools;
          std::string reason;
          if (!find_tools(&tools, &reason)) {
            fail(ErrorCode::BackendUnavailable, "QEMU is not available on this host: " + reason,
                 {{"backend", id()}, {"reason", reason}});
          }
          run_tool(tools.image, {"resize", record.value("disk_path", std::string()),
                                 std::to_string(requested) + "G"});
        }
        record["disk_gb"] = requested;
      } else if (key == "net" && value.is_string()) {
        record["net"] = value;
      } else {
        fail(ErrorCode::BackendUnsupported,
             "QEMU backend cannot change '" + key + "'",
             {{"backend", id()}, {"option", key}});
      }
    }
    save_record(env, ref, record);
  }

  // -- snapshots ----------------------------------------------------------
  // qcow2 internal snapshots (savevm/loadvm/delvm/info snapshots) are issued
  // through QMP's human-monitor-command. The VM must be alive (running or
  // paused) because the monitor is the only path to QEMU's snapshot state.
  SnapshotInfo snapshot_create(const BackendEnv& env, const std::string& ref,
                               const std::string& name,
                               const std::string& description) override {
    require_valid_snapshot_name(name);
    std::string live_state;
    Json record = load_live_snapshot_record(env, ref, &live_state);
    const int port = record.value("qmp_port", 0);
    const std::vector<SnapshotInfo> existing = qemu_list_snapshots(record, port);
    for (const auto& snapshot : existing) {
      if (snapshot.name == name) {
        fail(ErrorCode::AlreadyExists, "Snapshot already exists: " + name,
             {{"name", name}, {"ref", ref}});
      }
    }
    (void)qmp_human(port, "savevm " + name, 4);

    Json metadata =
        record.contains("snapshots") && record["snapshots"].is_object()
            ? record["snapshots"]
            : Json::object();
    metadata[name] = Json{{"description", description},
                          {"created_at", text::now_iso8601()},
                          {"state", live_state}};
    record["snapshots"] = metadata;
    save_record(env, ref, record);

    const std::vector<SnapshotInfo> updated = qemu_list_snapshots(load_record(env, ref), port);
    for (const auto& snapshot : updated) {
      if (snapshot.name == name) return snapshot;
    }
    SnapshotInfo info;
    info.name = name;
    info.description = description;
    info.created_at = text::now_iso8601();
    info.state = live_state;
    return info;
  }

  std::vector<SnapshotInfo> snapshot_list(const BackendEnv& env,
                                          const std::string& ref) override {
    const Json record = load_live_snapshot_record(env, ref);
    return qemu_list_snapshots(record, record.value("qmp_port", 0));
  }

  SnapshotInfo snapshot_restore(const BackendEnv& env, const std::string& ref,
                                const std::string& name) override {
    require_valid_snapshot_name(name);
    Json record = load_live_snapshot_record(env, ref);
    const int port = record.value("qmp_port", 0);
    const std::vector<SnapshotInfo> snapshots = qemu_list_snapshots(record, port);
    for (const auto& snapshot : snapshots) {
      if (snapshot.name != name) continue;
      (void)qmp_human(port, "loadvm " + name, 4);
      (void)state(env, ref);
      return snapshot;
    }
    fail(ErrorCode::NotFound, "Snapshot not found: " + name,
         {{"name", name}, {"ref", ref}});
  }

  void snapshot_delete(const BackendEnv& env, const std::string& ref,
                       const std::string& name) override {
    require_valid_snapshot_name(name);
    Json record = load_live_snapshot_record(env, ref);
    const int port = record.value("qmp_port", 0);
    const std::vector<SnapshotInfo> snapshots = qemu_list_snapshots(record, port);
    bool exists = false;
    for (const auto& snapshot : snapshots) {
      if (snapshot.name == name) {
        exists = true;
        break;
      }
    }
    if (!exists) {
      fail(ErrorCode::NotFound, "Snapshot not found: " + name,
           {{"name", name}, {"ref", ref}});
    }
    (void)qmp_human(port, "delvm " + name, 4);
    if (record.contains("snapshots") && record["snapshots"].is_object() &&
        record["snapshots"].contains(name)) {
      record["snapshots"].erase(name);
      save_record(env, ref, record);
    }
  }

  std::string create_child_disk(const BackendEnv& env,
                                const std::string& parent_path_utf8,
                                const std::string& child_path_utf8) override {
    if (!configured_endpoint(env).empty()) {
      fail(ErrorCode::BackendUnsupported,
           "QEMU remote mode cannot create backing-file child disks from local presets",
           {{"backend", id()},
            {"endpoint", configured_endpoint(env)},
            {"code", "BACKEND_UNSUPPORTED"}});
    }
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "QEMU is not available on this host: " + reason,
           {{"backend", id()}, {"reason", reason}, {"available", false}});
    }
    if (!std::filesystem::is_regular_file(path_from_utf8(parent_path_utf8))) {
      fail(ErrorCode::PresetIntegrityFailed,
           "Parent disk for the qcow2 backing file is missing",
           {{"parent", parent_path_utf8}});
    }
    const std::string parent_format = detect_disk_format(tools.image, parent_path_utf8);
    std::error_code ec;
    std::filesystem::create_directories(path_from_utf8(child_path_utf8).parent_path(), ec);
    run_tool(tools.image, {"create", "-f", "qcow2", "-F", parent_format, "-b",
                           absolute_utf8(path_from_utf8(parent_path_utf8)),
                           absolute_utf8(path_from_utf8(child_path_utf8))});
    return absolute_utf8(path_from_utf8(child_path_utf8));
  }

  void export_disk(const BackendEnv& env, const std::string& ref,
                   const std::string& target_path_utf8) override {
    const Json record = load_record(env, ref);
    if (record.value("remote", false) || !configured_endpoint(env).empty()) {
      fail(ErrorCode::BackendUnsupported,
           "QEMU remote mode cannot export a remote disk into a local preset",
           {{"backend", id()}, {"ref", ref}, {"code", "BACKEND_UNSUPPORTED"}});
    }
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "QEMU is not available on this host: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    const std::string disk = record.value("disk_path", std::string());
    if (!std::filesystem::is_regular_file(path_from_utf8(disk))) {
      fail(ErrorCode::BackendError, "QEMU disk image is missing",
           {{"ref", ref}, {"disk_path", disk}});
    }
    run_tool(tools.image, {"convert", "-O", "qcow2", disk,
                           absolute_utf8(path_from_utf8(target_path_utf8))}, 600000);
  }

  bool supports_screen() const override { return true; }

  rfb::ScreenFrame screenshot(const BackendEnv& env, const std::string& ref) override {
    const Json record = load_record(env, ref);
    const auto pid = record.value("pid", 0u);
    if (pid == 0 || !process_alive(pid)) {
      fail(ErrorCode::Conflict, "The QEMU VM is not running", {{"ref", ref}});
    }
    return vnc::capture(vnc_port(record), 8, 5000);
  }

  void send_input(const BackendEnv& env, const std::string& ref,
                  const InputEvent& event) override {
    const Json record = load_record(env, ref);
    const auto pid = record.value("pid", 0u);
    if (pid == 0 || !process_alive(pid)) {
      fail(ErrorCode::Conflict, "The QEMU VM is not running", {{"ref", ref}});
    }
    vnc::send_input(vnc_port(record), event, 4, 5000);
  }

  Json connect_info(const BackendEnv& env, const std::string& ref) override {
    const Json record = load_record(env, ref);
    const int port = vnc_port(record);
    const auto pid = record.value("pid", 0u);
    const bool remote = record.value("remote", false);
    return vnc::connect_info(
        port, pid != 0 && process_alive(pid),
        remote ? "VNC is bound to remote loopback with no password and forwarded "
                 "to this local loopback port through the SSH tunnel; use a local "
                 "VNC viewer."
               : "VNC is bound to loopback with no password; use a local VNC viewer.");
  }
};

}  // namespace

std::unique_ptr<Backend> make_qemu_backend() {
  return std::make_unique<QemuBackend>();
}

}  // namespace vmb
