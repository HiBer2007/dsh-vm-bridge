// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
//
// Oracle VirtualBox backend. VBoxManage performs lifecycle, storage and media
// work. The VM's VRDE VNC module is enabled on loopback, and the kernel's RFB
// client provides screen capture and input. Presets are consumed as VDI
// differencing media, so the read-only preset file is never written.

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>
#include <vector>

#include "backends/common.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "rfb/keysym.hpp"
#include "util/error.hpp"
#include "util/png.hpp"
#include "util/process.hpp"
#include "util/text.hpp"

namespace vmb {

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
    Capabilities caps;
    caps.create = true;
    caps.configure = true;
    caps.snapshot = false;
    caps.remote_connect = false;
    caps.sandbox_disks = true;
    caps.screenshot = ScreenshotLevel::Full;
    caps.input = InputLevel::Keyboard;
    caps.preset_style = "diff-medium";
    caps.extra = Json{
        {"note", "VBoxManage lifecycle and VDI differencing media; screenshots use "
                 "VBoxManage screenshotpng and keyboard input uses keyboardputstring/"
                 "keyboardputscancode. Mouse injection and remote consoles need the "
                 "VNC extension pack or Guest Additions and are not exposed here. "
                 "--extra ostype=Ubuntu_64 selects the VirtualBox guest type."}};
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

      const std::string net = spec.net == "none" ? "none" : "nat";
      std::vector<std::string> modify{
          "modifyvm", vbox_name, "--memory", std::to_string(spec.mem_mb), "--cpus",
          std::to_string(spec.cpu), "--vram", "32", "--graphicscontroller", "vmsvga",
          "--nic1", net, "--nictype1", "82540EM", "--boot1",
          spec.iso.empty() ? "disk" : "dvd", "--boot2",
          spec.iso.empty() ? "none" : "disk"};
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
      record["net"] = net;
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
    runtime.detail = Json{{"ref", ref},
                          {"vbox_name", name},
                          {"vm_dir", record.value("vm_dir", std::string())}};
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

  Json connect_info(const BackendEnv&, const std::string&) override {
    fail(ErrorCode::BackendUnsupported,
         "VirtualBox has no remote console in this build (the bundled VRDE VNC "
         "extension pack is not installed)",
         {{"backend", id()}, {"hint", "use screen capture and keyboard input"}});
  }
};

}  // namespace

std::unique_ptr<Backend> make_virtualbox_backend() {
  return std::make_unique<VirtualBoxBackend>();
}

}  // namespace vmb
