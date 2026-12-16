// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <string>

#include "backends/common.hpp"
#include "backends/vmware.hpp"

using namespace vmb;

TEST_CASE("vmware: vmx builder emits disk, CPU, memory and loopback VNC") {
  vmware::VmxConfig config;
  config.name = "demo \"vm\"";
  config.guest_os = "windows11-64";
  config.cpu = 4;
  config.mem_mb = 4096;
  config.disk_path = "C:\\vms\\demo\\disk.vmdk";
  config.iso_path = "C:\\iso\\setup.iso";
  config.net = "nat";
  config.vnc_port = 5907;
  config.vhv = true;

  const std::string vmx = vmware::build_vmx(config);
  CHECK(vmx.find("displayName = \"demo \\\"vm\\\"\"") != std::string::npos);
  CHECK(vmx.find("guestOS = \"windows11-64\"") != std::string::npos);
  CHECK(vmx.find("memsize = \"4096\"") != std::string::npos);
  CHECK(vmx.find("numvcpus = \"4\"") != std::string::npos);
  CHECK(vmx.find("scsi0:0.fileName = \"C:\\vms\\demo\\disk.vmdk\"") != std::string::npos);
  CHECK(vmx.find("ide1:0.fileName = \"C:\\iso\\setup.iso\"") != std::string::npos);
  CHECK(vmx.find("ethernet0.connectionType = \"nat\"") != std::string::npos);
  CHECK(vmx.find("RemoteDisplay.vnc.enabled = \"TRUE\"") != std::string::npos);
  CHECK(vmx.find("RemoteDisplay.vnc.port = \"5907\"") != std::string::npos);
  CHECK(vmx.find("RemoteDisplay.vnc.ip = \"127.0.0.1\"") != std::string::npos);
  CHECK(vmx.find("vhv.enable = \"TRUE\"") != std::string::npos);
}

TEST_CASE("vmware: vmx builder disables networking and CD-ROM when asked") {
  vmware::VmxConfig config;
  config.name = "minimal";
  config.disk_path = "disk.vmdk";
  config.net = "none";
  config.vnc_port = 5900;
  const std::string vmx = vmware::build_vmx(config);
  CHECK(vmx.find("ethernet0.present = \"FALSE\"") != std::string::npos);
  CHECK(vmx.find("ethernet0.connectionType") == std::string::npos);
  CHECK(vmx.find("ide1:0.present = \"FALSE\"") != std::string::npos);
  CHECK(vmx.find("RemoteDisplay.vnc.port = \"5900\"") != std::string::npos);
  CHECK(vmx.find("vhv.enable") == std::string::npos);
}

TEST_CASE("vmware: backend declares VM lifecycle and VNC capabilities") {
  const auto backend = make_vmware_backend();
  CHECK(backend->id() == "vmware");
  CHECK(backend->implemented());
  const Capabilities caps = backend->capabilities();
  CHECK(caps.create);
  CHECK(caps.configure);
  CHECK(caps.sandbox_disks);
  CHECK(caps.remote_connect);
  CHECK(caps.screenshot == ScreenshotLevel::Full);
  CHECK(caps.input == InputLevel::Full);
  CHECK(caps.preset_style == "copied-disk");
  CHECK(backend->export_format() == "vmdk");
  CHECK(backend->supports_preset_export());
  CHECK(backend->required_privilege("create") == PrivilegeLevel::None);
}
