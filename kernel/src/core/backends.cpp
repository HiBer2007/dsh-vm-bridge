// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "core/backends.hpp"

#include <algorithm>

#include "core/i18n.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "core/backend_extensions.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb {

const char* screenshot_level_name(ScreenshotLevel level) noexcept {
  switch (level) {
    case ScreenshotLevel::None: return "none";
    case ScreenshotLevel::Low: return "low";
    case ScreenshotLevel::Full: return "full";
  }
  return "none";
}

const char* input_level_name(InputLevel level) noexcept {
  switch (level) {
    case InputLevel::None: return "none";
    case InputLevel::Keyboard: return "keyboard";
    case InputLevel::Full: return "full";
  }
  return "none";
}

Json capabilities_to_json(const Capabilities& capabilities) {  Json out = Json::object();
  out["create"] = capabilities.create;
  out["configure"] = capabilities.configure;
  out["snapshot"] = capabilities.snapshot;
  out["remote_connect"] = capabilities.remote_connect;
  out["sandbox_disks"] = capabilities.sandbox_disks;
  out["screenshot"] = screenshot_level_name(capabilities.screenshot);
  out["input"] = input_level_name(capabilities.input);
  out["preset_style"] = capabilities.preset_style;
  if (!capabilities.extra.is_null()) out["extra"] = capabilities.extra;
  return out;
}

Json backend_operation_to_json(const BackendOperation& operation) {
  Json out = Json::object();
  out["name"] = operation.name;
  out["title"] = operation.title.empty() ? operation.name : operation.title;
  out["description"] = operation.description;
  if (operation.input_schema.is_object()) out["input_schema"] = operation.input_schema;
  return out;
}

Json snapshot_to_json(const SnapshotInfo& snapshot) {
  Json out = Json::object();
  out["name"] = snapshot.name;
  out["description"] = snapshot.description;
  out["created_at"] = snapshot.created_at.empty() ? Json(nullptr) : Json(snapshot.created_at);
  out["state"] = snapshot.state.empty() ? Json(nullptr) : Json(snapshot.state);
  if (snapshot.extra.is_object()) {
    for (const auto& [key, value] : snapshot.extra.items()) {
      if (!out.contains(key)) out[key] = value;
    }
  }
  return out;
}

bool valid_snapshot_name(const std::string& name) noexcept {
  if (name.size() < 2 || name.size() > 40) return false;
  const auto is_letter = [](unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  };
  const auto is_digit = [](unsigned char c) { return c >= '0' && c <= '9'; };
  const unsigned char first = static_cast<unsigned char>(name.front());
  if (!is_letter(first)) return false;
  for (std::size_t index = 1; index < name.size(); ++index) {
    const unsigned char c = static_cast<unsigned char>(name[index]);
    if (!is_letter(c) && !is_digit(c) && c != '_' && c != '-') return false;
  }
  return true;
}

void require_valid_snapshot_name(const std::string& name) {
  if (valid_snapshot_name(name)) return;
  fail(ErrorCode::InvalidArgument,
       "Snapshot names must be 2-40 characters, start with an ASCII letter and "
       "contain only ASCII letters, digits, '_' or '-'",
       {{"option", "name"},
        {"value", name},
        {"rule", "^[A-Za-z][A-Za-z0-9_-]{1,39}$"}});
}

namespace {

[[noreturn]] void snapshot_unimplemented(const Backend& backend, const char* what) {
  fail(ErrorCode::NotImplemented,
       "Backend '" + backend.id() + "' does not implement snapshot " + what,
       {{"backend", backend.id()},
        {"capability", "snapshot"},
        {"operation", what},
        {"code", "BACKEND_UNSUPPORTED"}});
}

}  // namespace

SnapshotInfo Backend::snapshot_create(const BackendEnv& env, const std::string& ref,
                                      const std::string& name,
                                      const std::string& description) {
  (void)env;
  (void)ref;
  (void)name;
  (void)description;
  snapshot_unimplemented(*this, "create");
}

