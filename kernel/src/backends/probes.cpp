// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// The concrete backend registry. Each platform integration is implemented in
// its own translation unit; this file only assembles them.

#include <memory>
#include <vector>

#include "backends/common.hpp"
#include "core/backends.hpp"

namespace vmb {

std::vector<std::unique_ptr<Backend>> create_backends() {
  std::vector<std::unique_ptr<Backend>> backends;
  backends.push_back(make_mock_backend());
  backends.push_back(make_hyperv_backend());
  backends.push_back(make_windows_sandbox_backend());
  backends.push_back(make_qemu_backend());
  backends.push_back(make_virtualbox_backend());
  backends.push_back(make_vmware_backend());
  backends.push_back(make_pve_backend());
  return backends;
}

}  // namespace vmb
