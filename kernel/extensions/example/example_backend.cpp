// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
//
// Reference vmbridge backend extension. Build it as a shared library and drop
// it into an `backends` directory next to vmbridge.exe to see it listed by
// `vmbridge backend list`. It is intentionally small: VM records are plain JSON
// files under <images_dir>/example, and two custom operations are exposed
// through `backend operations` / `backend call`.

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>

#include "vmbridge/backend_plugin.h"

namespace {

using Json = nlohmann::json;

std::string kImagesDir;

char* duplicate(const std::string& value) {
  char* out = static_cast<char*>(std::malloc(value.size() + 1));
  if (out == nullptr) return nullptr;
  std::memcpy(out, value.c_str(), value.size() + 1);
  return out;
}

Json ok(Json data = Json::object()) { return Json{{"ok", true}, {"data", std::move(data)}}; }

Json error(const std::string& code, const std::string& message, Json extra = Json::object()) {
  return Json{{"ok", false},
              {"error", Json{{"code", code}, {"message", message}, {"extra", std::move(extra)}}}};
}

std::filesystem::path store_dir() {
  return std::filesystem::path(kImagesDir) / "example";
}

std::filesystem::path record_path(const std::string& ref) {
  return store_dir() / (ref + ".json");
}

bool read_record(const std::string& ref, Json* out, Json* failure) {
  std::ifstream in(record_path(ref), std::ios::binary);
  if (!in) {
    *failure = error("NOT_FOUND", "Example VM not found: " + ref, Json{{"ref", ref}});
    return false;
  }
  try {
    std::ostringstream text;
    text << in.rdbuf();
    *out = Json::parse(text.str());
    if (!out->is_object()) throw std::runtime_error("not an object");
    return true;
  } catch (...) {
    *failure = error("BACKEND_ERROR", "Example VM record is corrupt: " + ref, Json{{"ref", ref}});
    return false;
  }
}

bool write_record(const std::string& ref, const Json& record, std::string* failure) {
  std::error_code ec;
  std::filesystem::create_directories(store_dir(), ec);
  std::ofstream out(record_path(ref), std::ios::binary | std::ios::trunc);
  if (!out) {
    *failure = "Cannot write the example VM record: " + ref;
    return false;
  }
  out << record.dump(2);
  return true;
}

std::string new_ref() {
  static std::mt19937_64 rng{std::random_device{}()};
  char buffer[24];
  std::snprintf(buffer, sizeof(buffer), "example-%016llx",
                static_cast<unsigned long long>(rng()));
  return buffer;
}

Json describe() {
  Json descriptor = Json::object();
  descriptor["id"] = "example";
  descriptor["display_name"] = "Example extension";
  descriptor["version"] = "1.0.0";
  descriptor["implemented"] = true;
  descriptor["available"] = true;
  descriptor["reason"] = "";
  descriptor["modes"] = Json::array({"local"});

  Json capabilities = Json::object();
  capabilities["create"] = true;
  capabilities["configure"] = true;
  capabilities["snapshot"] = false;
  capabilities["remote_connect"] = false;
  capabilities["sandbox_disks"] = false;
  capabilities["screenshot"] = "none";
  capabilities["input"] = "none";
  capabilities["preset_style"] = "filesystem";
  capabilities["extra"] = Json{
      {"note", "Reference ABI v1 extension. VM records are JSON files under "
                   "images/example; custom operations: example.echo, example.stats."}};
  descriptor["capabilities"] = capabilities;

  descriptor["required_privilege"] =
      Json{{"create", "none"}, {"configure", "none"}, {"operation", "none"}};

  Json echo = Json::object();
  echo["name"] = "example.echo";
  echo["title"] = "Echo";
  echo["description"] = "Echo a string through the extension operation channel.";
  Json echo_schema = Json::object();
  echo_schema["type"] = "object";
  echo_schema["properties"] = Json{{"text", Json{{"type", "string"}}}};
  echo_schema["required"] = Json::array({"text"});
  echo["input_schema"] = echo_schema;

  Json stats = Json::object();
  stats["name"] = "example.stats";
  stats["title"] = "Example VM statistics";
  stats["description"] = "Count the example VM records stored by this extension.";
  Json stats_schema = Json::object();
  stats_schema["type"] = "object";
  stats_schema["properties"] = Json::object();
  stats["input_schema"] = stats_schema;

  Json operations = Json::array();
  operations.push_back(echo);
  operations.push_back(stats);
  descriptor["operations"] = operations;
  return descriptor;
}

Json create(const Json& request) {
  const Json spec = request.value("spec", Json::object());
  if (!spec.is_object()) return error("INVALID_ARGUMENT", "create request needs a spec object");
  const std::string name = spec.value("name", std::string("example-vm"));
  if (name.empty() || name.size() > 64) {
    return error("INVALID_ARGUMENT", "Example VM name must be 1-64 characters");
  }
  std::string ref = new_ref();
  Json record = {{"ref", ref},
                 {"name", name},
                 {"state", "off"},
                 {"cpu", spec.value("cpu", 2)},
                 {"mem_mb", spec.value("mem_mb", 2048)},
                 {"disk_gb", spec.value("disk_gb", 40)},
                 {"net", spec.value("net", std::string("nat"))},
                 {"iso", spec.value("iso", std::string())}};
  std::string failure;
  if (!write_record(ref, record, &failure)) return error("BACKEND_ERROR", failure);
  return ok(Json{{"ref", ref}});
}

Json state(const Json& request) {
  const std::string ref = request.value("ref", std::string());
  Json record;
  Json failure;
  if (!read_record(ref, &record, &failure)) return failure;
  return ok(Json{{"state", record.value("state", std::string("unknown"))},
                 {"detail", record}});
}

Json power(const Json& request) {
  const std::string ref = request.value("ref", std::string());
  const std::string action = request.value("action", std::string());
  Json record;
  Json failure;
  if (!read_record(ref, &record, &failure)) return failure;
  std::string next;
  if (action == "start" || action == "resume") next = "running";
  else if (action == "pause") next = "paused";
  else if (action == "stop" || action == "shutdown") next = "off";
  else return error("INVALID_ARGUMENT", "Unknown power action: " + action, Json{{"action", action}});
  record["state"] = next;
  std::string write_failure;
  if (!write_record(ref, record, &write_failure)) return error("BACKEND_ERROR", write_failure);
  return ok();
}

Json configure(const Json& request) {
  const std::string ref = request.value("ref", std::string());
  const Json changes = request.value("changes", Json::object());
  if (!changes.is_object()) return error("INVALID_ARGUMENT", "configure request needs a changes object");
  Json record;
  Json failure;
  if (!read_record(ref, &record, &failure)) return failure;
  for (const auto& [key, value] : changes.items()) {
    if (key == "ref" || key == "state") continue;
    record[key] = value;
  }
  std::string write_failure;
  if (!write_record(ref, record, &write_failure)) return error("BACKEND_ERROR", write_failure);
  return ok();
}

Json destroy(const Json& request) {
  const std::string ref = request.value("ref", std::string());
  std::error_code ec;
  if (!std::filesystem::remove(record_path(ref), ec) || ec) {
    return error("NOT_FOUND", "Example VM not found: " + ref, Json{{"ref", ref}});
  }
  return ok();
}

Json custom_operation(const std::string& name, const Json& request) {
  if (name == "example.echo") {
    const Json args = request.value("args", Json::object());
    if (!args.is_object() || !args.contains("text") || !args["text"].is_string()) {
      return error("INVALID_ARGUMENT", "example.echo needs an argument object with a string `text`");
    }
    const std::string text = args["text"].get<std::string>();
    return ok(Json{{"message", "echo: " + text}, {"length", text.size()}});
  }
  if (name == "example.stats") {
    std::size_t count = 0;
    std::error_code ec;
    if (std::filesystem::is_directory(store_dir(), ec)) {
      for (const auto& entry : std::filesystem::directory_iterator(store_dir(), ec)) {
        if (entry.is_regular_file(ec) && entry.path().extension() == ".json") ++count;
      }
    }
    return ok(Json{{"count", count}, {"directory", std::filesystem::path(kImagesDir).string()}});
  }
  return error("BACKEND_UNSUPPORTED", "Example extension has no operation: " + name,
               Json{{"operation", name}});
}

Json call(const Json& request, const std::string& operation) {
  if (operation == "create") return create(request);
  if (operation == "destroy") return destroy(request);
  if (operation == "power") return power(request);
  if (operation == "state") return state(request);
  if (operation == "configure") return configure(request);
  if (operation == "snapshot.create" || operation == "snapshot.list" ||
      operation == "snapshot.restore" || operation == "snapshot.delete") {
    return error("BACKEND_UNSUPPORTED", "The example extension does not implement snapshots");
  }
  if (operation == "preset.export" || operation == "preset.child") {
    return error("BACKEND_UNSUPPORTED", "The example extension has no preset disks");
  }
  if (operation == "screen.capture" || operation == "input.send" || operation == "connect.info") {
    return error("BACKEND_UNSUPPORTED",
                 "The example extension has no screen, input or remote console");
  }
  if (operation.rfind("op:", 0) == 0) return custom_operation(operation.substr(3), request);
  return error("BACKEND_UNSUPPORTED", "Unknown example extension operation: " + operation,
               Json{{"operation", operation}});
}

void* create_instance(const char* host_json) {
  try {
    const Json host = Json::parse(host_json != nullptr ? host_json : "{}");
    kImagesDir = host.value("images_dir", std::string());
    if (kImagesDir.empty()) kImagesDir = (std::filesystem::current_path() / "images").string();
    return new int(1);
  } catch (...) {
    return nullptr;
  }
}

void destroy_instance(void* instance) {
  delete static_cast<int*>(instance);
  instance = nullptr;
}

char* describe_json(void*) {
  try {
    return duplicate(describe().dump());
  } catch (...) {
    return nullptr;
  }
}

char* call_json(void*, const char* operation, const char* request_json) {
  try {
    Json request = Json::parse(request_json != nullptr ? request_json : "{}");
    return duplicate(call(request, operation != nullptr ? operation : "").dump());
  } catch (const std::exception& failure) {
    return duplicate(error("BACKEND_ERROR", failure.what()).dump());
  } catch (...) {
    return duplicate(error("BACKEND_ERROR", "Unknown example extension failure").dump());
  }
}

void free_string(char* text) { std::free(text); }

const vmb_backend_api kApi = {
    VMB_BACKEND_ABI_VERSION,
    sizeof(vmb_backend_api),
    &create_instance,
    &destroy_instance,
    &describe_json,
    &call_json,
    &free_string,
};

}  // namespace

extern "C" VMB_BACKEND_EXPORT const vmb_backend_api* vmb_backend_entry(void) { return &kApi; }
