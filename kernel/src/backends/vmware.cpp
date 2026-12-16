// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
//
// VMware Workstation backend. A VM is a generated .vmx file plus a VMDK disk.
// vmrun drives power state and snapshots; RFB over the VM's built-in loopback
// VNC server provides screen capture and input. Preset children are created by
// vmware-vdiskmanager as independent writable copies (the preset itself is
// never attached writable or modified).

#include "backends/vmware.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#include "backends/common.hpp"
#include "backends/vnc.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "util/error.hpp"
#include "util/net.hpp"
#include "util/process.hpp"
#include "util/text.hpp"

namespace vmb::vmware {

std::string escape_vmx(const std::string& value) {
  std::string out;
  out.reserve(value.size() + 8);
  for (const char c : value) {
    if (c == '"') {
      out += "\\\"";
    } else if (c == '\n' || c == '\r') {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string build_vmx(const VmxConfig& config) {
  std::ostringstream out;
  out << ".encoding = \"UTF-8\"\n";
  out << "config.version = \"8\"\n";
  out << "virtualHW.version = \"21\"\n";
  out << "displayName = \"" << escape_vmx(config.name) << "\"\n";
  out << "guestOS = \"" << escape_vmx(config.guest_os.empty() ? "other-64" : config.guest_os)
      << "\"\n";
  out << "memsize = \"" << std::max(128, config.mem_mb) << "\"\n";
  out << "numvcpus = \"" << std::max(1, config.cpu) << "\"\n";
  out << "firmware = \"bios\"\n";
  if (config.vhv) out << "vhv.enable = \"TRUE\"\n";
  out << "pciBridge0.present = \"TRUE\"\n";
  for (const int bridge : {4, 5, 6, 7}) {
    out << "pciBridge" << bridge << ".present = \"TRUE\"\n";
    out << "pciBridge" << bridge << ".virtualDev = \"pcieRootPort\"\n";
    out << "pciBridge" << bridge << ".functions = \"8\"\n";
  }
  out << "vmci0.present = \"TRUE\"\n";
  out << "hpet0.present = \"TRUE\"\n";
  out << "floppy0.present = \"FALSE\"\n";
  out << "usb.present = \"FALSE\"\n";
  out << "ehci.present = \"FALSE\"\n";
  out << "sound.present = \"FALSE\"\n";

  out << "scsi0.present = \"TRUE\"\n";
  out << "scsi0.virtualDev = \"lsilogic\"\n";
  out << "scsi0:0.present = \"TRUE\"\n";
  out << "scsi0:0.fileName = \"" << escape_vmx(config.disk_path) << "\"\n";
  out << "scsi0:0.deviceType = \"scsi-hardDisk\"\n";

  if (!config.iso_path.empty()) {
    out << "ide1:0.present = \"TRUE\"\n";
    out << "ide1:0.deviceType = \"cdrom-image\"\n";
    out << "ide1:0.fileName = \"" << escape_vmx(config.iso_path) << "\"\n";
    out << "ide1:0.startConnected = \"TRUE\"\n";
  } else {
    out << "ide1:0.present = \"FALSE\"\n";
  }

  if (config.net == "none") {
    out << "ethernet0.present = \"FALSE\"\n";
  } else {
    out << "ethernet0.present = \"TRUE\"\n";
    out << "ethernet0.connectionType = \""
        << escape_vmx(config.net == "nat" ? "nat" : config.net) << "\"\n";
    out << "ethernet0.virtualDev = \"e1000\"\n";
    out << "ethernet0.addressType = \"generated\"\n";
    out << "ethernet0.startConnected = \"TRUE\"\n";
  }

  out << "RemoteDisplay.vnc.enabled = \"TRUE\"\n";
  out << "RemoteDisplay.vnc.port = \"" << config.vnc_port << "\"\n";
  out << "RemoteDisplay.vnc.ip = \"127.0.0.1\"\n";
  return out.str();
}

}  // namespace vmb::vmware

namespace vmb {

namespace {

struct Tools {
  std::wstring vmrun;
  std::wstring vdisk;
};

bool find_tools(Tools* tools, std::string* reason) {
  const auto try_dir = [&](const std::string& dir_utf8) {
    const auto dir = path_from_utf8(dir_utf8);
    const auto vmrun = dir / "vmrun.exe";
    const auto vdisk = dir / "vmware-vdiskmanager.exe";
    if (probe::file_exists(vmrun.wstring()) && probe::file_exists(vdisk.wstring())) {
      tools->vmrun = vmrun.wstring();
      tools->vdisk = vdisk.wstring();
      return true;
    }
    return false;
  };

  const std::string configured = probe::environment_utf8(L"VMBRIDGE_VMWARE_DIR");
  if (!configured.empty() && try_dir(configured)) {
    if (reason != nullptr) reason->clear();
    return true;
  }

  std::wstring vmrun;
  if (probe::find_executable(L"vmrun", &vmrun)) {
    const auto dir = std::filesystem::path(vmrun).parent_path();
    if (try_dir(path_to_utf8(dir))) {
      if (reason != nullptr) reason->clear();
      return true;
    }
  }
  if (probe::program_files_candidate(L"VMware\\VMware Workstation\\vmrun.exe", &vmrun)) {
    const auto dir = std::filesystem::path(vmrun).parent_path();
    if (try_dir(path_to_utf8(dir))) {
      if (reason != nullptr) reason->clear();
      return true;
    }
  }
  if (reason != nullptr) {
    *reason =
        "vmrun.exe and vmware-vdiskmanager.exe were not found together on PATH, in "
        "Program Files\\VMware\\VMware Workstation, or in VMBRIDGE_VMWARE_DIR";
  }
  return false;
}

std::filesystem::path vm_dir(const BackendEnv& env, const std::string& ref) {
  return env.paths->images_dir / "vmware" / ref;
}

std::string absolute_utf8(const std::filesystem::path& path) {
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(path, ec);
  return path_to_utf8(ec ? path : absolute);
}

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

void write_file(const std::filesystem::path& path, const std::string& content) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    fail(ErrorCode::BackendError, "Cannot write VMware file",
         {{"path", path_to_utf8(path)}});
  }
  out << content;
}

Json load_record(const BackendEnv& env, const std::string& ref) {
  const auto path = vm_dir(env, ref) / "vm.json";
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    fail(ErrorCode::BackendError, "VMware VM record is missing: " + ref,
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  try {
    const Json document = Json::parse(buffer.str());
    if (!document.is_object()) throw std::runtime_error("not an object");
    return document;
  } catch (const std::exception&) {
    fail(ErrorCode::BackendError, "VMware VM record is corrupt: " + ref, {{"ref", ref}});
  }
}

void save_record(const BackendEnv& env, const std::string& ref, Json& document) {
  const auto path = vm_dir(env, ref) / "vm.json";
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    fail(ErrorCode::BackendError, "Cannot write the VMware VM record",
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  document["updated_at"] = text::now_iso8601();
  out << document.dump(2);
}

std::string run_process_checked(const std::string& command_line, int timeout_ms,
                                const char* what) {
  const ProcessResult result = run_process(command_line, {}, {}, timeout_ms);
  if (!result.launched) {
    fail(ErrorCode::BackendError,
         std::string("Could not launch ") + what + " (Win32 error " +
             std::to_string(result.last_error) + ")",
         {{"command", command_line}, {"last_error", result.last_error}});
  }
  if (result.timed_out) {
    fail(ErrorCode::BackendError, std::string(what) + " timed out",
         {{"command", command_line}});
  }
  if (result.exit_code != 0) {
    fail(ErrorCode::BackendError, std::string(what) + " failed",
         {{"command", command_line},
          {"exit_code", result.exit_code},
          {"stdout", text::from_ansi(result.stdout_text)},
          {"stderr", text::from_ansi(result.stderr_text)}});
  }
  return text::from_ansi(result.stdout_text);
}

std::string vmrun(const Tools& tools, const std::vector<std::string>& args,
                  int timeout_ms = 120000) {
  std::vector<std::string> full{"-T", "ws"};
  full.insert(full.end(), args.begin(), args.end());
  return run_process_checked(
      quote_argument(text::to_utf8(tools.vmrun)) + " " + join_arguments(full),
      timeout_ms, "vmrun");
}

std::string vdisk(const Tools& tools, const std::vector<std::string>& args,
                  int timeout_ms = 300000) {
  return run_process_checked(
      quote_argument(text::to_utf8(tools.vdisk)) + " " + join_arguments(args),
      timeout_ms, "vmware-vdiskmanager");
}

std::string normalize_path(std::string path) {
  std::replace(path.begin(), path.end(), '/', '\\');
  std::transform(path.begin(), path.end(), path.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return path;
}

std::vector<std::string> running_vms(const Tools& tools) {
  const std::string output = vmrun(tools, {"list"}, 30000);
  std::vector<std::string> paths;
  std::istringstream lines(output);
  std::string line;
  bool first = true;
  while (std::getline(lines, line)) {
    line = text::trim(line);
    if (line.empty()) continue;
    if (first) {
      first = false;
      if (text::starts_with(text::to_lower(line), "total running vms")) continue;
    }
    paths.push_back(line);
  }
  return paths;
}

bool is_running(const Tools& tools, const std::string& vmx_path) {
  const std::string wanted = normalize_path(vmx_path);
  for (const auto& path : running_vms(tools)) {
    if (normalize_path(path) == wanted) return true;
  }
  return false;
}

void write_vmx(const BackendEnv& env, const std::string& ref, Json& record) {
  vmware::VmxConfig config;
  config.name = record.value("name", ref);
  config.guest_os = record.value("guest_os", std::string("other-64"));
  config.cpu = record.value("cpu", 2);
  config.mem_mb = record.value("mem_mb", 2048);
  config.disk_path = record.value("disk_path", std::string());
  config.iso_path = record.value("iso", std::string());
  config.net = record.value("net", std::string("nat"));
  config.vnc_port = record.value("vnc_port", 5900);
  config.vhv = record.value("vhv", false);
  const auto vmx = vm_dir(env, ref) / "vm.vmx";
  write_file(vmx, vmware::build_vmx(config));
  record["vmx_path"] = absolute_utf8(vmx);
}

void wait_for_presence(const Tools& tools, const std::string& vmx_path, bool present,
                       int attempts) {
  for (int attempt = 0; attempt < attempts; ++attempt) {
    if (is_running(tools, vmx_path) == present) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
  }
  fail(ErrorCode::BackendError,
       present ? "VMware VM did not start in time" : "VMware VM did not stop in time",
       {{"vmx", vmx_path}});
}

std::vector<std::string> list_snapshot_names(const Tools& tools,
                                             const std::string& vmx_path) {
  const std::string output = vmrun(tools, {"listSnapshots", vmx_path}, 60000);
  std::vector<std::string> names;
  std::istringstream lines(output);
  std::string line;
  bool first = true;
  while (std::getline(lines, line)) {
    line = text::trim(line);
    if (line.empty()) continue;
    if (first) {
      first = false;
      if (text::starts_with(text::to_lower(line), "total snapshots")) continue;
    }
    names.push_back(line);
  }
  return names;
}

bool has_snapshot_name(const std::vector<std::string>& names, const std::string& name) {
  return std::find(names.begin(), names.end(), name) != names.end();
}

class VmwareBackend final : public Backend {
 public:
  std::string id() const override { return "vmware"; }
  std::string display_key() const override { return "backend.vmware"; }
  std::vector<std::string> modes() const override { return {"local"}; }
  bool implemented() const override { return true; }

  bool available(std::string* reason) const override {
    Tools tools;
    return find_tools(&tools, reason);
  }

  std::string version() const override {
    Tools tools;
    if (!find_tools(&tools, nullptr)) return {};
    return probe::file_version_utf8(tools.vdisk);
  }

  Capabilities capabilities() const override {
    Capabilities caps;
    caps.create = true;
    caps.configure = true;
    caps.snapshot = true;
    caps.remote_connect = true;
    caps.sandbox_disks = true;
    caps.screenshot = ScreenshotLevel::Full;
    caps.input = InputLevel::Full;
    caps.preset_style = "copied-disk";
    caps.extra = Json{
        {"note", "vmrun power control and snapshots, built-in loopback VNC for "
                 "screen/input, and vmware-vdiskmanager for disks and independent preset "
                 "copies; --extra guest_os=windows11-64 and --extra vhv select guest "
                 "options"}};
    return caps;
  }

  PrivilegeLevel required_privilege(const std::string& op) const override {
    (void)op;
    return PrivilegeLevel::None;
  }

  std::string export_format() const override { return "vmdk"; }
  bool supports_preset_export() const override { return true; }

  std::string create(const BackendEnv& env, const VmSpec& spec) override {
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VMware Workstation is not available: " + reason,
           {{"backend", id()}, {"reason", reason}, {"available", false}});
    }
    if (!spec.iso.empty() &&
        !std::filesystem::is_regular_file(path_from_utf8(spec.iso))) {
      fail(ErrorCode::NotFound, "ISO image not found: " + spec.iso, {{"iso", spec.iso}});
    }
    const std::string net =
        spec.net == "none" || spec.net == "nat" || spec.net == "bridged" ||
                spec.net == "hostonly"
            ? spec.net
            : "nat";

    const std::string ref = text::new_id(12);
    const auto dir = vm_dir(env, ref);
    try {
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);
      if (ec) {
        fail(ErrorCode::BackendError, "Cannot create the VMware VM directory",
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
        disk_path = absolute_utf8(dir / "disk.vmdk");
        vdisk(tools, {"-c", "-s", std::to_string(spec.disk_gb) + "GB", "-a", "lsilogic",
                      "-t", "0", disk_path});
      }

      Json record = Json::object();
      record["ref"] = ref;
      record["name"] = spec.name;
      record["state"] = "off";
      record["disk_path"] = disk_path;
      record["iso"] = spec.iso;
      record["cpu"] = spec.cpu;
      record["mem_mb"] = spec.mem_mb;
      record["disk_gb"] = spec.disk_gb;
      record["net"] = net;
      record["guest_os"] = spec.extra.value("guest_os", std::string("other-64"));
      record["vhv"] = spec.extra.value("vhv", false);
      record["vnc_port"] = net::pick_free_loopback_port(5900, 5999);
      record["preset_id"] = spec.preset_id;
      record["vmx_path"] = absolute_utf8(dir / "vm.vmx");
      record["created_at"] = text::now_iso8601();
      write_vmx(env, ref, record);
      save_record(env, ref, record);
      return ref;
    } catch (...) {
      std::error_code ignored;
      std::filesystem::remove_all(dir, ignored);
      throw;
    }
  }

  void destroy(const BackendEnv& env, const std::string& ref) override {
    Tools tools;
    Json record;
    bool has_record = false;
    if (std::filesystem::exists(vm_dir(env, ref) / "vm.json")) {
      record = load_record(env, ref);
      has_record = true;
    }
    if (has_record && find_tools(&tools, nullptr)) {
      const std::string vmx = record.value("vmx_path", std::string());
      if (!vmx.empty() && is_running(tools, vmx)) {
        try {
          vmrun(tools, {"stop", vmx, "hard"}, 60000);
          wait_for_presence(tools, vmx, false, 40);
        } catch (const Error&) {
          // Removal below reports a clear error if the VM is still running.
        }
      }
    }
    std::error_code ec;
    const auto dir = vm_dir(env, ref);
    std::filesystem::remove_all(dir, ec);
    if (ec && std::filesystem::exists(dir)) {
      fail(ErrorCode::BackendError, "Cannot remove the VMware VM directory",
           {{"ref", ref}, {"path", path_to_utf8(dir)}, {"reason", ec.message()}});
    }
  }

  void power(const BackendEnv& env, const std::string& ref,
             const std::string& action) override {
    Json record = load_record(env, ref);
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VMware Workstation is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    const std::string vmx = record.value("vmx_path", std::string());

    if (action == "start") {
      if (is_running(tools, vmx)) {
        record["state"] = record.value("state", std::string()) == "paused" ? "paused"
                                                                          : "running";
        save_record(env, ref, record);
        return;
      }
      vmrun(tools, {"start", vmx, "nogui"});
      wait_for_presence(tools, vmx, true, 100);
      record["state"] = "running";
      save_record(env, ref, record);
      return;
    }

    if (action == "pause") {
      if (!is_running(tools, vmx)) {
        fail(ErrorCode::Conflict, "The VMware VM is not running", {{"ref", ref}});
      }
      if (record.value("state", std::string()) == "paused") return;
      vmrun(tools, {"pause", vmx}, 60000);
      record["state"] = "paused";
      save_record(env, ref, record);
      return;
    }

    if (action == "resume") {
      if (!is_running(tools, vmx)) {
        fail(ErrorCode::Conflict, "The VMware VM is not running", {{"ref", ref}});
      }
      if (record.value("state", std::string()) != "paused") return;
      vmrun(tools, {"unpause", vmx}, 60000);
      record["state"] = "running";
      save_record(env, ref, record);
      return;
    }

    if (action == "shutdown") {
      if (!is_running(tools, vmx)) {
        record["state"] = "off";
        save_record(env, ref, record);
        return;
      }
      if (record.value("state", std::string()) == "paused") {
        vmrun(tools, {"unpause", vmx}, 60000);
        record["state"] = "running";
        save_record(env, ref, record);
      }
      vmrun(tools, {"stop", vmx, "soft"}, 120000);
      return;
    }

    if (action == "stop" || action == "force-stop") {
      if (is_running(tools, vmx)) {
        vmrun(tools, {"stop", vmx, "hard"}, 60000);
        wait_for_presence(tools, vmx, false, 100);
      }
      record["state"] = "off";
      save_record(env, ref, record);
      return;
    }

    fail(ErrorCode::InvalidArgument, "Unsupported VMware power action: " + action,
         {{"action", action}});
  }

  VmRuntimeState state(const BackendEnv& env, const std::string& ref) override {
    Json record = load_record(env, ref);
    Tools tools;
    const bool ready = find_tools(&tools, nullptr);
    const bool running =
        ready && is_running(tools, record.value("vmx_path", std::string()));
    std::string next = "off";
    if (running) {
      next = record.value("state", std::string()) == "paused" ? "paused" : "running";
    }
    if (record.value("state", std::string()) != next) {
      record["state"] = next;
      save_record(env, ref, record);
    }
    VmRuntimeState runtime;
    runtime.state = next;
    runtime.detail = Json{{"ref", ref},
                          {"vmx_path", record.value("vmx_path", std::string())},
                          {"vnc_port", record.value("vnc_port", 0)}};
    return runtime;
  }

  void configure(const BackendEnv& env, const std::string& ref,
                 const Json& changes) override {
    Json record = load_record(env, ref);
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VMware Workstation is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    if (is_running(tools, record.value("vmx_path", std::string()))) {
      fail(ErrorCode::Conflict, "Stop the VMware VM before configuring it",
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
          fail(ErrorCode::BackendUnsupported, "VMware disks can grow but not shrink",
               {{"current_gb", current}, {"requested_gb", requested}});
        }
        if (requested > current) {
          vdisk(tools, {"-x", std::to_string(requested) + "GB",
                        record.value("disk_path", std::string())});
        }
        record["disk_gb"] = requested;
      } else if (key == "net" && value.is_string()) {
        record["net"] = value;
      } else {
        fail(ErrorCode::BackendUnsupported,
             "VMware backend cannot change '" + key + "'",
             {{"backend", id()}, {"option", key}});
      }
    }
    write_vmx(env, ref, record);
    save_record(env, ref, record);
  }

  // -- snapshots ----------------------------------------------------------
  // vmrun snapshot/listSnapshots/revertToSnapshot/deleteSnapshot. vmrun has no
  // description argument, so descriptions and creation state are kept in the
  // VM's local record and merged into the listing.
  SnapshotInfo snapshot_create(const BackendEnv& env, const std::string& ref,
                               const std::string& name,
                               const std::string& description) override {
    require_valid_snapshot_name(name);
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VMware Workstation is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    Json record = load_record(env, ref);
    const std::string vmx = record.value("vmx_path", std::string());
    const std::vector<std::string> existing = list_snapshot_names(tools, vmx);
    if (has_snapshot_name(existing, name)) {
      fail(ErrorCode::AlreadyExists, "Snapshot already exists: " + name,
           {{"name", name}, {"ref", ref}});
    }
    const VmRuntimeState runtime = state(env, ref);
    record = load_record(env, ref);
    vmrun(tools, {"snapshot", vmx, name}, 180000);

    Json metadata =
        record.contains("snapshots") && record["snapshots"].is_object()
            ? record["snapshots"]
            : Json::object();
    const std::string created_at = text::now_iso8601();
    metadata[name] = Json{{"description", description},
                          {"created_at", created_at},
                          {"state", runtime.state}};
    record["snapshots"] = metadata;
    save_record(env, ref, record);

    SnapshotInfo info;
    info.name = name;
    info.description = description;
    info.created_at = created_at;
    info.state = runtime.state;
    return info;
  }

  std::vector<SnapshotInfo> snapshot_list(const BackendEnv& env,
                                          const std::string& ref) override {
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VMware Workstation is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    const Json record = load_record(env, ref);
    const std::vector<std::string> names =
        list_snapshot_names(tools, record.value("vmx_path", std::string()));
    const Json metadata =
        record.contains("snapshots") && record["snapshots"].is_object()
            ? record["snapshots"]
            : Json::object();
    std::vector<SnapshotInfo> out;
    for (const auto& name : names) {
      SnapshotInfo info;
      info.name = name;
      if (metadata.contains(name) && metadata[name].is_object()) {
        const Json& meta = metadata[name];
        info.description = meta.value("description", std::string());
        info.created_at = meta.value("created_at", std::string());
        info.state = meta.value("state", std::string());
      }
      out.push_back(std::move(info));
    }
    return out;
  }

  SnapshotInfo snapshot_restore(const BackendEnv& env, const std::string& ref,
                                const std::string& name) override {
    require_valid_snapshot_name(name);
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VMware Workstation is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    Json record = load_record(env, ref);
    const std::string vmx = record.value("vmx_path", std::string());
    const std::vector<std::string> names = list_snapshot_names(tools, vmx);
    if (!has_snapshot_name(names, name)) {
      fail(ErrorCode::NotFound, "Snapshot not found: " + name,
           {{"name", name}, {"ref", ref}});
    }
    SnapshotInfo info;
    info.name = name;
    if (record.contains("snapshots") && record["snapshots"].is_object() &&
        record["snapshots"].contains(name) && record["snapshots"][name].is_object()) {
      const Json& meta = record["snapshots"][name];
      info.description = meta.value("description", std::string());
      info.created_at = meta.value("created_at", std::string());
      info.state = meta.value("state", std::string());
    }
    vmrun(tools, {"revertToSnapshot", vmx, name}, 300000);

    // Reverting a running VM's snapshot can leave it powered off (or paused,
    // depending on how the snapshot was taken). Re-estimate the live state
    // instead of trusting the pre-revert record.
    record["state"] = info.state == "paused" ? "paused" : "running";
    save_record(env, ref, record);
    (void)state(env, ref);
    return info;
  }

  void snapshot_delete(const BackendEnv& env, const std::string& ref,
                       const std::string& name) override {
    require_valid_snapshot_name(name);
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VMware Workstation is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    Json record = load_record(env, ref);
    const std::string vmx = record.value("vmx_path", std::string());
    const std::vector<std::string> names = list_snapshot_names(tools, vmx);
    if (!has_snapshot_name(names, name)) {
      fail(ErrorCode::NotFound, "Snapshot not found: " + name,
           {{"name", name}, {"ref", ref}});
    }
    vmrun(tools, {"deleteSnapshot", vmx, name}, 180000);
    if (record.contains("snapshots") && record["snapshots"].is_object() &&
        record["snapshots"].contains(name)) {
      record["snapshots"].erase(name);
      save_record(env, ref, record);
    }
  }

  std::string create_child_disk(const BackendEnv& env,
                                const std::string& parent_path_utf8,
                                const std::string& child_path_utf8) override {
    (void)env;
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VMware Workstation is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    if (!std::filesystem::is_regular_file(path_from_utf8(parent_path_utf8))) {
      fail(ErrorCode::PresetIntegrityFailed,
           "Parent disk for the VMware preset copy is missing",
           {{"parent", parent_path_utf8}});
    }
    std::error_code ec;
    std::filesystem::create_directories(path_from_utf8(child_path_utf8).parent_path(), ec);
    vdisk(tools, {"-r", parent_path_utf8, "-t", "0", child_path_utf8});
    return child_path_utf8;
  }

  void export_disk(const BackendEnv& env, const std::string& ref,
                   const std::string& target_path_utf8) override {
    (void)env;
    const Json record = load_record(env, ref);
    const std::string disk = record.value("disk_path", std::string());
    std::error_code ec;
    std::filesystem::create_directories(path_from_utf8(target_path_utf8).parent_path(), ec);
    std::filesystem::copy_file(path_from_utf8(disk), path_from_utf8(target_path_utf8),
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
      fail(ErrorCode::BackendError, "Cannot export the VMware disk",
           {{"disk", disk}, {"target", target_path_utf8}, {"reason", ec.message()}});
    }
  }

  bool supports_screen() const override { return true; }

  rfb::ScreenFrame screenshot(const BackendEnv& env, const std::string& ref) override {
    const Json record = load_record(env, ref);
    Tools tools;
    if (!find_tools(&tools, nullptr) ||
        !is_running(tools, record.value("vmx_path", std::string()))) {
      fail(ErrorCode::Conflict, "The VMware VM is not running", {{"ref", ref}});
    }
    return vnc::capture(record.value("vnc_port", 0), 20, 5000);
  }

  void send_input(const BackendEnv& env, const std::string& ref,
                  const InputEvent& event) override {
    const Json record = load_record(env, ref);
    Tools tools;
    if (!find_tools(&tools, nullptr) ||
        !is_running(tools, record.value("vmx_path", std::string()))) {
      fail(ErrorCode::Conflict, "The VMware VM is not running", {{"ref", ref}});
    }
    vnc::send_input(record.value("vnc_port", 0), event, 5, 5000);
  }

  Json connect_info(const BackendEnv& env, const std::string& ref) override {
    const Json record = load_record(env, ref);
    Tools tools;
    const bool running =
        find_tools(&tools, nullptr) &&
        is_running(tools, record.value("vmx_path", std::string()));
    return vnc::connect_info(record.value("vnc_port", 0), running,
                             "VMware built-in VNC is bound to loopback with no password.");
  }
};

}  // namespace

std::unique_ptr<Backend> make_vmware_backend() {
  return std::make_unique<VmwareBackend>();
}

}  // namespace vmb
