// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#include "platform/platform.hpp"

#include <dlfcn.h>

namespace vmb::platform {

namespace {

class PosixSharedLibrary final : public SharedLibrary {
 public:
  explicit PosixSharedLibrary(void* handle) : handle_(handle) {}
  ~PosixSharedLibrary() override {
    if (handle_ != nullptr) ::dlclose(handle_);
  }

  void* symbol(const std::string& name, std::string* error) override {
    ::dlerror();
    void* address = ::dlsym(handle_, name.c_str());
    const char* message = ::dlerror();
    if (message != nullptr) {
      if (error != nullptr) *error = "dlsym(" + name + "): " + message;
      return nullptr;
    }
    return address;
  }

 private:
  void* handle_ = nullptr;
};

}  // namespace

std::unique_ptr<SharedLibrary> open_shared_library(const std::filesystem::path& path,
                                                   std::string* error) {
  ::dlerror();
  void* handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle == nullptr) {
    const char* message = ::dlerror();
    if (error != nullptr) *error = message != nullptr ? message : "dlopen failed";
    return nullptr;
  }
  return std::make_unique<PosixSharedLibrary>(handle);
}

std::string shared_library_suffix() { return ".so"; }

}  // namespace vmb::platform
