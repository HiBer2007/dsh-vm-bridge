// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <filesystem>
#include <string>

#include "rfb/frame.hpp"

namespace vmb::png {

// Writes a BGRA frame as a PNG file through the Windows Imaging Component.
// Returns the number of bytes written.
std::size_t write_png(const std::filesystem::path& path, const rfb::ScreenFrame& frame);

}  // namespace vmb::png
