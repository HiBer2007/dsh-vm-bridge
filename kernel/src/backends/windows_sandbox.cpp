// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// Windows Sandbox backend. Windows Sandbox has no control API: a sandbox is
// described by a .wsb file and launched by WindowsSandbox.exe. This backend
// generates that configuration (read-only mapped folders + a logon script),
// tracks the launched client processes and destroys the local state when the
// machine is removed. It honestly declares screenshot/input/remote as absent.

#include "backends/windows_sandbox.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#include "backends/common.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "util/error.hpp"
#include "util/process.hpp"
#include "util/text.hpp"

namespace vmb::winsandbox {

std::string xml_escape(const std::string& value) {
  std::string out;
  out.reserve(value.size() + 16);
  for (const char c : value) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&apos;"; break;
      default: out.push_back(c); break;
    }
  }
  return out;
}

std::string build_wsb(const Config& config) {
  std::ostringstream out;
  out << "<Configuration>\n";
  out << "  <VGpu>" << (config.vgpu ? "Enable" : "Disable") << "</VGpu>\n";
  out << "  <Networking>" << (config.networking ? "Enable" : "Disable")
      << "</Networking>\n";
  if (config.memory_mb > 0) {
    out << "  <MemoryInMB>" << config.memory_mb << "</MemoryInMB>\n";
  }
  if (!config.mapped_folders.empty()) {
    out << "  <MappedFolders>\n";
    for (const auto& folder : config.mapped_folders) {
      out << "    <MappedFolder>\n";
      out << "      <HostFolder>" << xml_escape(folder.host_folder)
          << "</HostFolder>\n";
      out << "      <SandboxFolder>" << xml_escape(folder.sandbox_folder)
          << "</SandboxFolder>\n";
      out << "      <ReadOnly>" << (folder.read_only ? "true" : "false")
          << "</ReadOnly>\n";
      out << "    </MappedFolder>\n";
    }
    out << "  </MappedFolders>\n";
  }
  if (!config.logon_command.empty()) {
    out << "  <LogonCommand>\n";
    out << "    <Command>" << xml_escape(config.logon_command) << "</Command>\n";
    out << "  </LogonCommand>\n";
  }
  out << "</Configuration>\n";
  return out.str();
}

}  // namespace vmb::winsandbox

