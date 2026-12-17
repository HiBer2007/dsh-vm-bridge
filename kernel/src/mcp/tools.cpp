// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// The MCP tool catalog. Every tool is a thin schema plus an argument→argv
// translation, so a tool call and the equivalent CLI command run the exact same
// kernel code path (scoping, auditing and privilege gating included).

#include "mcp/tools.hpp"

#include <algorithm>
#include <map>

#include "cli/dispatch.hpp"
#include "core/context.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb::mcp {

namespace {

Json purpose_property() {
  return Json{{"type", "string"},
              {"minLength", 1},
              {"maxLength", 120},
              {"description",
               "Short human summary of why this operation is happening. Shown in the "
               "tool call UI and written to the audit trail."}};
}

Json vm_id_property() {
  return Json{{"type", "string"},
              {"description", "VM identifier returned by vm_create or vm_list."}};
}

// snake_case parameter name → CLI flag.
std::string flag_name(const std::string& key) {
  static const std::map<std::string, std::string> kAliases = {
      {"tags", "tag"},
      {"vm_id", "vm"},
      {"confirm", "yes"},
      {"from_vm", "from-vm"},
      {"expire_at", "expire-at"},
      {"op_ref", "op-ref"},
      {"min_size", "min-size"},
      {"max_size", "max-size"},
      {"out_dir", "out-dir"},
      {"interval_ms", "interval-ms"},
      {"double_click", "double"},
  };
  if (const auto it = kAliases.find(key); it != kAliases.end()) return it->second;
  return text::replace_all(key, "_", "-");
}

ToolSpec cli_tool(const std::string& name, const std::string& description, Json schema,
                  const std::vector<std::string>& command) {
  ToolSpec spec;
  spec.name = name;
  spec.description = description;
  spec.input_schema = std::move(schema);
  spec.execute = [command](Context& ctx, const Json& params) -> Json {
    const std::vector<std::string> tokens = argv_from_params(params, command);
    const Args args = Args::parse(tokens, 0, common_switch_names());
    return dispatch_command(ctx, args);
  };
  return spec;
}

Json schema_with(Json properties, Json required) {
  Json schema = Json::object();
  schema["type"] = "object";
  schema["properties"] = std::move(properties);
  schema["required"] = std::move(required);
  schema["additionalProperties"] = false;
  return schema;
}

}  // namespace

const std::vector<std::string>& supported_protocol_versions() {
  static const std::vector<std::string> kVersions = {
      "2025-06-18",
      "2025-03-26",
      "2024-11-05",
  };
  return kVersions;
}

std::vector<std::string> argv_from_params(const Json& params,
                                          const std::vector<std::string>& command) {
  std::vector<std::string> tokens = command;
  if (!params.is_object()) return tokens;

  for (const auto& [key, value] : params.items()) {
    if (value.is_null()) continue;
    const std::string flag = "--" + flag_name(key);

    if (value.is_boolean()) {
      if (value.get<bool>()) tokens.push_back(flag);
      continue;
    }
    if (value.is_array()) {
      for (const auto& item : value) {
        if (item.is_null()) continue;
        tokens.push_back(flag);
        tokens.push_back(item.is_string() ? item.get<std::string>() : item.dump());
      }
      continue;
    }
    if (flag == "--extra" && value.is_object()) {
      for (const auto& [extra_key, extra_value] : value.items()) {
        if (extra_value.is_null()) continue;
        tokens.push_back(flag);
        if (extra_value.is_boolean()) {
          tokens.push_back(extra_value.get<bool>() ? extra_key : extra_key + "=false");
        } else {
          tokens.push_back(extra_key + "=" +
                           (extra_value.is_string() ? extra_value.get<std::string>()
                                                    : extra_value.dump()));
        }
      }
      continue;
    }
    tokens.push_back(flag);
    tokens.push_back(value.is_string() ? value.get<std::string>() : value.dump());
  }
  return tokens;
}

void require_purpose(const Json& params) {
  if (!params.is_object()) {
    fail(ErrorCode::InvalidArgument, "Tool arguments must be an object",
         {{"field", "arguments"}});
  }
  const auto it = params.find("purpose");
  if (it == params.end() || !it->is_string() || text::trim(it->get<std::string>()).empty()) {
    fail(ErrorCode::InvalidArgument,
         "Every vmbridge tool call must include `purpose`: a one-line summary of what "
         "the operation is for (max 120 characters).",
         {{"field", "purpose"},
          {"hint", "e.g. \"start the sandbox to reproduce the failing test\""}});
  }
  const std::string purpose = it->get<std::string>();
  if (purpose.size() > 120) {
    fail(ErrorCode::InvalidArgument, "`purpose` must be at most 120 characters",
         {{"field", "purpose"}, {"length", purpose.size()}});
  }
}

