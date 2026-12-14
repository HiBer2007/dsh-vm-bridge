// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "util/json.hpp"

namespace vmb {

struct Context;

namespace mcp {

// One MCP tool. `execute` receives the validated arguments and returns the tool
// payload; failures throw vmb::Error.
struct ToolSpec {
  std::string name;
  std::string description;
  Json input_schema;
  std::function<Json(Context&, const Json&)> execute;
};

const std::vector<ToolSpec>& catalog();
const ToolSpec* find_tool(const std::string& name);

// Converts a tool argument object into CLI tokens prefixed by `command`.
// Rules: snake_case keys become --kebab-case flags; arrays repeat the flag;
// `true` booleans become switches; `confirm` maps to --yes; `tags` to --tag;
// `vm_id` to --vm.
std::vector<std::string> argv_from_params(const Json& params,
                                          const std::vector<std::string>& command);

// Validates the mandatory `purpose` field. Throws Error(InvalidArgument).
void require_purpose(const Json& params);

// Protocol versions this server accepts, newest first.
const std::vector<std::string>& supported_protocol_versions();

}  // namespace mcp
}  // namespace vmb
