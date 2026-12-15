// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core/backends.hpp"

namespace vmb::winsandbox {

// One folder mapped from the host into the disposable Windows Sandbox.
struct MappedFolder {
  std::string host_folder;     // absolute host path
  std::string sandbox_folder;  // path inside the sandbox
  bool read_only = true;
};

// The subset of the .wsb schema the kernel generates. Kept as a plain struct so
// the XML can be unit-tested without a Windows Sandbox host.
struct Config {
  std::string name;
  bool networking = true;
  bool vgpu = false;
  int memory_mb = 2048;  // <= 0 omits MemoryInMB
  std::vector<MappedFolder> mapped_folders;
  std::string logon_command;
};

std::string xml_escape(const std::string& value);
std::string build_wsb(const Config& config);

constexpr const char* kGuestDesktop = "C:\\Users\\WDAGUtilityAccount\\Desktop";
constexpr const char* kGuestSharedFolder = "C:\\Users\\WDAGUtilityAccount\\Desktop\\vm-bridge";
constexpr const char* kGuestPresetFolder = "C:\\Users\\WDAGUtilityAccount\\Desktop\\presets";

}  // namespace vmb::winsandbox

namespace vmb {

std::unique_ptr<Backend> make_windows_sandbox_backend();

}  // namespace vmb
