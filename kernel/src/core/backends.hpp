// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core/privilege.hpp"
#include "rfb/frame.hpp"
#include "util/error.hpp"
#include "util/json.hpp"

namespace vmb {

struct Paths;
class Store;

enum class ScreenshotLevel { None = 0, Low = 1, Full = 2 };
enum class InputLevel { None = 0, Keyboard = 1, Full = 2 };

const char* screenshot_level_name(ScreenshotLevel level) noexcept;
const char* input_level_name(InputLevel level) noexcept;

// Declared per backend so the API and the UI never promise what the platform
// cannot do.
struct Capabilities {
  bool create = false;
  bool configure = false;
  bool snapshot = false;
  bool remote_connect = false;
  bool sandbox_disks = false;  // can clone a read-only preset into a writable child
  ScreenshotLevel screenshot = ScreenshotLevel::None;
  InputLevel input = InputLevel::None;
  std::string preset_style = "none";  // vhdx-parent | qcow2-backing | diff-medium | linked-clone | mapped-dir | mock
  Json extra = Json::object();
};

Json capabilities_to_json(const Capabilities& capabilities);

struct VmSpec {
  std::string name;
  std::string preset_id;
  std::string disposition = "persistent";  // sandbox | persistent
  std::string iso;
  std::string net = "nat";
  int cpu = 2;
  int mem_mb = 2048;
  int disk_gb = 40;
  Json extra = Json::object();
};

struct VmRuntimeState {
  std::string state;                 // off | running | paused | saved | unknown
  Json detail = Json::object();
};

// Snapshot JSON shape shared by every backend and by the CLI:
//   { name, description, created_at, state, ...backend extras }
// created_at/state are null when the backend cannot determine them.
struct SnapshotInfo {
  std::string name;
  std::string description;
  std::string created_at;  // ISO-8601 when known
  std::string state;       // VM state recorded by the snapshot, when known
  Json extra = Json::object();
};

Json snapshot_to_json(const SnapshotInfo& snapshot);

// Snapshot names are limited to the portable Proxmox-compatible form so one
// validated name works with QEMU, VMware, VirtualBox, PVE and Hyper-V:
// ^[A-Za-z][A-Za-z0-9_-]{1,39}$ (2-40 characters, starts with a letter).
bool valid_snapshot_name(const std::string& name) noexcept;
void require_valid_snapshot_name(const std::string& name);

struct BackendEnv {
  const Paths* paths = nullptr;
  Store* store = nullptr;
};

// One input action requested by a caller. The kernel translates CLI flags and
// tool parameters into these; the backend decides how to deliver them.
struct InputEvent {
  enum class Kind {
    Move,
    Click,
    Wheel,
    Text,
    Key,
    Combo,
  };

  Kind kind = Kind::Move;
  int x = 0;
  int y = 0;
  int dx = 0;
  int dy = 0;
  rfb::MouseButton button = rfb::MouseButton::Left;
  bool double_click = false;
  std::string text;
  std::string key;
  std::string combo;
};

Json input_event_to_json(const InputEvent& event);

// One operation a backend defines beyond the shared VM lifecycle. The host
// publishes these through `backend operations`, `backend call`, MCP and the
// DSH plugin. `input_schema` is a JSON Schema object for the argument object.
struct BackendOperation {
  std::string name;
  std::string title;
  std::string description;
  Json input_schema = Json::object();
};

Json backend_operation_to_json(const BackendOperation& operation);

// Backend contract. Every implementation owns one platform integration; the
// kernel owns scoping, authorization, auditing and the unified JSON shape.
class Backend {
 public:
  virtual ~Backend() = default;

  virtual std::string id() const = 0;
  virtual std::string display_key() const = 0;  // i18n key: backend.<id>
  // Optional literal display name (used by extensions that ship their own
  // name). Built-ins leave this empty and are localized via display_key.
  virtual std::string display_name() const { return {}; }
  // "builtin" for compiled backends, "extension" for dynamically loaded ones.
  virtual std::string origin() const { return "builtin"; }
  virtual std::vector<std::string> modes() const { return {"local"}; }

  // Registry injects the environment after construction so availability probes
  // can consult configuration (for example a configured PVE endpoint).
  void bind(const BackendEnv& env) { env_ = env; }

  // False until the platform integration lands (M7); the API reports it
  // instead of pretending an unimplemented backend works.
  virtual bool implemented() const { return false; }

