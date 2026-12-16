// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#pragma once

#include "agent/common.hpp"

namespace vmb::agent {

// POST /exec with {command, args?, cwd?, timeout_ms?}. Runs the executable
// directly through CreateProcessW (never through a shell unless the caller
// explicitly names cmd.exe / powershell.exe and passes its own flags), captures
// stdout/stderr concurrently, enforces a timeout, and returns
// {ok, exit_code, stdout, stderr, timed_out, ...}.
Json execute_command(const Json& request, const AgentConfig& config);

}  // namespace vmb::agent