const std::vector<ToolSpec>& catalog() {
  static const std::vector<ToolSpec> kTools = [] {
    std::vector<ToolSpec> tools;

    // ---- virtual machines ------------------------------------------------
    tools.push_back(cli_tool(
        "vm_create",
        "Create a virtual machine. Sandboxes are disposable and must carry an "
        "expiry; persistent VMs stay until deleted. A preset image is consumed "
        "through a writable child disk.",
        schema_with(
            Json{{"name", Json{{"type", "string"}, {"maxLength", 64}}},
                 {"preset", Json{{"type", "string"},
                                 {"description", "Preset id as `namespace:name`."}}},
                 {"disposition", Json{{"type", "string"},
                                      {"enum", Json::array({"sandbox", "persistent"})},
                                      {"description",
                                       "sandbox = discarded at expire_at (default "
                                       "persistent)."}}},
                 {"expire_at", Json{{"type", "string"},
                                    {"description",
                                     "Required for sandbox VMs: ISO-8601 UTC or a "
                                     "relative duration such as +2h."}}},
                 {"cpu", Json{{"type", "integer"}, {"minimum", 1}}},
                 {"mem", Json{{"type", "integer"},
                              {"minimum", 128},
                              {"description", "Memory in MiB."}}},
                 {"disk", Json{{"type", "integer"},
                               {"minimum", 1},
                               {"description", "Disk size in GiB."}}},
                 {"iso", Json{{"type", "string"}}},
                 {"net", Json{{"type", "string"}, {"enum", Json::array({"nat", "none"})}}},
                 {"tags", Json{{"type", "array"}, {"items", Json{{"type", "string"}}}}},
                 {"backend", Json{{"type", "string"},
                                  {"description",
                                   "Override this session's default backend for this VM."}}},
                 {"start", Json{{"type", "boolean"},
                                {"description", "Start the VM right after creating it."}}},
                 {"extra", Json{{"type", "object"},
                                {"additionalProperties",
                                 Json{{"type", Json::array({"string", "number", "boolean"})}}},
                                {"description",
                                 "Backend-specific key/value options, for example "
                                 "{\"guest_os\":\"windows11-64\",\"vhv\":true} for VMware, "
                                 "{\"ostype\":\"Ubuntu_64\"} for VirtualBox, "
                                 "{\"gen2\":true,\"switch\":\"Default Switch\"} for Hyper-V, "
                                 "or {\"node\":\"pve1\",\"storage\":\"local-lvm\"} for PVE."}}},
                 {"purpose", purpose_property()}},
            Json::array({"name", "disposition", "purpose"})),
        {"vm", "create"}));

    tools.push_back(cli_tool(
        "vm_list",
        "List the virtual machines visible to this session. Other sessions' VMs stay "
        "hidden unless their owner granted access.",
        schema_with(
            Json{{"owner", Json{{"type", "string"},
                                {"description", "`mine` (default), `all`, or a session id."}}},
                 {"state", Json{{"type", "string"}}},
                 {"backend", Json{{"type", "string"},
                                  {"description", "Only machines using this backend."}}},
                 {"disposition", Json{{"type", "string"},
                                      {"enum", Json::array({"sandbox", "persistent"})}}},
                 {"tag", Json{{"type", "string"}}},
                 {"text", Json{{"type", "string"},
                               {"description", "Case-insensitive match on name, tags and config."}}},
                 {"preset", Json{{"type", "string"}}},
                 {"limit", Json{{"type", "integer"}, {"minimum", 1}}},
                 {"order", Json{{"type", "string"},
                                {"enum", Json::array({"created_desc", "created_asc", "name",
                                                      "updated_desc"})}}},
                 {"purpose", purpose_property()}},
            Json::array({"purpose"})),
        {"vm", "list"}));

    tools.push_back(cli_tool("vm_get",
                             "Fetch one VM with its live state, sandbox countdown, "
                             "capabilities and recent audit entries.",
                             schema_with(Json{{"id", vm_id_property()},
                                              {"purpose", purpose_property()}},
                                         Json::array({"id", "purpose"})),
                             {"vm", "get"}));

    tools.push_back(cli_tool(
        "vm_start", "Start a stopped VM. Refused for an expired sandbox.",
        schema_with(Json{{"id", vm_id_property()},
                         {"purpose", purpose_property()}},
                    Json::array({"id", "purpose"})),
        {"vm", "start"}));

    tools.push_back(cli_tool(
        "vm_stop", "Stop a VM immediately (power off).",
        schema_with(Json{{"id", vm_id_property()},
                         {"force", Json{{"type", "boolean"}}},
                         {"purpose", purpose_property()}},
                    Json::array({"id", "purpose"})),
        {"vm", "stop"}));

    tools.push_back(cli_tool(
        "vm_shutdown", "Ask the guest to shut down gracefully.",
        schema_with(Json{{"id", vm_id_property()},
                         {"purpose", purpose_property()}},
                    Json::array({"id", "purpose"})),
        {"vm", "shutdown"}));

    tools.push_back(cli_tool(
        "vm_delete", "Delete a VM and its child disk. Sandboxes are deleted without "
                     "waiting for expiry.",
        schema_with(Json{{"id", vm_id_property()},
                         {"purge", Json{{"type", "boolean"},
                                        {"description", "Also remove the disks."}}},
                         {"purpose", purpose_property()}},
                    Json::array({"id", "purpose"})),
        {"vm", "delete"}));

    tools.push_back(cli_tool(
        "vm_configure", "Change CPU, memory, disk size, name or tags of a stopped VM.",
        schema_with(Json{{"id", vm_id_property()},
                         {"cpu", Json{{"type", "integer"}, {"minimum", 1}}},
                         {"mem", Json{{"type", "integer"}, {"minimum", 128}}},
                         {"disk", Json{{"type", "integer"}, {"minimum", 1}}},
                         {"name", Json{{"type", "string"}, {"maxLength", 64}}},
                         {"tags", Json{{"type", "array"}, {"items", Json{{"type", "string"}}}}},
                         {"purpose", purpose_property()}},
                    Json::array({"id", "purpose"})),
        {"vm", "configure"}));

    // ---- screen and input ------------------------------------------------
    tools.push_back(cli_tool(
        "vm_screen_capture",
        "Capture the VM framebuffer as a PNG and return its path and dimensions.",
        schema_with(Json{{"id", vm_id_property()},
                         {"out", Json{{"type", "string"},
                                      {"description", "Output path; defaults under the image store."}}},
                         {"purpose", purpose_property()}},
                    Json::array({"id", "purpose"})),
        {"screen", "capture"}));

    tools.push_back(cli_tool(
        "vm_input_send",
        "Inject pointer, click, wheel, text, key or key-combo input into the VM.",
        schema_with(
            Json{{"id", vm_id_property()},
                 {"move", Json{{"type", "string"},
                               {"description", "Absolute position as `x,y`."}}},
                 {"click", Json{{"type", "string"},
                                {"enum", Json::array({"left", "middle", "right"})}}},
                 {"double_click", Json{{"type", "boolean"},
                                       {"description", "Send a double click."}}},
                 {"wheel", Json{{"type", "string"},
                                {"description", "Scroll steps as `dx,dy`; negative scrolls down."}}},
                 {"text", Json{{"type", "string"},
                               {"description", "ASCII text to type."}}},
                 {"key", Json{{"type", "string"},
                              {"description", "Key name such as enter, esc, tab, left, f5."}}},
                 {"combo", Json{{"type", "string"},
                                {"description", "Chord such as ctrl+alt+del."}}},
                 {"purpose", purpose_property()}},
            Json::array({"id", "purpose"})),
        {"input", "send"}));

    tools.push_back(cli_tool(
        "vm_connect_info",
        "Describe how a human would attach to this VM's console (RDP, VNC or noVNC).",
        schema_with(Json{{"id", vm_id_property()},
                         {"purpose", purpose_property()}},
                    Json::array({"id", "purpose"})),
        {"connect", "info"}));

    // ---- preset disks ----------------------------------------------------
    tools.push_back(cli_tool(
        "vm_preset_query",
        "Query read-only preset disks by namespace, name, tag, OS, architecture, "
        "backend compatibility, size range or free text.",
        schema_with(
            Json{{"ns", Json{{"type", "string"}, {"description", "Namespace filter."}}},
                 {"name", Json{{"type", "string"}, {"description", "Name substring."}}},
                 {"tag", Json{{"type", "string"}}},
                 {"os", Json{{"type", "string"}}},
                 {"arch", Json{{"type", "string"}}},
                 {"backend", Json{{"type", "string"},
                                  {"description", "Only presets compatible with this backend."}}},
                 {"min_size", Json{{"type", "integer"}, {"minimum", 0}}},
                 {"max_size", Json{{"type", "integer"}, {"minimum", 0}}},
                 {"text", Json{{"type", "string"},
                               {"description", "Search title, summary, detail and tags."}}},
                 {"sort", Json{{"type", "string"},
                               {"enum", Json::array({"created_desc", "created_asc", "name",
                                                     "size_asc", "size_desc"})}}},
                 {"limit", Json{{"type", "integer"}, {"minimum", 1}}},
                 {"purpose", purpose_property()}},
            Json::array({"purpose"})),
        {"preset", "list"}));

    tools.push_back(cli_tool(
        "vm_preset_get", "Fetch one preset's full metadata and its reference count.",
        schema_with(Json{{"id", Json{{"type", "string"},
                                     {"description", "Preset id as `namespace:name`."}}},
                         {"purpose", purpose_property()}},
                    Json::array({"id", "purpose"})),
        {"preset", "get"}));

    tools.push_back(cli_tool(
        "vm_preset_register",
        "Register a read-only preset disk: import an image file, or seal an existing VM "
        "into one. Requires title, summary and detail so the preset is discoverable.",
        schema_with(
            Json{{"id", Json{{"type", "string"},
                             {"description", "`namespace:name`, segments [A-Za-z0-9._-]."}}},
                 {"title", Json{{"type", "string"}, {"maxLength", 120}}},
                 {"summary", Json{{"type", "string"},
                                  {"maxLength", 200},
                                  {"description", "One line shown in lists."}}},
                 {"detail", Json{{"type", "string"},
                                 {"description",
                                  "What the image contains, how to log in, what it is for."}}},
                 {"file", Json{{"type", "string"},
                               {"description", "Image file to import."}}},
                 {"from_vm", Json{{"type", "string"},
                                  {"description", "Seal this VM instead of importing a file."}}},
                 {"confirm", Json{{"type", "boolean"},
                                  {"description",
                                   "Required with from_vm: sealing stops the VM. In the DSH "
                                   "plugin this becomes a user confirmation card."}}},
                 {"os", Json{{"type", "string"}}},
                 {"arch", Json{{"type", "string"}}},
                 {"format", Json{{"type", "string"}}},
                 {"version", Json{{"type", "string"}}},
                 {"tags", Json{{"type", "array"}, {"items", Json{{"type", "string"}}}}},
                 {"compat", Json{{"type", "array"},
                                 {"items", Json{{"type", "string"}}},
                                 {"description", "Backends this preset works with."}}},
                 {"purpose", purpose_property()}},
            Json::array({"id", "title", "summary", "detail", "purpose"})),
        {"preset", "register"}));

    tools.push_back(cli_tool(
        "vm_preset_remove",
        "Delete a preset and its image. Refused while a VM still references it.",
        schema_with(Json{{"id", Json{{"type", "string"}}},
                         {"confirm", Json{{"type", "boolean"},
                                          {"description", "Acknowledge the deletion."}}},
                         {"purpose", purpose_property()}},
                    Json::array({"id", "confirm", "purpose"})),
        {"preset", "remove"}));

    // ---- authorization ---------------------------------------------------
    // Cross-session access is granted by the owning session's user, never by the
    // caller. Until the DSH plugin adds a confirmation card (M5) this tool reports
    // the exact command the user has to run.
    {
      ToolSpec spec;
      spec.name = "vm_auth_request";
      spec.description =
          "Ask the owning session's user to let this session use one of their VMs. "
          "The kernel never grants access on its own: it returns the command the user "
          "must confirm.";
      spec.input_schema = schema_with(
          Json{{"to", Json{{"type", "string"},
                           {"description", "Session that should receive access."}}},
               {"vm", Json{{"type", "string"}, {"description", "One VM id."}}},
               {"all", Json{{"type", "boolean"},
                            {"description", "Ask for every VM of the owning session."}}},
               {"until", Json{{"type", "string"},
                              {"description", "ISO-8601 UTC instant or +2h."}}},
               {"purpose", purpose_property()}},
          Json::array({"to", "purpose"}));
      spec.execute = [](Context& ctx, const Json& params) -> Json {
        (void)ctx;
        const std::string to = params.value("to", std::string());
        const std::string vm = params.value("vm", std::string());
        const bool all = params.value("all", false);
        if (vm.empty() && !all) {
          fail(ErrorCode::InvalidArgument, "Pass `vm` or `all`",
               {{"field", "vm"}, {"hint", "vm: <id>, or all: true"}});
        }
        Json out = Json::object();
        out["status"] = "requires_user_action";
        out["grantee_session"] = to;
        out["vm"] = vm.empty() ? Json(nullptr) : Json(vm);
        out["scope"] = vm.empty() ? "all" : "vm";
        out["command"] = "vmbridge auth grant --to " + to +
                         (vm.empty() ? std::string(" --all") : " --vm " + vm) +
                         (params.contains("until")
                              ? " --until " + params["until"].get<std::string>()
                              : "") +
                         " --yes";
        out["note"] =
            "Run that command as the VM's owner (or approve the confirmation card in the "
            "DSH plugin, milestone M5). Sessions cannot widen their own visibility.";
        return out;
      };
      tools.push_back(std::move(spec));
    }

    // ---- diagnostics -----------------------------------------------------
    tools.push_back(cli_tool(
        "vm_backend_use",
        "Choose the default backend for subsequent operations in this session, or clear "
        "the session override to follow the global default. A single operation or VM can "
        "still select another backend explicitly (for example vm_create.backend).",
        schema_with(
            Json{{"backend", Json{{"type", "string"},
                                  {"description", "Backend id to use for this session."}}},
                 {"clear", Json{{"type", "boolean"},
                                {"description",
                                 "Drop this session's override and follow the global default."}}},
                 {"purpose", purpose_property()}},
            Json::array({"purpose"})),
        {"backend", "use"}));

    tools.push_back(cli_tool(
        "vm_backend_status",
        "Report this session's effective backend (or the requested one), its availability, "
        "capability matrix, required privileges and selection source.",
        schema_with(Json{{"backend", Json{{"type", "string"},
                                          {"description", "Inspect this backend instead."}}},
                         {"purpose", purpose_property()}},
                    Json::array({"purpose"})),
        {"backend", "status"}));

    tools.push_back(cli_tool(
        "vm_backend_operations",
        "List the extra operations a backend extension provides, such as a "
        "backend-specific command. Built-in backends keep their normal machine commands.",
        schema_with(
            Json{{"backend", Json{{"type", "string"},
                                  {"description", "Backend id to inspect."}}},
                 {"purpose", purpose_property()}},
            Json::array({"purpose"})),
        {"backend", "operations"}));

    tools.push_back(cli_tool(
        "vm_backend_call",
        "Run an operation defined by a backend extension. Call vm_backend_operations first to "
        "see the available names and their argument schema.",
        schema_with(
            Json{{"backend", Json{{"type", "string"},
                                  {"description", "Backend id; defaults to the session backend."}}},
                 {"operation", Json{{"type", "string"},
                                    {"description",
                                     "Operation name from vm_backend_operations."}}},
                 {"args", Json{{"type", "object"},
                               {"additionalProperties", true},
                               {"description",
                                "Arguments for the operation (default empty object)."}}},
                 {"purpose", purpose_property()}},
            Json::array({"operation", "purpose"})),
        {"backend", "call"}));

    tools.push_back(cli_tool(
        "vm_audit_list",
        "Read the operation audit trail, including each call's purpose and privilege path.",
        schema_with(Json{{"session", Json{{"type", "string"}}},
                         {"vm_id", Json{{"type", "string"}}},
                         {"limit", Json{{"type", "integer"},
                                        {"minimum", 1},
                                        {"maximum", 500}}},
                         {"purpose", purpose_property()}},
                    Json::array({"purpose"})),
        {"audit", "list"}));

    tools.push_back(cli_tool(
        "vm_privilege_status",
        "Report the current token level and, per backend, whether the required privilege "
        "is satisfied plus the elevation routes available.",
        schema_with(Json{{"purpose", purpose_property()}}, Json::array({"purpose"})),
        {"privilege", "status"}));

    tools.push_back(cli_tool(
        "vm_privilege_elevate",
        "Re-run a refused operation (identified by the one-shot op_ref from a "
        "PERMISSION_INSUFFICIENT error) under an elevated token.",
        schema_with(Json{{"mode", Json{{"type", "string"},
                                       {"enum", Json::array({"uac-self", "delegate"})}}},
                         {"op_ref", Json{{"type", "string"},
                                         {"description", "One-shot reference from the error."}}},
                         {"purpose", purpose_property()}},
                    Json::array({"mode", "op_ref", "purpose"})),
        {"privilege", "elevate"}));

    return tools;
  }();
  return kTools;
}

const ToolSpec* find_tool(const std::string& name) {
  for (const auto& tool : catalog()) {
    if (tool.name == name) return &tool;
  }
  return nullptr;
}

}  // namespace vmb::mcp
