// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// Command dispatch for the `vmbridge` CLI. Every command returns the unified
// JSON data payload; the envelope, error mapping and auditing live here so all
// three channels (CLI, MCP, DSH plugin) observe identical behaviour.

#include "cli/dispatch.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "core/backends.hpp"
#include "core/context.hpp"
#include "core/i18n.hpp"
#include "core/paths.hpp"
#include "core/privilege.hpp"
#include "core/session.hpp"
#include "core/store.hpp"
#include "util/args.hpp"
#include "util/error.hpp"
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
      out["backend_capabilities"] = capabilities_to_json(backend->capabilities());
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
  try {
    active = ctx.registry->active();
  } catch (const Error&) {
    active = nullptr;
  }
  if (active != nullptr) {
    out["active_backend"] = active->describe(ctx.env());
  } else {
    out["active_backend"] = Json(nullptr);
  }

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
  const std::string active_id = [&]() -> std::string {
    try {
      return ctx.registry->active()->id();
    } catch (const Error&) {
      return {};
    }
  }();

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
  out["sandbox_only"] = meta_or(ctx, "sandbox_only", "0") == "1";
  return out;
}

Json cmd_backend_status(Context& ctx, const Args& args) {
  const std::string explicit_id = args.get("backend");
  Backend* backend = ctx.backend(explicit_id);
  Json out = backend->describe(ctx.env());
  out["active"] = explicit_id.empty() || explicit_id == backend->id();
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
    out["diagnosis"] = out.value("reason", std::string("backend not ready"));
  }
  return out;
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

  const bool sandbox_only = args.flag("sandbox-only");
  Json warnings = Json::array();

  if (!backend->implemented()) {
    warnings.push_back("backend '" + backend_id +
                       "' is not implemented in this build; only availability is reported");
  }
  if (!sandbox_only && backend_id == "windows-sandbox") {
    warnings.push_back(
        "windows-sandbox can only run sandbox VMs; pass --sandbox-only or pick another backend");
  }

  ctx.store->meta_set("active_backend", backend_id);
  ctx.store->meta_set("sandbox_only", sandbox_only ? "1" : "0");
  ctx.store->meta_set("setup_at", ctx.store->now());
  if (const auto endpoint = args.maybe("endpoint"); endpoint && !endpoint->empty()) {
    ctx.store->meta_set(backend_id + ".endpoint", *endpoint);
  }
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
  spec.iso = args.get("iso");
  spec.net = args.get("net", "nat");
  spec.cpu = args.get_int("cpu", 2);
  spec.mem_mb = args.get_int("mem", 2048);
  spec.disk_gb = args.get_int("disk", 40);
  if (spec.cpu <= 0 || spec.mem_mb <= 0 || spec.disk_gb <= 0) {
    fail(ErrorCode::InvalidArgument, "--cpu, --mem and --disk must be positive",
         {{"cpu", spec.cpu}, {"mem_mb", spec.mem_mb}, {"disk_gb", spec.disk_gb}});
  }
  for (const auto& key : args.all("extra")) spec.extra[key] = true;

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
  const std::string owner = args.get("owner", ctx.session);
  Json grants = Json::array();
  for (const auto& grant : ctx.store->grant_list(owner)) {
    grants.push_back(grant_record_to_json(grant));
  }
  Json out = Json::object();
  out["grants"] = std::move(grants);
  out["owner_session"] = owner;
  return out;
}

// ---------------------------------------------------------------------------
// Help
// ---------------------------------------------------------------------------

