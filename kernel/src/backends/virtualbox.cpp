// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
//
// Oracle VirtualBox backend. VBoxManage performs lifecycle, storage and media
// work. When the host has the VNC extension pack installed, each created VM's
// VRDE VNC module is enabled on loopback and the kernel's RFB client provides
// screen capture, full input and remote console info. Without the extension
// pack the backend degrades to VBoxManage screenshotpng + keyboard-only input.
// Presets are consumed as VDI differencing media, so the read-only preset file
// is never written.

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <thread>
#include <vector>

#include "backends/common.hpp"
#include "backends/vnc.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "rfb/keysym.hpp"
#include "util/error.hpp"
#include "util/net.hpp"
#include "util/png.hpp"
#include "util/process.hpp"
#include "util/text.hpp"

namespace vmb {

namespace vbox {

// Pure parser for the output of `VBoxManage list extpacks`. Installed extension
// packs are printed as blocks introduced by "Pack no. N: <name>", followed by
// fields such as "Name: ..." / "VRDE Module: ..." / "Usable: true|false".
//
// A VNC pack is recognised by its pack name ("Pack no. 0: VNC", including
// variants such as "VNC Extension Pack"), by a "Name: VNC" field, or by a
// "VRDE Module: VNC" field. Only those identity fields are inspected: the
// free-text Description of an unrelated pack may mention VNC without providing
// the VNC VRDE module. A block explicitly reported as "Usable: false" cannot
// serve VRDE and is ignored.
//
// Defined with external linkage (no header) so the unit tests can bind
// directly to the implementation used by the probe. No VirtualBox install is
// needed to exercise the parser.
bool has_vnc_extpack(const std::string& output) {
  std::vector<std::vector<std::string>> packs;
  std::vector<std::string> current;
  std::istringstream lines(output);
  std::string line;
  while (std::getline(lines, line)) {
    const std::string trimmed = text::trim(line);
    if (trimmed.empty()) continue;
    if (text::to_lower(trimmed).rfind("pack no.", 0) == 0 && !current.empty()) {
      packs.push_back(std::move(current));
      current.clear();
    }
    current.push_back(trimmed);
  }
  if (!current.empty()) packs.push_back(std::move(current));
  for (const auto& pack : packs) {
    bool is_vnc = false;
    bool usable = true;
    for (const auto& entry : pack) {
      const auto colon = entry.find(':');
      if (colon == std::string::npos) continue;
      const std::string key = text::to_lower(text::trim(entry.substr(0, colon)));
      const std::string value =
          text::to_lower(text::trim(entry.substr(colon + 1)));
      if (key.rfind("pack no.", 0) == 0) {
        if (value.find("vnc") != std::string::npos) is_vnc = true;
      } else if (key == "name") {
        if (value.find("vnc") != std::string::npos) is_vnc = true;
      } else if (key == "vrde module") {
        if (value.find("vnc") != std::string::npos) is_vnc = true;
      } else if (key == "usable") {
        if (value == "false" || value == "no" || value == "0") usable = false;
      }
    }
    if (is_vnc && usable) return true;
  }
  return false;
}

}  // namespace vbox

namespace {

struct Tools {
  std::wstring vbox;
};

bool find_tools(Tools* tools, std::string* reason) {
  const auto try_dir = [&](const std::string& dir_utf8) {
    const auto candidate = path_from_utf8(dir_utf8) / "VBoxManage.exe";
    if (probe::file_exists(candidate.wstring())) {
      tools->vbox = candidate.wstring();
      return true;
    }
    return false;
  };

  const std::string configured = probe::environment_utf8(L"VMBRIDGE_VBOX_DIR");
  if (!configured.empty() && try_dir(configured)) {
    if (reason != nullptr) reason->clear();
    return true;
  }
  std::wstring found;
  if (probe::find_executable(L"VBoxManage", &found)) {
    tools->vbox = found;
    if (reason != nullptr) reason->clear();
    return true;
  }
  if (probe::program_files_candidate(L"Oracle\\VirtualBox\\VBoxManage.exe", &found)) {
    tools->vbox = found;
    if (reason != nullptr) reason->clear();
    return true;
  }
  if (reason != nullptr) {
    *reason =
        "VBoxManage.exe was not found on PATH, in Program Files\\Oracle\\VirtualBox, "
        "or in VMBRIDGE_VBOX_DIR";
  }
  return false;
}

std::filesystem::path record_dir(const BackendEnv& env, const std::string& ref) {
  return env.paths->images_dir / "vbox" / ref;
}

std::string absolute_utf8(const std::filesystem::path& path) {
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(path, ec);
  return path_to_utf8(ec ? path : absolute);
}

Json load_record(const BackendEnv& env, const std::string& ref) {
  const auto path = record_dir(env, ref) / "vm.json";
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    fail(ErrorCode::BackendError, "VirtualBox VM record is missing: " + ref,
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  try {
    const Json document = Json::parse(buffer.str());
    if (!document.is_object()) throw std::runtime_error("not an object");
    return document;
  } catch (const std::exception&) {
    fail(ErrorCode::BackendError, "VirtualBox VM record is corrupt: " + ref,
         {{"ref", ref}});
  }
}

void save_record(const BackendEnv& env, const std::string& ref, Json& document) {
  const auto path = record_dir(env, ref) / "vm.json";
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    fail(ErrorCode::BackendError, "Cannot write the VirtualBox VM record",
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  document["updated_at"] = text::now_iso8601();
  out << document.dump(2);
}

std::string run_vbox(const Tools& tools, const std::vector<std::string>& args,
                     int timeout_ms = 120000) {
  const std::string command_line =
      quote_argument(text::to_utf8(tools.vbox)) + " " + join_arguments(args);
  const ProcessResult result = run_process(command_line, {}, {}, timeout_ms);
  if (!result.launched) {
    fail(ErrorCode::BackendError,
         "Could not launch VBoxManage (Win32 error " +
             std::to_string(result.last_error) + ")",
         {{"command", command_line}, {"last_error", result.last_error}});
  }
  if (result.timed_out) {
    fail(ErrorCode::BackendError, "VBoxManage timed out", {{"command", command_line}});
  }
  if (result.exit_code != 0) {
    fail(ErrorCode::BackendError, "VBoxManage command failed",
         {{"command", command_line},
          {"exit_code", result.exit_code},
          {"stdout", text::from_ansi(result.stdout_text)},
          {"stderr", text::from_ansi(result.stderr_text)}});
  }
  return text::from_ansi(result.stdout_text);
}

std::map<std::string, std::string> parse_machine_output(const std::string& output) {
  std::map<std::string, std::string> fields;
  std::istringstream lines(output);
  std::string line;
  while (std::getline(lines, line)) {
    line = text::trim(line);
    const auto equals = line.find('=');
    if (equals == std::string::npos) continue;
    std::string key = text::trim(line.substr(0, equals));
    std::string value = text::trim(line.substr(equals + 1));
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
      value = value.substr(1, value.size() - 2);
    }
    fields[key] = value;
  }
  return fields;
}

std::string query_state(const Tools& tools, const std::string& name) {
  const auto fields =
      parse_machine_output(run_vbox(tools, {"showvminfo", name, "--machinereadable"}, 60000));
  const auto it = fields.find("VMState");
  return it == fields.end() ? std::string("unknown") : it->second;
}

std::string mapped_state(const std::string& raw) {
  if (raw == "running") return "running";
  if (raw == "paused") return "paused";
  if (raw == "saved") return "saved";
  if (raw == "poweroff" || raw == "aborted") return "off";
  if (raw == "starting" || raw == "stopping") return raw;
  return "unknown";
}

std::string wait_state(const Tools& tools, const std::string& name,
                       const std::string& expected, int attempts) {
  std::string last;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    last = mapped_state(query_state(tools, name));
    if (last == expected) return last;
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  return last;
}

std::string unquote_vbox_value(const std::string& raw) {
  std::string value = text::trim(raw);
  if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
    value = value.substr(1, value.size() - 2);
    std::string unescaped;
    for (std::size_t index = 0; index < value.size(); ++index) {
      if (value[index] == '\\' && index + 1 < value.size() &&
          (value[index + 1] == '"' || value[index + 1] == '\\')) {
        unescaped.push_back(value[index + 1]);
        ++index;
      } else {
        unescaped.push_back(value[index]);
      }
    }
    value = std::move(unescaped);
  }
  return value;
}

struct VBoxSnapshotEntry {
  std::string name;
  std::string uuid;
  std::string description;
};

std::vector<VBoxSnapshotEntry> parse_snapshot_list(const std::string& output) {
  std::vector<VBoxSnapshotEntry> entries;
  std::map<std::string, std::size_t> by_suffix;
  std::istringstream lines(output);
  std::string line;
  while (std::getline(lines, line)) {
    line = text::trim(line);
    const auto equals = line.find('=');
    if (equals == std::string::npos) continue;
    const std::string key = text::trim(line.substr(0, equals));
    const std::string value = unquote_vbox_value(line.substr(equals + 1));
    const auto suffix_for = [&](const std::string& prefix) -> std::string {
      if (!text::starts_with(key, prefix)) return {};
      const std::string suffix = key.substr(prefix.size());
      if (!suffix.empty() && suffix.front() != '-') return {};
      return suffix;
    };
    const std::string name_suffix = suffix_for("SnapshotName");
    if (!name_suffix.empty() || key == "SnapshotName") {
      if (by_suffix.count(name_suffix) == 0) {
        by_suffix[name_suffix] = entries.size();
        entries.push_back(VBoxSnapshotEntry{value, {}, {}});
      } else {
        entries[by_suffix[name_suffix]].name = value;
      }
      continue;
    }
    const std::string uuid_suffix = suffix_for("SnapshotUUID");
    if (!uuid_suffix.empty() || key == "SnapshotUUID") {
      const auto it = by_suffix.find(uuid_suffix);
      if (it != by_suffix.end()) entries[it->second].uuid = value;
      continue;
    }
    const std::string description_suffix = suffix_for("SnapshotDescription");
    if (!description_suffix.empty() || key == "SnapshotDescription") {
      const auto it = by_suffix.find(description_suffix);
      if (it != by_suffix.end()) entries[it->second].description = value;
    }
  }
  return entries;
}

std::vector<VBoxSnapshotEntry> list_vbox_snapshots(const Tools& tools,
                                                   const std::string& vm_name) {
  try {
    return parse_snapshot_list(run_vbox(
        tools, {"snapshot", vm_name, "list", "--machinereadable"}, 60000));
  } catch (const Error& error) {
    // With no snapshots VBoxManage exits 1 and prints only this notice on
    // stdout ("This machine does not have any snapshots"). It is not an error.
    if (error.code() == ErrorCode::BackendError) {
      const std::string output = text::to_lower(
          error.extra().value("stdout", std::string()) + " " +
          error.extra().value("stderr", std::string()));
      if (output.find("does not have any snapshots") != std::string::npos ||
          output.find("no snapshots") != std::string::npos) {
        return {};
      }
    }
    throw;
  }
}

const VBoxSnapshotEntry* find_vbox_snapshot(const std::vector<VBoxSnapshotEntry>& entries,
                                            const std::string& name) {
  for (const auto& entry : entries) {
    if (entry.name == name) return &entry;
  }
  return nullptr;
}

std::string disk_size_arg(int gb) {
  return std::to_string(static_cast<long long>(gb) * 1024);
}

struct KeyScan {
  int code = 0;
  bool extended = false;
  bool shift = false;
};

std::optional<KeyScan> scan_for_char(char c) {
  static const int kLetters[26] = {
      0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
      0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
  if (c >= 'a' && c <= 'z') return KeyScan{kLetters[c - 'a'], false, false};
  if (c >= 'A' && c <= 'Z') return KeyScan{kLetters[c - 'A'], false, true};
  if (c >= '1' && c <= '9') return KeyScan{0x02 + (c - '1'), false, false};
  switch (c) {
    case '0': return KeyScan{0x0B, false, false};
    case '!': return KeyScan{0x02, false, true};
    case '@': return KeyScan{0x03, false, true};
    case '#': return KeyScan{0x04, false, true};
    case '$': return KeyScan{0x05, false, true};
    case '%': return KeyScan{0x06, false, true};
    case '^': return KeyScan{0x07, false, true};
    case '&': return KeyScan{0x08, false, true};
    case '*': return KeyScan{0x09, false, true};
    case '(': return KeyScan{0x0A, false, true};
    case ')': return KeyScan{0x0B, false, true};
    case '-': return KeyScan{0x0C, false, false};
    case '_': return KeyScan{0x0C, false, true};
    case '=': return KeyScan{0x0D, false, false};
    case '+': return KeyScan{0x0D, false, true};
    case '[': return KeyScan{0x1A, false, false};
    case '{': return KeyScan{0x1A, false, true};
    case ']': return KeyScan{0x1B, false, false};
    case '}': return KeyScan{0x1B, false, true};
    case '\\': return KeyScan{0x2B, false, false};
    case '|': return KeyScan{0x2B, false, true};
    case ';': return KeyScan{0x27, false, false};
    case ':': return KeyScan{0x27, false, true};
    case '\'': return KeyScan{0x28, false, false};
    case '"': return KeyScan{0x28, false, true};
    case '`': return KeyScan{0x29, false, false};
    case '~': return KeyScan{0x29, false, true};
    case ',': return KeyScan{0x33, false, false};
    case '<': return KeyScan{0x33, false, true};
    case '.': return KeyScan{0x34, false, false};
    case '>': return KeyScan{0x34, false, true};
    case '/': return KeyScan{0x35, false, false};
    case '?': return KeyScan{0x35, false, true};
    case ' ': return KeyScan{0x39, false, false};
    case '\n':
    case '\r': return KeyScan{0x1C, false, false};
    case '\t': return KeyScan{0x0F, false, false};
    case '\b': return KeyScan{0x0E, false, false};
    case 0x1B: return KeyScan{0x01, false, false};
    default: return std::nullopt;
  }
}

std::optional<KeyScan> scan_for_key(const std::string& raw) {
  const std::string trimmed = text::trim(raw);
  if (trimmed.empty()) return std::nullopt;
  if (trimmed.size() == 1) return scan_for_char(trimmed[0]);
  const std::string name = text::to_lower(trimmed);
  if (name == "enter" || name == "return") return KeyScan{0x1C, false, false};
  if (name == "tab") return KeyScan{0x0F, false, false};
  if (name == "esc" || name == "escape") return KeyScan{0x01, false, false};
  if (name == "backspace") return KeyScan{0x0E, false, false};
  if (name == "delete" || name == "del") return KeyScan{0x53, true, false};
  if (name == "insert" || name == "ins") return KeyScan{0x52, true, false};
  if (name == "space") return KeyScan{0x39, false, false};
  if (name == "home") return KeyScan{0x47, true, false};
  if (name == "end") return KeyScan{0x4F, true, false};
  if (name == "left") return KeyScan{0x4B, true, false};
  if (name == "up") return KeyScan{0x48, true, false};
  if (name == "right") return KeyScan{0x4D, true, false};
  if (name == "down") return KeyScan{0x50, true, false};
  if (name == "pageup" || name == "pgup") return KeyScan{0x49, true, false};
  if (name == "pagedown" || name == "pgdn") return KeyScan{0x51, true, false};
  if (name == "ctrl" || name == "control") return KeyScan{0x1D, false, false};
  if (name == "alt") return KeyScan{0x38, false, false};
  if (name == "shift") return KeyScan{0x2A, false, false};
  if (name == "win" || name == "meta" || name == "super") return KeyScan{0x5B, true, false};
  if (name.size() >= 2 && name[0] == 'f') {
    bool digits = true;
    for (std::size_t i = 1; i < name.size(); ++i) {
      if (!std::isdigit(static_cast<unsigned char>(name[i]))) {
        digits = false;
        break;
      }
    }
    if (digits) {
      const int index = std::stoi(name.substr(1));
      if (index >= 1 && index <= 12) {
        static const int kFunction[12] = {0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40,
                                          0x41, 0x42, 0x43, 0x44, 0x57, 0x58};
        return KeyScan{kFunction[index - 1], false, false};
      }
    }
  }
  return std::nullopt;
}

std::string hex_scan(int value) {
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.push_back(kHex[(value >> 4) & 0xF]);
  out.push_back(kHex[value & 0xF]);
  return out;
}

void append_scan(std::vector<std::string>& tokens, const KeyScan& key, bool release) {
  if (key.extended) tokens.push_back("e0");
  tokens.push_back(hex_scan(release ? (key.code | 0x80) : key.code));
}

void send_scancode(const Tools& tools, const std::string& name,
                   const std::vector<std::string>& tokens) {
  std::vector<std::string> args = {"controlvm", name, "keyboardputscancode"};
  args.insert(args.end(), tokens.begin(), tokens.end());
  run_vbox(tools, args, 30000);
}

class VirtualBoxBackend final : public Backend {
 public:
  std::string id() const override { return "virtualbox"; }
  std::string display_key() const override { return "backend.virtualbox"; }
  std::vector<std::string> modes() const override { return {"local"}; }
  bool implemented() const override { return true; }

  bool available(std::string* reason) const override {
    Tools tools;
    return find_tools(&tools, reason);
  }

  std::string version() const override {
    Tools tools;
    if (!find_tools(&tools, nullptr)) return {};
    return probe::file_version_utf8(tools.vbox);
  }

  Capabilities capabilities() const override {
    const bool vnc = vnc_extpack_available();
    Capabilities caps;
    caps.create = true;
    caps.configure = true;
    caps.snapshot = true;
    caps.remote_connect = vnc;
    caps.sandbox_disks = true;
    caps.screenshot = ScreenshotLevel::Full;
    caps.input = vnc ? InputLevel::Full : InputLevel::Keyboard;
    caps.preset_style = "diff-medium";
    caps.extra = Json{{"note", vnc
                                   ? "VNC extension pack detected: VBoxManage lifecycle, "
                                     "snapshots and VDI differencing media; each VM gets "
                                     "a VRDE VNC console on 127.0.0.1 with null "
                                     "authentication, so screenshots, full mouse/keyboard "
                                     "input and remote console info use the shared RFB "
                                     "client. --extra ostype=Ubuntu_64 selects the "
                                     "VirtualBox guest type."
                                   : "No VNC extension pack detected: VBoxManage lifecycle, "
                                     "snapshots and VDI differencing media; screenshots "
                                     "use VBoxManage screenshotpng and keyboard input uses "
                                     "keyboardputstring/keyboardputscancode, with no mouse "
                                     "injection or remote console. Install a VirtualBox "
                                     "extension pack providing the VNC VRDE module and "
                                     "create a new VM to enable loopback VNC. --extra "
                                     "ostype=Ubuntu_64 selects the VirtualBox guest type."},
                    {"vnc_extpack", vnc}};
    return caps;
  }

  PrivilegeLevel required_privilege(const std::string& op) const override {
    (void)op;
    return PrivilegeLevel::None;
  }

  std::string export_format() const override { return "vdi"; }
  bool supports_preset_export() const override { return true; }

  std::string create(const BackendEnv& env, const VmSpec& spec) override {
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VirtualBox is not available: " + reason,
           {{"backend", id()}, {"reason", reason}, {"available", false}});
    }
    if (!spec.iso.empty() &&
        !std::filesystem::is_regular_file(path_from_utf8(spec.iso))) {
      fail(ErrorCode::NotFound, "ISO image not found: " + spec.iso, {{"iso", spec.iso}});
    }

    const std::string ref = text::new_id(12);
    const std::string vbox_name = "vmbridge-" + ref;
    const auto dir = record_dir(env, ref);
    try {
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);
      if (ec) {
        fail(ErrorCode::BackendError, "Cannot create the VirtualBox VM directory",
             {{"path", path_to_utf8(dir)}, {"reason", ec.message()}});
      }
      const std::string ostype = spec.extra.value("ostype", std::string("Other_64"));
      run_vbox(tools, {"createvm", "--name", vbox_name, "--basefolder",
                       absolute_utf8(dir), "--ostype", ostype, "--register"});

      std::string disk_path;
      if (spec.extra.contains("disk_path") && spec.extra["disk_path"].is_string()) {
        disk_path = spec.extra["disk_path"].get<std::string>();
        if (!std::filesystem::is_regular_file(path_from_utf8(disk_path))) {
          fail(ErrorCode::BackendError, "Preset child disk is missing: " + disk_path,
               {{"ref", ref}, {"disk_path", disk_path}});
        }
      } else {
        disk_path = absolute_utf8(dir / vbox_name / "disk.vdi");
        run_vbox(tools, {"createmedium", "disk", "--filename", disk_path, "--size",
                         disk_size_arg(spec.disk_gb), "--format", "VDI"});
      }

      run_vbox(tools, {"storagectl", vbox_name, "--name", "SATA", "--add", "sata",
                       "--controller", "IntelAhci"});
      run_vbox(tools, {"storageattach", vbox_name, "--storagectl", "SATA", "--port", "0",
                       "--device", "0", "--type", "hdd", "--medium", disk_path,
                       "--mtype", "normal"});
      if (!spec.iso.empty()) {
        run_vbox(tools, {"storageattach", vbox_name, "--storagectl", "SATA", "--port",
                         "1", "--device", "0", "--type", "dvddrive", "--medium",
                         spec.iso});
      }

      const std::string net_mode = spec.net == "none" ? "none" : "nat";
      const bool vnc = vnc_extpack_available();
      int vnc_port = 0;
      std::vector<std::string> modify{
          "modifyvm", vbox_name, "--memory", std::to_string(spec.mem_mb), "--cpus",
          std::to_string(spec.cpu), "--vram", "32", "--graphicscontroller", "vmsvga",
          "--nic1", net_mode, "--nictype1", "82540EM", "--boot1",
          spec.iso.empty() ? "disk" : "dvd", "--boot2",
          spec.iso.empty() ? "none" : "disk"};
      if (vnc) {
        // VRDE's VNC module comes from the VNC extension pack. Bind it to
        // loopback only, with the same unauthenticated model as the QEMU and
        // VMware backends. Only add these options when the pack is present:
        // otherwise modifyvm would fail with "No extension pack by the name
        // 'VNC' was found".
        vnc_port = net::pick_free_loopback_port(5900, 5999);
        modify.insert(modify.end(),
                      {"--vrde", "on", "--vrde-extpack", "VNC", "--vrde-port",
                       std::to_string(vnc_port), "--vrde-address", "127.0.0.1",
                       "--vrde-auth-type", "null"});
      }
      run_vbox(tools, modify);

      Json record = Json::object();
      record["ref"] = ref;
      record["name"] = spec.name;
      record["vbox_name"] = vbox_name;
      record["state"] = "off";
      record["disk_path"] = disk_path;
      record["iso"] = spec.iso;
      record["cpu"] = spec.cpu;
      record["mem_mb"] = spec.mem_mb;
      record["disk_gb"] = spec.disk_gb;
      record["net"] = net_mode;
      record["vnc_port"] = vnc_port;  // 0 keeps the native screenshotpng/keyboard path.
      record["ostype"] = ostype;
      record["preset_id"] = spec.preset_id;
      record["vm_dir"] = absolute_utf8(dir / vbox_name);
      record["created_at"] = text::now_iso8601();
      save_record(env, ref, record);
      return ref;
    } catch (...) {
      try {
        run_vbox(tools, {"unregistervm", vbox_name, "--delete"}, 60000);
      } catch (const Error&) {
      }
      std::error_code ignored;
      std::filesystem::remove_all(dir, ignored);
      throw;
    }
  }