namespace vmb {

namespace {

std::filesystem::path sandbox_root(const BackendEnv& env) {
  return env.paths->images_dir / "windows-sandbox";
}

std::filesystem::path vm_dir(const BackendEnv& env, const std::string& ref) {
  return sandbox_root(env) / ref;
}

std::filesystem::path record_path(const BackendEnv& env, const std::string& ref) {
  return vm_dir(env, ref) / "vm.json";
}

std::filesystem::path wsb_path(const BackendEnv& env, const std::string& ref) {
  return vm_dir(env, ref) / "sandbox.wsb";
}

std::filesystem::path shared_dir(const BackendEnv& env, const std::string& ref) {
  return vm_dir(env, ref) / "shared";
}

std::string exe_path() {
  const std::string override_path = probe::environment_utf8(L"VMBRIDGE_SANDBOX_EXE");
  if (!override_path.empty()) return override_path;
  const std::string system_root = probe::environment_utf8(L"SystemRoot");
  const std::string base = system_root.empty() ? std::string("C:\\Windows") : system_root;
  return base + "\\System32\\WindowsSandbox.exe";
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
    fail(ErrorCode::BackendError, "Windows Sandbox VM record is missing: " + ref,
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  try {
    const Json document = Json::parse(buffer.str());
    if (!document.is_object()) throw std::runtime_error("not an object");
    return document;
  } catch (const std::exception&) {
    fail(ErrorCode::BackendError, "Windows Sandbox VM record is corrupt: " + ref,
         {{"ref", ref}});
  }
}

void save_record(const BackendEnv& env, const std::string& ref, Json& document) {
  const auto path = record_path(env, ref);
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    fail(ErrorCode::BackendError, "Cannot write the Windows Sandbox VM record",
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  document["updated_at"] = text::now_iso8601();
  out << document.dump(2);
}

void write_file(const std::filesystem::path& path, const std::string& content) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    fail(ErrorCode::BackendError, "Cannot write the Windows Sandbox file",
         {{"path", path_to_utf8(path)}});
  }
  out << content;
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

std::vector<std::uint32_t> descendant_ids(std::uint32_t root) {
  std::vector<std::uint32_t> out;
  std::vector<std::uint32_t> frontier{root};
  for (int depth = 0; depth < 4 && !frontier.empty(); ++depth) {
    std::vector<std::uint32_t> next;
    for (const auto pid : frontier) {
      for (const auto child : child_process_ids(pid)) {
        if (std::find(out.begin(), out.end(), child) == out.end()) {
          out.push_back(child);
          next.push_back(child);
        }
      }
    }
    frontier = std::move(next);
  }
  return out;
}

std::vector<std::uint32_t> record_pids(const Json& record) {
  std::vector<std::uint32_t> pids;
  if (record.contains("pids") && record["pids"].is_array()) {
    for (const auto& entry : record["pids"]) {
      if (entry.is_number_unsigned()) pids.push_back(entry.get<std::uint32_t>());
    }
  }
  if (const auto pid = record.value("pid", 0u); pid != 0) {
    if (std::find(pids.begin(), pids.end(), pid) == pids.end()) pids.push_back(pid);
  }
  return pids;
}

bool any_alive(const std::vector<std::uint32_t>& pids) {
  for (const auto pid : pids) {
    if (process_alive(pid)) return true;
  }
  return false;
}

std::string start_script() {
  std::ostringstream out;
  out << "@echo off\r\n";
  out << "title vmbridge sandbox\r\n";
  out << "echo vmbridge sandbox is ready.\r\n";
  out << "echo This environment is disposable: close the sandbox window to discard it.\r\n";
  out << "echo Presets (mapped read-only): %USERPROFILE%\\Desktop\\presets\r\n";
  out << "echo.\r\n";
  out << "cmd /k\r\n";
  return out.str();
}

void apply_wsb(const BackendEnv& env, const std::string& ref, Json& record) {
  winsandbox::Config config;
  config.name = record.value("name", ref);
  config.networking = record.value("net", std::string("nat")) != "none";
  config.vgpu = record.value("vgpu", false);
  config.memory_mb = record.value("mem_mb", 2048);
  if (record.contains("mapped_folders") && record["mapped_folders"].is_array()) {
    for (const auto& entry : record["mapped_folders"]) {
      winsandbox::MappedFolder folder;
      folder.host_folder = entry.value("host", std::string());
      folder.sandbox_folder = entry.value("sandbox", std::string());
      folder.read_only = entry.value("read_only", true);
      config.mapped_folders.push_back(std::move(folder));
    }
  }
  if (record.contains("logon_command") && record["logon_command"].is_string()) {
    config.logon_command = record["logon_command"].get<std::string>();
  }
  write_file(wsb_path(env, ref), winsandbox::build_wsb(config));
  record["wsb_path"] = path_to_utf8(wsb_path(env, ref));
}

class WindowsSandboxBackend final : public Backend {
 public:
  std::string id() const override { return "windows-sandbox"; }
  std::string display_key() const override { return "backend.windows-sandbox"; }
  std::vector<std::string> modes() const override { return {"local"}; }
  bool implemented() const override { return true; }

  bool available(std::string* reason) const override {
    if (probe::file_exists(text::to_wide(exe_path()))) {
      if (reason != nullptr) reason->clear();
      return true;
    }
    if (reason != nullptr) {
      *reason =
          "WindowsSandbox.exe is not present on this host; Windows Sandbox requires "
          "Windows Pro/Enterprise/Education with the Containers-DisposableClientVM "
          "optional feature enabled";
    }
    return false;
  }

  std::string version() const override { return "windows"; }

  Capabilities capabilities() const override {
    Capabilities caps;
    caps.create = true;
    caps.configure = true;
    caps.snapshot = false;
    caps.remote_connect = false;
    caps.sandbox_disks = true;  // presets are mapped read-only, not booted
    caps.screenshot = ScreenshotLevel::None;
    caps.input = InputLevel::None;
    caps.preset_style = "mapped-dir";
    caps.extra = Json{{"note", "presets are exposed as read-only files inside the sandbox; "
                               "there is no screen or input API"}};
    return caps;
  }

  PrivilegeLevel required_privilege(const std::string& op) const override {
    (void)op;
    // Windows Sandbox can only be launched by an administrator (and enabling its
    // optional feature needs elevation as well).
    return PrivilegeLevel::Admin;
  }

  std::string privilege_reason(const std::string& op) const override {
    (void)op;
    return "Windows Sandbox requires an elevated administrator token";
  }

  std::string create(const BackendEnv& env, const VmSpec& spec) override {
    std::string reason;
    if (!available(&reason)) {
      fail(ErrorCode::BackendUnavailable,
           "Windows Sandbox is not available on this host: " + reason,
           {{"backend", id()}, {"reason", reason}, {"available", false}});
    }
    if (spec.disposition != "sandbox") {
      fail(ErrorCode::SandboxOnly,
           "Windows Sandbox can only run sandbox VMs; create with "
           "--disposition sandbox --expire-at +2h",
           {{"backend", id()}, {"disposition", spec.disposition}, {"sandbox_only", true}});
    }
    if (!spec.iso.empty()) {
      fail(ErrorCode::BackendUnsupported,
           "The Windows Sandbox backend cannot attach ISO images; map files through a "
           "preset instead",
           {{"backend", id()}, {"iso", spec.iso}});
    }

    const std::string ref = text::new_id(12);
    const auto dir = vm_dir(env, ref);
    try {
      std::error_code ec;
      std::filesystem::create_directories(shared_dir(env, ref), ec);
      if (ec) {
        fail(ErrorCode::BackendError, "Cannot create the Windows Sandbox directory",
             {{"path", path_to_utf8(dir)}, {"reason", ec.message()}});
      }
      write_file(shared_dir(env, ref) / "start.cmd", start_script());

      Json record = Json::object();
      record["ref"] = ref;
      record["name"] = spec.name;
      record["state"] = "off";
      record["pid"] = 0;
      record["pids"] = Json::array();
      record["cpu"] = spec.cpu;
      record["mem_mb"] = spec.mem_mb;
      record["disk_gb"] = spec.disk_gb;
      record["net"] = spec.net;
      record["vgpu"] = spec.extra.value("vgpu", false);
      record["created_at"] = text::now_iso8601();
      record["sandbox_folder"] = winsandbox::kGuestSharedFolder;

      Json mapped = Json::array();
      mapped.push_back(Json{{"host", absolute_utf8(shared_dir(env, ref))},
                            {"sandbox", winsandbox::kGuestSharedFolder},
                            {"read_only", true}});

      // A preset is not booted here: the preset store directory is mapped
      // read-only so its images are available to the sandboxed tools. The
      // per-VM descriptor created by create_child_disk() records the parent.
      std::string preset_file;
      if (spec.extra.contains("disk_path") && spec.extra["disk_path"].is_string()) {
        const auto descriptor_path = path_from_utf8(spec.extra["disk_path"].get<std::string>());
        std::ifstream in(descriptor_path, std::ios::binary);
        if (in) {
          std::ostringstream buffer;
          buffer << in.rdbuf();
          try {
            const Json descriptor = Json::parse(buffer.str());
            const std::string parent = descriptor.value("parent", std::string());
            if (!parent.empty()) {
              const auto parent_path = path_from_utf8(parent);
              if (!std::filesystem::exists(parent_path)) {
                fail(ErrorCode::PresetIntegrityFailed,
                     "Preset image referenced by this VM is missing: " + parent,
                     {{"preset_id", spec.preset_id}, {"parent", parent}});
              }
              preset_file = path_to_utf8(parent_path.filename());
              mapped.push_back(
                  Json{{"host", absolute_utf8(parent_path.parent_path())},
                       {"sandbox", winsandbox::kGuestPresetFolder},
                       {"read_only", true}});
              record["preset_id"] = spec.preset_id;
              record["preset_file"] = preset_file;
            }
          } catch (const Error&) {
            throw;
          } catch (const std::exception&) {
            // A non-JSON child disk (another backend's artifact) simply maps no
            // preset; the sandbox still starts with its shared folder.
          }
        }
      }
      record["mapped_folders"] = mapped;
      record["logon_command"] =
          "cmd.exe /c \"C:\\Users\\WDAGUtilityAccount\\Desktop\\vm-bridge\\start.cmd\"";
      apply_wsb(env, ref, record);
      save_record(env, ref, record);
      return ref;
    } catch (...) {
      std::error_code ignored;
      std::filesystem::remove_all(dir, ignored);
      throw;
    }
  }

  void destroy(const BackendEnv& env, const std::string& ref) override {
    const auto dir = vm_dir(env, ref);
    if (std::filesystem::exists(record_path(env, ref))) {
      Json record = load_record(env, ref);
      for (const auto pid : record_pids(record)) {
        if (process_alive(pid)) terminate_process(pid, 3000);
      }
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    if (ec && std::filesystem::exists(dir)) {
      fail(ErrorCode::BackendError, "Cannot remove the Windows Sandbox VM directory",
           {{"ref", ref}, {"path", path_to_utf8(dir)}, {"reason", ec.message()}});
    }
  }

  void power(const BackendEnv& env, const std::string& ref,
             const std::string& action) override {
    Json record = load_record(env, ref);
    std::vector<std::uint32_t> pids = record_pids(record);
    const bool alive = any_alive(pids);

    if (action == "start") {
      if (alive) {
        record["state"] = "running";
        save_record(env, ref, record);
        return;
      }
      std::string reason;
      if (!available(&reason)) {
        fail(ErrorCode::BackendUnavailable,
             "Windows Sandbox is not available on this host: " + reason,
             {{"backend", id()}, {"reason", reason}, {"available", false}});
      }
      const std::string wsb = record.value("wsb_path", path_to_utf8(wsb_path(env, ref)));
      if (!std::filesystem::exists(path_from_utf8(wsb))) {
        fail(ErrorCode::BackendError, "Windows Sandbox configuration file is missing",
             {{"ref", ref}, {"path", wsb}});
      }
      const std::string log_path = path_to_utf8(vm_dir(env, ref) / "sandbox.log");
      const std::string command_line =
          quote_argument(exe_path()) + " " + quote_argument(wsb);
      const DetachedSpawn spawned =
          spawn_detached(command_line, path_to_utf8(vm_dir(env, ref)), log_path, log_path);
      if (!spawned.launched) {
        fail(ErrorCode::BackendError,
             "Could not start WindowsSandbox.exe (Win32 error " +
                 std::to_string(spawned.last_error) + ")",
             {{"ref", ref}, {"last_error", spawned.last_error}});
      }
      // WindowsSandbox.exe may hand off to a child client process. Give it a
      // moment, then track the launcher and its descendants.
      std::this_thread::sleep_for(std::chrono::milliseconds(700));
      std::vector<std::uint32_t> tracked{spawned.pid};
      for (const auto child : descendant_ids(spawned.pid)) tracked.push_back(child);
      if (!any_alive(tracked)) {
        const std::string log_text = read_tail(path_from_utf8(log_path), 2000);
        fail(ErrorCode::BackendError,
             "WindowsSandbox.exe exited immediately; see the log for details",
             {{"ref", ref}, {"log", log_path}, {"log_tail", log_text}});
      }
      record["pid"] = spawned.pid;
      Json pid_array = Json::array();
      for (const auto pid : tracked) pid_array.push_back(pid);
      record["pids"] = std::move(pid_array);
      record["state"] = "running";
      record["log_path"] = log_path;
      save_record(env, ref, record);
      return;
    }

    if (action == "shutdown" || action == "stop" || action == "force-stop") {
      // Windows Sandbox exposes no graceful shutdown API; terminating its client
      // processes discards the disposable environment.
      for (const auto pid : pids) {
        if (process_alive(pid)) terminate_process(pid, 3000);
      }
      record["pid"] = 0;
      record["pids"] = Json::array();
      record["state"] = "off";
      save_record(env, ref, record);
      return;
    }

    if (action == "pause" || action == "resume") {
      fail(ErrorCode::BackendUnsupported,
           "Windows Sandbox cannot be paused or resumed",
           {{"backend", id()}, {"action", action}});
    }
    fail(ErrorCode::InvalidArgument, "Unsupported Windows Sandbox power action: " + action,
         {{"action", action}});
  }

  VmRuntimeState state(const BackendEnv& env, const std::string& ref) override {
    Json record = load_record(env, ref);
    const bool alive = any_alive(record_pids(record));
    const std::string next = alive ? "running" : "off";
    if (record.value("state", std::string()) != next) {
      record["state"] = next;
      if (!alive) {
        record["pid"] = 0;
        record["pids"] = Json::array();
      }
      save_record(env, ref, record);
    }
    VmRuntimeState runtime;
    runtime.state = next;
    runtime.detail = Json{{"ref", ref},
                          {"wsb_path", record.value("wsb_path", std::string())},
                          {"pid", record.value("pid", 0u)},
                          {"log_path", record.value("log_path", std::string())}};
    return runtime;
  }

  void configure(const BackendEnv& env, const std::string& ref,
                 const Json& changes) override {
    Json record = load_record(env, ref);
    if (any_alive(record_pids(record))) {
      fail(ErrorCode::Conflict, "Stop the Windows Sandbox before configuring it",
           {{"ref", ref}, {"hint", "vmbridge vm stop " + ref}});
    }
    for (const auto& [key, value] : changes.items()) {
      if (key == "name" && value.is_string()) {
        record["name"] = value;
      } else if (key == "mem_mb" && value.is_number_integer()) {
        const int memory = value.get<int>();
        if (memory < 128) {
          fail(ErrorCode::InvalidArgument, "mem_mb must be at least 128",
               {{"mem_mb", memory}});
        }
        record["mem_mb"] = memory;
      } else if (key == "net" && value.is_string()) {
        record["net"] = value;
      } else {
        fail(ErrorCode::BackendUnsupported,
             "Windows Sandbox cannot change '" + key + "'",
             {{"backend", id()}, {"option", key}});
      }
    }
    apply_wsb(env, ref, record);
    save_record(env, ref, record);
  }

  std::string create_child_disk(const BackendEnv& env,
                                const std::string& parent_path_utf8,
                                const std::string& child_path_utf8) override {
    (void)env;
    const auto parent = path_from_utf8(parent_path_utf8);
    if (!std::filesystem::exists(parent)) {
      fail(ErrorCode::PresetIntegrityFailed, "Parent disk for the Windows Sandbox mapping is missing",
           {{"parent", parent_path_utf8}});
    }
    Json descriptor = Json::object();
    descriptor["kind"] = "winsandbox-preset-mapping";
    descriptor["parent"] = absolute_utf8(parent);
    descriptor["created_at"] = text::now_iso8601();
    write_file(path_from_utf8(child_path_utf8), descriptor.dump(2));
    return child_path_utf8;
  }

  bool supports_preset_export() const override { return false; }

  rfb::ScreenFrame screenshot(const BackendEnv& env, const std::string& ref) override {
    (void)env;
    (void)ref;
    fail(ErrorCode::BackendUnsupported,
         "Windows Sandbox has no screen capture API; interact with its desktop window directly",
         {{"backend", id()}, {"capability", "screenshot"}});
  }

  void send_input(const BackendEnv& env, const std::string& ref,
                  const InputEvent& event) override {
    (void)env;
    (void)ref;
    (void)event;
    fail(ErrorCode::BackendUnsupported,
         "Windows Sandbox has no input injection API; interact with its desktop window directly",
         {{"backend", id()}, {"capability", "input"}});
  }

  Json connect_info(const BackendEnv& env, const std::string& ref) override {
    (void)env;
    (void)ref;
    fail(ErrorCode::BackendUnsupported,
         "Windows Sandbox has no remote console; launch the .wsb on the host desktop",
         {{"backend", id()}, {"capability", "connect"}});
  }
};

}  // namespace

std::unique_ptr<Backend> make_windows_sandbox_backend() {
  return std::make_unique<WindowsSandboxBackend>();
}

}  // namespace vmb
