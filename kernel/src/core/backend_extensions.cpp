// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
//
// Host side of the backend extension ABI. This file is portable C++: every OS
// call goes through platform/platform.hpp. The adapter translates the kernel's
// typed Backend interface to the JSON operation channel described in
// include/vmbridge/backend_plugin.h and back again.

#include "core/backend_extensions.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <utility>

#include "core/paths.hpp"
#include "platform/platform.hpp"
#include "util/error.hpp"
#include "util/text.hpp"
#include "vmbridge/backend_plugin.h"

namespace vmb {

namespace {

bool valid_identifier(const std::string& value) {
  if (value.empty() || value.size() > 64) return false;
  const auto first = static_cast<unsigned char>(value.front());
  if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z'))) return false;
  for (const char c : value) {
    const auto byte = static_cast<unsigned char>(c);
    if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
          (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-')) {
      return false;
    }
  }
  return true;
}

std::string lower_ascii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); });
  return value;
}

std::optional<std::vector<std::uint8_t>> base64_decode(const std::string& text) {
  auto value = [](unsigned char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  std::vector<std::uint8_t> out;
  out.reserve(text.size() * 3 / 4);
  int buffer = 0;
  int bits = 0;
  for (const char raw : text) {
    const unsigned char c = static_cast<unsigned char>(raw);
    if (c == '=' ) continue;
    if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
    const int digit = value(c);
    if (digit < 0) return std::nullopt;
    buffer = (buffer << 6) | digit;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<std::uint8_t>((buffer >> bits) & 0xff));
    }
  }
  return out;
}

SnapshotInfo snapshot_from_json(const Json& value) {
  if (!value.is_object()) {
    fail(ErrorCode::BackendError, "Extension returned a malformed snapshot object");
  }
  SnapshotInfo snapshot;
  snapshot.name = value.value("name", std::string());
  snapshot.description = value.value("description", std::string());
  snapshot.created_at = value.value("created_at", std::string());
  snapshot.state = value.value("state", std::string());
  if (value.contains("extra") && value["extra"].is_object()) snapshot.extra = value["extra"];
  for (const auto& [key, item] : value.items()) {
    if (key == "name" || key == "description" || key == "created_at" || key == "state" ||
        key == "extra") continue;
    snapshot.extra[key] = item;
  }
  return snapshot;
}

class DynamicBackend final : public Backend {
 public:
  DynamicBackend(std::string id, std::unique_ptr<platform::SharedLibrary> library,
                 const vmb_backend_api* api, void* instance, const Json& descriptor)
      : id_(std::move(id)), library_(std::move(library)), api_(api), instance_(instance) {
    try {
      parse_descriptor(descriptor);
    } catch (...) {
      if (api_->destroy != nullptr && instance_ != nullptr) api_->destroy(instance_);
      throw;
    }
  }

  ~DynamicBackend() override {
    if (api_ != nullptr && api_->destroy != nullptr && instance_ != nullptr) {
      api_->destroy(instance_);
    }
  }

  std::string id() const override { return id_; }
  std::string display_key() const override { return "backend." + id_; }
  std::string display_name() const override { return display_name_; }
  std::string origin() const override { return "extension"; }
  std::vector<std::string> modes() const override { return modes_; }
  bool implemented() const override { return implemented_; }
  bool available(std::string* reason) const override {
    if (reason != nullptr) *reason = reason_;
    return available_;
  }
  std::string version() const override { return version_; }
  Capabilities capabilities() const override { return capabilities_; }
  PrivilegeLevel required_privilege(const std::string& op) const override {
    const auto exact = privileges_.find(op);
    if (exact != privileges_.end()) return exact->second;
    const auto fallback = privileges_.find("operation");
    return fallback != privileges_.end() ? fallback->second : PrivilegeLevel::None;
  }
  bool supports_preset_export() const override { return preset_export_; }
  std::string export_format() const override { return export_format_; }
  std::vector<BackendOperation> extension_operations() const override { return operations_; }