  void destroy(const BackendEnv& env, const std::string& ref) override {
    Tools tools;
    const bool ready = find_tools(&tools, nullptr);
    if (std::filesystem::exists(record_dir(env, ref) / "vm.json")) {
      const Json record = load_record(env, ref);
      const std::string name = record.value("vbox_name", std::string());
      if (ready && !name.empty()) {
        try {
          const std::string state = mapped_state(query_state(tools, name));
          if (state == "running" || state == "paused") {
            try {
              run_vbox(tools, {"controlvm", name, "poweroff"}, 60000);
              (void)wait_state(tools, name, "off", 40);
            } catch (const Error&) {
            }
          } else if (state == "saved") {
            try {
              run_vbox(tools, {"discardstate", name}, 60000);
            } catch (const Error&) {
            }
          }
          try {
            run_vbox(tools, {"unregistervm", name, "--delete"}, 120000);
          } catch (const Error&) {
            // The VM may already be unregistered; removal of the directory is
            // still attempted below.
          }
        } catch (const Error&) {
        }
      }
    }
    std::error_code ec;
    std::filesystem::remove_all(record_dir(env, ref), ec);
    if (ec && std::filesystem::exists(record_dir(env, ref))) {
      fail(ErrorCode::BackendError, "Cannot remove the VirtualBox VM directory",
           {{"ref", ref}, {"path", path_to_utf8(record_dir(env, ref))},
            {"reason", ec.message()}});
    }
  }

