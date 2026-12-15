// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// QEMU backend: qcow2 disks and backing-file clones via qemu-img, one detached
// qemu-system-x86_64 process per VM, RFB for screen capture/input and QMP for
// pause/resume/powerdown. Screen and input reuse the kernel's own RFB client.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#include "backends/common.hpp"
#include "backends/qemu.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "rfb/client.hpp"
#include "rfb/keysym.hpp"
#include "rfb/socket.hpp"
#include "util/error.hpp"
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
  // -vnc is the display backend; none keeps a desktop window from opening.
  args.push_back("-display");
  args.push_back("none");
  args.push_back("-monitor");
  args.push_back("none");
  args.push_back("-serial");
  args.push_back("none");
  return args;
}

std::string build_command_line(const std::string& executable, const LaunchSpec& spec) {
  return quote_argument(executable) + " " + join_arguments(build_arguments(spec));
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
        "in Program Files\\qemu, or in VMBRIDGE_QEMU_DIR";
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

int pick_free_port(int first, int last) {
  rfb::ensure_winsock();
  for (int port = first; port <= last; ++port) {
    const SOCKET socket_handle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_handle == INVALID_SOCKET) continue;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<u_short>(port));
    const int bound = ::bind(socket_handle, reinterpret_cast<sockaddr*>(&address),
                             sizeof(address));
    ::closesocket(socket_handle);
    if (bound == 0) return port;
  }
  fail(ErrorCode::BackendError,
       "No free local TCP port in " + std::to_string(first) + ".." + std::to_string(last),
       {{"range", std::to_string(first) + "-" + std::to_string(last)}});
}

int vnc_port(const Json& record) { return record.value("vnc_port", 5900); }

std::string qmp_execute(int port, const std::string& command, int attempts = 1) {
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

      send(Json{{"execute", command}});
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

class QemuBackend final : public Backend {
 public:
  std::string id() const override { return "qemu"; }
  std::string display_key() const override { return "backend.qemu"; }
  std::vector<std::string> modes() const override { return {"local"}; }
  bool implemented() const override { return true; }

  bool available(std::string* reason) const override {
    Tools tools;
    return find_tools(&tools, reason);
  }

  std::string version() const override {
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
    Capabilities caps;
    caps.create = true;
    caps.configure = true;
    caps.snapshot = false;
    caps.remote_connect = true;
    caps.sandbox_disks = true;
    caps.screenshot = ScreenshotLevel::Full;
    caps.input = InputLevel::Full;
    caps.preset_style = "qcow2-backing";
    caps.extra = Json{{"note", "one local qemu-system-x86_64 process per VM; VNC is bound "
                               "to 127.0.0.1 with no password; --extra whpx requests WHPX, "
                               "--extra virtio uses a virtio disk instead of IDE"}};
    return caps;
  }

  PrivilegeLevel required_privilege(const std::string& op) const override {
    (void)op;
    return PrivilegeLevel::None;
  }

  std::string export_format() const override { return "qcow2"; }
  bool supports_preset_export() const override { return true; }

  std::string create(const BackendEnv& env, const VmSpec& spec) override {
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

      const int vnc = pick_free_port(5900, 5999);
      int qmp = pick_free_port(45000, 45999);
      if (qmp == vnc) qmp = pick_free_port(46000, 46999);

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

  std::string create_child_disk(const BackendEnv& env,
                                const std::string& parent_path_utf8,
                                const std::string& child_path_utf8) override {
    (void)env;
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
    (void)env;
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "QEMU is not available on this host: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    const Json record = load_record(env, ref);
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
    rfb::Client client;
    try {
      client.connect("127.0.0.1", vnc_port(record), 5000);
      client.handshake();
      rfb::ScreenFrame frame = client.capture();
      client.close();
      return frame;
    } catch (...) {
      client.close();
      throw;
    }
  }

  void send_input(const BackendEnv& env, const std::string& ref,
                  const InputEvent& event) override {
    const Json record = load_record(env, ref);
    const auto pid = record.value("pid", 0u);
    if (pid == 0 || !process_alive(pid)) {
      fail(ErrorCode::Conflict, "The QEMU VM is not running", {{"ref", ref}});
    }
    rfb::Client client;
    try {
      client.connect("127.0.0.1", vnc_port(record), 5000);
      client.handshake();
      switch (event.kind) {
        case InputEvent::Kind::Move:
          client.pointer(event.x, event.y, 0);
          break;
        case InputEvent::Kind::Click:
          client.click(event.x, event.y, event.button, event.double_click);
          break;
        case InputEvent::Kind::Wheel:
          client.wheel(event.x, event.y, event.dy != 0 ? event.dy : event.dx);
          break;
        case InputEvent::Kind::Text:
          client.type_text(event.text);
          break;
        case InputEvent::Kind::Key: {
          const auto keysym = rfb::keysym_for_name(event.key);
          if (!keysym.has_value()) {
            fail(ErrorCode::InvalidArgument, "Unknown key name: " + event.key,
                 {{"key", event.key}});
          }
          client.key(*keysym, true);
          client.key(*keysym, false);
          break;
        }
        case InputEvent::Kind::Combo:
          client.send_combo(event.combo);
          break;
      }
      client.close();
    } catch (...) {
      client.close();
      throw;
    }
  }

  Json connect_info(const BackendEnv& env, const std::string& ref) override {
    const Json record = load_record(env, ref);
    const int port = vnc_port(record);
    const auto pid = record.value("pid", 0u);
    Json out = Json::object();
    out["kind"] = "vnc";
    out["address"] = "127.0.0.1:" + std::to_string(port);
    out["url"] = "vnc://127.0.0.1:" + std::to_string(port);
    out["one_time_credential"] = Json(nullptr);
    out["expires_at"] = Json(nullptr);
    out["running"] = pid != 0 && process_alive(pid);
    out["note"] = "VNC is bound to loopback with no password; use a local VNC viewer.";
    return out;
  }
};

}  // namespace

std::unique_ptr<Backend> make_qemu_backend() {
  return std::make_unique<QemuBackend>();
}

}  // namespace vmb
