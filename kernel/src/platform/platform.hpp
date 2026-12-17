// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
//
// The small platform-execution seam used by the portable core. OS-specific
// code lives under src/platform/win (and later src/platform/posix); the core
// never includes <windows.h> or calls dlopen/LoadLibrary directly.
#pragma once

#include <filesystem>
#include <memory>
#include <string>

namespace vmb::platform {

// A loaded native library. `open` returns null on failure and fills `error`
// with the OS diagnostic. The library stays loaded until the object is
// destroyed; symbols must not be used after that.
class SharedLibrary {
 public:
  virtual ~SharedLibrary() = default;
  virtual void* symbol(const std::string& name, std::string* error) = 0;
};

std::unique_ptr<SharedLibrary> open_shared_library(const std::filesystem::path& path,
                                                   std::string* error);

// Platform-native filename suffix for shared libraries (".dll" on Windows,
// ".so" on Linux; both may be returned for a loader that accepts either).
std::string shared_library_suffix();

}  // namespace vmb::platform