  void power(const BackendEnv& env, const std::string& ref,
             const std::string& action) override {
    Json record = load_record(env, ref);
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VirtualBox is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    const std::string name = record.value("vbox_name", std::string());
    const std::string current = mapped_state(query_state(tools, name));

    if (action == "start") {
      if (current == "running" || current == "paused" || current == "saved") {
        if (current == "paused") {
          run_vbox(tools, {"controlvm", name, "resume"}, 60000);
        } else if (current == "saved") {
          run_vbox(tools, {"startvm", name, "--type", "headless"}, 120000);
        }
      } else {
        run_vbox(tools, {"startvm", name, "--type", "headless"}, 120000);
      }
      const std::string next = wait_state(tools, name, "running", 80);
      if (next != "running") {
        fail(ErrorCode::BackendError, "VirtualBox VM did not reach the running state",
             {{"ref", ref}, {"state", next}});
      }
      record["state"] = "running";
      save_record(env, ref, record);
      return;
    }

    if (action == "pause") {
      if (current != "running") {
        fail(ErrorCode::Conflict, "The VirtualBox VM is not running",
             {{"ref", ref}, {"state", current}});
      }
      run_vbox(tools, {"controlvm", name, "pause"}, 60000);
      record["state"] = "paused";
      save_record(env, ref, record);
      return;
    }

    if (action == "resume") {
      if (current == "paused") {
        run_vbox(tools, {"controlvm", name, "resume"}, 60000);
      } else if (current == "saved" || current == "off") {
        run_vbox(tools, {"startvm", name, "--type", "headless"}, 120000);
      } else if (current == "running") {
        record["state"] = "running";
        save_record(env, ref, record);
        return;
      } else {
        fail(ErrorCode::Conflict, "The VirtualBox VM cannot be resumed from state " +
                                      current,
             {{"ref", ref}, {"state", current}});
      }
      const std::string next = wait_state(tools, name, "running", 80);
      if (next != "running") {
        fail(ErrorCode::BackendError, "VirtualBox VM did not reach the running state",
             {{"ref", ref}, {"state", next}});
      }
      record["state"] = "running";
      save_record(env, ref, record);
      return;
    }

    if (action == "shutdown") {
      if (current == "running" || current == "paused") {
        if (current == "paused") {
          run_vbox(tools, {"controlvm", name, "resume"}, 60000);
          record["state"] = "running";
        }
        run_vbox(tools, {"controlvm", name, "acpipowerbutton"}, 60000);
      } else if (current == "off") {
        record["state"] = "off";
        save_record(env, ref, record);
      } else {
        fail(ErrorCode::Conflict, "The VirtualBox VM cannot be shut down from state " +
                                      current,
             {{"ref", ref}, {"state", current}});
      }
      return;
    }

    if (action == "stop" || action == "force-stop") {
      if (current == "running" || current == "paused" || current == "starting") {
        run_vbox(tools, {"controlvm", name, "poweroff"}, 60000);
        (void)wait_state(tools, name, "off", 40);
      } else if (current == "saved") {
        run_vbox(tools, {"discardstate", name}, 60000);
      }
      record["state"] = "off";
      save_record(env, ref, record);
      return;
    }

    fail(ErrorCode::InvalidArgument, "Unsupported VirtualBox power action: " + action,
         {{"action", action}});
  }

