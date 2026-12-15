// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vmb {

struct ProcessResult {
  bool launched = false;
  bool timed_out = false;
  std::uint32_t exit_code = 0;
  std::uint32_t last_error = 0;
  std::string stdout_text;
  std::string stderr_text;
};

// Runs a command line through CreateProcessW with captured stdout/stderr.
// `command_line` must already contain the executable as its first token and is
// passed to the child verbatim (Windows hands the raw string to the process).
// `utf8_cwd` is optional; an empty value inherits the current directory.
ProcessResult run_process(const std::string& command_line,
                          const std::string& utf8_cwd = {},
                          const std::vector<std::string>& extra_env = {},
                          int timeout_ms = 60000);

// Launches a long-lived child without waiting for it. stdout/stderr are appended
// to the given log files when provided, so a launcher can report why a detached
// process (QEMU, Windows Sandbox) died shortly after start.
struct DetachedSpawn {
  bool launched = false;
  std::uint32_t pid = 0;
  std::uint32_t last_error = 0;
};

DetachedSpawn spawn_detached(const std::string& command_line,
                             const std::string& utf8_cwd = {},
                             const std::string& stdout_path = {},
                             const std::string& stderr_path = {});

bool process_alive(std::uint32_t pid);
bool terminate_process(std::uint32_t pid, int wait_ms = 5000);

// Direct children of a process, from a Toolhelp snapshot (empty when the
// process has exited or cannot be inspected).
std::vector<std::uint32_t> child_process_ids(std::uint32_t parent_pid);

// Quotes one argument for a Windows command line (the standard
// CommandLineToArgvW-compatible algorithm).
std::string quote_argument(const std::string& utf8_arg);

// Joins already-quoted or raw tokens with single spaces.
std::string join_arguments(const std::vector<std::string>& tokens);

// Current process image path in UTF-8.
std::string current_executable_path();

}  // namespace vmb
