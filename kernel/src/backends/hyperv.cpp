// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
//
// Hyper-V backend. The Hyper-V PowerShell module is the control plane: every
// operation is a short script that returns one JSON object. A configured
// hyperv.endpoint wraps the same script in Invoke-Command (PowerShell
// remoting), so local and remote hosts share one implementation.
//
// Screen capture and input injection are not exposed by Hyper-V for arbitrary
// guests, so those capabilities are declared as none. The Hyper-V console is
// offered through vmconnect via connect_info.

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "backends/common.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "util/error.hpp"
#include "util/process.hpp"
#include "util/text.hpp"

namespace vmb {

namespace {

std::string base64_encode(const unsigned char* data, std::size_t size) {
  static const char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((size + 2) / 3) * 4);
  std::size_t index = 0;
  while (index + 2 < size) {
    const std::uint32_t block = (static_cast<std::uint32_t>(data[index]) << 16) |
                                (static_cast<std::uint32_t>(data[index + 1]) << 8) |
                                static_cast<std::uint32_t>(data[index + 2]);
    out.push_back(kAlphabet[(block >> 18) & 0x3F]);
    out.push_back(kAlphabet[(block >> 12) & 0x3F]);
    out.push_back(kAlphabet[(block >> 6) & 0x3F]);
    out.push_back(kAlphabet[block & 0x3F]);
    index += 3;
  }
  if (index < size) {
    std::uint32_t block = static_cast<std::uint32_t>(data[index]) << 16;
    if (index + 1 < size) block |= static_cast<std::uint32_t>(data[index + 1]) << 8;
    out.push_back(kAlphabet[(block >> 18) & 0x3F]);
    out.push_back(kAlphabet[(block >> 12) & 0x3F]);
    out.push_back(index + 1 < size ? kAlphabet[(block >> 6) & 0x3F] : '=');
    out.push_back('=');
  }
  return out;
}

std::string base64_utf16le(const std::string& utf8) {
  const std::wstring wide = text::to_wide(utf8);
  std::vector<unsigned char> bytes(wide.size() * 2);
  if (!wide.empty()) {
    std::memcpy(bytes.data(), wide.data(), bytes.size());
  }
  return base64_encode(bytes.data(), bytes.size());
}

std::string base64_bytes(const std::string& text) {
  return base64_encode(reinterpret_cast<const unsigned char*>(text.data()), text.size());
}

std::string ps_quote(const std::string& value) {
  std::string out = "'";
  for (const char c : value) {
    if (c == '\'') out += "''";
    else out.push_back(c);
  }
  out.push_back('\'');
  return out;
}

std::string powershell_path() {
  const std::string override_path = probe::environment_utf8(L"VMBRIDGE_POWERSHELL");
  if (!override_path.empty()) return override_path;
  const std::string root = probe::environment_utf8(L"SystemRoot");
  return (root.empty() ? std::string("C:\\Windows") : root) +
         "\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
}

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

Json parse_json_output(const std::string& stdout_text) {
  const std::string text = text::trim(stdout_text);
  if (text.empty()) {
    fail(ErrorCode::BackendError, "PowerShell returned no JSON output");
  }
  try {
    return Json::parse(text);
  } catch (...) {
    // Some hosts prepend a BOM or a warning line; take the last JSON-looking line.
    std::istringstream lines(text);
    std::string line;
    std::string last;
    while (std::getline(lines, line)) {
      line = text::trim(line);
      if (!line.empty() && (line.front() == '{' || line.front() == '[')) last = line;
    }
    if (!last.empty()) {
      try {
        return Json::parse(last);
      } catch (...) {
      }
    }
  }
  fail(ErrorCode::BackendError, "PowerShell returned malformed JSON",
       {{"stdout", stdout_text}});
}

std::filesystem::path record_dir(const BackendEnv& env, const std::string& ref) {
  return env.paths->images_dir / "hyperv" / ref;
}

std::string absolute_utf8(const std::filesystem::path& path) {
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(path, ec);
  return path_to_utf8(ec ? path : absolute);
}

Json load_record(const BackendEnv& env, const std::string& ref) {
  const auto path = record_dir(env, ref) / "vm.json";
  const std::string text = read_file(path);
  if (text.empty()) {
    fail(ErrorCode::BackendError, "Hyper-V VM record is missing: " + ref,
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  try {
    const Json document = Json::parse(text);
    if (!document.is_object()) throw std::runtime_error("not an object");
    return document;
  } catch (const std::exception&) {
    fail(ErrorCode::BackendError, "Hyper-V VM record is corrupt: " + ref, {{"ref", ref}});
  }
}

void save_record(const BackendEnv& env, const std::string& ref, Json& document) {
  const auto path = record_dir(env, ref) / "vm.json";
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    fail(ErrorCode::BackendError, "Cannot write the Hyper-V VM record",
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  document["updated_at"] = text::now_iso8601();
  out << document.dump(2);
}

void run_hyperv(const BackendEnv& env, const std::string& body, int timeout_ms,
                const char* what, Json* result = nullptr) {
  std::string script =
      "$ErrorActionPreference = 'Stop'\n"
      "$ProgressPreference = 'SilentlyContinue'\n"
      "try {\n" + body + "\n} catch {\n"
      "  @{ ok = $false; error = $_.Exception.Message } | ConvertTo-Json -Compress\n"
      "}\n";

  const std::string endpoint =
      env.store != nullptr ? env.store->meta_get("hyperv.endpoint") : std::string();
  std::string wrapper = script;
  if (!endpoint.empty()) {
    const std::string inner = base64_bytes(script);
    wrapper =
        "$ErrorActionPreference = 'Stop'\n"
        "try {\n"
        "  Invoke-Command -ComputerName " + ps_quote(endpoint) +
        " -ScriptBlock { param($s) Invoke-Expression ([Text.Encoding]::UTF8.GetString("
        "[Convert]::FromBase64String($s))) } -ArgumentList " + ps_quote(inner) + "\n"
        "} catch {\n"
        "  @{ ok = $false; error = $_.Exception.Message } | ConvertTo-Json -Compress\n"
        "}\n";
  }

  const std::string encoded = base64_utf16le(wrapper);
  const std::string command_line =
      quote_argument(powershell_path()) +
      " -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand " +
      encoded;
  const ProcessResult process = run_process(command_line, {}, {}, timeout_ms);
  if (!process.launched) {
    fail(ErrorCode::BackendError,
         std::string("Could not start PowerShell for ") + what + " (Win32 error " +
             std::to_string(process.last_error) + ")",
         {{"last_error", process.last_error}});
  }
  if (process.timed_out) {
    fail(ErrorCode::BackendError, std::string("PowerShell timed out during ") + what);
  }
  const std::string stdout_text = text::from_ansi(process.stdout_text);
  const Json parsed = parse_json_output(stdout_text);
  if (!parsed.is_object() || !parsed.value("ok", false)) {
    const std::string message =
        parsed.is_object() ? parsed.value("error", std::string("Hyper-V command failed"))
                           : std::string("Hyper-V command failed");
    fail(ErrorCode::BackendError, std::string("Hyper-V ") + what + ": " + message,
         {{"backend", "hyperv"},
          {"stderr", text::from_ansi(process.stderr_text)},
          {"stdout", stdout_text}});
  }
  if (result != nullptr) *result = parsed;
}

std::string state_from_vm(const BackendEnv& env, const std::string& hyperv_name) {
  const std::string body =
      "  $vm = Get-VM -Name " + ps_quote(hyperv_name) + " -ErrorAction Stop\n"
      "  @{ ok = $true; state = $vm.State.ToString() } | ConvertTo-Json -Compress\n";
  Json result;
  run_hyperv(env, body, 60000, "state", &result);
  return result.value("state", std::string("Unknown"));
}

std::string mapped_state(const std::string& raw) {
  if (raw == "Running" || raw == "Starting" || raw == "Stopping" ||
      raw == "Resetting" || raw == "Snapshotting") {
    return "running";
  }
  if (raw == "Paused") return "paused";
  if (raw == "Saved") return "saved";
  if (raw == "Off") return "off";
  return "unknown";
}

std::string wait_state(const BackendEnv& env, const std::string& name,
                       const std::string& expected, int attempts) {
  std::string last;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    last = mapped_state(state_from_vm(env, name));
    if (last == expected) return last;
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  return last;
}

bool local_service_available() { return probe::service_running(L"vmms"); }

class HyperVBackend final : public Backend {
 public:
  std::string id() const override { return "hyperv"; }
  std::string display_key() const override { return "backend.hyperv"; }
  std::vector<std::string> modes() const override { return {"local", "remote"}; }
  bool implemented() const override { return true; }

  bool available(std::string* reason) const override {
    const std::string endpoint =
        env_.store != nullptr ? env_.store->meta_get("hyperv.endpoint") : std::string();
    if (!endpoint.empty()) {
      if (reason != nullptr) reason->clear();
      return true;
    }
    if (local_service_available()) {
      if (reason != nullptr) reason->clear();
      return true;
    }
    if (reason != nullptr) {
      *reason =
          "Hyper-V Virtual Machine Management service (vmms) is not running; enable "
          "Hyper-V or configure a remote endpoint with `vmbridge setup --backend hyperv "
          "--endpoint <host>`";
    }
    return false;
  }

  std::string version() const override { return "windows"; }

  Capabilities capabilities() const override {
    Capabilities caps;
    caps.create = true;
    caps.configure = true;
    caps.snapshot = false;
    caps.remote_connect = true;
    caps.sandbox_disks = true;
    caps.screenshot = ScreenshotLevel::None;
    caps.input = InputLevel::None;
    caps.preset_style = "vhdx-parent";
    caps.extra = Json{
        {"note", "Hyper-V PowerShell module over local WinRM/vmms; no native screen "
                 "capture or input API (use vmconnect), presets are VHDX differencing "
                 "disks, --extra gen2 builds a generation-2 VM, --extra switch=<name> "
                 "selects a virtual switch"}};
    return caps;
  }

  PrivilegeLevel required_privilege(const std::string& op) const override {
    (void)op;
    return PrivilegeLevel::Admin;
  }

  std::string privilege_reason(const std::string& op) const override {
    (void)op;
    return "Hyper-V WMI, VHDX differencing and vmms operations require an elevated "
           "administrator token";
  }

  std::string export_format() const override { return "vhdx"; }
  bool supports_preset_export() const override { return true; }

  std::string create(const BackendEnv& env, const VmSpec& spec) override {
    std::string reason;
    if (!available(&reason)) {
      fail(ErrorCode::BackendUnavailable, "Hyper-V is not available: " + reason,
           {{"backend", id()}, {"reason", reason}, {"available", false}});
    }
    if (!spec.iso.empty() &&
        !std::filesystem::is_regular_file(path_from_utf8(spec.iso))) {
      fail(ErrorCode::NotFound, "ISO image not found: " + spec.iso, {{"iso", spec.iso}});
    }
    const std::string ref = text::new_id(12);
    const std::string hyperv_name = "vmbridge-" + ref;
    const auto dir = record_dir(env, ref);
    const auto vm_files = dir / "vm";
    try {
      std::error_code ec;
      std::filesystem::create_directories(vm_files, ec);
      if (ec) {
        fail(ErrorCode::BackendError, "Cannot create the Hyper-V VM directory",
             {{"path", path_to_utf8(vm_files)}, {"reason", ec.message()}});
      }

      std::string disk_path;
      const bool preset_disk = spec.extra.contains("disk_path") &&
                               spec.extra["disk_path"].is_string();
      if (preset_disk) {
        disk_path = spec.extra["disk_path"].get<std::string>();
        if (!std::filesystem::is_regular_file(path_from_utf8(disk_path))) {
          fail(ErrorCode::BackendError, "Preset child disk is missing: " + disk_path,
               {{"ref", ref}, {"disk_path", disk_path}});
        }
      } else {
        disk_path = absolute_utf8(dir / "disk.vhdx");
      }
      const bool gen2 = spec.extra.value("gen2", false);
      const std::string switch_name =
          spec.extra.value("switch", std::string("Default Switch"));
      const std::string ostype_note = spec.extra.value("guest_os", std::string());
      std::ostringstream body;
      body << "  $name = " << ps_quote(hyperv_name) << "\n";
      body << "  $vmDir = " << ps_quote(absolute_utf8(vm_files)) << "\n";
      body << "  $disk = " << ps_quote(disk_path) << "\n";
      body << "  $iso = " << ps_quote(spec.iso) << "\n";
      body << "  $switch = " << ps_quote(switch_name) << "\n";
      if (!preset_disk) {
        body << "  New-VHD -Path $disk -SizeBytes " << (static_cast<long long>(spec.disk_gb) * 1024LL * 1024LL * 1024LL)
             << " -Dynamic | Out-Null\n";
      }
      body << "  $net = " << ps_quote(spec.net == "none" ? "none" : "nat") << "\n";
      body << "  $vmArgs = @{ Name = $name; Path = $vmDir; MemoryStartupBytes = "
           << (static_cast<long long>(spec.mem_mb) * 1024LL * 1024LL)
           << "; Generation = " << (gen2 ? 2 : 1) << "; NoVHD = $true }\n";
      body << "  if ($net -ne 'none') {\n"
              "    $sw = Get-VMSwitch -Name $switch -ErrorAction SilentlyContinue\n"
              "    if ($null -eq $sw) { throw \"virtual switch '$switch' was not found\" }\n"
              "    $vmArgs.SwitchName = $sw.Name\n"
              "  }\n";
      body << "  New-VM @vmArgs | Out-Null\n";
      body << "  Add-VMHardDiskDrive -VMName $name -Path $disk\n";
      body << "  if ($iso -ne '') {\n"
              "    $dvd = Add-VMDvdDrive -VMName $name -Path $iso\n"
              "    if (" << (gen2 ? "$true" : "$false") << ") {\n"
              "      Set-VMFirmware -VMName $name -FirstBootDevice $dvd -EnableSecureBoot Off\n"
              "    }\n"
              "  }\n";
      body << "  if (" << (spec.cpu > 0 ? spec.cpu : 1) << " -gt 1) { Set-VM -Name $name -ProcessorCount "
           << (spec.cpu > 0 ? spec.cpu : 1) << " }\n";
      body << "  if (" << (ostype_note.empty() ? std::string("$false") : std::string("$true"))
           << ") { Set-VM -Name $name -Notes " << ps_quote(ostype_note) << " }\n";
      body << "  @{ ok = $true; name = $name; state = (Get-VM -Name $name).State.ToString() } | ConvertTo-Json -Compress\n";
      Json result;
      run_hyperv(env, body.str(), 120000, "create", &result);

      Json record = Json::object();
      record["ref"] = ref;
      record["name"] = spec.name;
      record["hyperv_name"] = hyperv_name;
      record["state"] = mapped_state(result.value("state", std::string("Off")));
      record["disk_path"] = disk_path;
      record["iso"] = spec.iso;
      record["cpu"] = spec.cpu;
      record["mem_mb"] = spec.mem_mb;
      record["disk_gb"] = spec.disk_gb;
      record["net"] = spec.net == "none" ? "none" : "nat";
      record["gen"] = gen2 ? 2 : 1;
      record["switch"] = switch_name;
      record["preset_id"] = spec.preset_id;
      record["vm_dir"] = absolute_utf8(vm_files);
      record["created_at"] = text::now_iso8601();
      save_record(env, ref, record);
      return ref;
    } catch (...) {
      try {
        run_hyperv(env, "  Remove-VM -Name " + ps_quote(hyperv_name) + " -Force -ErrorAction SilentlyContinue\n  @{ ok = $true } | ConvertTo-Json -Compress\n",
                   60000, "create cleanup");
      } catch (const Error&) {
      }
      std::error_code ignored;
      std::filesystem::remove_all(dir, ignored);
      throw;
    }
  }

  void destroy(const BackendEnv& env, const std::string& ref) override {
    if (std::filesystem::exists(record_dir(env, ref) / "vm.json")) {
      const Json record = load_record(env, ref);
      const std::string name = record.value("hyperv_name", std::string());
      if (!name.empty()) {
        std::ostringstream body;
        body << "  $vm = Get-VM -Name " << ps_quote(name) << " -ErrorAction SilentlyContinue\n"
                "  if ($null -ne $vm) {\n"
                "    if ($vm.State -ne 'Off') { Stop-VM -Name " << ps_quote(name) << " -TurnOff -Force -ErrorAction SilentlyContinue }\n"
                "    Remove-VM -Name " << ps_quote(name) << " -Force\n"
                "  }\n"
                "  @{ ok = $true } | ConvertTo-Json -Compress\n";
        try {
          run_hyperv(env, body.str(), 120000, "destroy");
        } catch (const Error&) {
        }
      }
    }
    std::error_code ec;
    std::filesystem::remove_all(record_dir(env, ref), ec);
    if (ec && std::filesystem::exists(record_dir(env, ref))) {
      fail(ErrorCode::BackendError, "Cannot remove the Hyper-V VM directory",
           {{"ref", ref}, {"path", path_to_utf8(record_dir(env, ref))},
            {"reason", ec.message()}});
    }
  }

  void power(const BackendEnv& env, const std::string& ref,
             const std::string& action) override {
    Json record = load_record(env, ref);
    const std::string name = record.value("hyperv_name", std::string());
    const std::string current = mapped_state(state_from_vm(env, name));
    std::string body;
    if (action == "start" || (action == "resume" && current == "off")) {
      if (current == "running") {
        record["state"] = current;
        save_record(env, ref, record);
        return;
      }
      if (current == "paused") {
        body = "  Resume-VM -Name " + ps_quote(name) +
               " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
      } else {
        body = "  Start-VM -Name " + ps_quote(name) +
               " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
      }
    } else if (action == "pause") {
      if (current != "running") {
        fail(ErrorCode::Conflict, "The Hyper-V VM is not running",
             {{"ref", ref}, {"state", current}});
      }
      body = "  Suspend-VM -Name " + ps_quote(name) +
             " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
    } else if (action == "resume") {
      if (current == "paused") {
        body = "  Resume-VM -Name " + ps_quote(name) +
               " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
      } else if (current == "saved") {
        body = "  Start-VM -Name " + ps_quote(name) +
               " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
      } else if (current == "running") {
        record["state"] = "running";
        save_record(env, ref, record);
        return;
      } else {
        fail(ErrorCode::Conflict, "The Hyper-V VM cannot be resumed from state " + current,
             {{"ref", ref}, {"state", current}});
      }
    } else if (action == "shutdown") {
      if (current == "off") {
        record["state"] = "off";
        save_record(env, ref, record);
        return;
      }
      if (current == "saved") {
        fail(ErrorCode::Conflict, "A saved Hyper-V VM has no running guest to shut down",
             {{"ref", ref}, {"state", current}});
      }
      if (current == "paused") {
        run_hyperv(env, "  Resume-VM -Name " + ps_quote(name) +
                            " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n",
                   60000, "shutdown resume");
      }
      body = "  Stop-VM -Name " + ps_quote(name) +
             " -Force -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
    } else if (action == "stop" || action == "force-stop") {
      if (current == "saved") {
        body = "  Start-VM -Name " + ps_quote(name) +
               " -ErrorAction Stop\n  Start-Sleep -Milliseconds 500\n  Stop-VM -Name " +
               ps_quote(name) +
               " -TurnOff -Force -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
      } else if (current == "running" || current == "paused") {
        body = "  Stop-VM -Name " + ps_quote(name) +
               " -TurnOff -Force -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
      } else {
        record["state"] = "off";
        save_record(env, ref, record);
        return;
      }
    } else {
      fail(ErrorCode::InvalidArgument, "Unsupported Hyper-V power action: " + action,
           {{"action", action}});
    }
    run_hyperv(env, body, 120000, "power");
    const std::string expected =
        action == "shutdown" || action == "stop" || action == "force-stop"
            ? "off"
            : action == "pause" ? "paused" : "running";
    (void)wait_state(env, name, expected, 60);
    record["state"] = mapped_state(state_from_vm(env, name));
    save_record(env, ref, record);
  }

  VmRuntimeState state(const BackendEnv& env, const std::string& ref) override {
    Json record = load_record(env, ref);
    const std::string name = record.value("hyperv_name", std::string());
    const std::string next = mapped_state(state_from_vm(env, name));
    if (record.value("state", std::string()) != next) {
      record["state"] = next;
      save_record(env, ref, record);
    }
    VmRuntimeState runtime;
    runtime.state = next;
    runtime.detail = Json{{"ref", ref}, {"hyperv_name", name}};
    return runtime;
  }

  void configure(const BackendEnv& env, const std::string& ref,
                 const Json& changes) override {
    Json record = load_record(env, ref);
    const std::string name = record.value("hyperv_name", std::string());
    const std::string current = mapped_state(state_from_vm(env, name));
    if (current != "off") {
      fail(ErrorCode::Conflict, "Power off the Hyper-V VM before configuring it",
           {{"ref", ref}, {"state", current}, {"hint", "vmbridge vm stop " + ref}});
    }
    bool need_set = false;
    int new_cpu = record.value("cpu", 0);
    int new_mem = record.value("mem_mb", 0);
    for (const auto& [key, value] : changes.items()) {
      if (key == "name" && value.is_string()) {
        record["name"] = value;
      } else if (key == "cpu" && value.is_number_integer()) {
        if (value.get<int>() <= 0) {
          fail(ErrorCode::InvalidArgument, "cpu must be positive",
               {{"cpu", value.get<int>()}});
        }
        new_cpu = value.get<int>();
        record["cpu"] = value;
        need_set = true;
      } else if (key == "mem_mb" && value.is_number_integer()) {
        if (value.get<int>() < 128) {
          fail(ErrorCode::InvalidArgument, "mem_mb must be at least 128",
               {{"mem_mb", value.get<int>()}});
        }
        new_mem = value.get<int>();
        record["mem_mb"] = value;
        need_set = true;
      } else if (key == "disk_gb" && value.is_number_integer()) {
        const int requested = value.get<int>();
        const int old = record.value("disk_gb", 0);
        if (requested <= 0) {
          fail(ErrorCode::InvalidArgument, "disk_gb must be positive",
               {{"disk_gb", requested}});
        }
        if (requested < old) {
          fail(ErrorCode::BackendUnsupported, "Hyper-V VHDX files can grow but not shrink",
               {{"current_gb", old}, {"requested_gb", requested}});
        }
        if (requested > old) {
          std::ostringstream body;
          body << "  Resize-VHD -Path " << ps_quote(record.value("disk_path", std::string()))
               << " -SizeBytes " << (static_cast<long long>(requested) * 1024LL * 1024LL * 1024LL)
               << " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
          run_hyperv(env, body.str(), 120000, "resize disk");
        }
        record["disk_gb"] = requested;
      } else if (key == "net" && value.is_string()) {
        const std::string net = value.get<std::string>() == "none" ? "none" : "nat";
        std::ostringstream body;
        body << "  $name = " << ps_quote(name) << "\n";
        if (net == "none") {
          body << "  Get-VMNetworkAdapter -VMName $name -ErrorAction SilentlyContinue | Remove-VMNetworkAdapter\n";
        } else {
          body << "  $sw = Get-VMSwitch -Name " << ps_quote("Default Switch")
               << " -ErrorAction Stop\n"
                  "  Get-VMNetworkAdapter -VMName $name -ErrorAction SilentlyContinue | Remove-VMNetworkAdapter\n"
                  "  Add-VMNetworkAdapter -VMName $name -SwitchName $sw.Name\n";
        }
        body << "  @{ ok = $true } | ConvertTo-Json -Compress\n";
        run_hyperv(env, body.str(), 60000, "configure network");
        record["net"] = net;
      } else {
        fail(ErrorCode::BackendUnsupported,
             "Hyper-V backend cannot change '" + key + "'",
             {{"backend", id()}, {"option", key}});
      }
    }
    if (need_set) {
      std::ostringstream body;
      body << "  Set-VM -Name " << ps_quote(name);
      if (new_cpu > 0) body << " -ProcessorCount " << new_cpu;
      if (new_mem > 0) {
        body << " -MemoryStartupBytes "
             << (static_cast<long long>(new_mem) * 1024LL * 1024LL);
      }
      body << " -ErrorAction Stop | Out-Null\n"
              "  @{ ok = $true } | ConvertTo-Json -Compress\n";
      run_hyperv(env, body.str(), 60000, "configure");
    }
    save_record(env, ref, record);
  }

  std::string create_child_disk(const BackendEnv& env,
                                const std::string& parent_path_utf8,
                                const std::string& child_path_utf8) override {
    (void)env;
    if (!std::filesystem::is_regular_file(path_from_utf8(parent_path_utf8))) {
      fail(ErrorCode::PresetIntegrityFailed,
           "Parent VHDX for the Hyper-V differencing disk is missing",
           {{"parent", parent_path_utf8}});
    }
    std::error_code ec;
    std::filesystem::create_directories(path_from_utf8(child_path_utf8).parent_path(), ec);
    const std::string body =
        "  New-VHD -Path " + ps_quote(absolute_utf8(path_from_utf8(child_path_utf8))) +
        " -ParentPath " + ps_quote(absolute_utf8(path_from_utf8(parent_path_utf8))) +
        " -ErrorAction Stop | Out-Null\n"
        "  @{ ok = $true } | ConvertTo-Json -Compress\n";
    run_hyperv(env, body, 120000, "create child disk");
    return child_path_utf8;
  }

  void export_disk(const BackendEnv& env, const std::string& ref,
                   const std::string& target_path_utf8) override {
    const Json record = load_record(env, ref);
    const std::string disk = record.value("disk_path", std::string());
    std::error_code ec;
    std::filesystem::create_directories(path_from_utf8(target_path_utf8).parent_path(), ec);
    const std::string body =
        "  $src = " + ps_quote(disk) + "\n"
        "  $dst = " + ps_quote(absolute_utf8(path_from_utf8(target_path_utf8))) + "\n"
        "  if (Test-Path -LiteralPath $dst) { Remove-Item -LiteralPath $dst -Force }\n"
        "  $vhd = Get-VHD -Path $src -ErrorAction Stop\n"
        "  if ($vhd.ParentPath) { Merge-VHD -Path $src -DestinationPath $dst -Force -ErrorAction Stop }\n"
        "  else { Copy-Item -LiteralPath $src -Destination $dst -Force -ErrorAction Stop }\n"
        "  @{ ok = $true } | ConvertTo-Json -Compress\n";
    run_hyperv(env, body, 600000, "export disk");
  }

  rfb::ScreenFrame screenshot(const BackendEnv& env, const std::string& ref) override {
    (void)env;
    (void)ref;
    fail(ErrorCode::BackendUnsupported,
         "Hyper-V does not expose screen capture through this API; use vmconnect",
         {{"backend", id()}, {"capability", "screenshot"}});
  }

  void send_input(const BackendEnv& env, const std::string& ref,
                  const InputEvent& event) override {
    (void)env;
    (void)ref;
    (void)event;
    fail(ErrorCode::BackendUnsupported,
         "Hyper-V does not expose input injection through this API; use vmconnect or a "
         "guest agent",
         {{"backend", id()}, {"capability", "input"}});
  }

  Json connect_info(const BackendEnv& env, const std::string& ref) override {
    const Json record = load_record(env, ref);
    const std::string name = record.value("hyperv_name", std::string());
    const std::string endpoint =
        env.store != nullptr ? env.store->meta_get("hyperv.endpoint") : std::string();
    Json out = Json::object();
    out["kind"] = "vmconnect";
    out["address"] = name;
    out["host"] = endpoint.empty() ? std::string("localhost") : endpoint;
    out["one_time_credential"] = Json(nullptr);
    out["expires_at"] = Json(nullptr);
    out["note"] = "Run `vmconnect.exe " + out["host"].get<std::string>() + " " + name +
                  "` (or use the Hyper-V Manager console).";
    return out;
  }
};

}  // namespace

std::unique_ptr<Backend> make_hyperv_backend() {
  return std::make_unique<HyperVBackend>();
}

}  // namespace vmb