  VmRuntimeState state(const BackendEnv& env, const std::string& ref) override {
    Json record = load_record(env, ref);
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VirtualBox is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    const std::string name = record.value("vbox_name", std::string());
    const std::string next = mapped_state(query_state(tools, name));
    if (record.value("state", std::string()) != next) {
      record["state"] = next;
      save_record(env, ref, record);
    }
    VmRuntimeState runtime;
    runtime.state = next;
    const int vnc_port = record.value("vnc_port", 0);
    runtime.detail = Json{{"ref", ref},
                          {"vbox_name", name},
                          {"vm_dir", record.value("vm_dir", std::string())},
                          {"vnc_port", vnc_port},
                          {"vnc_available", vnc_port > 0}};
    return runtime;
  }

  void configure(const BackendEnv& env, const std::string& ref,
                 const Json& changes) override {
    Json record = load_record(env, ref);
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VirtualBox is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    const std::string name = record.value("vbox_name", std::string());
    const std::string current = mapped_state(query_state(tools, name));
    if (current != "off") {
      fail(ErrorCode::Conflict, "Power off the VirtualBox VM before configuring it",
           {{"ref", ref}, {"state", current}, {"hint", "vmbridge vm stop " + ref}});
    }
    std::vector<std::string> modify{"modifyvm", name};
    bool need_modify = false;
    for (const auto& [key, value] : changes.items()) {
      if (key == "name" && value.is_string()) {
        record["name"] = value;
      } else if (key == "cpu" && value.is_number_integer()) {
        if (value.get<int>() <= 0) {
          fail(ErrorCode::InvalidArgument, "cpu must be positive",
               {{"cpu", value.get<int>()}});
        }
        modify.insert(modify.end(), {"--cpus", std::to_string(value.get<int>())});
        need_modify = true;
        record["cpu"] = value;
      } else if (key == "mem_mb" && value.is_number_integer()) {
        if (value.get<int>() < 128) {
          fail(ErrorCode::InvalidArgument, "mem_mb must be at least 128",
               {{"mem_mb", value.get<int>()}});
        }
        modify.insert(modify.end(), {"--memory", std::to_string(value.get<int>())});
        need_modify = true;
        record["mem_mb"] = value;
      } else if (key == "disk_gb" && value.is_number_integer()) {
        const int requested = value.get<int>();
        const int old = record.value("disk_gb", 0);
        if (requested <= 0) {
          fail(ErrorCode::InvalidArgument, "disk_gb must be positive",
               {{"disk_gb", requested}});
        }
        if (requested < old) {
          fail(ErrorCode::BackendUnsupported, "VirtualBox disks can grow but not shrink",
               {{"current_gb", old}, {"requested_gb", requested}});
        }
        if (requested > old) {
          run_vbox(tools, {"modifymedium", "disk",
                           record.value("disk_path", std::string()), "--resize",
                           disk_size_arg(requested)}, 120000);
        }
        record["disk_gb"] = requested;
      } else if (key == "net" && value.is_string()) {
        record["net"] = value.get<std::string>() == "none" ? "none" : "nat";
        modify.insert(modify.end(), {"--nic1", record["net"].get<std::string>()});
        need_modify = true;
      } else {
        fail(ErrorCode::BackendUnsupported,
             "VirtualBox backend cannot change '" + key + "'",
             {{"backend", id()}, {"option", key}});
      }
    }
    if (need_modify) run_vbox(tools, modify);
    save_record(env, ref, record);
  }