  std::string create(const BackendEnv& env, const VmSpec& spec) override {
    (void)env;
    Json request_spec = Json::object();
    request_spec["name"] = spec.name;
    request_spec["preset_id"] = spec.preset_id;
    request_spec["disposition"] = spec.disposition;
    request_spec["iso"] = spec.iso;
    request_spec["net"] = spec.net;
    request_spec["cpu"] = spec.cpu;
    request_spec["mem_mb"] = spec.mem_mb;
    request_spec["disk_gb"] = spec.disk_gb;
    request_spec["extra"] = spec.extra;
    const Json data = call("create", Json{{"spec", request_spec}});
    const std::string ref = data.is_object() ? data.value("ref", std::string()) : std::string();
    if (ref.empty()) {
      fail(ErrorCode::BackendError, "Backend extension '" + id_ + "' returned no VM reference",
           {{"backend", id_}, {"operation", "create"}});
    }
    return ref;
  }

  void destroy(const BackendEnv& env, const std::string& ref) override {
    (void)env;
    (void)call("destroy", Json{{"ref", ref}});
  }

  void power(const BackendEnv& env, const std::string& ref,
             const std::string& action) override {
    (void)env;
    (void)call("power", Json{{"ref", ref}, {"action", action}});
  }

  VmRuntimeState state(const BackendEnv& env, const std::string& ref) override {
    (void)env;
    const Json data = call("state", Json{{"ref", ref}});
    VmRuntimeState result;
    result.state = data.is_object() ? data.value("state", std::string("unknown")) : "unknown";
    if (result.state.empty()) result.state = "unknown";
    if (data.is_object() && data.contains("detail") && data["detail"].is_object()) {
      result.detail = data["detail"];
    }
    return result;
  }

  void configure(const BackendEnv& env, const std::string& ref,
                 const Json& changes) override {
    (void)env;
    (void)call("configure", Json{{"ref", ref}, {"changes", changes}});
  }

  SnapshotInfo snapshot_create(const BackendEnv& env, const std::string& ref,
                               const std::string& name,
                               const std::string& description) override {
    (void)env;
    const Json data = call("snapshot.create",
                           Json{{"ref", ref}, {"name", name}, {"description", description}});
    return snapshot_from_json(data.is_object() && data.contains("snapshot") ? data["snapshot"] : data);
  }

  std::vector<SnapshotInfo> snapshot_list(const BackendEnv& env,
                                          const std::string& ref) override {
    (void)env;
    const Json data = call("snapshot.list", Json{{"ref", ref}});
    const Json list = data.is_object() && data.contains("snapshots") ? data["snapshots"] : data;
    if (!list.is_array()) fail(ErrorCode::BackendError, "Extension returned a malformed snapshot list");
    std::vector<SnapshotInfo> result;
    for (const auto& item : list) result.push_back(snapshot_from_json(item));
    return result;
  }

  SnapshotInfo snapshot_restore(const BackendEnv& env, const std::string& ref,
                                const std::string& name) override {
    (void)env;
    const Json data = call("snapshot.restore", Json{{"ref", ref}, {"name", name}});
    return snapshot_from_json(data.is_object() && data.contains("snapshot") ? data["snapshot"] : data);
  }

  void snapshot_delete(const BackendEnv& env, const std::string& ref,
                       const std::string& name) override {
    (void)env;
    (void)call("snapshot.delete", Json{{"ref", ref}, {"name", name}});
  }

  void export_disk(const BackendEnv& env, const std::string& ref,
                   const std::string& target_path_utf8) override {
    (void)env;
    (void)call("preset.export", Json{{"ref", ref}, {"target", target_path_utf8}});
  }

  std::string create_child_disk(const BackendEnv& env, const std::string& parent_path_utf8,
                                const std::string& child_path_utf8) override {
    (void)env;
    const Json data = call("preset.child",
                           Json{{"parent", parent_path_utf8}, {"child", child_path_utf8}});
    if (data.is_object() && data.contains("path") && data["path"].is_string()) {
      return data["path"].get<std::string>();
    }
    return child_path_utf8;
  }

  bool supports_screen() const override {
    return capabilities_.screenshot != ScreenshotLevel::None;
  }

