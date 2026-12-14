// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// Platform backends. Until a platform integration lands (milestone M7) each of
// these reports honest availability, declares its required token level and
// refuses operations with BACKEND_UNSUPPORTED / NOT_IMPLEMENTED instead of
// pretending to work.

#include <functional>

#include "backends/common.hpp"
#include "core/backends.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb {

namespace {

using ProbeFn = std::function<bool(const BackendEnv&, std::string*)>;

class StubBackend final : public Backend {
 public:
  StubBackend(std::string id, std::vector<std::string> modes, PrivilegeLevel required,
              std::string privilege_reason, ProbeFn probe, std::string version_text,
              std::string planned_milestone)
      : id_(std::move(id)),
        modes_(std::move(modes)),
        required_(required),
        privilege_reason_(std::move(privilege_reason)),
        probe_(std::move(probe)),
        version_(std::move(version_text)),
        milestone_(std::move(planned_milestone)) {}

  std::string id() const override { return id_; }
  std::string display_key() const override { return "backend." + id_; }
  std::vector<std::string> modes() const override { return modes_; }
  bool implemented() const override { return false; }

  bool available(std::string* reason) const override {
    return probe_(env_, reason);
  }

  std::string version() const override { return version_; }

  Capabilities capabilities() const override {
    // Declared capability surface of the planned integration. `create` stays
    // false until implemented() flips, so callers cannot assume otherwise.
    Capabilities caps;
    caps.preset_style = "none";
    return caps;
  }

  PrivilegeLevel required_privilege(const std::string& op) const override {
    (void)op;
    return required_;
  }

  std::string privilege_reason(const std::string& op) const override {
    if (required_privilege(op) == PrivilegeLevel::None) return {};
    return privilege_reason_;
  }

  std::string create(const BackendEnv&, const VmSpec&) override { unsupported(); }
  void destroy(const BackendEnv&, const std::string&) override { unsupported(); }
  void power(const BackendEnv&, const std::string&, const std::string&) override {
    unsupported();
  }
  VmRuntimeState state(const BackendEnv&, const std::string&) override { unsupported(); }
  void configure(const BackendEnv&, const std::string&, const Json&) override {
    unsupported();
  }

 private:
  [[noreturn]] void unsupported() const {
    fail(ErrorCode::NotImplemented,
         "Backend '" + id_ + "' is probed but not implemented yet (planned milestone " +
             milestone_ + ")",
         {{"backend", id_}, {"milestone", milestone_}, {"implemented", false}});
  }

  std::string id_;
  std::vector<std::string> modes_;
  PrivilegeLevel required_;
  std::string privilege_reason_;
  ProbeFn probe_;
  std::string version_;
  std::string milestone_;
};

ProbeFn hyperv_probe() {
  return [](const BackendEnv&, std::string* reason) {
    if (probe::service_running(L"vmms")) {
      if (reason != nullptr) reason->clear();
      return true;
    }
    if (reason != nullptr) {
      *reason = "Hyper-V Virtual Machine Management service (vmms) is not running";
    }
    return false;
  };
}

ProbeFn windows_sandbox_probe() {
  return [](const BackendEnv&, std::string* reason) {
    const std::string system_root = probe::environment_utf8(L"SystemRoot");
    const std::wstring base = system_root.empty() ? L"C:\\Windows"
                                                  : text::to_wide(system_root);
    if (probe::file_exists(base + L"\\System32\\WindowsSandbox.exe")) {
      if (reason != nullptr) reason->clear();
      return true;
    }
    if (reason != nullptr) *reason = "WindowsSandbox.exe is not present on this host";
    return false;
  };
}

ProbeFn qemu_probe() {
  return [](const BackendEnv&, std::string* reason) {
    std::wstring found;
    if (probe::find_executable(L"qemu-system-x86_64", &found) ||
        probe::program_files_candidate(L"qemu\\qemu-system-x86_64.exe", &found)) {
      if (reason != nullptr) reason->clear();
      return true;
    }
    if (reason != nullptr) *reason = "qemu-system-x86_64 was not found on PATH or Program Files";
    return false;
  };
}

ProbeFn virtualbox_probe() {
  return [](const BackendEnv&, std::string* reason) {
    std::wstring found;
    if (probe::find_executable(L"VBoxManage", &found) ||
        probe::program_files_candidate(L"Oracle\\VirtualBox\\VBoxManage.exe", &found)) {
      if (reason != nullptr) reason->clear();
      return true;
    }
    if (reason != nullptr) *reason = "VBoxManage was not found on PATH or Program Files";
    return false;
  };
}

ProbeFn vmware_probe() {
  return [](const BackendEnv&, std::string* reason) {
    std::wstring found;
    if (probe::find_executable(L"vmrun", &found) ||
        probe::program_files_candidate(L"VMware\\VMware Workstation\\vmrun.exe", &found)) {
      if (reason != nullptr) reason->clear();
      return true;
    }
    if (reason != nullptr) *reason = "vmrun was not found on PATH or Program Files";
    return false;
  };
}

ProbeFn pve_probe() {
  return [](const BackendEnv& env, std::string* reason) {
    if (env.store == nullptr) {
      if (reason != nullptr) *reason = "no state store available";
      return false;
    }
    const std::string endpoint = env.store->meta_get("pve.endpoint");
    if (endpoint.empty()) {
      if (reason != nullptr) {
        *reason = "PVE endpoint is not configured yet (`vmbridge setup --backend pve --endpoint ...`)";
      }
      return false;
    }
    if (reason != nullptr) reason->clear();
    return true;
  };
}

}  // namespace

std::vector<std::unique_ptr<Backend>> create_backends() {
  std::vector<std::unique_ptr<Backend>> backends;
  backends.push_back(make_mock_backend());
  backends.push_back(std::make_unique<StubBackend>(
      "hyperv", std::vector<std::string>{"local", "remote"}, PrivilegeLevel::Admin,
      "Hyper-V WMI and differencing-disk operations require an elevated administrator token",
      hyperv_probe(), "windows", "M7"));
  backends.push_back(std::make_unique<StubBackend>(
      "windows-sandbox", std::vector<std::string>{"local"}, PrivilegeLevel::Admin,
      "Windows Sandbox is launched through an elevated shell", windows_sandbox_probe(),
      "", "M7"));
  backends.push_back(std::make_unique<StubBackend>(
      "qemu", std::vector<std::string>{"local", "remote"}, PrivilegeLevel::None, "",
      qemu_probe(), "", "M7"));
  backends.push_back(std::make_unique<StubBackend>(
      "virtualbox", std::vector<std::string>{"local"}, PrivilegeLevel::None, "",
      virtualbox_probe(), "", "M7"));
  backends.push_back(std::make_unique<StubBackend>(
      "vmware", std::vector<std::string>{"local"}, PrivilegeLevel::None, "",
      vmware_probe(), "", "M7"));
  backends.push_back(std::make_unique<StubBackend>(
      "pve", std::vector<std::string>{"remote"}, PrivilegeLevel::None, "", pve_probe(), "",
      "M7"));
  return backends;
}

}  // namespace vmb
