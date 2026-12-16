// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include "backends/common.hpp"
#include "backends/qemu.hpp"
#include "core/backends.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "util/error.hpp"

// Internal pure helpers implemented in backends/qemu.cpp (not part of the
// public backend header). Declared here so their behavior is unit-tested.
namespace vmb::qemu {

bool parse_ssh_endpoint(const std::string& endpoint, std::string* target, int* port,
                        std::string* error);
std::string posix_shell_quote(const std::string& value);
bool looks_like_windows_local_path(const std::string& path);
std::string build_ssh_command_line(const std::string& ssh_executable,
                                   const std::string& target, int port,
                                   const std::string& script);
std::string build_ssh_tunnel_command_line(const std::string& ssh_executable,
                                          const std::string& target, int port,
                                          int local_vnc_port, int remote_vnc_port,
                                          int local_qmp_port, int remote_qmp_port);

}  // namespace vmb::qemu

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
  CHECK_FALSE(has_flag(args, "-display"));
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
  CHECK(caps.snapshot);
  CHECK(caps.sandbox_disks);
  CHECK(caps.remote_connect);
  CHECK(caps.screenshot == ScreenshotLevel::Full);
  CHECK(caps.input == InputLevel::Full);
  CHECK(caps.preset_style == "qcow2-backing");
  CHECK(backend->export_format() == "qcow2");
  CHECK(backend->required_privilege("create") == PrivilegeLevel::None);
}

TEST_CASE("qemu remote: endpoint forms parse without DNS or options") {
  std::string target;
  int port = -1;
  std::string error;

  CHECK(qemu::parse_ssh_endpoint("user@host", &target, &port, &error));
  CHECK(target == "user@host");
  CHECK(port == 0);
  CHECK(error.empty());

  CHECK(qemu::parse_ssh_endpoint("user@host:2222", &target, &port, &error));
  CHECK(target == "user@host");
  CHECK(port == 2222);

  CHECK(qemu::parse_ssh_endpoint("ssh://user@host:2200", &target, &port, &error));
  CHECK(target == "user@host");
  CHECK(port == 2200);

  CHECK(qemu::parse_ssh_endpoint("ssh://host", &target, &port, &error));
  CHECK(target == "host");
  CHECK(port == 0);

  CHECK(qemu::parse_ssh_endpoint("ssh://host:22", &target, &port, &error));
  CHECK(target == "host");
  CHECK(port == 22);

  CHECK(qemu::parse_ssh_endpoint("host", &target, &port, &error));
  CHECK(target == "host");
  CHECK(port == 0);

  CHECK(qemu::parse_ssh_endpoint("ssh://user@[2001:db8::1]:2222", &target, &port,
                                 &error));
  CHECK(target == "user@[2001:db8::1]");
  CHECK(port == 2222);
}

TEST_CASE("qemu remote: malformed endpoints are rejected") {
  for (const char* invalid :
       {"", "   ", "@host", "user@", "user@@host", "host:0", "host:70000",
        "host:22x", "host:", "host name", "user@host/extra", "-oProxyCommand=x",
        "ssh://", "ssh://user@host?x", "user@-host", "2001:db8::1",
        "user@host\nsecond"}) {
    std::string target = "unchanged";
    int port = -1;
    std::string error;
    CAPTURE(invalid);
    CHECK_FALSE(qemu::parse_ssh_endpoint(invalid, &target, &port, &error));
    CHECK_FALSE(error.empty());
  }
}

TEST_CASE("qemu remote: POSIX shell quoting is literal") {
  CHECK(qemu::posix_shell_quote("plain") == "'plain'");
  CHECK(qemu::posix_shell_quote("") == "''");
  CHECK(qemu::posix_shell_quote("a'b") == "'a'\\''b'");
  CHECK(qemu::posix_shell_quote("$HOME; rm -rf /") == "'$HOME; rm -rf /'");
  CHECK(qemu::posix_shell_quote("two words") == "'two words'");
}

TEST_CASE("qemu remote: local Windows ISO paths are recognized") {
  CHECK(qemu::looks_like_windows_local_path("C:\\isos\\install.iso"));
  CHECK(qemu::looks_like_windows_local_path("C:/isos/install.iso"));
  CHECK(qemu::looks_like_windows_local_path("\\\\server\\share\\install.iso"));
  CHECK(qemu::looks_like_windows_local_path("//server/share/install.iso"));
  CHECK_FALSE(qemu::looks_like_windows_local_path("/var/lib/vms/install.iso"));
  CHECK_FALSE(qemu::looks_like_windows_local_path("~/isos/install.iso"));
  CHECK_FALSE(qemu::looks_like_windows_local_path(""));
}