std::vector<SnapshotInfo> Backend::snapshot_list(const BackendEnv& env,
                                                 const std::string& ref) {
  (void)env;
  (void)ref;
  snapshot_unimplemented(*this, "list");
}

SnapshotInfo Backend::snapshot_restore(const BackendEnv& env, const std::string& ref,
                                       const std::string& name) {
  (void)env;
  (void)ref;
  (void)name;
  snapshot_unimplemented(*this, "restore");
}

void Backend::snapshot_delete(const BackendEnv& env, const std::string& ref,
                              const std::string& name) {
  (void)env;
  (void)ref;
  (void)name;
  snapshot_unimplemented(*this, "delete");
}

void Backend::export_disk(const BackendEnv& env, const std::string& ref,
                          const std::string& target_path_utf8) {
  (void)env;
  (void)ref;
  (void)target_path_utf8;
  fail(ErrorCode::NotImplemented,
       "Backend '" + id() + "' cannot export a disk image into a preset yet "
       "(planned milestone M7)",
       {{"backend", id()}, {"milestone", "M7"}});
}

std::string Backend::create_child_disk(const BackendEnv& env,
                                       const std::string& parent_path_utf8,
                                       const std::string& child_path_utf8) {
  (void)env;
  (void)parent_path_utf8;
  (void)child_path_utf8;
  fail(ErrorCode::NotImplemented,
       "Backend '" + id() + "' cannot create differencing disks from presets yet "
       "(planned milestone M7)",
       {{"backend", id()}, {"milestone", "M7"}, {"code", "BACKEND_UNSUPPORTED"}});
}

Json input_event_to_json(const InputEvent& event) {
  Json out = Json::object();
  switch (event.kind) {
    case InputEvent::Kind::Move: out["kind"] = "move"; break;
    case InputEvent::Kind::Click: out["kind"] = "click"; break;
    case InputEvent::Kind::Wheel: out["kind"] = "wheel"; break;
    case InputEvent::Kind::Text: out["kind"] = "text"; break;
    case InputEvent::Kind::Key: out["kind"] = "key"; break;
    case InputEvent::Kind::Combo: out["kind"] = "combo"; break;
  }
  out["x"] = event.x;
  out["y"] = event.y;
  if (event.kind == InputEvent::Kind::Wheel) {
    out["dx"] = event.dx;
    out["dy"] = event.dy;
  }
  if (event.kind == InputEvent::Kind::Click) {
    switch (event.button) {
      case rfb::MouseButton::Left: out["button"] = "left"; break;
      case rfb::MouseButton::Middle: out["button"] = "middle"; break;
      case rfb::MouseButton::Right: out["button"] = "right"; break;
    }
    out["double"] = event.double_click;
  }
  if (event.kind == InputEvent::Kind::Text) out["text"] = event.text;
  if (event.kind == InputEvent::Kind::Key) out["key"] = event.key;
  if (event.kind == InputEvent::Kind::Combo) out["combo"] = event.combo;
  return out;
}

rfb::ScreenFrame Backend::screenshot(const BackendEnv& env, const std::string& ref) {
  (void)env;
  (void)ref;
  fail(ErrorCode::NotImplemented,
       "Backend '" + id() + "' cannot capture the screen yet (planned milestone M7)",
       {{"backend", id()}, {"milestone", "M7"}});
}

void Backend::send_input(const BackendEnv& env, const std::string& ref,
                         const InputEvent& event) {
  (void)env;
  (void)ref;
  (void)event;
  fail(ErrorCode::NotImplemented,
       "Backend '" + id() + "' cannot inject input yet (planned milestone M7)",
       {{"backend", id()}, {"milestone", "M7"}});
}

