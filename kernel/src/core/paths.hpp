// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <filesystem>
#include <string>

namespace vmb {

// Resolves every directory the kernel touches.
//
// Precedence for the config root:
//   1. --config-dir <path>
//   2. VMBRIDGE_HOME
//   3. %LOCALAPPDATA%\vmbridge
struct Paths {
  std::filesystem::path config_dir;
  std::filesystem::path state_db;      // <config_dir>\state.db
  std::filesystem::path images_dir;    // <config_dir>\images
  std::filesystem::path mock_dir;      // <config_dir>\images\mock
  std::filesystem::path exe_dir;       // directory of vmbridge.exe
  std::filesystem::path i18n_dir;      // <exe_dir>\res\i18n
  std::filesystem::path credentials;   // <config_dir>\credentials.dat

  static Paths resolve(const std::string& config_override);

  // Creates config_dir, images_dir and mock_dir when missing.
  void ensure_directories() const;

  static std::filesystem::path executable_dir();
};

// UTF-8 string form of a path (Windows uses UTF-16 paths internally).
std::string path_to_utf8(const std::filesystem::path& path);
std::filesystem::path path_from_utf8(const std::string& utf8);

}  // namespace vmb