std::string builtin_help() {
  const I18n& i18n = I18n::instance();
  const std::string usage = i18n.t(
      "help.usage",
      "vmbridge <group> <verb> [options]\n"
      "\n"
      "Groups:\n"
      "  version                      Print kernel version information\n"
      "  status                       Show session, token, active backend and counters\n"
      "  setup                        Choose the backend (default hyperv) and sandbox-only mode\n"
      "  backend list|status|test     Inspect backends and their capabilities\n"
      "  privilege status             Show token level and required privileges per backend\n"
      "  vm create|list|get|start|stop|shutdown|pause|resume|delete|configure|state\n"
      "  preset list|get              Query read-only preset disks\n"
      "  auth list                    List cross-session access grants\n"
      "  audit list                   Read the operation audit trail\n"
      "\n"
      "Global options:\n"
      "  --session <id>     Session scope (agents inject this; CLI defaults to local-cli)\n"
      "  --config-dir <p>   Override the state directory\n"
      "  --lang <code>      Localized messages (en, zh-CN)\n"
      "  --purpose <text>   Short human description recorded in the audit trail\n"
      "  --pretty           Pretty-print JSON output\n"
      "\n"
      "Every command prints one JSON envelope: {ok, data} or {ok:false, error:{code,...}}.");
  return usage;
}

Json cmd_help(const Args& args) {
  (void)args;
  Json out = Json::object();
  out["usage"] = builtin_help();
  out["version"] = VMBRIDGE_VERSION;
  return out;
}

// ---------------------------------------------------------------------------
// Not-yet-implemented surfaces (each milestone flips one group).
// ---------------------------------------------------------------------------

[[noreturn]] void not_implemented(const std::string& op, const std::string& milestone) {
  fail(ErrorCode::NotImplemented,
       "'" + op + "' is not implemented yet (planned milestone " + milestone + ")",
       {{"op", op}, {"milestone", milestone}});
}

}  // namespace

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

