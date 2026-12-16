// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
#pragma once

#include <string>

namespace vmb::vmware {

struct VmxConfig {
  std::string name;
  std::string guest_os = "other-64";
  int cpu = 2;
  int mem_mb = 2048;
  std::string disk_path;
  std::string iso_path;
  std::string net = "nat";  // nat | none | bridged | hostonly
  int vnc_port = 5900;
  bool vhv = false;
};

std::string escape_vmx(const std::string& value);
std::string build_vmx(const VmxConfig& config);

}  // namespace vmb::vmware
