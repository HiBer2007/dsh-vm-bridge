// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "core/paths.hpp"

#include <windows.h>

#include <system_error>

#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb {

namespace {
std::string env_utf8(const wchar_t* name) {
  DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
  if (needed == 0) return {};
  std::wstring buffer(needed, L'\0');
  const DWORD written = ::GetEnvironmentVariableW(name, buffer.data(), needed);
  if (written == 0) return {};
  buffer.resize(written);
  return text::to_utf8(buffer);
}
}  // namespace

std::string path_to_utf8(const std::filesystem::path& path) {
  return text::to_utf8(path.wstring());
}

std::filesystem::path path_from_utf8(const std::string& utf8) {
  return std::filesystem::path(text::to_wide(utf8));
}

std::filesystem::path Paths::executable_dir() {
  std::wstring buffer(MAX_PATH, L'\0');
  for (;;) {
    const DWORD written = ::GetModuleFileNameW(nullptr, buffer.data(),
                                               static_cast<DWORD>(buffer.size()));
    if (written == 0) return std::filesystem::current_path();
    if (written < buffer.size()) {
      buffer.resize(written);
      break;
    }
    buffer.resize(buffer.size() * 2);
  }
  const auto full = std::filesystem::path(buffer);
  return full.parent_path();
}

Paths Paths::resolve(const std::string& config_override) {
  Paths paths;
  if (!config_override.empty()) {
    paths.config_dir = path_from_utf8(config_override);
  } else {
    const std::string home = env_utf8(L"VMBRIDGE_HOME");
    if (!home.empty()) {
      paths.config_dir = path_from_utf8(home);
    } else {
      const std::string local = env_utf8(L"LOCALAPPDATA");
      const std::string base = local.empty() ? std::string(".") : local;
      paths.config_dir = path_from_utf8(base) / "vmbridge";
    }
  }
  paths.state_db = paths.config_dir / "state.db";
  paths.images_dir = paths.config_dir / "images";
  paths.mock_dir = paths.images_dir / "mock";
  paths.credentials = paths.config_dir / "credentials.dat";
  paths.exe_dir = executable_dir();
  paths.i18n_dir = paths.exe_dir / "res" / "i18n";
  return paths;
}

void Paths::ensure_directories() const {
  std::error_code ec;
  std::filesystem::create_directories(config_dir, ec);
  if (ec) {
    fail(ErrorCode::Internal, "Cannot create config directory",
         {{"path", path_to_utf8(config_dir)}, {"reason", ec.message()}});
  }
  std::filesystem::create_directories(images_dir, ec);
  std::filesystem::create_directories(mock_dir, ec);
  if (ec) {
    fail(ErrorCode::Internal, "Cannot create images directory",
         {{"path", path_to_utf8(images_dir)}, {"reason", ec.message()}});
  }
}

}  // namespace vmb