TEST_CASE("qemu remote: ssh command line batches and forwards") {
  const std::string line = qemu::build_ssh_command_line(
      "C:\\Program Files\\OpenSSH\\ssh.exe", "user@host", 2222, "printf '%s' hello");
  CHECK(line.rfind("\"C:\\Program Files\\OpenSSH\\ssh.exe\"", 0) == 0);
  CHECK(line.find(" -T ") != std::string::npos);
  CHECK(line.find("-o BatchMode=yes") != std::string::npos);
  CHECK(line.find("-o ConnectTimeout=10") != std::string::npos);
  CHECK(line.find("-o StrictHostKeyChecking=accept-new") != std::string::npos);
  CHECK(line.find("-p 2222") != std::string::npos);
  CHECK(line.find("user@host") != std::string::npos);
  CHECK(line.find("sh -c 'printf '\\''%s'\\'' hello'") != std::string::npos);

  const std::string default_port =
      qemu::build_ssh_command_line("ssh.exe", "host", 0, "true");
  CHECK(default_port.find(" -p ") == std::string::npos);
  CHECK(default_port.find("sh -c 'true'") != std::string::npos);
}

TEST_CASE("qemu remote: tunnel command forwards VNC and QMP to remote loopback") {
  const std::string line = qemu::build_ssh_tunnel_command_line(
      "C:\\Program Files\\OpenSSH\\ssh.exe", "user@host", 2200, 5905, 6102, 45123,
      47890);
  CHECK(line.rfind("\"C:\\Program Files\\OpenSSH\\ssh.exe\"", 0) == 0);
  CHECK(line.find(" -N ") != std::string::npos);
  CHECK(line.find(" -T ") != std::string::npos);
  CHECK(line.find("-o ExitOnForwardFailure=yes") != std::string::npos);
  CHECK(line.find("-o BatchMode=yes") != std::string::npos);
  CHECK(line.find("-p 2200") != std::string::npos);
  CHECK(line.find("-L 127.0.0.1:5905:127.0.0.1:6102") != std::string::npos);
  CHECK(line.find("-L 127.0.0.1:45123:127.0.0.1:47890") != std::string::npos);
  CHECK(line.find("sh -c") == std::string::npos);
  CHECK(line.rfind("user@host") != std::string::npos);
}

TEST_CASE("qemu remote: endpoint disables presets and refuses local preset disks") {
  const auto stamp =
      std::to_string(static_cast<unsigned long long>(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  const auto root =
      std::filesystem::temp_directory_path() / ("vmbridge-qemu-remote-test-" + stamp);
  Paths paths = Paths::resolve(path_to_utf8(root));
  paths.ensure_directories();
  {
  Store store(paths.state_db);
  store.meta_set("qemu.endpoint", "user@host");
  const auto backend = make_qemu_backend();
  BackendEnv env{&paths, &store};
  backend->bind(env);

  const Capabilities caps = backend->capabilities();
  CHECK_FALSE(caps.sandbox_disks);
  CHECK_FALSE(backend->supports_preset_export());
  CHECK(caps.preset_style == "none");
  CHECK(caps.snapshot);
  CHECK(caps.screenshot == ScreenshotLevel::Full);
  CHECK(caps.input == InputLevel::Full);
  const auto modes = backend->modes();
  CHECK(std::find(modes.begin(), modes.end(), "local") != modes.end());
  CHECK(std::find(modes.begin(), modes.end(), "remote") != modes.end());

  VmSpec preset_spec;
  preset_spec.name = "preset-child";
  preset_spec.preset_id = "tools:base";
  preset_spec.disk_gb = 1;
  bool rejected_preset = false;
  try {
    (void)backend->create(env, preset_spec);
  } catch (const Error& error) {
    rejected_preset = error.code() == ErrorCode::BackendUnsupported;
  }
  CHECK(rejected_preset);

  VmSpec disk_path_spec;
  disk_path_spec.name = "disk-path-child";
  disk_path_spec.disk_gb = 1;
  disk_path_spec.extra["disk_path"] = "C:\\vms\\child.qcow2";
  bool rejected_disk_path = false;
  try {
    (void)backend->create(env, disk_path_spec);
  } catch (const Error& error) {
    rejected_disk_path = error.code() == ErrorCode::BackendUnsupported;
  }
  CHECK(rejected_disk_path);

  bool rejected_child = false;
  try {
    (void)backend->create_child_disk(env, "C:\\vms\\parent.qcow2",
                                     "C:\\vms\\child.qcow2");
  } catch (const Error& error) {
    rejected_child = error.code() == ErrorCode::BackendUnsupported;
  }
  CHECK(rejected_child);

  bool rejected_iso = false;
  VmSpec local_iso_spec;
  local_iso_spec.name = "local-iso";
  local_iso_spec.iso = "C:\\isos\\install.iso";
  local_iso_spec.disk_gb = 1;
  try {
    (void)backend->create(env, local_iso_spec);
  } catch (const Error& error) {
    rejected_iso = error.code() == ErrorCode::InvalidArgument;
  }
  CHECK(rejected_iso);
  }

  std::error_code ignored;
  std::filesystem::remove_all(root, ignored);
}
