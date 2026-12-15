// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "backends/common.hpp"
#include "backends/qemu.hpp"
#include "core/backends.hpp"

using namespace vmb;

namespace {

bool has_pair(const std::vector<std::string>& args, const std::string& flag,
              const std::string& value) {
  for (std::size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == flag && args[i + 1] == value) return true;
  }
  return false;
}

bool has_flag(const std::vector<std::string>& args, const std::string& flag) {
  return std::find(args.begin(), args.end(), flag) != args.end();
}

}  // namespace

TEST_CASE("qemu: option escaping doubles commas") {
  CHECK(qemu::escape_option("a,b") == "a,,b");
  CHECK(qemu::escape_option("plain") == "plain");
}

TEST_CASE("qemu: launch arguments cover disk, NIC, VNC and QMP") {
  qemu::LaunchSpec spec;
  spec.name = "win,10";
  spec.disk = "C:\\vms\\a,b\\disk.qcow2";
  spec.disk_interface = "virtio";
  spec.iso = "C:\\iso\\setup.iso";
  spec.cpu = 4;
  spec.mem_mb = 4096;
  spec.net = "nat";
  spec.vnc_port = 5905;
  spec.qmp_port = 45123;
  spec.whpx = true;

  const std::vector<std::string> args = qemu::build_arguments(spec);
  CHECK(has_pair(args, "-name", "win,,10"));
  CHECK(has_pair(args, "-m", "4096"));
  CHECK(has_pair(args, "-smp", "4"));
  CHECK(has_pair(args, "-accel", "whpx"));
  CHECK(has_pair(args, "-drive",
                 "file=C:\\vms\\a,,b\\disk.qcow2,format=qcow2,if=virtio"));
  CHECK(has_pair(args, "-cdrom", "C:\\iso\\setup.iso"));
  CHECK(has_pair(args, "-nic", "user,model=e1000"));
  CHECK(has_pair(args, "-vnc", "127.0.0.1:5"));
  CHECK(has_pair(args, "-qmp", "tcp:127.0.0.1:45123,server=on,wait=off"));
  CHECK(has_pair(args, "-display", "none"));
  CHECK(has_pair(args, "-monitor", "none"));
  CHECK(has_pair(args, "-serial", "none"));
}

TEST_CASE("qemu: minimal spec omits optional flags") {
  qemu::LaunchSpec spec;
  spec.disk = "C:\\vms\\disk.qcow2";
  spec.net = "none";
  spec.vnc_port = 5900;
  const std::vector<std::string> args = qemu::build_arguments(spec);
  CHECK_FALSE(has_flag(args, "-cdrom"));
  CHECK_FALSE(has_flag(args, "-accel"));
  CHECK_FALSE(has_flag(args, "-qmp"));
  CHECK(has_pair(args, "-nic", "none"));
  CHECK(has_pair(args, "-vnc", "127.0.0.1:0"));
  CHECK(has_pair(args, "-drive", "file=C:\\vms\\disk.qcow2,format=qcow2,if=ide"));
}

TEST_CASE("qemu: memory and CPU are clamped to safe minima") {
  qemu::LaunchSpec spec;
  spec.disk = "disk.qcow2";
  spec.cpu = 0;
  spec.mem_mb = 1;
  const std::vector<std::string> args = qemu::build_arguments(spec);
  CHECK(has_pair(args, "-m", "128"));
  CHECK(has_pair(args, "-smp", "1"));
}

TEST_CASE("qemu: command line quotes the executable and arguments") {
  qemu::LaunchSpec spec;
  spec.name = "demo vm";
  spec.disk = "C:\\vms\\my disk.qcow2";
  spec.vnc_port = 5901;
  const std::string line =
      qemu::build_command_line("C:\\Program Files\\qemu\\qemu-system-x86_64.exe", spec);
  CHECK(line.find("\"C:\\Program Files\\qemu\\qemu-system-x86_64.exe\"") == 0);
  CHECK(line.find("\"demo vm\"") != std::string::npos);
  CHECK(line.find("\"file=C:\\vms\\my disk.qcow2,format=qcow2,if=ide\"") !=
        std::string::npos);
}

TEST_CASE("qemu: backend declares working capabilities") {
  const auto backend = make_qemu_backend();
  CHECK(backend->id() == "qemu");
  CHECK(backend->implemented());
  const Capabilities caps = backend->capabilities();
  CHECK(caps.create);
  CHECK(caps.configure);
  CHECK(caps.sandbox_disks);
  CHECK(caps.remote_connect);
  CHECK(caps.screenshot == ScreenshotLevel::Full);
  CHECK(caps.input == InputLevel::Full);
  CHECK(caps.preset_style == "qcow2-backing");
  CHECK(backend->export_format() == "qcow2");
  CHECK(backend->required_privilege("create") == PrivilegeLevel::None);
}
