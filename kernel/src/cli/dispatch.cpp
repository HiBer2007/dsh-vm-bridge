// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// Command dispatch for the `vmbridge` CLI. Every command returns the unified
// JSON data payload; the envelope, error mapping and auditing live here so all
// three channels (CLI, MCP, DSH plugin) observe identical behaviour.

#include "cli/dispatch.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "core/backends.hpp"
#include "agent/client.hpp"
#include "core/context.hpp"
#include "core/elevation.hpp"
#include "core/i18n.hpp"
#include "core/janitor.hpp"
#include "core/paths.hpp"
#include "core/presets.hpp"
#include "core/privilege.hpp"
#include "core/session.hpp"
#include "core/store.hpp"
#include "mcp/server.hpp"
#include "rfb/client.hpp"
#include "util/args.hpp"
#include "util/credentials.hpp"
#include "util/error.hpp"
#include "util/png.hpp"
#include "util/process.hpp"
#include "util/text.hpp"

#ifndef VMBRIDGE_VERSION
#define VMBRIDGE_VERSION "0.1.0"
#endif

namespace vmb {
namespace {

constexpr const char* kAppName = "vmbridge";

Json ok_envelope(Json data) {
  Json out = Json::object();
  out["ok"] = true;
  out["data"] = std::move(data);
  return out;
}

Json error_envelope(const Error& error) {
  Json payload = Json::object();
  payload["code"] = error_code_name(error.code());
  payload["message"] = error.what();
  for (const auto& [key, value] : error.extra().items()) {
    if (payload.contains(key)) continue;
    payload[key] = value;
  }
  Json out = Json::object();
  out["ok"] = false;
  out["error"] = std::move(payload);
  return out;
}

void print_json(const Json& value, bool pretty) {
  std::cout << (pretty ? value.dump(2) : value.dump()) << std::endl;
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

std::string require_option(const Args& args, const char* name) {
  const auto value = args.maybe(name);
  if (!value.has_value() || value->empty()) {
    fail(ErrorCode::InvalidArgument,
         std::string("Missing required option --") + name,
         {{"option", name}});
  }
  return *value;
}

std::int64_t now_seconds() {
  const auto now = text::parse_instant(text::now_iso8601());
  return now.value_or(0);
}

std::string meta_or(const Context& ctx, const char* key, const std::string& fallback) {
  return ctx.store->meta_get(key, fallback);
}


// ---------------------------------------------------------------------------
// Small IO helpers
// ---------------------------------------------------------------------------

bool stdin_is_console() {
  DWORD mode = 0;
  return ::GetConsoleMode(::GetStdHandle(STD_INPUT_HANDLE), &mode) != 0;
}

bool confirm_on_console(const std::string& question) {
  std::cerr << question << " [y/N] " << std::flush;
  std::string line;
  if (!std::getline(std::cin, line)) return false;
  const std::string answer = text::to_lower(text::trim(line));
  return answer == "y" || answer == "yes";
}

Json read_json_file(const std::string& utf8_path) {
  std::ifstream in(path_from_utf8(utf8_path), std::ios::binary);
  if (!in) return Json();
  std::ostringstream buffer;
  buffer << in.rdbuf();
  try {
    return Json::parse(buffer.str());
  } catch (...) {
    return Json();
  }
}

void write_text_file(const std::string& utf8_path, const std::string& text) {
  std::ofstream out(path_from_utf8(utf8_path), std::ios::binary | std::ios::trunc);
  if (!out) return;
  out << text;
}

// Records the refused command so `privilege elevate --op-ref` can replay exactly
// this operation under an elevated token, and returns the error payload the model
// reads: the original extra fields plus the reference and the ready-made command.
Json enrich_permission_error(Context& ctx, const Args& args, const Error& error) {
  Json extra = error.extra();

  std::string op = "unknown";
  if (const auto from_error = extra.find("op"); from_error != extra.end() &&
                                              from_error->is_string()) {
    op = from_error->get<std::string>();
  }

  Json payload = Json::object();
  payload["argv"] = args.to_tokens();
  payload["op"] = op;
  payload["session"] = ctx.session;
  payload["exe"] = current_executable_path();

  const std::string ref = text::new_id(10);
  ctx.store->privilege_request_add(ref, ctx.session, op, payload);
  ctx.store->privilege_request_purge(24 * 3600);

  extra["op_ref"] = ref;
  extra["elevate_command"] =
      "vmbridge privilege elevate --mode uac-self --op-ref " + ref;
  return extra;
}

// Every mutating command records what it did, for whom and under which token.
class Operation {
 public:
  Operation(Context& ctx, std::string op, std::string vm_id, std::string purpose, Json args)
      : ctx_(ctx),
        op_(std::move(op)),
        vm_id_(std::move(vm_id)),
        purpose_(std::move(purpose)),
        args_(std::move(args)) {}

  void success(const Json& result, const Json& privilege) {
    ctx_.store->audit_add(ctx_.session, vm_id_, op_, purpose_, args_, result, privilege);
    done_ = true;
  }

  void failure(const Error& error, const Json& privilege) {
    Json result = Json::object();
    result["error"] = error_code_name(error.code());
    result["message"] = error.what();
    ctx_.store->audit_add(ctx_.session, vm_id_, op_, purpose_, args_, result, privilege);
    done_ = true;
  }

  ~Operation() {
    if (!done_) {
      Json result = Json::object();
      result["error"] = "ABORTED";
      ctx_.store->audit_add(ctx_.session, vm_id_, op_, purpose_, args_, result, Json::object());
    }
  }

 private:
  Context& ctx_;
  std::string op_;
  std::string vm_id_;
  std::string purpose_;
  Json args_;
  bool done_ = false;
};

Json privilege_snapshot(const TokenInfo& token, PrivilegeLevel required) {
  Json out = Json::object();
  out["required"] = privilege_name(required);
  out["current"] = token.is_admin ? "admin" : "none";
  out["elevated"] = token.is_admin;
  return out;
}

// Gate that all backend-touching paths share.
void gate_privilege(Context& ctx, const Backend* backend, const std::string& op) {
  const PrivilegeLevel required = backend->required_privilege(op);
  const auto options = elevation_options(required, ctx.token, ctx.dsh_mode);
  enforce_privilege(required, ctx.token, "vm." + op, backend->privilege_reason(op), options);
}

VmRecord load_vm(Context& ctx, const std::string& id, const std::string& op) {
  VmRecord vm;
  if (!ctx.store->vm_get(id, &vm)) {
    fail(ErrorCode::NotFound, "VM not found: " + id, {{"vm_id", id}});
  }
  require_access(*ctx.store, ctx.session, vm, op);
  return vm;
}

void refresh_state(Context& ctx, VmRecord& vm) {
  Backend* backend = ctx.registry->find(vm.backend);
  if (backend == nullptr || !backend->implemented()) return;
  const VmRuntimeState runtime = backend->state(ctx.env(), vm.backend_ref);
  if (runtime.state != vm.state) {
    vm.state = runtime.state;
    vm.updated_at = ctx.store->now();
    ctx.store->vm_update(vm);
  }
}

Json vm_view(Context& ctx, const VmRecord& vm, bool include_capabilities) {
  Json out = vm_record_to_json(vm);
  if (include_capabilities) {
    if (const Backend* backend = ctx.registry->find(vm.backend); backend != nullptr) {
      Json caps = capabilities_to_json(backend->capabilities());
      if (agent_client::resolve(*ctx.store, ctx.paths, vm).has_value()) {
        caps["screenshot"] = "full";
        caps["input"] = "full";
        caps["guest_agent"] = true;
      }
      out["backend_capabilities"] = std::move(caps);
    }
  }
  return out;
}

void ensure_not_expired(const VmRecord& vm) {
  if (vm.disposition != "sandbox" || vm.expire_at.empty()) return;
  if (text::seconds_until(vm.expire_at) > 0) return;
  fail(ErrorCode::SandboxExpired,
       "Sandbox VM " + vm.id + " expired at " + vm.expire_at,
       {{"vm_id", vm.id}, {"expired_at", vm.expire_at}, {"disposition", vm.disposition}});
}

// ---------------------------------------------------------------------------
// Commands: introspection
// ---------------------------------------------------------------------------

Json cmd_version() {
  Json out = Json::object();
  out["name"] = kAppName;
  out["version"] = VMBRIDGE_VERSION;
  out["schema"] = 1;
#if defined(_MSC_VER)
  out["compiler"] = std::string("msvc-") + std::to_string(_MSC_VER);
#elif defined(__GNUC__)
  out["compiler"] = std::string("gcc-") + std::to_string(__GNUC__) + "." +
                    std::to_string(__GNUC_MINOR__) + "." + std::to_string(__GNUC_PATCHLEVEL__);
#else
  out["compiler"] = "unknown";
#endif
  out["build_date"] = std::string(__DATE__) + " " + std::string(__TIME__);
  return out;
}

Json cmd_status(Context& ctx) {
  Json out = Json::object();
  out["version"] = VMBRIDGE_VERSION;
  out["session"] = ctx.session;
  out["explicit_session"] = ctx.explicit_session;
  out["user_context"] = ctx.user_context;
  out["dsh_mode"] = ctx.dsh_mode;
  out["token"] = token_to_json(ctx.token);

  Backend* active = nullptr;
  std::string active_source;
  try {
    active = ctx.backend({}, &active_source);
  } catch (const Error&) {
    active = nullptr;
  }
  if (active != nullptr) {
    out["active_backend"] = active->describe(ctx.env());
    out["active_backend_source"] = active_source;
  } else {
    out["active_backend"] = Json(nullptr);
    out["active_backend_source"] = Json(nullptr);
  }
  out["global_backend"] = ctx.globalBackendId();
  const std::string session_backend = ctx.sessionBackendId();
  out["session_backend"] =
      session_backend.empty() ? Json(nullptr) : Json(session_backend);

  out["sandbox_only"] = meta_or(ctx, "sandbox_only", "0") == "1";
  out["config_dir"] = path_to_utf8(ctx.paths.config_dir);
  out["state_db"] = path_to_utf8(ctx.paths.state_db);
  out["images_dir"] = path_to_utf8(ctx.paths.images_dir);

  Json counts = Json::object();
  counts["owned"] = ctx.store->vm_count(ctx.session, "");
  counts["owned_sandbox"] = ctx.store->vm_count(ctx.session, "sandbox");
  counts["owned_persistent"] = ctx.store->vm_count(ctx.session, "persistent");
  out["vm_counts"] = std::move(counts);
  return out;
}

Json cmd_backend_list(Context& ctx, const Args& args) {
  const bool available_only = args.flag("available-only");
  std::string active_source;
  Backend* effective = nullptr;
  try {
    effective = ctx.backend({}, &active_source);
  } catch (const Error&) {
    effective = nullptr;
  }
  const std::string active_id = effective != nullptr ? effective->id() : std::string();

  Json items = Json::array();
  for (const Backend* backend : ctx.registry->all()) {
    Json item = backend->describe(ctx.env());
    item["active"] = backend->id() == active_id;
    if (available_only && !item.value("available", false)) continue;
    items.push_back(std::move(item));
  }
  Json out = Json::object();
  out["backends"] = std::move(items);
  out["default"] = kDefaultBackend;
  out["active"] = active_id;
  out["source"] = active_source.empty() ? Json(nullptr) : Json(active_source);
  out["global"] = ctx.globalBackendId();
  const std::string session_backend = ctx.sessionBackendId();
  out["session_backend"] =
      session_backend.empty() ? Json(nullptr) : Json(session_backend);
  out["sandbox_only"] = meta_or(ctx, "sandbox_only", "0") == "1";
  out["extension_diagnostics"] = ctx.registry->extension_diagnostics();
  return out;
}

Json cmd_backend_status(Context& ctx, const Args& args) {
  const std::string explicit_id = args.get("backend");
  std::string source;
  Backend* effective = ctx.backend({}, &source);
  Backend* backend = explicit_id.empty() ? effective : ctx.backend(explicit_id, &source);
  Json out = backend->describe(ctx.env());
  out["active"] = backend->id() == effective->id();
  out["source"] = source;
  out["effective_backend"] = effective->id();
  out["global_backend"] = ctx.globalBackendId();
  const std::string session_backend = ctx.sessionBackendId();
  out["session_backend"] =
      session_backend.empty() ? Json(nullptr) : Json(session_backend);
  out["sandbox_only"] = meta_or(ctx, "sandbox_only", "0") == "1";
  return out;
}

Json cmd_backend_test(Context& ctx, const Args& args) {
  Backend* backend = ctx.backend(args.get("backend"));
  Json out = backend->describe(ctx.env());

  Json checks = Json::array();
  checks.push_back(Json{{"check", "implemented"}, {"ok", backend->implemented()}});
  checks.push_back(Json{{"check", "available"}, {"ok", out.value("available", false)}});

  const PrivilegeLevel required = backend->required_privilege("create");
  const bool privilege_ok = satisfies(required, ctx.token);
  checks.push_back(Json{{"check", "privilege"},
                        {"ok", privilege_ok},
                        {"required", privilege_name(required)}});

  bool all_ok = true;
  for (const auto& check : checks) {
    if (!check.value("ok", false)) all_ok = false;
  }
  out["checks"] = std::move(checks);
  out["passed"] = all_ok;
  if (!all_ok) {
    if (!backend->implemented()) {
      out["diagnosis"] =
          "backend is not implemented in this build (planned milestone M7)";
    } else {
      out["diagnosis"] = out.value("reason", std::string("backend not ready"));
    }
  }
  return out;
}

Json cmd_backend_use(Context& ctx, const Args& args) {
  const bool clear = args.flag("clear");
  std::string backend_id = args.get("backend");
  if (backend_id.empty()) backend_id = args.get("id");
  if (clear && !backend_id.empty()) {
    fail(ErrorCode::InvalidArgument,
         "Use either a backend id or --clear, not both",
         {{"option", "backend"}});
  }
  if (!clear && backend_id.empty()) {
    fail(ErrorCode::InvalidArgument,
         "backend use needs a backend id (or --clear to follow the global default)",
         {{"option", "backend"}});
  }

  const std::string key = "session_backend:" + ctx.session;
  Json warnings = Json::array();
  if (clear) {
    ctx.store->meta_set(key, "");
  } else {
    Backend* wanted = ctx.registry->find(backend_id);
    if (wanted == nullptr) {
      fail(ErrorCode::InvalidArgument, "Unknown backend: " + backend_id,
           {{"backend", backend_id}});
    }
    if (!wanted->implemented()) {
      warnings.push_back("backend '" + backend_id +
                         "' is not implemented in this build; only availability is reported");
    }
    std::string reason;
    if (wanted->implemented() && !wanted->available(&reason)) {
      warnings.push_back("backend '" + backend_id +
                         "' is not available on this host: " + reason);
    }
    ctx.store->meta_set(key, backend_id);
  }

  std::string source;
  Backend* active = ctx.backend({}, &source);
  const std::string selected = ctx.sessionBackendId();
  Json out = Json::object();
  out["session"] = ctx.session;
  out["backend"] = active->describe(ctx.env());
  out["active_backend"] = active->id();
  out["source"] = source;
  out["global_backend"] = ctx.globalBackendId();
  out["session_backend"] = selected.empty() ? Json(nullptr) : Json(selected);
  out["warnings"] = std::move(warnings);
  out["cleared"] = clear;
  return out;
}

Json cmd_backend_operations(Context& ctx, const Args& args) {
  std::string filter = args.get("backend");
  if (filter.empty()) filter = args.get("id");
  Json items = Json::array();
  for (const Backend* backend : ctx.registry->all()) {
    if (!filter.empty() && backend->id() != filter) continue;
    Json item = Json::object();
    item["id"] = backend->id();
    item["display_name"] = backend->display_name().empty()
                               ? I18n::instance().t(backend->display_key(), backend->id())
                               : backend->display_name();
    item["origin"] = backend->origin();
    Json operations = Json::array();
    for (const auto& operation : backend->extension_operations()) {
      operations.push_back(backend_operation_to_json(operation));
    }
    item["operations"] = std::move(operations);
    items.push_back(std::move(item));
  }
  if (!filter.empty() && items.empty()) {
    fail(ErrorCode::NotFound, "Unknown backend: " + filter, {{"backend", filter}});
  }
  Json out = Json::object();
  out["backends"] = std::move(items);
  if (!filter.empty()) out["backend"] = filter;
  return out;
}

Json cmd_backend_call(Context& ctx, const Args& args) {
  std::string backend_id = args.get("backend");
  if (backend_id.empty()) backend_id = args.get("id");
  std::string operation = args.get("operation");
  if (operation.empty() && args.positionals().size() > 3) {
    operation = args.positionals()[3];
  }
  if (operation.empty()) {
    fail(ErrorCode::InvalidArgument,
         "backend call needs an operation name", {{"option", "operation"}});
  }
  Backend* backend = ctx.backend(backend_id);
  bool supported = false;
  for (const auto& candidate : backend->extension_operations()) {
    if (candidate.name == operation) {
      supported = true;
      break;
    }
  }
  if (!supported) {
    fail(ErrorCode::BackendUnsupported,
         "Backend '" + backend->id() + "' does not provide the operation " + operation,
         {{"backend", backend->id()}, {"operation", operation},
          {"hint", "run `vmbridge backend operations --backend " + backend->id() + "`"}});
  }
  if (!backend->implemented()) {
    fail(ErrorCode::BackendUnsupported,
         "Backend '" + backend->id() + "' is not implemented in this build",
         {{"backend", backend->id()}});
  }
  std::string unavailable;
  if (!backend->available(&unavailable)) {
    fail(ErrorCode::BackendUnavailable,
         "Backend '" + backend->id() + "' is not available: " + unavailable,
         {{"backend", backend->id()}, {"reason", unavailable}, {"available", false}});
  }
  Json call_args = Json::object();
  if (const auto raw = args.maybe("args"); raw && !raw->empty()) {
    try {
      call_args = Json::parse(*raw);
    } catch (...) {
      fail(ErrorCode::InvalidArgument, "--args must be a JSON object",
           {{"option", "args"}});
    }
    if (!call_args.is_object()) {
      fail(ErrorCode::InvalidArgument, "--args must be a JSON object",
           {{"option", "args"}});
    }
  }
  const std::string privilege_op = "operation:" + operation;
  const PrivilegeLevel required = backend->required_privilege(privilege_op);
  const Json privileges = privilege_snapshot(ctx.token, required);
  Json audit_args = Json::object();
  audit_args["backend"] = backend->id();
  audit_args["operation"] = operation;
  audit_args["args"] = call_args;
  Operation audit(ctx, "backend.call", "", args.get("purpose"), audit_args);
  try {
    gate_privilege(ctx, backend, privilege_op);
    const Json data = backend->invoke_extension(ctx.env(), operation, call_args);
    Json out = Json::object();
    out["backend"] = backend->id();
    out["operation"] = operation;
    out["data"] = data;
    audit.success(out, privileges);
    return out;
  } catch (const Error& failure) {
    audit.failure(failure, privileges);
    throw;
  }
}

Json cmd_privilege_status(Context& ctx) {
  Json out = Json::object();
  out["token"] = token_to_json(ctx.token);

  Json backends = Json::array();
  for (const Backend* backend : ctx.registry->all()) {
    const PrivilegeLevel required = backend->required_privilege("create");
    Json item = Json::object();
    item["id"] = backend->id();
    item["required"] = privilege_name(required);
    item["satisfied"] = satisfies(required, ctx.token);
    const std::string reason = backend->privilege_reason("create");
    item["reason"] = reason.empty() ? Json(nullptr) : Json(reason);
    if (!item["satisfied"].get<bool>()) {
      item["options"] =
          elevation_options_to_json(elevation_options(required, ctx.token, ctx.dsh_mode));
    }
    backends.push_back(std::move(item));
  }
  out["backends"] = std::move(backends);
  out["elevate_command"] = "vmbridge privilege elevate --mode uac-self --op-ref <op_ref>";
  return out;
}

// ---------------------------------------------------------------------------
// Commands: setup
// ---------------------------------------------------------------------------

Json cmd_setup(Context& ctx, const Args& args) {
  const std::string backend_id = args.get("backend", kDefaultBackend);
  Backend* backend = ctx.registry->find(backend_id);
  if (backend == nullptr) {
    fail(ErrorCode::InvalidArgument, "Unknown backend: " + backend_id,
         {{"backend", backend_id}});
  }

  // Connection settings are written first so `available` can judge the backend
  // this setup is configuring (for example a PVE endpoint with no local daemon).
  if (const auto endpoint = args.maybe("endpoint"); endpoint && !endpoint->empty()) {
    ctx.store->meta_set(backend_id + ".endpoint", *endpoint);
  }
  if (const auto token = args.maybe("token"); token && !token->empty()) {
    std::string credential_error;
    if (!credentials::save(ctx.paths, backend_id + ".token", *token, &credential_error)) {
      fail(ErrorCode::Internal, "Cannot store the backend token: " + credential_error,
           {{"backend", backend_id}, {"key", backend_id + ".token"}});
    }
  }
  for (const char* key : {"node", "storage", "bridge"}) {
    if (const auto value = args.maybe(key); value && !value->empty()) {
      ctx.store->meta_set(backend_id + "." + key, *value);
    }
  }
  if (const auto value = args.maybe("import-storage"); value && !value->empty()) {
    ctx.store->meta_set(backend_id + ".import_storage", *value);
  }
  if (args.has("insecure") || args.flag("insecure")) {
    ctx.store->meta_set(backend_id + ".insecure", args.flag("insecure") ? "1" : "0");
  }
  if (const auto agent = args.maybe("guest-agent"); agent && !agent->empty()) {
    ctx.store->meta_set("guest_agent.endpoint", *agent);
  }
  if (const auto agent_token = args.maybe("guest-agent-token");
      agent_token && !agent_token->empty()) {
    std::string credential_error;
    if (!credentials::save(ctx.paths, "guest_agent.token", *agent_token,
                           &credential_error)) {
      fail(ErrorCode::Internal, "Cannot store the guest agent token: " + credential_error,
           {{"key", "guest_agent.token"}});
    }
  }

  bool sandbox_only = args.flag("sandbox-only");
  Json warnings = Json::array();

  if (!backend->implemented()) {
    warnings.push_back("backend '" + backend_id +
                       "' is not implemented in this build; only availability is reported");
  }
  std::string availability_reason;
  if (backend->implemented() && !backend->available(&availability_reason)) {
    warnings.push_back("backend '" + backend_id + "' is not available on this host: " +
                       availability_reason);
  }
  if (!sandbox_only && backend_id == "windows-sandbox") {
    // The Windows Sandbox backend has no persistent-VM concept, so selecting it
    // implies sandbox-only mode instead of producing an installation whose
    // default disposition can never work.
    sandbox_only = true;
    warnings.push_back(
        "windows-sandbox can only run sandbox VMs; sandbox-only mode was enabled");
  }

  ctx.store->meta_set("active_backend", backend_id);
  ctx.store->meta_set("sandbox_only", sandbox_only ? "1" : "0");
  ctx.store->meta_set("setup_at", ctx.store->now());
  const std::string max_ttl = args.get("max-ttl-hours");
  if (!max_ttl.empty()) ctx.store->meta_set("sandbox_max_ttl_hours", max_ttl);

  Json out = Json::object();
  out["active_backend"] = backend_id;
  out["sandbox_only"] = sandbox_only;
  out["backend"] = backend->describe(ctx.env());
  out["warnings"] = std::move(warnings);
  out["config_dir"] = path_to_utf8(ctx.paths.config_dir);
  return out;
}

// ---------------------------------------------------------------------------
// Commands: virtual machines
// ---------------------------------------------------------------------------

Json cmd_vm_create(Context& ctx, const Args& args) {
  const std::string name = require_option(args, "name");
  if (name.size() > 64) {
    fail(ErrorCode::InvalidArgument, "--name must be at most 64 bytes",
         {{"option", "name"}});
  }

  const std::string disposition = text::to_lower(args.get("disposition", "persistent"));
  if (disposition != "sandbox" && disposition != "persistent") {
    fail(ErrorCode::InvalidArgument, "--disposition must be sandbox or persistent",
         {{"option", "disposition"}, {"value", disposition}});
  }

  const bool sandbox_only = meta_or(ctx, "sandbox_only", "0") == "1";
  if (sandbox_only && disposition != "sandbox") {
    fail(ErrorCode::SandboxOnly,
         "This installation is sandbox-only; persistent VMs are refused",
         {{"disposition", disposition}, {"sandbox_only", true}});
  }

  std::string expire_at;
  if (disposition == "sandbox") {
    const auto raw = args.maybe("expire-at");
    if (!raw.has_value() || raw->empty()) {
      fail(ErrorCode::InvalidArgument,
           "--expire-at is required for sandbox VMs (ISO-8601 UTC or a relative duration "
           "such as +2h)",
           {{"option", "expire-at"}, {"disposition", disposition}});
    }
    const auto instant = text::parse_instant(*raw);
    if (!instant.has_value()) {
      fail(ErrorCode::InvalidArgument,
           "--expire-at must be an ISO-8601 UTC instant (2026-12-14T20:00:00Z) or a relative "
           "duration like +2h",
           {{"option", "expire-at"}, {"value", *raw}});
    }
    const std::int64_t now = now_seconds();
    if (*instant <= now) {
      fail(ErrorCode::InvalidArgument, "--expire-at must be in the future",
           {{"option", "expire-at"}, {"value", *raw}});
    }
    std::int64_t max_hours = 24;
    try {
      max_hours = std::stoll(meta_or(ctx, "sandbox_max_ttl_hours", "24"));
    } catch (...) {
      max_hours = 24;
    }
    if (*instant - now > max_hours * 3600) {
      fail(ErrorCode::InvalidArgument,
           "expire_at exceeds the configured maximum sandbox lifetime of " +
               std::to_string(max_hours) + " hours",
           {{"option", "expire-at"}, {"max_hours", max_hours}});
    }
    expire_at = text::to_iso8601(*instant);
  } else if (args.has("expire-at")) {
    fail(ErrorCode::InvalidArgument, "--expire-at only applies to sandbox VMs",
         {{"option", "expire-at"}, {"disposition", disposition}});
  }

  std::string preset_id;
  if (const auto preset = args.maybe("preset"); preset && !preset->empty()) {
    preset_id = *preset;
    if (!ctx.store->preset_exists(preset_id)) {
      fail(ErrorCode::NotFound, "Preset not found: " + preset_id,
           {{"preset_id", preset_id}});
    }
  }

  Backend* backend = ctx.backend(args.get("backend"));
  if (!backend->implemented()) {
    fail(ErrorCode::BackendUnsupported,
         "Backend '" + backend->id() + "' is not implemented yet (planned milestone M7)",
         {{"backend", backend->id()}, {"implemented", false}});
  }
  const PrivilegeLevel required = backend->required_privilege("create");
  gate_privilege(ctx, backend, "create");

  VmSpec spec;
  spec.name = name;
  spec.preset_id = preset_id;
  spec.disposition = disposition;
  spec.iso = args.get("iso");
  spec.net = args.get("net", "nat");
  spec.cpu = args.get_int("cpu", 2);
  spec.mem_mb = args.get_int("mem", 2048);
  spec.disk_gb = args.get_int("disk", 40);
  if (spec.cpu <= 0 || spec.mem_mb <= 0 || spec.disk_gb <= 0) {
    fail(ErrorCode::InvalidArgument, "--cpu, --mem and --disk must be positive",
         {{"cpu", spec.cpu}, {"mem_mb", spec.mem_mb}, {"disk_gb", spec.disk_gb}});
  }
  for (const auto& token : args.all("extra")) {
    const std::size_t equals = token.find('=');
    if (equals == std::string::npos) {
      if (token.empty()) {
        fail(ErrorCode::InvalidArgument, "--extra needs a key", {{"option", "extra"}});
      }
      spec.extra[token] = true;
      continue;
    }
    const std::string key = token.substr(0, equals);
    const std::string value = token.substr(equals + 1);
    if (key.empty()) {
      fail(ErrorCode::InvalidArgument, "--extra needs a key before '='",
           {{"option", "extra"}, {"value", token}});
    }
    if (value == "true") {
      spec.extra[key] = true;
    } else if (value == "false") {
      spec.extra[key] = false;
    } else {
      spec.extra[key] = value;
    }
  }

  Json privileges = privilege_snapshot(ctx.token, required);
  Json audit_args = Json::object();
  audit_args["name"] = name;
  audit_args["disposition"] = disposition;
  audit_args["preset_id"] = preset_id;
  audit_args["backend"] = backend->id();
  audit_args["expire_at"] = expire_at;
  audit_args["cpu"] = spec.cpu;
  audit_args["mem_mb"] = spec.mem_mb;
  audit_args["disk_gb"] = spec.disk_gb;
  Operation operation(ctx, "vm.create", "", args.get("purpose"), audit_args);

  VmRecord vm;
  vm.id = text::new_id(12);

  // A preset is always consumed through a writable child disk: the recorded
  // digest is re-verified first, then the backend clones it. The preset image
  // itself is never attached writable (PLAN §5.6).
  PresetRecord preset;
  const bool use_preset = !preset_id.empty();
  if (use_preset) {
    if (!ctx.store->preset_get(preset_id, &preset)) {
      fail(ErrorCode::NotFound, "Preset not found: " + preset_id,
           {{"preset_id", preset_id}});
    }
    std::string verify_error;
    if (!verify_preset_file(preset, &verify_error)) {
      fail(ErrorCode::PresetIntegrityFailed,
           "Preset image failed verification: " + verify_error,
           {{"preset_id", preset_id}, {"path", preset.file_path}});
    }
    if (!backend->capabilities().sandbox_disks) {
      fail(ErrorCode::BackendUnsupported,
           "Backend '" + backend->id() + "' cannot clone preset disks",
           {{"backend", backend->id()}, {"preset_id", preset_id}});
    }
    const auto disk_dir = ctx.paths.images_dir / "vms" / vm.id;
    std::error_code ec;
    std::filesystem::create_directories(disk_dir, ec);
    if (ec) {
      fail(ErrorCode::Internal, "Cannot create the VM disk directory",
           {{"path", path_to_utf8(disk_dir)}, {"reason", ec.message()}});
    }
    const auto child_disk = disk_dir / ("disk." + preset.format);
    const std::string child = backend->create_child_disk(
        ctx.env(), preset.file_path, path_to_utf8(child_disk));
    spec.extra["disk_path"] = child;
    spec.extra["preset_id"] = preset_id;
  }

  vm.backend = backend->id();
  vm.name = name;
  vm.owner_session = ctx.session;
  vm.disposition = disposition;
  vm.expire_at = expire_at;
  vm.preset_id = preset_id;
  vm.created_at = ctx.store->now();
  vm.updated_at = vm.created_at;
  vm.last_purpose = args.get("purpose");
  Json config = Json::object();
  config["cpu"] = spec.cpu;
  config["mem_mb"] = spec.mem_mb;
  config["disk_gb"] = spec.disk_gb;
  config["iso"] = spec.iso;
  config["net"] = spec.net;
  if (!spec.extra.empty()) config["extra"] = spec.extra;
  if (spec.extra.contains("disk_path")) {
    config["disk_path"] = spec.extra["disk_path"];
  }
  vm.config = dump_json_text(config);

  std::vector<std::string> tags;
  for (const auto& tag : args.all("tag")) {
    if (!tag.empty()) tags.push_back(tag);
  }
  vm.tags = text::join(tags, ",");

  try {
    vm.backend_ref = backend->create(ctx.env(), spec);
    const VmRuntimeState runtime = backend->state(ctx.env(), vm.backend_ref);
    vm.state = runtime.state;
    ctx.store->vm_insert(vm);
    if (args.flag("start")) {
      backend->power(ctx.env(), vm.backend_ref, "start");
      vm.state = "running";
      ctx.store->vm_set_state(vm.id, vm.state, args.get("purpose"));
    }
  } catch (const Error& error) {
    // A failed create must not leave an orphaned child disk behind.
    if (use_preset) {
      std::error_code ignored;
      std::filesystem::remove_all(ctx.paths.images_dir / "vms" / vm.id, ignored);
    }
    operation.failure(error, privileges);
    throw;
  }

  Json result = vm_view(ctx, vm, true);
  result["operation"] = "vm.create";
  operation.success(result, privileges);
  return result;
}

Json cmd_vm_list(Context& ctx, const Args& args) {
  VmQuery query;
  query.owner_session = ctx.session;
  query.all_owners = args.flag("all");

  if (const auto owner = args.maybe("owner"); owner && !owner->empty()) {
    if (*owner == "all") {
      query.all_owners = true;
      query.owner_session.clear();
    } else if (*owner != "mine") {
      query.all_owners = false;
      query.owner_session = *owner;
    }
  }
  query.backend = args.get("backend");
  query.state = args.get("state");
  query.disposition = args.get("disposition");
  query.tag = args.get("tag");
  query.text = args.get("text");
  query.preset_id = args.get("preset");
  query.limit = args.get_int("limit", 0);
  query.order = args.get("order", "created_desc");

  const std::vector<VmRecord> rows = ctx.store->vm_list(query);

  Json vms = Json::array();
  int hidden = 0;
  for (VmRecord vm : rows) {
    if (!ctx.user_context && !can_access(*ctx.store, ctx.session, vm)) {
      ++hidden;
      continue;
    }
    refresh_state(ctx, vm);
    vms.push_back(vm_view(ctx, vm, false));
  }

  Json out = Json::object();
  out["vms"] = std::move(vms);
  out["total"] = static_cast<int>(out["vms"].size());
  out["hidden_unauthorized"] = hidden;
  out["session"] = ctx.session;
  out["scope"] = query.all_owners ? "all" : "session";
  return out;
}

Json cmd_vm_get(Context& ctx, const Args& args) {
  const std::string id = require_option(args, "id");
  VmRecord vm = load_vm(ctx, id, "get");
  refresh_state(ctx, vm);
  Json out = vm_view(ctx, vm, true);
  out["audit"] = Json::array();
  for (const auto& record : ctx.store->audit_list("", id, 5)) {
    out["audit"].push_back(audit_record_to_json(record));
  }
  return out;
}

Json cmd_vm_power(Context& ctx, const Args& args, const std::string& action) {
  const std::string id = require_option(args, "id");
  VmRecord vm = load_vm(ctx, id, action);
  if (action == "start" || action == "resume") ensure_not_expired(vm);

  Backend* backend = ctx.registry->find(vm.backend);
  if (backend == nullptr) {
    fail(ErrorCode::BackendUnsupported, "VM references an unknown backend: " + vm.backend,
         {{"vm_id", vm.id}, {"backend", vm.backend}});
  }
  if (!backend->implemented()) {
    fail(ErrorCode::BackendUnsupported,
         "Backend '" + backend->id() + "' is not implemented yet (planned milestone M7)",
         {{"backend", backend->id()}});
  }
  const PrivilegeLevel required = backend->required_privilege(action);
  gate_privilege(ctx, backend, action);

  Json privileges = privilege_snapshot(ctx.token, required);
  Json audit_args = Json::object();
  audit_args["action"] = action;
  audit_args["force"] = args.flag("force");
  Operation operation(ctx, "vm." + action, vm.id, args.get("purpose"), audit_args);

  try {
    backend->power(ctx.env(), vm.backend_ref, action);
    const VmRuntimeState runtime = backend->state(ctx.env(), vm.backend_ref);
    vm.state = runtime.state;
    ctx.store->vm_set_state(vm.id, vm.state, args.get("purpose"));
  } catch (const Error& error) {
    operation.failure(error, privileges);
    throw;
  }

  Json result = vm_view(ctx, vm, false);
  result["action"] = action;
  operation.success(result, privileges);
  return result;
}

Json cmd_vm_delete(Context& ctx, const Args& args) {
  const std::string id = require_option(args, "id");
  VmRecord vm = load_vm(ctx, id, "delete");

  Backend* backend = ctx.registry->find(vm.backend);
  Json privileges = Json::object();
  Operation operation(ctx, "vm.delete", vm.id, args.get("purpose"),
                      Json{{"purge", args.flag("purge")}});

  if (backend != nullptr && backend->implemented()) {
    const PrivilegeLevel required = backend->required_privilege("destroy");
    gate_privilege(ctx, backend, "destroy");
    privileges = privilege_snapshot(ctx.token, required);
    try {
      backend->destroy(ctx.env(), vm.backend_ref);
    } catch (const Error& error) {
      operation.failure(error, privileges);
      throw;
    }
  }
  ctx.store->vm_delete(vm.id);
  // A preset-backed VM has its own child disk directory under images\vms\<id>;
  // the backend destroy above only removes backend-owned state.
  {
    std::error_code ignored;
    std::filesystem::remove_all(ctx.paths.images_dir / "vms" / vm.id, ignored);
  }

  Json out = Json::object();
  out["id"] = vm.id;
  out["deleted"] = true;
  out["name"] = vm.name;
  operation.success(out, privileges);
  return out;
}

Json cmd_vm_configure(Context& ctx, const Args& args) {
  const std::string id = require_option(args, "id");
  VmRecord vm = load_vm(ctx, id, "configure");

  Backend* backend = ctx.registry->find(vm.backend);
  if (backend == nullptr) {
    fail(ErrorCode::BackendUnsupported, "VM references an unknown backend: " + vm.backend,
         {{"vm_id", vm.id}});
  }
  if (!backend->implemented()) {
    fail(ErrorCode::BackendUnsupported,
         "Backend '" + backend->id() + "' is not implemented yet (planned milestone M7)",
         {{"backend", backend->id()}});
  }
  const PrivilegeLevel required = backend->required_privilege("configure");
  gate_privilege(ctx, backend, "configure");

  Json changes = Json::object();
  if (args.has("cpu")) changes["cpu"] = args.get_int("cpu", 0);
  if (args.has("mem")) changes["mem_mb"] = args.get_int("mem", 0);
  if (args.has("disk")) changes["disk_gb"] = args.get_int("disk", 0);
  if (const auto name = args.maybe("name"); name && !name->empty()) changes["name"] = *name;
  if (changes.empty() && !args.has("tag")) {
    fail(ErrorCode::InvalidArgument,
         "Nothing to configure: pass at least one of --cpu, --mem, --disk, --name, --tag",
         {{"option", "id"}});
  }

  Json privileges = privilege_snapshot(ctx.token, required);
  Operation operation(ctx, "vm.configure", vm.id, args.get("purpose"), changes);

  try {
    backend->configure(ctx.env(), vm.backend_ref, changes);
    Json config = parse_json_text(vm.config);
    for (const auto& [key, value] : changes.items()) {
      if (key == "name") continue;
      config[key] = value;
    }
    vm.config = dump_json_text(config);
    if (const auto name = changes.find("name"); name != changes.end()) {
      vm.name = name->get<std::string>();
    }
    if (args.has("tag")) {
      std::vector<std::string> tags;
      for (const auto& tag : args.all("tag")) {
        if (!tag.empty()) tags.push_back(tag);
      }
      vm.tags = text::join(tags, ",");
    }
    vm.updated_at = ctx.store->now();
    ctx.store->vm_update(vm);
  } catch (const Error& error) {
    operation.failure(error, privileges);
    throw;
  }

  Json result = vm_view(ctx, vm, false);
  result["changed"] = changes;
  operation.success(result, privileges);
  return result;
}

Json cmd_vm_state(Context& ctx, const Args& args) {
  const std::string id = require_option(args, "id");
  VmRecord vm = load_vm(ctx, id, "state");
  refresh_state(ctx, vm);
  Json out = Json::object();
  out["id"] = vm.id;
  out["state"] = vm.state;
  out["disposition"] = vm.disposition;
  out["expire_at"] = vm.expire_at.empty() ? Json(nullptr) : Json(vm.expire_at);
  out["remaining_seconds"] =
      vm.expire_at.empty() ? Json(nullptr) : Json(text::seconds_until(vm.expire_at));
  return out;
}

// ---------------------------------------------------------------------------
// Commands: VM snapshots
// ---------------------------------------------------------------------------

struct SnapshotTarget {
  VmRecord vm;
  Backend* backend = nullptr;
  PrivilegeLevel required = PrivilegeLevel::None;
};

SnapshotTarget snapshot_target(Context& ctx, const Args& args) {
  const std::string id = require_option(args, "id");
  VmRecord vm = load_vm(ctx, id, "snapshot");
  Backend* backend = ctx.registry->find(vm.backend);
  if (backend == nullptr) {
    fail(ErrorCode::BackendUnsupported,
         "VM references an unknown backend: " + vm.backend,
         {{"vm_id", vm.id}, {"backend", vm.backend}, {"capability", "snapshot"}});
  }
  if (!backend->implemented()) {
    fail(ErrorCode::BackendUnsupported,
         "Backend '" + backend->id() + "' is not implemented yet (planned milestone M7)",
         {{"vm_id", vm.id}, {"backend", backend->id()}, {"capability", "snapshot"}});
  }
  if (!backend->capabilities().snapshot) {
    fail(ErrorCode::BackendUnsupported,
         "Backend '" + backend->id() + "' does not support VM snapshots",
         {{"vm_id", vm.id},
          {"backend", backend->id()},
          {"capability", "snapshot"}});
  }
  gate_privilege(ctx, backend, "snapshot");
  SnapshotTarget target;
  target.vm = std::move(vm);
  target.backend = backend;
  target.required = backend->required_privilege("snapshot");
  return target;
}

std::string default_snapshot_name() {
  std::string digits;
  for (const char c : text::now_iso8601()) {
    if (c >= '0' && c <= '9') digits.push_back(c);
  }
  if (digits.size() > 14) digits.resize(14);
  if (digits.size() < 14) return "snap-" + text::new_id(8);
  return "snap-" + digits + "-" + text::new_id(4);
}

Json cmd_vm_snapshot_create(Context& ctx, const Args& args) {
  SnapshotTarget target = snapshot_target(ctx, args);
  ensure_not_expired(target.vm);
  std::string name = args.get("name");
  if (name.empty()) {
    if (args.has("name")) require_valid_snapshot_name(name);
    name = default_snapshot_name();
  }
  require_valid_snapshot_name(name);
  const std::string description = args.get("description");

  Json audit_args = Json::object();
  audit_args["backend"] = target.backend->id();
  audit_args["name"] = name;
  audit_args["description"] = description;
  Operation operation(ctx, "vm.snapshot.create", target.vm.id, args.get("purpose"),
                      audit_args);
  const Json privileges = privilege_snapshot(ctx.token, target.required);
  SnapshotInfo info;
  try {
    info = target.backend->snapshot_create(ctx.env(), target.vm.backend_ref, name,
                                           description);
  } catch (const Error& error) {
    operation.failure(error, privileges);
    throw;
  }

  Json result = snapshot_to_json(info);
  result["vm_id"] = target.vm.id;
  result["backend"] = target.backend->id();
  result["operation"] = "vm.snapshot.create";
  operation.success(result, privileges);
  return result;
}

Json cmd_vm_snapshot_list(Context& ctx, const Args& args) {
  SnapshotTarget target = snapshot_target(ctx, args);
  Operation operation(ctx, "vm.snapshot.list", target.vm.id, args.get("purpose"),
                      Json{{"backend", target.backend->id()}});
  const Json privileges = privilege_snapshot(ctx.token, target.required);
  std::vector<SnapshotInfo> snapshots;
  try {
    snapshots = target.backend->snapshot_list(ctx.env(), target.vm.backend_ref);
  } catch (const Error& error) {
    operation.failure(error, privileges);
    throw;
  }

  Json entries = Json::array();
  for (const auto& snapshot : snapshots) entries.push_back(snapshot_to_json(snapshot));
  Json result = Json::object();
  result["vm_id"] = target.vm.id;
  result["backend"] = target.backend->id();
  result["snapshots"] = std::move(entries);
  result["total"] = static_cast<int>(result["snapshots"].size());
  operation.success(result, privileges);
  return result;
}

Json cmd_vm_snapshot_restore(Context& ctx, const Args& args) {
  SnapshotTarget target = snapshot_target(ctx, args);
  ensure_not_expired(target.vm);
  const std::string name = require_option(args, "name");
  require_valid_snapshot_name(name);

  Json audit_args = Json::object();
  audit_args["backend"] = target.backend->id();
  audit_args["name"] = name;
  Operation operation(ctx, "vm.snapshot.restore", target.vm.id, args.get("purpose"),
                      audit_args);
  const Json privileges = privilege_snapshot(ctx.token, target.required);
  SnapshotInfo info;
  std::string live_state = target.vm.state;
  try {
    info = target.backend->snapshot_restore(ctx.env(), target.vm.backend_ref, name);
    const VmRuntimeState runtime = target.backend->state(ctx.env(), target.vm.backend_ref);
    live_state = runtime.state;
    ctx.store->vm_set_state(target.vm.id, live_state, args.get("purpose"));
  } catch (const Error& error) {
    operation.failure(error, privileges);
    throw;
  }

  const Json snapshot_json = snapshot_to_json(info);
  Json result = snapshot_json;
  result["vm_id"] = target.vm.id;
  result["backend"] = target.backend->id();
  result["name"] = info.name;
  result["restored"] = true;
  result["state"] = live_state;
  result["snapshot"] = snapshot_json;
  operation.success(result, privileges);
  return result;
}

Json cmd_vm_snapshot_delete(Context& ctx, const Args& args) {
  SnapshotTarget target = snapshot_target(ctx, args);
  const std::string name = require_option(args, "name");
  require_valid_snapshot_name(name);

  Json audit_args = Json::object();
  audit_args["backend"] = target.backend->id();
  audit_args["name"] = name;
  Operation operation(ctx, "vm.snapshot.delete", target.vm.id, args.get("purpose"),
                      audit_args);
  const Json privileges = privilege_snapshot(ctx.token, target.required);
  try {
    target.backend->snapshot_delete(ctx.env(), target.vm.backend_ref, name);
  } catch (const Error& error) {
    operation.failure(error, privileges);
    throw;
  }

  Json result = Json::object();
  result["vm_id"] = target.vm.id;
  result["backend"] = target.backend->id();
  result["name"] = name;
  result["deleted"] = true;
  operation.success(result, privileges);
  return result;
}

// ---------------------------------------------------------------------------
// Commands: presets
// ---------------------------------------------------------------------------

Json cmd_preset_list(Context& ctx, const Args& args) {
  PresetQuery query;
  query.ns = args.get("ns");
  query.name_like = args.get("name");
  query.tag = args.get("tag");
  query.os = args.get("os");
  query.arch = args.get("arch");
  query.backend_compat = args.get("backend");
  query.text = args.get("text");
  if (const auto size = args.maybe("min-size"); size && !size->empty()) {
    query.min_size = args.get_int64("min-size", -1);
  }
  if (const auto size = args.maybe("max-size"); size && !size->empty()) {
    query.max_size = args.get_int64("max-size", -1);
  }
  query.sort = args.get("sort", "created_desc");
  query.limit = args.get_int("limit", 0);

  const auto rows = ctx.store->preset_list(query);
  Json presets = Json::array();
  for (const auto& preset : rows) {
    Json item = preset_record_to_json(preset);
    item["vm_refs"] = ctx.store->vm_count_by_preset(preset.id);
    presets.push_back(std::move(item));
  }
  Json out = Json::object();
  out["presets"] = std::move(presets);
  out["total"] = static_cast<int>(out["presets"].size());
  return out;
}

Json cmd_preset_get(Context& ctx, const Args& args) {
  const std::string id = require_option(args, "id");
  PresetRecord preset;
  if (!ctx.store->preset_get(id, &preset)) {
    fail(ErrorCode::NotFound, "Preset not found: " + id, {{"preset_id", id}});
  }
  Json out = preset_record_to_json(preset);
  out["vm_refs"] = ctx.store->vm_count_by_preset(id);
  return out;
}

// `preset register` (seal a VM, or import a file) and `preset import` share this
// path so the metadata rules and read-only handling never diverge.
Json cmd_preset_register(Context& ctx, const Args& args, bool seal_from_vm) {
  PresetInput input;
  // Metadata is validated as a set by register_preset so a missing summary and a
  // missing detail are reported together, not one per invocation.
  input.id = args.get("id");
  input.title = args.get("title");
  input.summary = args.get("summary");
  input.detail = args.get("detail");
  input.os = args.get("os");
  input.arch = args.get("arch");
  input.format = args.get("format");
  input.version = args.get("version");
  for (const auto& tag : args.all("tag")) input.tags.push_back(tag);
  for (const auto& compat : args.all("compat")) input.backend_compat.push_back(compat);

  std::filesystem::path staging;
  std::string source_vm_id;

  if (seal_from_vm) {
    source_vm_id = require_option(args, "from-vm");
    VmRecord vm = load_vm(ctx, source_vm_id, "preset.register");

    // Sealing stops the machine, so it needs the same human gate as any other
    // disruptive operation.
    if (!args.flag("yes")) {
      if (!stdin_is_console()) {
        fail(ErrorCode::InvalidArgument,
             "Sealing a VM into a preset stops it: re-run with --yes",
             {{"hint", "vmbridge preset register --from-vm " + source_vm_id +
                           " --id <ns:name> --title <t> --summary <s> --detail <d> --yes"}});
      }
      if (!confirm_on_console("Stop VM '" + vm.name + "' and seal it into preset '" +
                              input.id + "'?")) {
        fail(ErrorCode::ElevationDenied, "Sealing cancelled by the user",
             {{"vm_id", source_vm_id}});
      }
    }

    Backend* backend = ctx.registry->find(vm.backend);
    if (backend == nullptr || !backend->implemented() || !backend->supports_preset_export()) {
      fail(ErrorCode::BackendUnsupported,
           "Backend '" + vm.backend + "' cannot export a disk image into a preset yet "
           "(planned milestone M7)",
           {{"backend", vm.backend}, {"vm_id", vm.id}});
    }
    gate_privilege(ctx, backend, "snapshot");

    if (vm.state == "running" || vm.state == "paused") {
      try {
        backend->power(ctx.env(), vm.backend_ref, "shutdown");
        ctx.store->vm_set_state(vm.id, "off", args.get("purpose"));
      } catch (const Error&) {
        // Export still decides: a backend may export a stopped image regardless.
      }
    }

    staging = ctx.paths.images_dir / "presets" / ".staging" /
              (text::new_id(8) + ".export");
    std::error_code ec;
    std::filesystem::create_directories(staging.parent_path(), ec);
    backend->export_disk(ctx.env(), vm.backend_ref, path_to_utf8(staging));
    input.source_path = path_to_utf8(staging);
    if (input.format.empty() && backend != nullptr) {
      input.format = backend->export_format();
    }
  } else {
    input.source_path = args.get("file");
  }

  PresetRecord record;
  try {
    record = register_preset(*ctx.store, ctx.paths, input);
  } catch (const Error&) {
    if (!staging.empty()) {
      std::error_code ignored;
      std::filesystem::remove(staging, ignored);
    }
    throw;
  }
  if (!staging.empty()) {
    std::error_code ignored;
    std::filesystem::remove(staging, ignored);
  }

  Json audited = Json::object();
  audited["preset_id"] = record.id;
  audited["source_vm"] = source_vm_id;
  audited["size_bytes"] = record.size_bytes;
  audited["sha256"] = record.sha256;
  ctx.store->audit_add(ctx.session, source_vm_id, "preset.register", args.get("purpose"),
                       audited, Json{{"read_only", true}}, Json{{"required", "none"}});

  Json out = preset_record_to_json(record);
  out["vm_refs"] = ctx.store->vm_count_by_preset(record.id);
  out["imported"] = true;
  return out;
}

Json cmd_preset_remove(Context& ctx, const Args& args) {
  const std::string id = require_option(args, "id");
  PresetRecord preset;
  if (!ctx.store->preset_get(id, &preset)) {
    fail(ErrorCode::NotFound, "Preset not found: " + id, {{"preset_id", id}});
  }

  if (!args.flag("yes") && !args.flag("confirm")) {
    fail(ErrorCode::InvalidArgument,
         "Removing a preset deletes its image: re-run with --yes",
         {{"preset_id", id},
          {"hint", "vmbridge preset remove --id " + id + " --yes"}});
  }

  // Reference protection: a preset with live children must not disappear under
  // them (PLAN §5.6).
  const std::int64_t refs = ctx.store->vm_count_by_preset(id);
  if (refs > 0) {
    VmQuery query;
    query.all_owners = true;
    query.preset_id = id;
    Json referencing = Json::array();
    for (const auto& vm : ctx.store->vm_list(query)) {
      referencing.push_back(Json{{"id", vm.id}, {"name", vm.name},
                                 {"state", vm.state}, {"owner_session", vm.owner_session}});
    }
    fail(ErrorCode::PresetInUse,
         "Preset " + id + " is still referenced by " + std::to_string(refs) + " VM(s)",
         {{"preset_id", id}, {"vms", referencing}});
  }

  const std::string file_path = preset.file_path;
  remove_preset(*ctx.store, ctx.paths, id);

  Json audited = Json::object();
  audited["preset_id"] = id;
  audited["file"] = file_path;
  ctx.store->audit_add(ctx.session, "", "preset.remove", args.get("purpose"), audited,
                       Json{{"removed", true}}, Json{{"required", "none"}});

  Json out = Json::object();
  out["id"] = id;
  out["removed"] = true;
  out["file"] = file_path;
  return out;
}

// ---------------------------------------------------------------------------
// Commands: audit / auth
// ---------------------------------------------------------------------------

Json cmd_audit_list(Context& ctx, const Args& args) {
  const std::string session = args.get("session");
  const std::string vm_id = args.get("vm");
  const int limit = args.get_int("limit", 50);
  Json records = Json::array();
  for (const auto& record : ctx.store->audit_list(session, vm_id, limit)) {
    records.push_back(audit_record_to_json(record));
  }
  Json out = Json::object();
  out["records"] = std::move(records);
  return out;
}

Json cmd_auth_list(Context& ctx, const Args& args) {
  // `--all` is the UI's view: every grant, cross-session, for the human at the
  // console. An agent session may only see its own grants.
  if (args.flag("all") && !ctx.user_context) {
    fail(ErrorCode::NoGrant,
         "Listing every grant requires the user context; an agent session sees its own",
         {{"hint", "use `auth list` without --all from a session"}});
  }
  const std::string owner = args.flag("all") ? std::string() : args.get("owner", ctx.session);
  Json grants = Json::array();
  for (const auto& grant : ctx.store->grant_list(owner)) {
    grants.push_back(grant_record_to_json(grant));
  }
  Json out = Json::object();
  out["grants"] = std::move(grants);
  out["owner_session"] = owner.empty() ? Json("all") : Json(owner);
  return out;
}

// ---------------------------------------------------------------------------
// Commands: screen and input (M3)
// ---------------------------------------------------------------------------

struct ScreenTarget {
  VmRecord vm;
  Backend* backend = nullptr;
};

ScreenTarget resolve_screen_target(Context& ctx, const Args& args, const char* op) {
  const std::string id = require_option(args, "id");
  ScreenTarget target;
  target.vm = load_vm(ctx, id, op);

  Backend* backend = ctx.registry->find(target.vm.backend);
  if (backend == nullptr) {
    fail(ErrorCode::BackendUnsupported, "VM references an unknown backend: " +
                                             target.vm.backend,
         {{"vm_id", target.vm.id}, {"backend", target.vm.backend}});
  }
  if (!backend->implemented()) {
    fail(ErrorCode::NotImplemented,
         "Backend '" + backend->id() + "' is not implemented yet (planned milestone M7)",
         {{"backend", backend->id()}, {"vm_id", target.vm.id}, {"milestone", "M7"}});
  }
  if (!backend->supports_screen() &&
      !agent_client::resolve(*ctx.store, ctx.paths, target.vm).has_value()) {
    fail(ErrorCode::BackendUnsupported,
         "Backend '" + backend->id() + "' does not provide screen capture or input injection",
         {{"backend", backend->id()},
          {"vm_id", target.vm.id},
          {"capabilities", capabilities_to_json(backend->capabilities())}});
  }
  target.backend = backend;
  return target;
}

ScreenTarget resolve_connect_target(Context& ctx, const Args& args, const char* op) {
  const std::string id = require_option(args, "id");
  ScreenTarget target;
  target.vm = load_vm(ctx, id, op);

  Backend* backend = ctx.registry->find(target.vm.backend);
  if (backend == nullptr) {
    fail(ErrorCode::BackendUnsupported,
         "VM references an unknown backend: " + target.vm.backend,
         {{"vm_id", target.vm.id}, {"backend", target.vm.backend}});
  }
  if (!backend->implemented()) {
    fail(ErrorCode::NotImplemented,
         "Backend '" + backend->id() + "' is not implemented yet (planned milestone M7)",
         {{"backend", backend->id()}, {"vm_id", target.vm.id}, {"milestone", "M7"}});
  }
  if (!backend->capabilities().remote_connect) {
    fail(ErrorCode::BackendUnsupported,
         "Backend '" + backend->id() + "' has no remote console",
         {{"backend", backend->id()},
          {"vm_id", target.vm.id},
          {"capabilities", capabilities_to_json(backend->capabilities())}});
  }
  target.backend = backend;
  return target;
}

std::string make_screen_path(const Context& ctx, const std::string& vm_id,
                             const std::string& suffix) {
  std::error_code ec;
  const auto dir = ctx.paths.images_dir / "screens";
  std::filesystem::create_directories(dir, ec);
  const std::string stamp =
      text::replace_all(text::replace_all(text::now_iso8601(), ":", "-"), ".", "-");
  return path_to_utf8(dir / (vm_id + "-" + stamp + suffix));
}

Json cmd_screen_capture(Context& ctx, const Args& args) {
  const ScreenTarget target = resolve_screen_target(ctx, args, "screenshot");
  gate_privilege(ctx, target.backend, "screenshot");

  const PrivilegeLevel required = target.backend->required_privilege("screenshot");
  Json privileges = privilege_snapshot(ctx.token, required);
  Json audit_args = Json::object();
  audit_args["vm_id"] = target.vm.id;
  Operation operation(ctx, "screen.capture", target.vm.id, args.get("purpose"),
                      audit_args);

  const auto agent = agent_client::resolve(*ctx.store, ctx.paths, target.vm);
  rfb::ScreenFrame frame;
  try {
    frame = agent.has_value()
                ? agent_client::screenshot(*agent)
                : target.backend->screenshot(ctx.env(), target.vm.backend_ref);
  } catch (const Error& error) {
    operation.failure(error, privileges);
    throw;
  }

  std::string out = args.get("out");
  if (out.empty()) out = make_screen_path(ctx, target.vm.id, ".png");

  std::size_t bytes = 0;
  try {
    bytes = png::write_png(path_from_utf8(out), frame);
  } catch (const Error& error) {
    operation.failure(error, privileges);
    throw;
  }

  Json result = Json::object();
  result["vm_id"] = target.vm.id;
  result["backend"] = target.backend->id();
  result["path"] = out;
  result["width"] = frame.width;
  result["height"] = frame.height;
  result["bytes"] = bytes;
  operation.success(result, privileges);
  return result;
}

Json cmd_screen_stream(Context& ctx, const Args& args) {
  const ScreenTarget target = resolve_screen_target(ctx, args, "screenshot");
  gate_privilege(ctx, target.backend, "screenshot");

  const int frames = std::max(1, args.get_int("frames", 3));
  const int interval_ms = std::max(0, args.get_int("interval-ms", 300));
  std::string out_dir = args.get("out-dir");
  if (out_dir.empty()) {
    out_dir = path_to_utf8(ctx.paths.images_dir / "screens" / target.vm.id);
  }
  std::error_code ec;
  std::filesystem::create_directories(path_from_utf8(out_dir), ec);
  if (ec) {
    fail(ErrorCode::Internal, "Cannot create the frame directory",
         {{"path", out_dir}, {"reason", ec.message()}});
  }

  Json written = Json::array();
  int width = 0;
  int height = 0;
  const auto agent = agent_client::resolve(*ctx.store, ctx.paths, target.vm);
  for (int index = 0; index < frames; ++index) {
    const rfb::ScreenFrame frame =
        agent.has_value()
            ? agent_client::screenshot(*agent)
            : target.backend->screenshot(ctx.env(), target.vm.backend_ref);
    width = frame.width;
    height = frame.height;
    const auto frame_path =
        path_from_utf8(out_dir) / ("frame-" + std::to_string(index) + ".png");
    const std::size_t bytes = png::write_png(frame_path, frame);
    written.push_back(Json{{"path", path_to_utf8(frame_path)}, {"bytes", bytes}});
    if (index + 1 < frames && interval_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
    }
  }

  ctx.store->audit_add(ctx.session, target.vm.id, "screen.stream", args.get("purpose"),
                       Json{{"frames", frames}},
                       Json{{"written", written.size()}},
                       privilege_snapshot(ctx.token,
                                          target.backend->required_privilege("screenshot")));

  Json out = Json::object();
  out["vm_id"] = target.vm.id;
  out["backend"] = target.backend->id();
  out["dir"] = out_dir;
  out["frames"] = std::move(written);
  out["width"] = width;
  out["height"] = height;
  out["note"] =
      "Writes PNG frames to files; the DSH plugin pushes live frames over its "
      "/vm-bridge/screenshot/stream WebSocket.";
  return out;
}

Json cmd_connect_info(Context& ctx, const Args& args) {
  const ScreenTarget target = resolve_connect_target(ctx, args, "connect");
  gate_privilege(ctx, target.backend, "connect");

  Json out = target.backend->connect_info(ctx.env(), target.vm.backend_ref);
  out["vm_id"] = target.vm.id;
  out["backend"] = target.backend->id();
  out["capabilities"] = capabilities_to_json(target.backend->capabilities());
  ctx.store->audit_add(ctx.session, target.vm.id, "connect.info", args.get("purpose"),
                       Json::object(), Json{{"kind", out.value("kind", std::string())}},
                       privilege_snapshot(ctx.token,
                                          target.backend->required_privilege("connect")));
  return out;
}

Json cmd_input_send(Context& ctx, const Args& args) {
  const ScreenTarget target = resolve_screen_target(ctx, args, "input");
  gate_privilege(ctx, target.backend, "input");

  std::vector<InputEvent> events;
  int pointer_x = args.get_int("x", 0);
  int pointer_y = args.get_int("y", 0);

  // Coordinates use the unambiguous "x,y" form: the argv parser would otherwise
  // have to guess whether the token after --move is a coordinate or a command.
  const auto parse_pair = [](const std::string& spec, int* first, int* second) {
    const auto parts = text::split(spec, ',');
    if (parts.empty() || parts[0].empty()) {
      fail(ErrorCode::InvalidArgument, "Expected coordinates as <x>,<y>",
           {{"value", spec}});
    }
    try {
      *first = std::stoi(text::trim(parts[0]));
      if (parts.size() >= 2 && !parts[1].empty()) *second = std::stoi(text::trim(parts[1]));
    } catch (...) {
      fail(ErrorCode::InvalidArgument, "Coordinates must be integers",
           {{"value", spec}});
    }
  };

  if (args.has("move")) {
    InputEvent event;
    event.kind = InputEvent::Kind::Move;
    parse_pair(args.get("move"), &event.x, &event.y);
    pointer_x = event.x;
    pointer_y = event.y;
    events.push_back(event);
  }

  if (args.has("click")) {
    const std::string button = text::to_lower(args.get("click", "left"));
    InputEvent event;
    event.kind = InputEvent::Kind::Click;
    event.x = pointer_x;
    event.y = pointer_y;
    event.double_click = args.flag("double");
    if (button == "left") {
      event.button = rfb::MouseButton::Left;
    } else if (button == "right") {
      event.button = rfb::MouseButton::Right;
    } else if (button == "middle") {
      event.button = rfb::MouseButton::Middle;
    } else {
      fail(ErrorCode::InvalidArgument, "--click must be left, right or middle",
           {{"option", "click"}, {"value", button}});
    }
    events.push_back(event);
  }

  if (args.has("wheel")) {
    InputEvent event;
    event.kind = InputEvent::Kind::Wheel;
    event.x = pointer_x;
    event.y = pointer_y;
    parse_pair(args.get("wheel"), &event.dx, &event.dy);
    events.push_back(event);
  }

  if (const auto value = args.maybe("text"); value && !value->empty()) {
    InputEvent event;
    event.kind = InputEvent::Kind::Text;
    event.text = *value;
    events.push_back(event);
  }

  if (const auto value = args.maybe("key"); value && !value->empty()) {
    InputEvent event;
    event.kind = InputEvent::Kind::Key;
    event.key = *value;
    events.push_back(event);
  }

  if (const auto value = args.maybe("combo"); value && !value->empty()) {
    InputEvent event;
    event.kind = InputEvent::Kind::Combo;
    event.combo = *value;
    events.push_back(event);
  }

  if (events.empty()) {
    fail(ErrorCode::InvalidArgument,
         "Nothing to send: pass --move, --click, --wheel, --text, --key or --combo",
         {{"hint", "vmbridge input send --id <vm> --move 100 200 --click left"}});
  }

  const PrivilegeLevel required = target.backend->required_privilege("input");
  Json privileges = privilege_snapshot(ctx.token, required);
  Json audit_args = Json::object();
  audit_args["vm_id"] = target.vm.id;
  audit_args["events"] = Json::array();
  for (const auto& event : events) audit_args["events"].push_back(input_event_to_json(event));

  Operation operation(ctx, "input.send", target.vm.id, args.get("purpose"), audit_args);
  const auto agent = agent_client::resolve(*ctx.store, ctx.paths, target.vm);
  try {
    for (const auto& event : events) {
      if (agent.has_value()) {
        agent_client::send_input(*agent, event);
      } else {
        target.backend->send_input(ctx.env(), target.vm.backend_ref, event);
      }
    }
  } catch (const Error& error) {
    operation.failure(error, privileges);
    throw;
  }

  Json result = Json::object();
  result["vm_id"] = target.vm.id;
  result["backend"] = target.backend->id();
  result["accepted"] = true;
  result["count"] = static_cast<int>(events.size());
  Json delivered = Json::array();
  for (const auto& event : events) delivered.push_back(input_event_to_json(event));
  result["events"] = std::move(delivered);
  operation.success(result, privileges);
  return result;
}

// ---------------------------------------------------------------------------
// Commands: cross-session authorization (M1)
// ---------------------------------------------------------------------------

Json cmd_auth_grant(Context& ctx, const Args& args) {
  const std::string grantee = require_option(args, "to");
  if (grantee == ctx.session) {
    fail(ErrorCode::InvalidArgument, "Cannot grant access to the same session",
         {{"session", grantee}});
  }

  const bool all = args.flag("all");
  std::string vm_id = args.get("vm");
  if (all && !vm_id.empty()) {
    fail(ErrorCode::InvalidArgument, "Use either --vm <id> or --all, not both", {{"option", "vm"}});
  }
  if (!all && vm_id.empty()) {
    fail(ErrorCode::InvalidArgument, "Pass --vm <id> (one VM) or --all (every VM of this session)",
         {{"hint", "vmbridge auth grant --to <session> --vm <id> --yes"}});
  }

  if (!vm_id.empty()) {
    VmRecord vm;
    if (!ctx.store->vm_get(vm_id, &vm)) {
      fail(ErrorCode::NotFound, "VM not found: " + vm_id, {{"vm_id", vm_id}});
    }
    if (vm.owner_session != ctx.session) {
      fail(ErrorCode::NoGrant, "Only the owner session can grant access to a VM",
           {{"vm_id", vm_id}, {"owner_session", vm.owner_session}});
    }
  }

  std::string until;
  if (const auto raw = args.maybe("until"); raw && !raw->empty()) {
    const auto instant = text::parse_instant(*raw);
    if (!instant.has_value()) {
      fail(ErrorCode::InvalidArgument,
           "--until must be an ISO-8601 UTC instant or a relative duration like +2h",
           {{"option", "until"}, {"value", *raw}});
    }
    if (*instant <= now_seconds()) {
      fail(ErrorCode::InvalidArgument, "--until must be in the future",
           {{"option", "until"}, {"value", *raw}});
    }
    until = text::to_iso8601(*instant);
  }

  // A grant widens visibility across sessions, which is exactly the kind of
  // decision a human should confirm. `--yes` is the explicit non-interactive path.
  if (!args.flag("yes")) {
    if (!stdin_is_console()) {
      fail(ErrorCode::InvalidArgument,
           "Granting cross-session access needs confirmation: re-run with --yes",
           {{"hint", "vmbridge auth grant --to " + grantee + " --vm " +
                         (vm_id.empty() ? std::string("<id>") : vm_id) + " --yes"}});
    }
    const std::string question =
        "Grant session '" + grantee + "' access to " +
        (vm_id.empty() ? std::string("all VMs of this session") : "VM " + vm_id) +
        (until.empty() ? std::string(" without expiry") : " until " + until) + "?";
    if (!confirm_on_console(question)) {
      fail(ErrorCode::ElevationDenied, "Grant cancelled by the user",
           {{"grantee", grantee}, {"vm_id", vm_id}});
    }
  }

  GrantRecord grant;
  grant.id = text::new_id(12);
  grant.owner_session = ctx.session;
  grant.grantee_session = grantee;
  grant.vm_id = vm_id;
  grant.until = until;
  grant.granted_by = ctx.session;
  grant.note = args.get("note");
  grant.created_at = ctx.store->now();
  ctx.store->grant_insert(grant);

  Json audited = Json::object();
  audited["grant_id"] = grant.id;
  audited["grantee_session"] = grantee;
  audited["vm_id"] = vm_id;
  audited["until"] = until.empty() ? Json(nullptr) : Json(until);
  ctx.store->audit_add(ctx.session, vm_id, "auth.grant", args.get("purpose"), audited,
                       Json{{"created", true}}, Json{{"required", "none"}});

  Json out = grant_record_to_json(grant);
  out["scope"] = vm_id.empty() ? "all" : "vm";
  return out;
}

Json cmd_auth_revoke(Context& ctx, const Args& args) {
  const std::string grant_id = args.get("id");
  const std::string grantee = args.get("session");
  const std::string vm_filter = args.get("vm");

  Json revoked = Json::array();
  for (const auto& grant : ctx.store->grant_list("")) {
    // Only the grant's owner may revoke it, unless a human at the console asks.
    if (!ctx.user_context && grant.owner_session != ctx.session) continue;
    if (!grant_id.empty() && grant.id != grant_id) continue;
    if (grant_id.empty()) {
      if (!grantee.empty() && grant.grantee_session != grantee) continue;
      if (!vm_filter.empty() && grant.vm_id != vm_filter) continue;
      if (grantee.empty() && vm_filter.empty()) continue;  // refuse "revoke everything"
    }
    if (ctx.store->grant_revoke(grant.id)) revoked.push_back(grant.id);
  }

  if (revoked.empty()) {
    fail(ErrorCode::NotFound, "No matching grant to revoke",
         {{"id", grant_id}, {"session", grantee}, {"vm", vm_filter}});
  }

  Json audited = Json::object();
  audited["revoked"] = revoked;
  ctx.store->audit_add(ctx.session, vm_filter, "auth.revoke", args.get("purpose"), audited,
                       Json{{"count", revoked.size()}}, Json{{"required", "none"}});

  Json out = Json::object();
  out["revoked"] = std::move(revoked);
  out["count"] = static_cast<int>(out["revoked"].size());
  return out;
}

Json cmd_auth_requests(Context& ctx) {
  Json out = Json::object();
  out["requests"] = Json::array();
  out["session"] = ctx.session;
  out["note"] =
      "Cross-session access requests are raised by the DSH confirmation card (milestone M5). "
      "From the CLI, grant directly with `vmbridge auth grant --to <session> --vm <id> --yes`.";
  return out;
}

// ---------------------------------------------------------------------------
// Commands: sandbox janitor (M1)
// ---------------------------------------------------------------------------

Json cmd_janitor(Context& ctx, const Args& args) {
  const bool dry_run = args.flag("dry-run");

  if (args.flag("daemon")) {
    const int interval = std::max(1, args.get_int("interval-seconds", 60));
    // Daemon mode is a long-running NDJSON stream: one envelope per sweep.
    for (;;) {
      const SweepOutcome outcome = sweep_expired(ctx, dry_run);
      print_json(ok_envelope(outcome.to_json()), false);
      std::this_thread::sleep_for(std::chrono::seconds(interval));
    }
  }

  const SweepOutcome outcome = sweep_expired(ctx, dry_run);
  Json out = outcome.to_json();
  out["dry_run"] = dry_run;
  return out;
}

// ---------------------------------------------------------------------------
// Commands: elevation (M1)
// ---------------------------------------------------------------------------

Json cmd_privilege_elevate(Context& ctx, const Args& args) {
  const std::string requested_mode = args.get("mode", "uac-self");
  std::string mode = requested_mode;
  // The DSH Host replays delegate requests through ctx.shell (the execution
  // privilege selector). A standalone kernel invocation has no harness shell
  // to borrow, so follow the documented fallback instead of leaving a dead
  // subcommand: run once under uac-self and say that it fell back.
  const bool delegate_fallback = mode == "delegate";
  if (delegate_fallback) mode = "uac-self";
  const std::string ref = require_option(args, "op-ref");

  if (mode != "uac-self") {
    fail(ErrorCode::InvalidArgument,
         "--mode must be uac-self (single UAC prompt) or delegate (DSH plugin only)",
         {{"mode", mode}});
  }

  std::string session;
  std::string op;
  Json payload;
  if (!ctx.store->privilege_request_get(ref, &session, &op, &payload)) {
    fail(ErrorCode::NotFound, "Unknown or already consumed operation reference: " + ref,
         {{"op_ref", ref},
          {"hint", "op_ref values are one-shot; retry the original command to get a new one"}});
  }

  const std::vector<std::string> stored = payload.value("argv", std::vector<std::string>{});
  if (stored.empty()) {
    fail(ErrorCode::Internal, "Stored elevation request has no command line",
         {{"op_ref", ref}});
  }

  const std::string result_path =
      path_to_utf8(std::filesystem::temp_directory_path() /
                   ("vmbridge-elevated-" + text::new_id(8) + ".json"));

  std::vector<std::string> argv = stored;
  // Elevation goes through the shell/AppInfo service, which builds a fresh
  // environment. Pass the state directory and session explicitly so the elevated
  // child can never land in a different store than the caller.
  const auto has_option = [](const std::vector<std::string>& tokens,
                             const std::string& name) {
    const std::string flag = "--" + name;
    for (const auto& token : tokens) {
      if (token == flag || text::starts_with(token, flag + "=")) return true;
    }
    return false;
  };
  if (!has_option(argv, "config-dir")) {
    argv.push_back("--config-dir");
    argv.push_back(path_to_utf8(ctx.paths.config_dir));
  }
  if (!has_option(argv, "session")) {
    argv.push_back("--session");
    argv.push_back(ctx.session);
  }
  argv.push_back("--result-file");
  argv.push_back(result_path);
  argv.push_back("--privilege-elevated");

  const std::string exe = payload.value("exe", current_executable_path());
  const std::string parameters = join_arguments(argv);
  const int timeout_ms = std::max(5, args.get_int("timeout-seconds", 120)) * 1000;

  const ElevationRun run =
      run_elevated(exe, parameters, path_to_utf8(ctx.paths.exe_dir), timeout_ms);
  ctx.store->privilege_request_remove(ref);

  if (!run.launched) {
    std::error_code ignored;
    std::filesystem::remove(path_from_utf8(result_path), ignored);
    if (run.cancelled) {
      fail(ErrorCode::ElevationDenied, "The elevation prompt was declined",
           {{"op_ref", ref}, {"mode", mode}, {"op", op}});
    }
    fail(ErrorCode::ElevationFailed,
         "Could not start the elevated process (Win32 error " +
             std::to_string(run.last_error) + ")",
         {{"op_ref", ref}, {"last_error", run.last_error}});
  }
  if (run.timed_out) {
    std::error_code ignored;
    std::filesystem::remove(path_from_utf8(result_path), ignored);
    fail(ErrorCode::ElevationFailed, "The elevated operation timed out",
         {{"op_ref", ref}, {"timeout_seconds", timeout_ms / 1000}});
  }

  const Json child = read_json_file(result_path);
  std::error_code ignored;
  std::filesystem::remove(path_from_utf8(result_path), ignored);

  if (child.is_null() || !child.is_object()) {
    fail(ErrorCode::ElevationFailed,
         "The elevated process exited without a result (exit code " +
             std::to_string(run.exit_code) + ")",
         {{"op_ref", ref}, {"exit_code", run.exit_code}});
  }

  if (!child.value("ok", false)) {
    const Json child_error = child.value("error", Json::object());
    const std::string code = child_error.value("code", std::string("INTERNAL"));
    const std::string message =
        child_error.value("message", std::string("elevated operation failed"));
    const ErrorCode mapped = error_code_from_name(code).value_or(ErrorCode::ElevationFailed);
    Json extra = child_error;
    extra["op_ref"] = ref;
    extra["elevated"] = true;
    fail(mapped, message + " (after elevation)", extra);
  }

  Json audited = Json::object();
  audited["op_ref"] = ref;
  audited["mode"] = mode;
  if (delegate_fallback) audited["requested_mode"] = requested_mode;
  audited["op"] = op;
  audited["exit_code"] = run.exit_code;
  ctx.store->audit_add(ctx.session, "", "privilege.elevate", args.get("purpose"), audited,
                       Json{{"ok", true}},
                       Json{{"required", "admin"}, {"elevated", true}, {"mode", mode}});

  Json out = Json::object();
  out["elevated"] = true;
  out["op_ref"] = ref;
  out["mode"] = mode;
  if (delegate_fallback) {
    out["requested_mode"] = requested_mode;
    out["fallback"] = "uac-self";
    out["note"] =
        "delegate elevation is replayed by the DSH plugin through its shell; the "
        "standalone CLI fell back to a single uac-self elevation";
  }
  out["op"] = op;
  out["result"] = child.value("data", Json::object());
  return out;
}

// Reads a stored elevation request without running it. The DSH plugin uses this
// for the `delegate` route: it replays the argv itself through the harness shell
// executor, which is the channel the execution-privilege selector routes.
Json cmd_privilege_show(Context& ctx, const Args& args) {
  const std::string ref = require_option(args, "op-ref");
  std::string session;
  std::string op;
  Json payload;
  if (!ctx.store->privilege_request_get(ref, &session, &op, &payload)) {
    fail(ErrorCode::NotFound, "Unknown or already consumed operation reference: " + ref,
         {{"op_ref", ref}});
  }
  Json out = Json::object();
  out["op_ref"] = ref;
  out["op"] = op;
  out["session"] = session;
  out["argv"] = payload.value("argv", Json::array());
  out["exe"] = payload.value("exe", std::string());
  return out;
}

Json cmd_privilege_consume(Context& ctx, const Args& args) {
  const std::string ref = require_option(args, "op-ref");
  const bool removed = ctx.store->privilege_request_remove(ref);
  if (!removed) {
    fail(ErrorCode::NotFound, "Unknown or already consumed operation reference: " + ref,
         {{"op_ref", ref}});
  }
  Json out = Json::object();
  out["op_ref"] = ref;
  out["consumed"] = true;
  return out;
}

Json cmd_privilege_grant_group(Context& ctx, const Args& args) {
  const std::string group_name = args.get("group", "Hyper-V Administrators");
  const std::string user = ctx.token.user.empty() ? std::string(".") : ctx.token.user;

  Json out = Json::object();
  out["group"] = group_name;
  out["user"] = user;

  if (args.flag("dry-run")) {
    out["dry_run"] = true;
    out["applied"] = false;
    out["command"] =
        "net localgroup \"" + group_name + "\" \"" + user + "\" /add";
    out["note"] = "Run without --dry-run to apply; needs an elevated token.";
    return out;
  }

  const PrivilegeLevel required = PrivilegeLevel::Admin;
  enforce_privilege(required, ctx.token, "privilege.grant-group",
                    "changing local group membership requires an elevated token",
                    elevation_options(required, ctx.token, ctx.dsh_mode));

  const std::string command =
      "net localgroup " + quote_argument(group_name) + " " + quote_argument(user) + " /add";
  const ProcessResult process = run_process(command, "", {}, 30000);

  out["applied"] = process.launched && process.exit_code == 0;
  out["exit_code"] = process.exit_code;
  out["stdout"] = text::from_ansi(process.stdout_text);
  out["stderr"] = text::from_ansi(process.stderr_text);
  out["note"] =
      "Log off and back on (or restart) so the new group membership applies to new tokens.";
  if (!process.launched) {
    out["last_error"] = process.last_error;
  }

  Json audited = Json::object();
  audited["group"] = group_name;
  audited["user"] = user;
  audited["applied"] = out["applied"];
  ctx.store->audit_add(ctx.session, "", "privilege.grant-group", args.get("purpose"), audited,
                       Json{{"applied", out["applied"]}},
                       Json{{"required", "admin"}, {"elevated", ctx.token.is_admin}});
  return out;
}

// ---------------------------------------------------------------------------
// Commands: vmbr-agent guest operations (M8)
// ---------------------------------------------------------------------------

std::optional<agent_client::Config> require_guest_agent(Context& ctx,
                                                         const VmRecord& vm) {
  auto config = agent_client::resolve(*ctx.store, ctx.paths, vm);
  if (!config.has_value()) {
    fail(ErrorCode::BackendUnavailable,
         "Guest agent is not configured for this VM. Set `guest_agent.endpoint` "
         "with setup --guest-agent and store a token with --guest-agent-token, or "
         "pass `--extra guest_agent=http://host:48231` when creating the VM.",
         {{"vm_id", vm.id}, {"backend", vm.backend}});
  }
  return config;
}

Json cmd_guest_info(Context& ctx, const Args& args) {
  const VmRecord vm = load_vm(ctx, require_option(args, "id"), "guest.info");
  const auto config = require_guest_agent(ctx, vm);
  Json out = Json::object();
  out["vm_id"] = vm.id;
  out["guest_agent"] = true;
  out["info"] = agent_client::info(*config);
  ctx.store->audit_add(ctx.session, vm.id, "guest.info", args.get("purpose"),
                       Json{{"vm_id", vm.id}}, out, Json{{"required", "none"}});
  return out;
}

Json cmd_guest_exec(Context& ctx, const Args& args) {
  const VmRecord vm = load_vm(ctx, require_option(args, "id"), "guest.exec");
  const auto config = require_guest_agent(ctx, vm);
  const std::string command = require_option(args, "command");
  const std::string cwd = args.get("cwd");
  const int timeout_ms = args.get_int("timeout-ms", 30000);
  const std::vector<std::string> operands = args.all("arg");
  Json out = agent_client::exec(*config, command, operands, cwd, timeout_ms);
  out["vm_id"] = vm.id;
  out["guest_agent"] = true;
  Json audit_result = Json::object();
  audit_result["ok"] = out.value("ok", false);
  if (out.contains("exit_code")) audit_result["exit_code"] = out["exit_code"];
  audit_result["timed_out"] = out.value("timed_out", false);
  ctx.store->audit_add(ctx.session, vm.id, "guest.exec", args.get("purpose"),
                       Json{{"vm_id", vm.id}, {"command", command}, {"cwd", cwd},
                            {"timeout_ms", timeout_ms}},
                       audit_result,
                       Json{{"required", "none"}});
  return out;
}

Json cmd_guest_upload(Context& ctx, const Args& args) {
  const VmRecord vm = load_vm(ctx, require_option(args, "id"), "guest.upload");
  const auto config = require_guest_agent(ctx, vm);
  const std::string local = require_option(args, "file");
  const std::string target = require_option(args, "to");
  std::ifstream in(path_from_utf8(local), std::ios::binary);
  if (!in) {
    fail(ErrorCode::NotFound, "Cannot open local file for upload",
         {{"path", local}});
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  const std::string bytes = buffer.str();
  Json out = agent_client::upload(*config, target, bytes, args.flag("overwrite"));
  out["vm_id"] = vm.id;
  out["guest_agent"] = true;
  out["local_file"] = local;
  ctx.store->audit_add(ctx.session, vm.id, "guest.upload", args.get("purpose"),
                       Json{{"vm_id", vm.id}, {"to", target}, {"local_file", local},
                            {"bytes", bytes.size()}},
                       out, Json{{"required", "none"}});
  return out;
}

Json cmd_guest_download(Context& ctx, const Args& args) {
  const VmRecord vm = load_vm(ctx, require_option(args, "id"), "guest.download");
  const auto config = require_guest_agent(ctx, vm);
  const std::string source = require_option(args, "from");
  const std::string local = require_option(args, "out");
  const std::string bytes = agent_client::download(*config, source);
  std::ofstream out(path_from_utf8(local), std::ios::binary | std::ios::trunc);
  if (!out) {
    fail(ErrorCode::NotFound, "Cannot open the local download destination",
         {{"path", local}});
  }
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  out.close();
  if (!out) {
    fail(ErrorCode::Internal, "Failed to write the downloaded file",
         {{"path", local}});
  }
  Json result = Json::object();
  result["vm_id"] = vm.id;
  result["guest_agent"] = true;
  result["from"] = source;
  result["path"] = local;
  result["bytes"] = bytes.size();
  ctx.store->audit_add(ctx.session, vm.id, "guest.download", args.get("purpose"),
                       Json{{"vm_id", vm.id}, {"from", source}, {"path", local}},
                       Json{{"bytes", bytes.size()}}, Json{{"required", "none"}});
  return result;
}

// ---------------------------------------------------------------------------
// Help
// ---------------------------------------------------------------------------

std::string builtin_help() {
  const I18n& i18n = I18n::instance();
  const std::string usage = i18n.t(
      "help.usage",
      "vmbridge: manage virtual machines from the command line\n"
      "\n"
      "Usage: vmbridge <group> <command> [options]\n"
      "\n"
      "Getting started\n"
      "  status                        Show the active backend, access level and machine counts\n"
      "  setup                         Choose which virtualization software to use\n"
      "  backend list|status|test       See which backends are installed and what they can do\n"
      "  backend operations|call        Inspect and run operations provided by backend extensions\n"
      "  backend use <id>              Use this backend for the current session (--clear resets)\n"
      "  help                          Show this text\n"
      "\n"
      "Machines\n"
      "  vm create                     Create a machine (add --start to power it on)\n"
      "  vm list                       List your machines\n"
      "  vm get|state <id>             Show one machine, its settings and its live state\n"
      "  vm start|stop|shutdown|pause|resume <id>\n"
      "  vm configure <id>             Change CPU, memory, disk size, name or tags\n"
      "  vm delete <id>                Delete a machine together with its disk\n"
      "\n"
      "Snapshots (vm snapshot ...)\n"
      "  vm snapshot create <id> [--name <name>] [--description <text>]\n"
      "  vm snapshot list <id>\n"
      "  vm snapshot restore <id> --name <name>\n"
      "  vm snapshot delete <id> --name <name>\n"
      "  The machine id can also be passed as --id. Snapshot names are 2-40\n"
      "  characters, start with a letter, and use letters, digits, _ or -.\n"
      "\n"
      "Screen and input\n"
      "  screen capture <id>           Save the machine screen as a PNG\n"
      "  screen stream <id>            Save several frames in a row\n"
      "  input send <id>               Move the pointer, click, scroll or type\n"
      "  connect info <id>             Explain how to open the machine console\n"
      "\n"
      "Guest agent (vmbr-agent running inside the machine)\n"
      "  guest info|exec|upload|download <id>\n"
      "\n"
      "Disks, sharing and housekeeping\n"
      "  preset list|get|register|import|remove\n"
      "                                 Manage read-only preset images\n"
      "  auth list|grant|revoke|requests\n"
      "                                 Share machines with other sessions\n"
      "  audit list                    Review what has been done and why\n"
      "  janitor [--daemon]            Clean up expired sandboxes\n"
      "  privilege status|elevate|grant-group\n"
      "                                 Manage elevation when a task needs more access\n"
      "\n"
      "Other\n"
      "  mcp                           Serve the MCP protocol on stdin/stdout (for AI tools)\n"
      "  version                       Print the version\n"
      "\n"
      "Global options\n"
      "  --session <id>     Run as a specific session (the CLI defaults to local-cli)\n"
      "  --config-dir <p>   Use a different state directory\n"
      "  --lang <code>      Message language: en, zh-CN\n"
      "  --purpose <text>   One line saying why you ran this; kept in the audit trail\n"
      "  --pretty           Pretty-print JSON output\n"
      "  --no-wipe          Skip the expired-sandbox cleanup for this run\n"
      "\n"
      "Every command prints one JSON object: {ok, data} on success,\n"
      "or {ok:false, error:{code, message}} when something goes wrong.\n"
      "Snapshots work with mock, qemu, vmware, virtualbox, pve and hyperv;\n"
      "windows-sandbox machines cannot be snapshotted.");
  return usage;
}

Json cmd_help(const Args& args) {
  (void)args;
  Json out = Json::object();
  out["usage"] = builtin_help();
  out["version"] = VMBRIDGE_VERSION;
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

namespace {

// Builds the per-invocation context both channels share (CLI process and the
// long-running MCP server).
std::unique_ptr<Context> make_context(const Paths& probe_paths, const Args& args) {
  auto ctx = std::make_unique<Context>();
  ctx->paths = probe_paths;
  ctx->paths.ensure_directories();
  ctx->store = std::make_unique<Store>(ctx->paths.state_db);
  ctx->registry = std::make_unique<BackendRegistry>(&ctx->paths, ctx->store.get());
  ctx->session = resolve_session_id(args);
  {
    const char* env_session = std::getenv("VMBRIDGE_SESSION");
    ctx->explicit_session =
        args.has("session") || (env_session != nullptr && *env_session != '\0');
  }
  {
    const char* env_dsh = std::getenv("VMBRIDGE_DSH");
    ctx->dsh_mode = env_dsh != nullptr && std::string(env_dsh) == "1";
  }
  // A human at the console sees everything. The DSH plugin reaches the kernel
  // through authenticated browser routes, which pass `--as-user` after the cookie
  // check — so the UI can list every session's VMs without granting the agent
  // anything.
  ctx->user_context =
      !ctx->explicit_session || args.flag("as-user");
  // The elevated child of `privilege elevate` must observe the real token, never
  // a simulated one inherited from the launcher's environment.
  if (args.flag("privilege-elevated")) set_fake_token_suppressed(true);
  ctx->token = current_token();
  return ctx;
}

}  // namespace

namespace {
Json dispatch_command_inner(Context& ctx, const Args& raw_args);
}  // namespace

// Runs one command group against an existing context and returns its data
// payload. Throws Error on failure. Shared by the CLI and the MCP server so both
// channels cannot drift apart.
Json dispatch_command(Context& ctx, const Args& raw_args) {
  try {
    return dispatch_command_inner(ctx, raw_args);
  } catch (const Error& error) {
    if (error.code() != ErrorCode::PermissionInsufficient) throw;
    // Attach the one-shot elevation reference in one place, so the CLI envelope
    // and the MCP tool error carry identical guidance.
    throw Error(error.code(), error.what(), enrich_permission_error(ctx, raw_args, error));
  }
}

namespace {

Json dispatch_command_inner(Context& ctx, const Args& raw_args) {
  const auto& positionals = raw_args.positionals();
  if (positionals.empty()) {
    fail(ErrorCode::InvalidArgument, "No command given",
         {{"hint", "run `vmbridge help`"}});
  }

  // `vm start <id>`: lift one positional id into the uniform option space so
  // command handlers only ever read options. `vm snapshot <action> <id>` has an
  // extra sub-action before the id, so the id lives at positionals[3].
  Args args = raw_args;
  if (positionals.size() > 2 && !args.has("id")) {
    if (positionals[0] == "vm" && positionals[1] == "snapshot") {
      if (positionals.size() > 3) args.set_option("id", positionals[3]);
    } else {
      args.set_option("id", positionals[2]);
    }
  }

  const std::string& group = positionals[0];
  const std::string verb = positionals.size() > 1 ? positionals[1] : std::string();

  // Lazy expiry sweep: sandboxes are disposable by contract, so a VM command
  // cleans up anything already past its deadline before it runs.
  if (group == "vm" && !args.flag("no-wipe")) {
    try {
      sweep_expired(ctx, false);
    } catch (const Error&) {
      // Cleanup must never block the requested command.
    }
  }

  auto need_verb = [&](const char* what) -> const std::string& {
    if (verb.empty()) {
      fail(ErrorCode::InvalidArgument,
           std::string("Missing subcommand for '") + what + "'", {{"group", what}});
    }
    return verb;
  };

  if (group == "version") {
    return cmd_version();
  }
  if (group == "status") {
    return cmd_status(ctx);
  }
  if (group == "help") {
    return cmd_help(args);
  }
  if (group == "setup") {
    return cmd_setup(ctx, args);
  }
  if (group == "backend") {
    const std::string& sub = need_verb("backend");
    if (sub == "list") return cmd_backend_list(ctx, args);
    if (sub == "status") return cmd_backend_status(ctx, args);
    if (sub == "test") return cmd_backend_test(ctx, args);
    if (sub == "use") return cmd_backend_use(ctx, args);
    if (sub == "operations") return cmd_backend_operations(ctx, args);
    if (sub == "call") return cmd_backend_call(ctx, args);
    fail(ErrorCode::InvalidArgument, "Unknown backend subcommand: " + sub, {{"verb", sub}});
  }
  if (group == "privilege") {
    const std::string& sub = need_verb("privilege");
    if (sub == "status") return cmd_privilege_status(ctx);
    if (sub == "elevate") return cmd_privilege_elevate(ctx, args);
    if (sub == "show") return cmd_privilege_show(ctx, args);
    if (sub == "consume") return cmd_privilege_consume(ctx, args);
    if (sub == "grant-group") return cmd_privilege_grant_group(ctx, args);
    fail(ErrorCode::InvalidArgument, "Unknown privilege subcommand: " + sub, {{"verb", sub}});
  }
  if (group == "vm") {
    const std::string& sub = need_verb("vm");
    if (sub == "create") return cmd_vm_create(ctx, args);
    if (sub == "list") return cmd_vm_list(ctx, args);
    if (sub == "get") return cmd_vm_get(ctx, args);
    if (sub == "start" || sub == "stop" || sub == "shutdown" || sub == "pause" ||
        sub == "resume") {
      return cmd_vm_power(ctx, args, sub);
    }
    if (sub == "delete") return cmd_vm_delete(ctx, args);
    if (sub == "configure") return cmd_vm_configure(ctx, args);
    if (sub == "state") return cmd_vm_state(ctx, args);
    if (sub == "snapshot") {
      if (positionals.size() < 3) {
        fail(ErrorCode::InvalidArgument,
             "Missing vm snapshot subcommand (create|list|restore|delete)",
             {{"group", "vm snapshot"},
              {"hint", "vmbridge vm snapshot create|list|restore|delete <id> ..."}});
      }
      const std::string& action = positionals[2];
      if (action == "create") return cmd_vm_snapshot_create(ctx, args);
      if (action == "list") return cmd_vm_snapshot_list(ctx, args);
      if (action == "restore") return cmd_vm_snapshot_restore(ctx, args);
      if (action == "delete") return cmd_vm_snapshot_delete(ctx, args);
      fail(ErrorCode::InvalidArgument, "Unknown vm snapshot subcommand: " + action,
           {{"verb", action}, {"hint", "create|list|restore|delete"}});
    }
    fail(ErrorCode::InvalidArgument, "Unknown vm subcommand: " + sub, {{"verb", sub}});
  }
  if (group == "preset") {
    const std::string& sub = need_verb("preset");
    if (sub == "list") return cmd_preset_list(ctx, args);
    if (sub == "get") return cmd_preset_get(ctx, args);
    if (sub == "register") return cmd_preset_register(ctx, args, args.has("from-vm"));
    if (sub == "import") return cmd_preset_register(ctx, args, false);
    if (sub == "remove") return cmd_preset_remove(ctx, args);
    fail(ErrorCode::InvalidArgument, "Unknown preset subcommand: " + sub, {{"verb", sub}});
  }
  if (group == "auth") {
    const std::string& sub = need_verb("auth");
    if (sub == "list") return cmd_auth_list(ctx, args);
    if (sub == "grant") return cmd_auth_grant(ctx, args);
    if (sub == "revoke") return cmd_auth_revoke(ctx, args);
    if (sub == "requests") return cmd_auth_requests(ctx);
    fail(ErrorCode::InvalidArgument, "Unknown auth subcommand: " + sub, {{"verb", sub}});
  }
  if (group == "audit") {
    const std::string& sub = need_verb("audit");
    if (sub == "list") return cmd_audit_list(ctx, args);
    fail(ErrorCode::InvalidArgument, "Unknown audit subcommand: " + sub, {{"verb", sub}});
  }
  if (group == "janitor") {
    return cmd_janitor(ctx, args);
  }
  if (group == "guest") {
    const std::string& sub = need_verb("guest");
    if (sub == "info") return cmd_guest_info(ctx, args);
    if (sub == "exec") return cmd_guest_exec(ctx, args);
    if (sub == "upload") return cmd_guest_upload(ctx, args);
    if (sub == "download") return cmd_guest_download(ctx, args);
    fail(ErrorCode::InvalidArgument, "Unknown guest subcommand: " + sub, {{"verb", sub}});
  }
  if (group == "screen") {
    const std::string& sub = need_verb("screen");
    if (sub == "capture") return cmd_screen_capture(ctx, args);
    if (sub == "stream") return cmd_screen_stream(ctx, args);
    fail(ErrorCode::InvalidArgument, "Unknown screen subcommand: " + sub, {{"verb", sub}});
  }
  if (group == "input") {
    const std::string& sub = need_verb("input");
    if (sub == "send") return cmd_input_send(ctx, args);
    fail(ErrorCode::InvalidArgument, "Unknown input subcommand: " + sub, {{"verb", sub}});
  }
  if (group == "connect") {
    const std::string& sub = need_verb("connect");
    if (sub == "info") return cmd_connect_info(ctx, args);
    fail(ErrorCode::InvalidArgument, "Unknown connect subcommand: " + sub, {{"verb", sub}});
  }
  if (group == "mcp") {
    fail(ErrorCode::InvalidArgument,
         "The MCP server is entered from the process entry point, not through dispatch",
         {{"group", group}});
  }
  fail(ErrorCode::InvalidArgument, "Unknown command group: " + group,
       {{"group", group}, {"hint", "run `vmbridge help`"}});
}

}  // namespace

int run(const std::vector<std::string>& tokens) {
  bool pretty = false;
  std::string result_file;
  std::unique_ptr<Context> ctx;
  Json envelope = Json::object();
  int exit_code = 0;

  try {
    const Args args = Args::parse(tokens, 0, common_switch_names());
    pretty = args.flag("pretty");
    result_file = args.get("result-file");

    // Resolve language and initialize localization before any message is built.
    std::string lang = args.get("lang");
    if (lang.empty()) {
      const char* from_env = std::getenv("VMBRIDGE_LANG");
      lang = (from_env != nullptr && *from_env != '\0') ? from_env : "en";
    }
    const Paths probe_paths = Paths::resolve(args.get("config-dir"));
    I18n::instance().load(probe_paths.i18n_dir, lang);

    const auto& positionals = args.positionals();

    if (args.flag("version")) {
      envelope = ok_envelope(cmd_version());
    } else if (args.flag("help") || positionals.empty()) {
      envelope = ok_envelope(cmd_help(args));
    } else if (positionals[0] == "mcp") {
      // The stdio MCP server owns stdout: it speaks JSON-RPC there and prints no
      // envelope of its own.
      ctx = make_context(probe_paths, args);
      return mcp::serve(*ctx);
    } else {
      ctx = make_context(probe_paths, args);
      envelope = ok_envelope(dispatch_command(*ctx, args));
    }
  } catch (const Error& error) {
    exit_code = 1;
    envelope = error_envelope(error);
  } catch (const std::exception& error) {
    exit_code = 1;
    envelope = error_envelope(Error(ErrorCode::Internal, error.what()));
  } catch (...) {
    exit_code = 1;
    envelope = error_envelope(Error(ErrorCode::Internal, "unknown failure"));
  }

  const std::string rendered = pretty ? envelope.dump(2) : envelope.dump();
  std::cout << rendered << std::endl;
  if (!result_file.empty()) write_text_file(result_file, rendered);
  return exit_code;
}

}  // namespace vmb
