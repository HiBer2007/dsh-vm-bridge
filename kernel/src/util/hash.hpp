// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <filesystem>
#include <string>

namespace vmb::hash {

// SHA-256 over a memory buffer, lowercase hex.
std::string sha256_hex(const void* data, std::size_t size);
std::string sha256_hex(const std::string& bytes);

// SHA-256 over a file, lowercase hex. Returns an empty string when the file
// cannot be read.
std::string sha256_file(const std::filesystem::path& path);

}  // namespace vmb::hash
