// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <cstdint>
#include <string>

namespace vmb {

// Launches the kernel again through the UAC elevation prompt (`runas` verb) and
// waits for it. This is the `uac-self` elevation route: one operation, one
// prompt, no resident broker process.
struct ElevationRun {
  bool launched = false;
  bool cancelled = false;   // the user dismissed the UAC prompt
  bool timed_out = false;
  std::uint32_t exit_code = 0;
  std::uint32_t last_error = 0;
};

ElevationRun run_elevated(const std::string& executable_utf8,
                          const std::string& parameters_utf8,
                          const std::string& working_dir_utf8, int timeout_ms);

}  // namespace vmb
