// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// Mock backend: a fully working in-process/filesystem backend used by unit
// tests, the CI smoke suite and the M0 acceptance path. It models the same
// contract as real backends (create/power/state/destroy/configure) so the
// kernel pipeline can be exercised without any hypervisor present.

#include <filesystem>
#include <fstream>
#include <sstream>

#include "backends/common.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb {

namespace {

class MockBackend final : public Backend {
 public:
  std::string id() const override { return "mock"; }
  std::string display_key() const override { return "backend.mock"; }
  std::vector<std::string> modes() const override { return {"local"}; }
  bool implemented() const override { return true; }

  bool available(std::string* reason) const override {
    if (reason != nullptr) reason->clear();
    return true;
  }

  std::string version() const override { return "mock-1"; }

  Capabilities capabilities() const override {
    Capabilities caps;
    caps.create = true;
    caps.configure = true;
    caps.snapshot = true;
    caps.remote_connect = true;
    caps.sandbox_disks = true;
    caps.screenshot = ScreenshotLevel::Full;
    caps.input = InputLevel::Full;
    caps.preset_style = "mock";
    caps.extra = Json{{"note", "test backend, no hypervisor involved"}};
    return caps;
  }

  PrivilegeLevel required_privilege(const std::string& op) const override {
    (void)op;
    // Test hook: VMBRIDGE_MOCK_PRIVILEGE=admin makes every mock operation
    // demand elevation so the PERMISSION_INSUFFICIENT path can be exercised on
    // an already-elevated developer session.
    const std::string override_level = probe::environment_utf8(L"VMBRIDGE_MOCK_PRIVILEGE");
    if (text::iequals(override_level, "admin")) return PrivilegeLevel::Admin;
    return PrivilegeLevel::None;
  }

  std::string privilege_reason(const std::string& op) const override {
    if (required_privilege(op) == PrivilegeLevel::Admin) {
      return "VMBRIDGE_MOCK_PRIVILEGE=admin requests an elevated token for mock operations";
    }
    return {};
  }

  std::string create(const BackendEnv& env, const VmSpec& spec) override {
    const std::string ref = text::new_id(12);
    Json document = Json::object();
    document["ref"] = ref;
    document["name"] = spec.name;
    document["state"] = "off";
    document["cpu"] = spec.cpu;
    document["mem_mb"] = spec.mem_mb;
    document["disk_gb"] = spec.disk_gb;
    document["iso"] = spec.iso;
    document["net"] = spec.net;
    document["preset_id"] = spec.preset_id;
    document["extra"] = spec.extra;
    document["created_at"] = text::now_iso8601();
    write(env, ref, document);
    return ref;
  }

  void destroy(const BackendEnv& env, const std::string& ref) override {
    std::error_code ec;
    std::filesystem::remove(record_path(env, ref), ec);
  }

  void power(const BackendEnv& env, const std::string& ref,
             const std::string& action) override {
    Json document = load(env, ref);
    std::string next = document.value("state", "off");
    if (action == "start" || action == "resume") {
      next = "running";
    } else if (action == "pause") {
      next = "paused";
    } else if (action == "stop" || action == "shutdown" || action == "force-stop") {
      next = "off";
    } else {
      fail(ErrorCode::InvalidArgument, "Unsupported mock power action: " + action,
           {{"action", action}});
    }
    document["state"] = next;
    document["updated_at"] = text::now_iso8601();
    write(env, ref, document);
  }

  VmRuntimeState state(const BackendEnv& env, const std::string& ref) override {
    const Json document = load(env, ref);
    VmRuntimeState runtime;
    runtime.state = document.value("state", "unknown");
    runtime.detail = Json{{"mock_ref", ref}, {"path", path_to_utf8(record_path(env, ref))}};
    return runtime;
  }

  void configure(const BackendEnv& env, const std::string& ref,
                 const Json& changes) override {
    Json document = load(env, ref);
    for (const auto& [key, value] : changes.items()) document[key] = value;
    document["updated_at"] = text::now_iso8601();
    write(env, ref, document);
  }

 private:
  static std::filesystem::path record_path(const BackendEnv& env, const std::string& ref) {
    return env.paths->mock_dir / (ref + ".json");
  }

  static Json load(const BackendEnv& env, const std::string& ref) {
    const auto path = record_path(env, ref);
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      fail(ErrorCode::BackendError, "Mock VM record is missing: " + ref,
           {{"ref", ref}, {"path", path_to_utf8(path)}});
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    try {
      return Json::parse(buffer.str());
    } catch (const std::exception&) {
      fail(ErrorCode::BackendError, "Mock VM record is corrupt: " + ref, {{"ref", ref}});
    }
  }

  static void write(const BackendEnv& env, const std::string& ref, const Json& document) {
    const auto path = record_path(env, ref);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
      fail(ErrorCode::BackendError, "Cannot write mock VM record: " + ref,
           {{"ref", ref}, {"path", path_to_utf8(path)}});
    }
    out << document.dump(2);
  }
};

}  // namespace

std::unique_ptr<Backend> make_mock_backend() {
  return std::make_unique<MockBackend>();
}

}  // namespace vmb
