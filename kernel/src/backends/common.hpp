// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <string>

#include "core/backends.hpp"

namespace vmb {

// Filesystem and service probes shared by the platform backends.
namespace probe {

bool file_exists(const std::wstring& path);
bool find_executable(const wchar_t* exe_name, std::wstring* found_path);
bool service_running(const wchar_t* service_name);
std::string environment_utf8(const wchar_t* name);
bool program_files_candidate(const wchar_t* relative, std::wstring* found_path);
std::string file_version_utf8(const std::wstring& path);

}  // namespace probe

// Concrete backend factories (one per platform integration).
std::unique_ptr<Backend> make_mock_backend();
std::unique_ptr<Backend> make_windows_sandbox_backend();
std::unique_ptr<Backend> make_qemu_backend();
std::unique_ptr<Backend> make_vmware_backend();
std::unique_ptr<Backend> make_virtualbox_backend();
std::unique_ptr<Backend> make_hyperv_backend();
std::unique_ptr<Backend> make_pve_backend();

}  // namespace vmb
