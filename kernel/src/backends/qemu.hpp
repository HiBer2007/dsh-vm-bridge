// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core/backends.hpp"

namespace vmb::qemu {

// Everything needed to build one qemu-system-x86_64 command line. Pure data so
// the argument construction can be unit-tested without QEMU installed.
struct LaunchSpec {
  std::string name;
  std::string disk;
  std::string disk_format = "qcow2";
  std::string disk_interface = "ide";  // ide (default) or virtio
  std::string iso;
  std::string net = "nat";
  int cpu = 2;
  int mem_mb = 2048;
  int vnc_port = 5900;
  int qmp_port = 0;
  bool whpx = false;
};

// QEMU option values use ',' as a separator; literal commas are doubled.
std::string escape_option(const std::string& value);

// Arguments after the executable: -name, -m, -smp, -drive, -nic, -vnc, -qmp,
// -display none, ... The VNC display is derived from vnc_port (5900 + display).
std::vector<std::string> build_arguments(const LaunchSpec& spec);

std::string build_command_line(const std::string& executable, const LaunchSpec& spec);

}  // namespace vmb::qemu

namespace vmb {

std::unique_ptr<Backend> make_qemu_backend();

}  // namespace vmb