Json Backend::connect_info(const BackendEnv& env, const std::string& ref) {
  (void)env;
  (void)ref;
  fail(ErrorCode::NotImplemented,
       "Backend '" + id() + "' cannot describe a remote connection yet "
       "(planned milestone M7)",
       {{"backend", id()}, {"milestone", "M7"}});
}

Json Backend::invoke_extension(const BackendEnv& env, const std::string& name,
                               const Json& args) {
  (void)env;
  (void)args;
  fail(ErrorCode::BackendUnsupported,
       "Backend '" + id() + "' does not provide the operation '" + name + "'",
       {{"backend", id()}, {"operation", name}, {"code", "BACKEND_UNSUPPORTED"}});
}

Json Backend::describe(const BackendEnv& env) const {  Json out = Json::object();
  out["id"] = id();
  const std::string literal_name = display_name();
  out["display_name"] =
      !literal_name.empty() ? literal_name
                            : I18n::instance().t(std::string("backend.") + id(), id());
  out["origin"] = origin();
  out["implemented"] = implemented();
  out["modes"] = modes();

  std::string reason;
  const bool ready = available(&reason);
  out["available"] = ready;
  out["reason"] = reason;

  const std::string version_text = version();
  out["version"] = version_text.empty() ? Json(nullptr) : Json(version_text);
  out["capabilities"] = capabilities_to_json(capabilities());

  Json required = Json::object();
  for (const char* op : {"create", "configure", "destroy", "start", "stop", "shutdown",
                         "pause", "resume", "snapshot", "screenshot", "input", "connect"}) {
    required[op] = privilege_name(required_privilege(op));
  }
  out["required_privilege"] = required;
  Json operations = Json::array();
  for (const auto& operation : extension_operations()) {
    operations.push_back(backend_operation_to_json(operation));
  }
  out["operations"] = std::move(operations);
  (void)env;
  return out;
}

BackendRegistry::BackendRegistry(const Paths* paths, Store* store) {
  env_.paths = paths;
  env_.store = store;
  backends_ = create_backends();
  for (auto& extension : load_backend_extensions(env_, &extension_diagnostics_)) {
    bool duplicate = false;
    for (const auto& backend : backends_) {
      if (backend->id() == extension->id()) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      extension_diagnostics_.push_back("extension '" + extension->id() +
                                       "' ignored: another backend already uses that id");
      continue;
    }
    backends_.push_back(std::move(extension));
  }
  for (auto& backend : backends_) backend->bind(env_);
}

Backend* BackendRegistry::find(const std::string& id) {
  for (auto& backend : backends_) {
    if (backend->id() == id) return backend.get();
  }
  return nullptr;
}

const Backend* BackendRegistry::find(const std::string& id) const {
  for (const auto& backend : backends_) {
    if (backend->id() == id) return backend.get();
  }
  return nullptr;
}

std::vector<Backend*> BackendRegistry::all() {
  std::vector<Backend*> out;
  out.reserve(backends_.size());
  for (auto& backend : backends_) out.push_back(backend.get());
  std::sort(out.begin(), out.end(),
            [](const Backend* a, const Backend* b) { return a->id() < b->id(); });
  return out;
}

std::vector<const Backend*> BackendRegistry::all() const {
  std::vector<const Backend*> out;
  out.reserve(backends_.size());
  for (const auto& backend : backends_) out.push_back(backend.get());
  std::sort(out.begin(), out.end(),
            [](const Backend* a, const Backend* b) { return a->id() < b->id(); });
  return out;
}

Backend* BackendRegistry::active() {
  std::string wanted;
  if (env_.store != nullptr) wanted = env_.store->meta_get("active_backend");
  if (wanted.empty()) wanted = kDefaultBackend;
  Backend* backend = find(wanted);
  if (backend == nullptr) {
    fail(ErrorCode::InvalidArgument, "Unknown active backend: " + wanted,
         {{"backend", wanted}});
  }
  return backend;
}

}  // namespace vmb