  // -- snapshots ----------------------------------------------------------
  // VBoxManage snapshot <vm> take/list/restore/delete. Taking a snapshot while
  // running is supported; restoring one is refused by VirtualBox while the VM
  // is running, so map that to a clear CONFLICT before invoking VBoxManage.
  SnapshotInfo snapshot_create(const BackendEnv& env, const std::string& ref,
                               const std::string& name,
                               const std::string& description) override {
    require_valid_snapshot_name(name);
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VirtualBox is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    Json record = load_record(env, ref);
    const std::string vm_name = record.value("vbox_name", std::string());
    const std::vector<VBoxSnapshotEntry> existing = list_vbox_snapshots(tools, vm_name);
    if (find_vbox_snapshot(existing, name) != nullptr) {
      fail(ErrorCode::AlreadyExists, "Snapshot already exists: " + name,
           {{"name", name}, {"ref", ref}});
    }
    const std::string state = mapped_state(query_state(tools, vm_name));
    std::vector<std::string> args{"snapshot", vm_name, "take", name};
    if (!description.empty()) args.push_back("--description=" + description);
    run_vbox(tools, args, 180000);

    Json metadata =
        record.contains("snapshots") && record["snapshots"].is_object()
            ? record["snapshots"]
            : Json::object();
    const std::string created_at = text::now_iso8601();
    metadata[name] = Json{{"description", description},
                          {"created_at", created_at},
                          {"state", state}};
    record["snapshots"] = metadata;
    save_record(env, ref, record);

    SnapshotInfo info;
    info.name = name;
    info.description = description;
    info.created_at = created_at;
    info.state = state;
    return info;
  }

