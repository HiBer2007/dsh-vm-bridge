// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core/backends.hpp"

namespace vmb {

// Scans the directories named by VMBRIDGE_BACKEND_DIR and
// `<exe_dir>/backends`, loads ABI v1 shared libraries and returns one Backend
// adapter per valid library. Failures are appended to `diagnostics` and never
// abort startup: a broken third-party DLL must not prevent the kernel from
// helping with the user's VMs. Duplicate ids are rejected.
std::vector<std::unique_ptr<Backend>> load_backend_extensions(
    const BackendEnv& env, std::vector<std::string>* diagnostics);

}  // namespace vmb