  rfb::ScreenFrame screenshot(const BackendEnv& env, const std::string& ref) override {
    (void)env;
    const Json data = call("screen.capture", Json{{"ref", ref}});
    if (!data.is_object()) fail(ErrorCode::BackendError, "Extension returned a malformed screenshot");
    const int width = data.value("width", 0);
    const int height = data.value("height", 0);
    const std::string format = lower_ascii(data.value("format", std::string("bgra")));
    const std::string encoded = data.value("data_base64", std::string());
    if (width <= 0 || height <= 0 || width > 32768 || height > 32768 ||
        static_cast<std::uint64_t>(width) * height * 4ull > (512ull << 20)) {
      fail(ErrorCode::BackendError, "Extension returned invalid screenshot dimensions",
           {{"width", width}, {"height", height}});
    }
    if (format != "bgra") {
      fail(ErrorCode::BackendUnsupported,
           "Backend extension returned an unsupported screenshot format: " + format,
           {{"format", format}});
    }
    const auto bytes = base64_decode(encoded);
    if (!bytes.has_value() || bytes->size() != static_cast<std::size_t>(width) * height * 4) {
      fail(ErrorCode::BackendError, "Extension returned malformed screenshot pixel data",
           {{"width", width}, {"height", height}});
    }
    rfb::ScreenFrame frame;
    frame.width = width;
    frame.height = height;
    frame.pixels = *bytes;
    return frame;
  }

  void send_input(const BackendEnv& env, const std::string& ref,
                  const InputEvent& event) override {
    (void)env;
    (void)call("input.send", Json{{"ref", ref}, {"event", input_event_to_json(event)}});
  }

  Json connect_info(const BackendEnv& env, const std::string& ref) override {
    (void)env;
    const Json data = call("connect.info", Json{{"ref", ref}});
    return data.is_object() ? data : Json::object();
  }

  Json invoke_extension(const BackendEnv& env, const std::string& name,
                        const Json& args) override {
    (void)env;
    if (!valid_identifier(name)) {
      fail(ErrorCode::InvalidArgument, "Invalid extension operation name",
           {{"operation", name}, {"backend", id_}});
    }
    bool known = false;
    for (const auto& operation : operations_) {
      if (operation.name == name) {
        known = true;
        break;
      }
    }
    if (!known) {
      fail(ErrorCode::BackendUnsupported,
           "Backend '" + id_ + "' does not provide the operation '" + name + "'",
           {{"backend", id_}, {"operation", name}, {"code", "BACKEND_UNSUPPORTED"}});
    }
    return call("op:" + name, Json{{"args", args}});
  }

 private:
  Json call(const std::string& operation, const Json& request) {
    std::lock_guard<std::mutex> lock(call_mutex_);
    if (api_ == nullptr || api_->call_json == nullptr || instance_ == nullptr) {
      fail(ErrorCode::BackendUnavailable, "Backend extension is not loaded",
           {{"backend", id_}});
    }
    const std::string request_text = request.dump();
    char* raw = api_->call_json(instance_, operation.c_str(), request_text.c_str());
    if (raw == nullptr) {
      fail(ErrorCode::BackendError,
           "Backend extension '" + id_ + "' returned no response for " + operation,
           {{"backend", id_}, {"operation", operation}});
    }
    std::string response_text(raw);
    if (api_->free_string != nullptr) api_->free_string(raw);
    Json response;
    try {
      response = Json::parse(response_text);
    } catch (...) {
      fail(ErrorCode::BackendError,
           "Backend extension '" + id_ + "' returned malformed JSON for " + operation,
           {{"backend", id_}, {"operation", operation}});
    }
    if (!response.is_object()) {
      fail(ErrorCode::BackendError,
           "Backend extension '" + id_ + "' returned a non-object response for " + operation,
           {{"backend", id_}, {"operation", operation}});
    }
    if (!response.value("ok", false)) {
      const Json detail = response.contains("error") && response["error"].is_object()
                              ? response["error"]
                              : Json::object();
      const std::string code = detail.value("code", std::string("BACKEND_ERROR"));
      const std::string message =
          detail.value("message", "Backend extension '" + id_ + "' failed: " + operation);
      Json extra = detail.contains("extra") && detail["extra"].is_object()
                       ? detail["extra"]
                       : Json::object();
      extra["backend"] = id_;
      extra["operation"] = operation;
      const auto mapped = error_code_from_name(code);
      fail(mapped.value_or(ErrorCode::BackendError), message, extra);
    }
    if (!response.contains("data")) return Json::object();
    return response["data"];
  }

