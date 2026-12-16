// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#pragma once

#include "agent/common.hpp"

namespace vmb::agent {

struct ScreenPng {
  int width = 0;
  int height = 0;
  int origin_x = 0;
  int origin_y = 0;
  std::string bytes;  // PNG file contents
};

// Opt into per-monitor DPI awareness so GetSystemMetrics and input coordinates
// share physical screen pixels.
void enable_dpi_awareness();

// Captures the whole virtual desktop with GDI BitBlt, encodes it as PNG via
// util/png (WIC), and returns the encoded bytes. Throws AgentError:
//   503 DESKTOP_UNAVAILABLE when the interactive desktop cannot be captured
//       (no screen DC, BitBlt failure, or an entirely black frame),
//   500 PNG_ENCODE_FAILED when WIC encoding fails.
ScreenPng capture_screen_png();

}  // namespace vmb::agent