int run(int argc, char** argv) {
  bool pretty = false;
  try {
    std::vector<std::string> tokens;
    tokens.reserve(static_cast<std::size_t>(argc));
    for (int i = 1; i < argc; ++i) tokens.emplace_back(argv[i]);

    const Args args = Args::parse(tokens, 0, common_switch_names());
    pretty = args.flag("pretty");

    // Resolve language and initialize localization before any message is built.
    std::string lang = args.get("lang");
    if (lang.empty()) {
      const std::string from_env = [] {
        const char* value = std::getenv("VMBRIDGE_LANG");
        return value == nullptr ? std::string() : std::string(value);
      }();
      lang = from_env.empty() ? "en" : from_env;
    }
    const Paths probe_paths = Paths::resolve(args.get("config-dir"));
    I18n::instance().load(probe_paths.i18n_dir, lang);

    const auto& positionals = args.positionals();

    if (args.flag("version")) {
      print_json(ok_envelope(cmd_version()), pretty);
      return 0;
    }
    if (args.flag("help") || positionals.empty()) {
      print_json(ok_envelope(cmd_help(args)), pretty);
      return 0;
    }

    const std::string group = positionals[0];
    const std::string verb = positionals.size() > 1 ? positionals[1] : std::string();

    Context ctx;
    ctx.paths = probe_paths;
    ctx.paths.ensure_directories();
    ctx.store = std::make_unique<Store>(ctx.paths.state_db);
    ctx.registry = std::make_unique<BackendRegistry>(&ctx.paths, ctx.store.get());
    ctx.session = resolve_session_id(args);
    {
      const char* env_session = std::getenv("VMBRIDGE_SESSION");
      ctx.explicit_session =
          args.has("session") || (env_session != nullptr && *env_session != '\0');
    }
    {
      const char* env_dsh = std::getenv("VMBRIDGE_DSH");
      ctx.dsh_mode = env_dsh != nullptr && std::string(env_dsh) == "1";
    }
    ctx.user_context = !ctx.explicit_session && !ctx.dsh_mode;
    ctx.token = current_token();

    // `vm start <id>`: lift one positional id into the uniform option space so
    // command handlers only ever read options.
    Args effective = args;
    if (positionals.size() > 2 && !effective.has("id")) {
      effective.set_option("id", positionals[2]);
    }

    Json data = Json::object();

    auto need_verb = [&](const char* what) -> const std::string& {
      if (verb.empty()) {
        fail(ErrorCode::InvalidArgument, std::string("Missing subcommand for '") + what + "'",
             {{"group", what}});
      }
      return verb;
    };

    if (group == "version") {
      data = cmd_version();
    } else if (group == "status") {
      data = cmd_status(ctx);
    } else if (group == "help") {
      data = cmd_help(effective);
    } else if (group == "setup") {
      data = cmd_setup(ctx, effective);
    } else if (group == "backend") {
      const std::string& sub = need_verb("backend");
      if (sub == "list") {
        data = cmd_backend_list(ctx, effective);
      } else if (sub == "status") {
        data = cmd_backend_status(ctx, effective);
      } else if (sub == "test") {
        data = cmd_backend_test(ctx, effective);
      } else {
        fail(ErrorCode::InvalidArgument, "Unknown backend subcommand: " + sub,
             {{"verb", sub}});
      }
    } else if (group == "privilege") {
      const std::string& sub = need_verb("privilege");
      if (sub == "status") {
        data = cmd_privilege_status(ctx);
      } else if (sub == "elevate") {
        not_implemented("privilege elevate", "M1");
      } else {
        fail(ErrorCode::InvalidArgument, "Unknown privilege subcommand: " + sub,
             {{"verb", sub}});
      }
    } else if (group == "vm") {
      const std::string& sub = need_verb("vm");
      if (sub == "create") {
        data = cmd_vm_create(ctx, effective);
      } else if (sub == "list") {
        data = cmd_vm_list(ctx, effective);
      } else if (sub == "get") {
        data = cmd_vm_get(ctx, effective);
      } else if (sub == "start" || sub == "stop" || sub == "shutdown" || sub == "pause" ||
                 sub == "resume") {
        data = cmd_vm_power(ctx, effective, sub);
      } else if (sub == "delete") {
        data = cmd_vm_delete(ctx, effective);
      } else if (sub == "configure") {
        data = cmd_vm_configure(ctx, effective);
      } else if (sub == "state") {
        data = cmd_vm_state(ctx, effective);
      } else if (sub == "snapshot") {
        not_implemented("vm snapshot", "M2");
      } else {
        fail(ErrorCode::InvalidArgument, "Unknown vm subcommand: " + sub, {{"verb", sub}});
      }
    } else if (group == "preset") {
      const std::string& sub = need_verb("preset");
      if (sub == "list") {
        data = cmd_preset_list(ctx, effective);
      } else if (sub == "get") {
        data = cmd_preset_get(ctx, effective);
      } else if (sub == "register" || sub == "import" || sub == "remove") {
        not_implemented("preset " + sub, "M2");
      } else {
        fail(ErrorCode::InvalidArgument, "Unknown preset subcommand: " + sub,
             {{"verb", sub}});
      }
    } else if (group == "auth") {
      const std::string& sub = need_verb("auth");
      if (sub == "list") {
        data = cmd_auth_list(ctx, effective);
      } else if (sub == "grant" || sub == "revoke" || sub == "requests") {
        not_implemented("auth " + sub, "M1");
      } else {
        fail(ErrorCode::InvalidArgument, "Unknown auth subcommand: " + sub, {{"verb", sub}});
      }
    } else if (group == "audit") {
      const std::string& sub = need_verb("audit");
      if (sub == "list") {
        data = cmd_audit_list(ctx, effective);
      } else {
        fail(ErrorCode::InvalidArgument, "Unknown audit subcommand: " + sub, {{"verb", sub}});
      }
    } else if (group == "screen" || group == "input" || group == "connect") {
      not_implemented(group, "M3");
    } else if (group == "mcp") {
      not_implemented("mcp", "M4");
    } else if (group == "janitor") {
      not_implemented("janitor", "M1");
    } else {
      fail(ErrorCode::InvalidArgument, "Unknown command group: " + group,
           {{"group", group}, {"hint", "run `vmbridge help`"}});
    }

    print_json(ok_envelope(std::move(data)), pretty);
    return 0;
  } catch (const Error& error) {
    print_json(error_envelope(error), pretty);
    return 1;
  } catch (const std::exception& error) {
    const Error internal(ErrorCode::Internal, error.what());
    print_json(error_envelope(internal), pretty);
    return 1;
  } catch (...) {
    const Error internal(ErrorCode::Internal, "unknown failure");
    print_json(error_envelope(internal), pretty);
    return 1;
  }
}

}  // namespace vmb
