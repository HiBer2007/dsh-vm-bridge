// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <string>
#include <vector>

#include "util/args.hpp"
#include "util/json.hpp"

namespace vmb {

struct Context;

// Entry point of the CLI. `tokens` are the arguments after argv[0], already
// converted to UTF-8. Returns the process exit code: 0 on success, 1 on any
// error (the JSON envelope carries the machine-readable code).
int run(const std::vector<std::string>& tokens);

// Runs one command group against an existing context and returns its data
// payload, throwing Error on failure. Shared by the CLI and the MCP server so
// the two channels cannot drift apart.
Json dispatch_command(Context& ctx, const Args& args);

}  // namespace vmb
