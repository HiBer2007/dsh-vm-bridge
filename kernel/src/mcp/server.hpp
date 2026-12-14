// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

namespace vmb {

struct Context;

namespace mcp {

// Runs the MCP stdio server until stdin reaches EOF. stdout carries JSON-RPC
// messages and nothing else; diagnostics go to stderr. Returns a process exit
// code.
int serve(Context& ctx);

}  // namespace mcp
}  // namespace vmb