  std::vector<SnapshotInfo> snapshot_list(const BackendEnv& env,
                                          const std::string& ref) override {
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VirtualBox is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    const Json record = load_record(env, ref);
    const std::vector<VBoxSnapshotEntry> entries =
        list_vbox_snapshots(tools, record.value("vbox_name", std::string()));
    const Json metadata =
        record.contains("snapshots") && record["snapshots"].is_object()
            ? record["snapshots"]
            : Json::object();
    std::vector<SnapshotInfo> out;
    for (const auto& entry : entries) {
      SnapshotInfo info;
      info.name = entry.name;
      info.description = entry.description;
      if (metadata.contains(entry.name) && metadata[entry.name].is_object()) {
        const Json& meta = metadata[entry.name];
        const std::string meta_description = meta.value("description", std::string());
        if (!meta_description.empty() || info.description.empty()) {
          info.description = meta_description;
        }
        info.created_at = meta.value("created_at", std::string());
        info.state = meta.value("state", std::string());
      }
      if (!entry.uuid.empty()) info.extra["uuid"] = entry.uuid;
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
      fail(ErrorCode::BackendUnavailable, "VirtualBox is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    Json record = load_record(env, ref);
    const std::string vm_name = record.value("vbox_name", std::string());
    const std::vector<VBoxSnapshotEntry> entries = list_vbox_snapshots(tools, vm_name);
    const VBoxSnapshotEntry* entry = find_vbox_snapshot(entries, name);
    if (entry == nullptr) {
      fail(ErrorCode::NotFound, "Snapshot not found: " + name,
           {{"name", name}, {"ref", ref}});
    }
    const std::string current = mapped_state(query_state(tools, vm_name));
    if (current == "running" || current == "paused") {
      fail(ErrorCode::Conflict,
           "Stop the VirtualBox VM before restoring a snapshot",
           {{"ref", ref}, {"state", current}, {"hint", "vmbridge vm stop " + ref}});
    }
    run_vbox(tools, {"snapshot", vm_name, "restore", name}, 300000);
    (void)state(env, ref);

    SnapshotInfo info;
    info.name = name;
    info.description = entry->description;
    if (record.contains("snapshots") && record["snapshots"].is_object() &&
        record["snapshots"].contains(name) && record["snapshots"][name].is_object()) {
      const Json& meta = record["snapshots"][name];
      const std::string meta_description = meta.value("description", std::string());
      if (!meta_description.empty() || info.description.empty()) {
        info.description = meta_description;
      }
      info.created_at = meta.value("created_at", std::string());
      info.state = meta.value("state", std::string());
    }
    if (!entry->uuid.empty()) info.extra["uuid"] = entry->uuid;
    return info;
  }

  void snapshot_delete(const BackendEnv& env, const std::string& ref,
                       const std::string& name) override {
    require_valid_snapshot_name(name);
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VirtualBox is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    Json record = load_record(env, ref);
    const std::string vm_name = record.value("vbox_name", std::string());
    const std::vector<VBoxSnapshotEntry> entries = list_vbox_snapshots(tools, vm_name);
    if (find_vbox_snapshot(entries, name) == nullptr) {
      fail(ErrorCode::NotFound, "Snapshot not found: " + name,
           {{"name", name}, {"ref", ref}});
    }
    run_vbox(tools, {"snapshot", vm_name, "delete", name}, 300000);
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
      fail(ErrorCode::BackendUnavailable, "VirtualBox is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    if (!std::filesystem::is_regular_file(path_from_utf8(parent_path_utf8))) {
      fail(ErrorCode::PresetIntegrityFailed,
           "Parent disk for the VirtualBox differencing medium is missing",
           {{"parent", parent_path_utf8}});
    }
    std::error_code ec;
    std::filesystem::create_directories(path_from_utf8(child_path_utf8).parent_path(), ec);
    const std::string parent_ext =
        text::to_lower(path_from_utf8(parent_path_utf8).extension().string());
    if (parent_ext != ".vdi") {
      fail(ErrorCode::BackendUnsupported,
           "VirtualBox differencing media need a VDI parent image",
           {{"backend", id()}, {"parent", parent_path_utf8}});
    }
    run_vbox(tools, {"createmedium", "disk", "--filename", absolute_utf8(path_from_utf8(child_path_utf8)),
                     "--diffparent", absolute_utf8(path_from_utf8(parent_path_utf8)),
                     "--format", "VDI"});
    return child_path_utf8;
  }

  void export_disk(const BackendEnv& env, const std::string& ref,
                   const std::string& target_path_utf8) override {
    (void)env;
    Tools tools;
    std::string reason;
    if (!find_tools(&tools, &reason)) {
      fail(ErrorCode::BackendUnavailable, "VirtualBox is not available: " + reason,
           {{"backend", id()}, {"reason", reason}});
    }
    const Json record = load_record(env, ref);
    const std::string disk = record.value("disk_path", std::string());
    const std::string temporary = target_path_utf8 + ".vdi";
    run_vbox(tools, {"clonemedium", disk, temporary, "--format", "VDI"}, 600000);
    std::error_code ec;
    std::filesystem::create_directories(path_from_utf8(target_path_utf8).parent_path(), ec);
    std::filesystem::copy_file(path_from_utf8(temporary),
                               path_from_utf8(target_path_utf8),
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
      fail(ErrorCode::BackendError, "Cannot export the VirtualBox disk",
           {{"disk", disk}, {"target", target_path_utf8}, {"reason", ec.message()}});
    }
    try {
      run_vbox(tools, {"closemedium", "disk", temporary, "--delete"}, 60000);
    } catch (const Error&) {
      std::error_code remove_ec;
      std::filesystem::remove(path_from_utf8(temporary), remove_ec);
    }
    // The clone still carries the source disk's UUID. The exported preset is a
    // new medium, so give it a fresh UUID before VirtualBox ever registers it as
    // a differencing parent (otherwise a second VM from this preset fails with
    // "hard disk ... with UUID ... already exists").
    run_vbox(tools, {"internalcommands", "sethduuid", target_path_utf8}, 60000);
  }

  bool supports_screen() const override { return true; }

  rfb::ScreenFrame screenshot(const BackendEnv& env, const std::string& ref) override {
    const Json record = load_record(env, ref);
    Tools tools;
    if (!find_tools(&tools, nullptr)) {
      fail(ErrorCode::BackendUnavailable, "VirtualBox is not available",
           {{"backend", id()}});
    }
    const std::string name = record.value("vbox_name", std::string());
    if (mapped_state(query_state(tools, name)) != "running") {
      fail(ErrorCode::Conflict, "The VirtualBox VM is not running", {{"ref", ref}});
    }
    const int vnc_port = record.value("vnc_port", 0);
    if (vnc_port > 0) {
      // The VRDE listener can trail the VM's "running" state slightly, so retry
      // the RFB connection for a few seconds before reporting a capture error.
      return vnc::capture(vnc_port, 20, 5000);
    }
    const auto path = record_dir(env, ref) / ("screenshot-" + text::new_id(8) + ".png");
    bool captured = false;
    std::string last_stderr;
    // The VM is "running" before the virtual VGA has a mode. In that short
    // window VBoxManage reports "Unsupported resolution ... 0x0"; wait for the
    // display and retry instead of surfacing a transient firmware-stage error.
    for (int attempt = 0; attempt < 60; ++attempt) {
      std::error_code stale_ec;
      std::filesystem::remove(path, stale_ec);
      try {
        run_vbox(tools, {"controlvm", name, "screenshotpng", path_to_utf8(path)}, 30000);
        captured = true;
        break;
      } catch (const Error& error) {
        last_stderr = error.extra().value("stderr", std::string());
        if (last_stderr.find("Unsupported resolution") == std::string::npos &&
            last_stderr.find("0x0") == std::string::npos) {
          throw;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
      }
    }
    if (!captured) {
      fail(ErrorCode::BackendError,
           "VirtualBox virtual display did not produce a screenshot resolution in time",
           {{"backend", id()}, {"stderr", last_stderr}});
    }
    try {
      rfb::ScreenFrame frame = png::read_png(path);
      std::error_code ec;
      std::filesystem::remove(path, ec);
      return frame;
    } catch (...) {
      std::error_code ec;
      std::filesystem::remove(path, ec);
      throw;
    }
  }

  void send_input(const BackendEnv& env, const std::string& ref,
                  const InputEvent& event) override {
    const Json record = load_record(env, ref);
    Tools tools;
    if (!find_tools(&tools, nullptr)) {
      fail(ErrorCode::BackendUnavailable, "VirtualBox is not available",
           {{"backend", id()}});
    }
    const std::string name = record.value("vbox_name", std::string());
    if (mapped_state(query_state(tools, name)) != "running") {
      fail(ErrorCode::Conflict, "The VirtualBox VM is not running", {{"ref", ref}});
    }
    const int vnc_port = record.value("vnc_port", 0);
    if (vnc_port > 0) {
      vnc::send_input(vnc_port, event, 5, 5000);
      return;
    }
    switch (event.kind) {
      case InputEvent::Kind::Text:
        if (!event.text.empty()) {
          run_vbox(tools, {"controlvm", name, "keyboardputstring", event.text}, 30000);
        }
        return;
      case InputEvent::Kind::Key: {
        const auto key = scan_for_key(event.key);
        if (!key.has_value()) {
          fail(ErrorCode::InvalidArgument, "Unknown key name: " + event.key,
               {{"key", event.key}});
        }
        std::vector<std::string> tokens;
        if (key->shift) tokens.push_back("2a");
        append_scan(tokens, *key, false);
        append_scan(tokens, *key, true);
        if (key->shift) tokens.push_back("aa");
        send_scancode(tools, name, tokens);
        return;
      }
      case InputEvent::Kind::Combo: {
        const auto parts = rfb::parse_combo(event.combo);
        if (!parts.has_value()) {
          fail(ErrorCode::InvalidArgument, "Invalid key combo: " + event.combo,
               {{"combo", event.combo}});
        }
        std::vector<KeyScan> modifiers;
        for (const auto& raw : parts->modifiers) {
          const auto modifier = scan_for_key(raw);
          if (!modifier.has_value()) {
            fail(ErrorCode::InvalidArgument, "Unknown modifier in combo: " + raw,
                 {{"combo", event.combo}});
          }
          modifiers.push_back(*modifier);
        }
        const auto key = scan_for_key(parts->key);
        if (!key.has_value()) {
          fail(ErrorCode::InvalidArgument, "Unknown key in combo: " + parts->key,
               {{"combo", event.combo}});
        }
        const bool has_shift = std::any_of(modifiers.begin(), modifiers.end(),
                                           [](const KeyScan& m) { return m.code == 0x2A; });
        if (key->shift && !has_shift) modifiers.push_back(KeyScan{0x2A, false, false});
        std::vector<std::string> tokens;
        for (const auto& modifier : modifiers) append_scan(tokens, modifier, false);
        append_scan(tokens, *key, false);
        append_scan(tokens, *key, true);
        for (auto it = modifiers.rbegin(); it != modifiers.rend(); ++it) {
          append_scan(tokens, *it, true);
        }
        send_scancode(tools, name, tokens);
        return;
      }
      case InputEvent::Kind::Move:
      case InputEvent::Kind::Click:
      case InputEvent::Kind::Wheel:
        fail(ErrorCode::BackendUnsupported,
             "VirtualBox mouse injection needs the VNC extension pack or Guest Additions; "
             "this backend exposes keyboard input only",
             {{"backend", id()}, {"capability", "input"}, {"level", "keyboard"}});
    }
  }

  Json connect_info(const BackendEnv& env, const std::string& ref) override {
    const Json record = load_record(env, ref);
    const int vnc_port = record.value("vnc_port", 0);
    if (vnc_port <= 0) {
      fail(ErrorCode::BackendUnsupported,
           "This VirtualBox VM has no remote console: it was created without the VNC "
           "extension pack, so VRDE VNC is not configured. Install the VNC extension "
           "pack and create a new VM to enable a loopback VNC console.",
           {{"backend", id()},
            {"hint", "use screen capture and keyboard input; existing VMs keep their "
                     "native VBoxManage configuration"}});
    }
    Tools tools;
    bool running = false;
    if (find_tools(&tools, nullptr)) {
      const std::string current =
          mapped_state(query_state(tools, record.value("vbox_name", std::string())));
      running = current == "running" || current == "paused";
    }
    return vnc::connect_info(
        vnc_port, running,
        "VirtualBox VRDE VNC is bound to loopback with no password (null "
        "authentication); use a local VNC viewer.");
  }

 private:
  // Run VBoxManage list extpacks at most once per backend instance (the
  // registry keeps one instance for the lifetime of the process) and reuse the
  // answer, so repeated capabilities()/describe() calls stay cheap. Any probe
  // failure degrades honestly to the native screenshotpng/keyboard-only path.
  bool vnc_extpack_available() const {
    if (!vnc_probed_) {
      vnc_probed_ = true;
      Tools tools;
      if (find_tools(&tools, nullptr)) {
        try {
          vnc_extpack_ = vbox::has_vnc_extpack(run_vbox(tools, {"list", "extpacks"}, 5000));
        } catch (const Error&) {
          vnc_extpack_ = false;
        }
      }
    }
    return vnc_extpack_;
  }

  mutable bool vnc_probed_ = false;
  mutable bool vnc_extpack_ = false;
};

}  // namespace

std::unique_ptr<Backend> make_virtualbox_backend() {
  return std::make_unique<VirtualBoxBackend>();
}

}  // namespace vmb
