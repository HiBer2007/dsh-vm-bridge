// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// The process entry point. Arguments are re-read from the wide command line:
// `char** argv` is produced by the ANSI code page, which mangles non-ASCII
// arguments (for example a Chinese --purpose) into bytes that are not valid
// UTF-8. Every string that leaves this kernel is UTF-8 JSON, so the conversion
// has to happen here, once.

#include <windows.h>
#include <shellapi.h>

#include <string>
#include <vector>

#include "cli/dispatch.hpp"
#include "util/text.hpp"

int main(int argc, char** argv) {
  // JSON payloads are UTF-8; make the console interpret them as such.
  ::SetConsoleOutputCP(CP_UTF8);
  ::SetConsoleCP(CP_UTF8);

  std::vector<std::string> tokens;
  int wide_argc = 0;
  LPWSTR* wide_argv = ::CommandLineToArgvW(::GetCommandLineW(), &wide_argc);
  if (wide_argv != nullptr && wide_argc > 1) {
    tokens.reserve(static_cast<std::size_t>(wide_argc - 1));
    for (int i = 1; i < wide_argc; ++i) {
      tokens.push_back(vmb::text::to_utf8(std::wstring(wide_argv[i])));
    }
    ::LocalFree(wide_argv);
    return vmb::run(tokens);
  }
  if (wide_argv != nullptr) ::LocalFree(wide_argv);

  // Fallback: no arguments at all (or the wide parse failed) — hand over argv.
  for (int i = 1; i < argc; ++i) tokens.emplace_back(argv[i]);
  return vmb::run(tokens);
}
