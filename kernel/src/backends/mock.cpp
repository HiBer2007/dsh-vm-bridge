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
#include "rfb/client.hpp"
#include "rfb/server.hpp"
#include "util/error.hpp"
#include "util/hash.hpp"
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

  // -- snapshots ----------------------------------------------------------
  // Snapshots live in the VM's JSON record under "snapshots". Each entry keeps
  // the VM state at capture time, so restore is an observable rollback and
  // survives backend/process restarts. The mock has no disk image; the kernel
  // store stays the owner of VM configuration metadata.
  SnapshotInfo snapshot_create(const BackendEnv& env, const std::string& ref,
                               const std::string& name,
                               const std::string& description) override {
    require_valid_snapshot_name(name);
    Json document = load(env, ref);
    Json snapshots = snapshot_array(document, ref);
    for (const auto& snapshot : snapshots) {
      if (snapshot.is_object() && snapshot.value("name", std::string()) == name) {
        fail(ErrorCode::AlreadyExists, "Snapshot already exists: " + name,
             {{"name", name}, {"ref", ref}});
      }
    }

    Json entry = Json::object();
    entry["name"] = name;
    entry["description"] = description;
    entry["created_at"] = text::now_iso8601();
    entry["state"] = document.value("state", std::string("off"));
    snapshots.push_back(entry);
    document["snapshots"] = snapshots;
    document["updated_at"] = text::now_iso8601();
    write(env, ref, document);

    SnapshotInfo info;
    info.name = name;
    info.description = description;
    info.created_at = entry["created_at"].get<std::string>();
    info.state = entry["state"].get<std::string>();
    return info;
  }

  std::vector<SnapshotInfo> snapshot_list(const BackendEnv& env,
                                          const std::string& ref) override {
    const Json document = load(env, ref);
    const Json snapshots = snapshot_array(document, ref);
    std::vector<SnapshotInfo> out;
    for (const auto& snapshot : snapshots) {
      if (!snapshot.is_object()) {
        fail(ErrorCode::BackendError, "Mock VM snapshot table is corrupt: " + ref,
             {{"ref", ref}});
      }
      SnapshotInfo info;
      info.name = snapshot.value("name", std::string());
      info.description = snapshot.value("description", std::string());
      info.created_at = snapshot.value("created_at", std::string());
      info.state = snapshot.value("state", std::string());
      out.push_back(std::move(info));
    }
    return out;
  }

  SnapshotInfo snapshot_restore(const BackendEnv& env, const std::string& ref,
                                const std::string& name) override {
    require_valid_snapshot_name(name);
    Json document = load(env, ref);
    Json snapshots = snapshot_array(document, ref);
    const std::size_t index = snapshot_index(snapshots, name, ref);
    const Json& snapshot = snapshots[index];
    if (snapshot.contains("state") && snapshot["state"].is_string()) {
      document["state"] = snapshot["state"];
    }
    document["updated_at"] = text::now_iso8601();
    write(env, ref, document);

    SnapshotInfo info;
    info.name = snapshot.value("name", std::string());
    info.description = snapshot.value("description", std::string());
    info.created_at = snapshot.value("created_at", std::string());
    info.state = snapshot.value("state", std::string());
    return info;
  }

  void snapshot_delete(const BackendEnv& env, const std::string& ref,
                       const std::string& name) override {
    require_valid_snapshot_name(name);
    Json document = load(env, ref);
    Json snapshots = snapshot_array(document, ref);
    const std::size_t index = snapshot_index(snapshots, name, ref);
    snapshots.erase(snapshots.begin() + static_cast<std::ptrdiff_t>(index));
    document["snapshots"] = snapshots;
    document["updated_at"] = text::now_iso8601();
    write(env, ref, document);
  }

  // -- preset disks ------------------------------------------------------
  // The mock backend models a disk as a JSON descriptor so the preset and
  // seeding pipeline can be exercised without a hypervisor.
  bool supports_preset_export() const override { return true; }
  std::string export_format() const override { return "json"; }

  void export_disk(const BackendEnv& env, const std::string& ref,
                   const std::string& target_path_utf8) override {
    const Json document = load(env, ref);
    Json image = Json::object();
    image["kind"] = "mock-disk-image";
    image["source_ref"] = ref;
    image["vm_name"] = document.value("name", std::string());
    image["imported_at"] = text::now_iso8601();

    const auto target = path_from_utf8(target_path_utf8);
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (!out) {
      fail(ErrorCode::BackendError, "Cannot write the mock disk export",
           {{"path", target_path_utf8}});
    }
    out << image.dump(2);
  }

  std::string create_child_disk(const BackendEnv& env,
                                const std::string& parent_path_utf8,
                                const std::string& child_path_utf8) override {
    (void)env;
    if (!std::filesystem::exists(path_from_utf8(parent_path_utf8))) {
      fail(ErrorCode::PresetIntegrityFailed, "Parent disk for the mock clone is missing",
           {{"parent", parent_path_utf8}});
    }
    Json child = Json::object();
    child["kind"] = "mock-differencing-disk";
    child["parent"] = parent_path_utf8;
    child["parent_sha256"] = hash::sha256_file(path_from_utf8(parent_path_utf8));
    child["created_at"] = text::now_iso8601();

    const auto target = path_from_utf8(child_path_utf8);
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (!out) {
      fail(ErrorCode::BackendError, "Cannot write the mock differencing disk",
           {{"path", child_path_utf8}});
    }
    out << child.dump(2);
    return child_path_utf8;
  }

  // -- screen and input --------------------------------------------------
  // The mock screen is a real RFB round-trip: an in-process test server serves a
  // deterministic frame and the production RFB client decodes it, so the whole
  // capture path is exercised without a hypervisor.
  bool supports_screen() const override { return true; }

  rfb::ScreenFrame screenshot(const BackendEnv& env, const std::string& ref) override {
    const Json document = load(env, ref);
    const std::string name = document.value("name", std::string("mock"));
    const std::string digest = hash::sha256_hex(name);
    const auto seed = static_cast<std::uint8_t>(
        digest.empty() ? 0x5A : std::stoul(digest.substr(0, 2), nullptr, 16));

    rfb::TestServer server(320, 240, 1, seed);
    server.start();
    rfb::Client client;
    try {
      client.connect("127.0.0.1", server.port(), 5000);
      client.handshake();
      rfb::ScreenFrame frame = client.capture();
      client.close();
      server.stop();
      return frame;
    } catch (...) {
      client.close();
      server.stop();
      throw;
    }
  }

  void send_input(const BackendEnv& env, const std::string& ref,
                  const InputEvent& event) override {
    Json document = load(env, ref);
    Json log = document.contains("inputs") && document["inputs"].is_array()
                   ? document["inputs"]
                   : Json::array();
    if (log.size() >= 100) log.erase(log.begin());
    Json entry = input_event_to_json(event);
    entry["at"] = text::now_iso8601();
    log.push_back(std::move(entry));
    document["inputs"] = log;
    document["updated_at"] = text::now_iso8601();
    write(env, ref, document);
  }

  Json connect_info(const BackendEnv& env, const std::string& ref) override {
    (void)env;
    Json out = Json::object();
    out["kind"] = "mock";
    out["address"] = Json(nullptr);
    out["backend_ref"] = ref;
    out["note"] =
        "The mock backend has no real console; use `screen capture` to read its "
        "synthetic framebuffer.";
    return out;
  }

 private:
  static Json snapshot_array(const Json& document, const std::string& ref) {
    if (!document.contains("snapshots") || document["snapshots"].is_null()) {
      return Json::array();
    }
    if (!document["snapshots"].is_array()) {
      fail(ErrorCode::BackendError, "Mock VM snapshot table is corrupt: " + ref,
           {{"ref", ref}});
    }
    return document["snapshots"];
  }

  static std::size_t snapshot_index(const Json& snapshots, const std::string& name,
                                    const std::string& ref) {
    for (std::size_t index = 0; index < snapshots.size(); ++index) {
      if (snapshots[index].is_object() &&
          snapshots[index].value("name", std::string()) == name) {
        return index;
      }
    }
    fail(ErrorCode::NotFound, "Snapshot not found: " + name,
         {{"name", name}, {"ref", ref}});
  }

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
