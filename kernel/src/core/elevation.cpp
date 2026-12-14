// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "core/elevation.hpp"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <memory>

#include "util/text.hpp"

namespace vmb {

namespace {
struct HandleCloser {
  void operator()(HANDLE handle) const {
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE) ::CloseHandle(handle);
  }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;
}  // namespace

ElevationRun run_elevated(const std::string& executable_utf8,
                          const std::string& parameters_utf8,
                          const std::string& working_dir_utf8, int timeout_ms) {
  ElevationRun result;

  const HRESULT com = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  SHELLEXECUTEINFOW info{};
  info.cbSize = sizeof(info);
  info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
  info.lpVerb = L"runas";
  info.nShow = SW_HIDE;

  const std::wstring executable = text::to_wide(executable_utf8);
  const std::wstring parameters = text::to_wide(parameters_utf8);
  const std::wstring working_dir = text::to_wide(working_dir_utf8);
  info.lpFile = executable.c_str();
  info.lpParameters = parameters.empty() ? nullptr : parameters.c_str();
  info.lpDirectory = working_dir.empty() ? nullptr : working_dir.c_str();

  if (::ShellExecuteExW(&info) == 0) {
    result.last_error = ::GetLastError();
    // ERROR_CANCELLED (1223) means the user declined the elevation prompt.
    result.cancelled = result.last_error == ERROR_CANCELLED;
    if (SUCCEEDED(com)) ::CoUninitialize();
    return result;
  }

  if (info.hProcess == nullptr) {
    result.last_error = ERROR_INVALID_HANDLE;
    if (SUCCEEDED(com)) ::CoUninitialize();
    return result;
  }

  result.launched = true;
  const UniqueHandle process(info.hProcess);

  const DWORD waited = ::WaitForSingleObject(info.hProcess, static_cast<DWORD>(timeout_ms));
  if (waited == WAIT_TIMEOUT) {
    result.timed_out = true;
    ::TerminateProcess(info.hProcess, 1);
    ::WaitForSingleObject(info.hProcess, 5000);
  }

  DWORD exit_code = 0;
  if (::GetExitCodeProcess(info.hProcess, &exit_code) != 0) {
    result.exit_code = static_cast<std::uint32_t>(exit_code);
  }

  if (SUCCEEDED(com)) ::CoUninitialize();
  return result;
}

}  // namespace vmb
