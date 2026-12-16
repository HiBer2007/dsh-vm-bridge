// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
#pragma once

#include <optional>
#include <string>

namespace vmb {

struct Paths;

// Per-user secret storage in <config_dir>/credentials.dat. Values are encrypted
// with DPAPI (the current Windows user's credentials) before reaching disk.
namespace credentials {

bool save(const Paths& paths, const std::string& key, const std::string& value,
          std::string* error = nullptr);
std::optional<std::string> load(const Paths& paths, const std::string& key);
bool erase(const Paths& paths, const std::string& key);

}  // namespace credentials

}  // namespace vmb