  void parse_descriptor(const Json& descriptor) {
    if (!descriptor.is_object()) fail(ErrorCode::BackendError, "Extension descriptor is not an object");
    display_name_ = descriptor.value("display_name", id_);
    version_ = descriptor.value("version", std::string());
    implemented_ = descriptor.value("implemented", true);
    available_ = descriptor.value("available", true);
    reason_ = descriptor.value("reason", std::string());
    if (descriptor.contains("modes") && descriptor["modes"].is_array()) {
      modes_.clear();
      for (const auto& mode : descriptor["modes"]) {
        if (mode.is_string()) modes_.push_back(mode.get<std::string>());
      }
      if (modes_.empty()) modes_.push_back("local");
    }
    if (descriptor.contains("capabilities") && descriptor["capabilities"].is_object()) {
      const Json& caps = descriptor["capabilities"];
      capabilities_.create = caps.value("create", false);
      capabilities_.configure = caps.value("configure", false);
      capabilities_.snapshot = caps.value("snapshot", false);
      capabilities_.remote_connect = caps.value("remote_connect", false);
      capabilities_.sandbox_disks = caps.value("sandbox_disks", false);
      const std::string screenshot = caps.value("screenshot", std::string("none"));
      capabilities_.screenshot = screenshot == "full" ? ScreenshotLevel::Full
                                   : screenshot == "low" ? ScreenshotLevel::Low
                                                         : ScreenshotLevel::None;
      const std::string input = caps.value("input", std::string("none"));
      capabilities_.input = input == "full" ? InputLevel::Full
                              : input == "keyboard" ? InputLevel::Keyboard
                                                    : InputLevel::None;
      capabilities_.preset_style = caps.value("preset_style", std::string("none"));
      if (caps.contains("extra") && caps["extra"].is_object()) capabilities_.extra = caps["extra"];
    }
    if (descriptor.contains("required_privilege") && descriptor["required_privilege"].is_object()) {
      for (const auto& [key, value] : descriptor["required_privilege"].items()) {
        if (value.is_string() && lower_ascii(value.get<std::string>()) == "admin") {
          privileges_[key] = PrivilegeLevel::Admin;
        } else {
          privileges_[key] = PrivilegeLevel::None;
        }
      }
    }
    if (descriptor.contains("preset_export") && descriptor["preset_export"].is_boolean()) {
      preset_export_ = descriptor["preset_export"].get<bool>();
    }
    export_format_ = descriptor.value("export_format", std::string("raw"));
    if (descriptor.contains("operations") && descriptor["operations"].is_array()) {
      std::vector<std::string> seen;
      for (const auto& item : descriptor["operations"]) {
        if (!item.is_object()) continue;
        BackendOperation operation;
        operation.name = item.value("name", std::string());
        if (!valid_identifier(operation.name)) continue;
        if (std::find(seen.begin(), seen.end(), operation.name) != seen.end()) continue;
        seen.push_back(operation.name);
        operation.title = item.value("title", operation.name);
        operation.description = item.value("description", std::string());
        if (item.contains("input_schema") && item["input_schema"].is_object()) {
          operation.input_schema = item["input_schema"];
        }
        operations_.push_back(std::move(operation));
      }
    }
  }

  std::string id_;
  std::unique_ptr<platform::SharedLibrary> library_;
  const vmb_backend_api* api_ = nullptr;
  void* instance_ = nullptr;
  std::string display_name_;
  std::string version_;
  std::string reason_;
  bool implemented_ = true;
  bool available_ = true;
  bool preset_export_ = false;
  std::string export_format_ = "raw";
  std::vector<std::string> modes_ = {"local"};
  Capabilities capabilities_;
  std::map<std::string, PrivilegeLevel> privileges_;
  std::vector<BackendOperation> operations_;
  std::mutex call_mutex_;
};

std::vector<std::filesystem::path> extension_directories(const BackendEnv& env) {
  std::vector<std::filesystem::path> directories;
  const char* override_dir = std::getenv("VMBRIDGE_BACKEND_DIR");
  if (override_dir != nullptr && *override_dir != '\0') {
    directories.push_back(path_from_utf8(override_dir));
  }
  if (env.paths != nullptr && !env.paths->exe_dir.empty()) {
    directories.push_back(env.paths->exe_dir / "backends");
  }
  return directories;
}

}  // namespace

