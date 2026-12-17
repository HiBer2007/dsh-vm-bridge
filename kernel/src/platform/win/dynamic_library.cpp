// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#include "platform/platform.hpp"

#include <windows.h>

#include <system_error>

namespace vmb::platform {

namespace {

class WindowsSharedLibrary final : public SharedLibrary {
 public:
  explicit WindowsSharedLibrary(HMODULE module) : module_(module) {}
  ~WindowsSharedLibrary() override {
    if (module_ != nullptr) ::FreeLibrary(module_);
  }

  void* symbol(const std::string& name, std::string* error) override {
    FARPROC address = ::GetProcAddress(module_, name.c_str());
    if (address == nullptr) {
      if (error != nullptr) {
        *error = "symbol '" + name + "' was not found (Win32 error " +
                 std::to_string(::GetLastError()) + ")";
      }
      return nullptr;
    }
    return reinterpret_cast<void*>(address);
  }

 private:
  HMODULE module_ = nullptr;
};

}  // namespace

std::unique_ptr<SharedLibrary> open_shared_library(const std::filesystem::path& path,
                                                   std::string* error) {
  // LOAD_WITH_ALTERED_SEARCH_PATH lets a backend put private helper DLLs next to
  // itself without changing the process-wide DLL search path.
  HMODULE module = ::LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (module == nullptr) {
    if (error != nullptr) {
      *error = "LoadLibraryExW failed for '" + path.string() + "' (Win32 error " +
               std::to_string(::GetLastError()) + ")";
    }
    return nullptr;
  }
  return std::make_unique<WindowsSharedLibrary>(module);
}

std::string shared_library_suffix() { return ".dll"; }

}  // namespace vmb::platform
