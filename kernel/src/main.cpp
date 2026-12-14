// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <windows.h>

#include "cli/dispatch.hpp"

int main(int argc, char** argv) {
  // JSON payloads are UTF-8; make the console interpret them as such.
  ::SetConsoleOutputCP(CP_UTF8);
  ::SetConsoleCP(CP_UTF8);
  return vmb::run(argc, argv);
}