std::vector<std::unique_ptr<Backend>> load_backend_extensions(
    const BackendEnv& env, std::vector<std::string>* diagnostics) {
  std::vector<std::unique_ptr<Backend>> loaded;
  const std::string suffix = platform::shared_library_suffix();
  for (const auto& directory : extension_directories(env)) {
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec)) continue;
    std::vector<std::filesystem::path> candidates;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
      if (ec) break;
      if (!entry.is_regular_file(ec)) continue;
      if (entry.path().extension().string() == suffix) candidates.push_back(entry.path());
    }
    std::sort(candidates.begin(), candidates.end());
    for (const auto& candidate : candidates) {
      std::string error;
      auto library = platform::open_shared_library(candidate, &error);
      if (!library) {
        if (diagnostics != nullptr) {
          diagnostics->push_back("extension '" + path_to_utf8(candidate) + "' not loaded: " + error);
        }
        continue;
      }
      void* symbol = library->symbol(VMB_BACKEND_ENTRY_NAME, &error);
      if (symbol == nullptr) {
        if (diagnostics != nullptr) {
          diagnostics->push_back("extension '" + path_to_utf8(candidate) + "' not loaded: " + error);
        }
        continue;
      }
      auto entry = reinterpret_cast<vmb_backend_entry_fn>(symbol);
      const vmb_backend_api* api = entry();
      if (api == nullptr || api->abi_version != VMB_BACKEND_ABI_VERSION ||
          api->struct_size < sizeof(vmb_backend_api) || api->create == nullptr ||
          api->destroy == nullptr || api->describe_json == nullptr ||
          api->call_json == nullptr || api->free_string == nullptr) {
        if (diagnostics != nullptr) {
          diagnostics->push_back("extension '" + path_to_utf8(candidate) +
                                 "' not loaded: ABI v1 table is missing or incompatible");
        }
        continue;
      }
      Json host = Json::object();
      host["abi_version"] = VMB_BACKEND_ABI_VERSION;
      host["exe_dir"] = env.paths != nullptr ? path_to_utf8(env.paths->exe_dir) : std::string();
      host["config_dir"] = env.paths != nullptr ? path_to_utf8(env.paths->config_dir) : std::string();
      host["images_dir"] = env.paths != nullptr ? path_to_utf8(env.paths->images_dir) : std::string();
      const std::string host_text = host.dump();
      void* instance = api->create(host_text.c_str());
      if (instance == nullptr) {
        if (diagnostics != nullptr) {
          diagnostics->push_back("extension '" + path_to_utf8(candidate) +
                                 "' not loaded: create() returned null");
        }
        continue;
      }
      char* raw_descriptor = api->describe_json(instance);
      if (raw_descriptor == nullptr) {
        api->destroy(instance);
        if (diagnostics != nullptr) {
          diagnostics->push_back("extension '" + path_to_utf8(candidate) +
                                 "' not loaded: describe_json() returned null");
        }
        continue;
      }
      Json descriptor;
      try {
        descriptor = Json::parse(raw_descriptor);
      } catch (...) {
        api->free_string(raw_descriptor);
        api->destroy(instance);
        if (diagnostics != nullptr) {
          diagnostics->push_back("extension '" + path_to_utf8(candidate) +
                                 "' not loaded: describe_json() returned malformed JSON");
        }
        continue;
      }
      api->free_string(raw_descriptor);
      const std::string id = descriptor.is_object() ? descriptor.value("id", std::string()) : std::string();
      if (!valid_identifier(id)) {
        api->destroy(instance);
        if (diagnostics != nullptr) {
          diagnostics->push_back("extension '" + path_to_utf8(candidate) +
                                 "' not loaded: descriptor has no valid id");
        }
        continue;
      }
      try {
        loaded.push_back(std::make_unique<DynamicBackend>(
            id, std::move(library), api, instance, descriptor));
      } catch (const Error& failure) {
        if (diagnostics != nullptr) {
          diagnostics->push_back("extension '" + path_to_utf8(candidate) + "' not loaded: " +
                                 failure.what());
        }
      } catch (const std::exception& failure) {
        if (diagnostics != nullptr) {
          diagnostics->push_back("extension '" + path_to_utf8(candidate) + "' not loaded: " +
                                 failure.what());
        }
      }
    }
  }
  return loaded;
}

}  // namespace vmb
