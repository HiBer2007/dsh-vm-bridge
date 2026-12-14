// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

namespace vmb {

// Entry point of the CLI. Returns the process exit code: 0 on success,
// 1 on any error (the JSON envelope carries the machine-readable code).
int run(int argc, char** argv);

}  // namespace vmb