  // True when the required software is present on this host.
  virtual bool available(std::string* reason) const {
    if (reason != nullptr) *reason = "not implemented in this build";
    return false;
  }

  virtual std::string version() const { return {}; }
  virtual Capabilities capabilities() const { return {}; }

  virtual PrivilegeLevel required_privilege(const std::string& op) const {
    (void)op;
    return PrivilegeLevel::None;
  }
  virtual std::string privilege_reason(const std::string& op) const {
    (void)op;
    return {};
  }

  virtual std::string create(const BackendEnv& env, const VmSpec& spec) = 0;
  virtual void destroy(const BackendEnv& env, const std::string& ref) = 0;
  virtual void power(const BackendEnv& env, const std::string& ref,
                     const std::string& action) = 0;
  virtual VmRuntimeState state(const BackendEnv& env, const std::string& ref) = 0;
  virtual void configure(const BackendEnv& env, const std::string& ref,
                         const Json& changes) = 0;

  // -- snapshots -----------------------------------------------------------
  // Backends without snapshot support keep capabilities().snapshot == false
  // and inherit these NOT_IMPLEMENTED defaults; the CLI turns that capability
  // into BACKEND_UNSUPPORTED before calling them.
  virtual SnapshotInfo snapshot_create(const BackendEnv& env, const std::string& ref,
                                       const std::string& name,
                                       const std::string& description);
  virtual std::vector<SnapshotInfo> snapshot_list(const BackendEnv& env,
                                                  const std::string& ref);
  virtual SnapshotInfo snapshot_restore(const BackendEnv& env, const std::string& ref,
                                        const std::string& name);
  virtual void snapshot_delete(const BackendEnv& env, const std::string& ref,
                               const std::string& name);

  // -- preset disks (M2) ---------------------------------------------------
  // Sealing a VM into a preset needs a real disk export; differencing clones
  // are how every preset is turned into a writable VM.
  virtual bool supports_preset_export() const { return false; }

  // Format recorded when a VM disk is sealed into a preset without an explicit
  // `--format` (QEMU exports qcow2, mock a JSON descriptor, ...).
  virtual std::string export_format() const { return "raw"; }

  virtual void export_disk(const BackendEnv& env, const std::string& ref,
                           const std::string& target_path_utf8);

  virtual std::string create_child_disk(const BackendEnv& env,
                                        const std::string& parent_path_utf8,
                                        const std::string& child_path_utf8);

  // -- screen and input (M3) -----------------------------------------------
  virtual bool supports_screen() const { return false; }

  virtual rfb::ScreenFrame screenshot(const BackendEnv& env, const std::string& ref);

  virtual void send_input(const BackendEnv& env, const std::string& ref,
                          const InputEvent& event);

  virtual Json connect_info(const BackendEnv& env, const std::string& ref);

  // -- extension-defined operations ---------------------------------------
  // Built-ins return an empty list. Dynamically loaded backends fill this
  // from their ABI manifest. The host validates names and requires `purpose`
  // before calling `invoke_extension`.
  virtual std::vector<BackendOperation> extension_operations() const { return {}; }
  virtual Json invoke_extension(const BackendEnv& env, const std::string& name,
                                const Json& args);

  // Shared JSON description used by `backend list/status`.
  Json describe(const BackendEnv& env) const;

 protected:
  BackendEnv env_;
};

class BackendRegistry {
 public:
  BackendRegistry(const Paths* paths, Store* store);

  Backend* find(const std::string& id);
  const Backend* find(const std::string& id) const;
  std::vector<Backend*> all();
  std::vector<const Backend*> all() const;

  // The backend selected at install time (meta.active_backend), or the
  // documented default when setup has not run yet.
  Backend* active();

  const BackendEnv& env() const { return env_; }
  // Human-readable problems from the last extension scan (bad ABI, duplicate
  // id, failed load). Empty when every candidate loaded cleanly.
  const std::vector<std::string>& extension_diagnostics() const {
    return extension_diagnostics_;
  }

 private:
  BackendEnv env_;
  std::vector<std::unique_ptr<Backend>> backends_;
  std::vector<std::string> extension_diagnostics_;
};

// Factory used by the registry; implemented in backends/*.cpp.
std::vector<std::unique_ptr<Backend>> create_backends();

// Default backend id when nothing was configured (PLAN §5.8).
constexpr const char* kDefaultBackend = "hyperv";

}  // namespace vmb
