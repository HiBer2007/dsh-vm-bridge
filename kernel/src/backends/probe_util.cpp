// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <windows.h>

#include <memory>
#include <string>
#include <vector>

#include "backends/common.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb::probe {

bool file_exists(const std::wstring& path) {
  const DWORD attributes = ::GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool find_executable(const wchar_t* exe_name, std::wstring* found_path) {
  wchar_t buffer[MAX_PATH * 2] = {};
  const DWORD written = ::SearchPathW(nullptr, exe_name, L".exe",
                                      static_cast<DWORD>(std::size(buffer)), buffer, nullptr);
  if (written == 0 || written >= sizeof(buffer) / sizeof(buffer[0])) return false;
  if (found_path != nullptr) *found_path = buffer;
  return true;
}

bool service_running(const wchar_t* service_name) {
  SC_HANDLE manager = ::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (manager == nullptr) return false;
  SC_HANDLE service = ::OpenServiceW(manager, service_name, SERVICE_QUERY_STATUS);
  bool running = false;
  if (service != nullptr) {
    SERVICE_STATUS_PROCESS status{};
    DWORD needed = 0;
    if (::QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                               reinterpret_cast<LPBYTE>(&status), sizeof(status),
                               &needed) != 0) {
      running = status.dwCurrentState == SERVICE_RUNNING;
    }
    ::CloseServiceHandle(service);
  }
  ::CloseServiceHandle(manager);
  return running;
}

std::string environment_utf8(const wchar_t* name) {
  DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
  if (needed == 0) return {};
  std::wstring buffer(needed, L'\0');
  const DWORD written = ::GetEnvironmentVariableW(name, buffer.data(), needed);
  if (written == 0) return {};
  buffer.resize(written);
  return text::to_utf8(buffer);
}

bool program_files_candidate(const wchar_t* relative, std::wstring* found_path) {
  for (const wchar_t* env : {L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramW6432"}) {
    const std::string base = environment_utf8(env);
    if (base.empty()) continue;
    std::wstring candidate = text::to_wide(base) + L"\\" + relative;
    if (file_exists(candidate)) {
      if (found_path != nullptr) *found_path = candidate;
      return true;
    }
  }
  return false;
}

std::string file_version_utf8(const std::wstring& path) {
  DWORD ignored = 0;
  const DWORD size = ::GetFileVersionInfoSizeW(path.c_str(), &ignored);
  if (size == 0) return {};
  std::vector<unsigned char> data(size);
  if (::GetFileVersionInfoW(path.c_str(), 0, size, data.data()) == 0) return {};
  VS_FIXEDFILEINFO* info = nullptr;
  UINT length = 0;
  if (::VerQueryValueW(data.data(), L"\\", reinterpret_cast<LPVOID*>(&info), &length) == 0 ||
      info == nullptr) {
    return {};
  }
  return std::to_string(HIWORD(info->dwFileVersionMS)) + "." +
         std::to_string(LOWORD(info->dwFileVersionMS)) + "." +
         std::to_string(HIWORD(info->dwFileVersionLS)) + "." +
         std::to_string(LOWORD(info->dwFileVersionLS));
}

}  // namespace vmb::probe
