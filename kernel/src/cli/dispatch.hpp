// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <string>
#include <vector>

namespace vmb {

// Entry point of the CLI. `tokens` are the arguments after argv[0], already
// converted to UTF-8. Returns the process exit code: 0 on success, 1 on any
// error (the JSON envelope carries the machine-readable code).
int run(const std::vector<std::string>& tokens);

}  // namespace vmb
