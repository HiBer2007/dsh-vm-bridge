// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <windows.h>

#include <filesystem>
#include <string>

#include "core/paths.hpp"
#include "util/process.hpp"
#include "util/text.hpp"

using namespace vmb;

TEST_CASE("process: spawn_detached does not leak an inheritable pipe to the child") {
  SECURITY_ATTRIBUTES attributes{};
  attributes.nLength = sizeof(attributes);
  attributes.bInheritHandle = TRUE;
  HANDLE read_end = nullptr;
  HANDLE write_end = nullptr;
  REQUIRE(::CreatePipe(&read_end, &write_end, &attributes, 0) != 0);
  ::SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

  const std::string root = path_to_utf8(
      std::filesystem::temp_directory_path() / ("vmbridge-proc-" + text::new_id(8)));
  std::filesystem::create_directories(path_from_utf8(root));
  const std::string stdout_log = root + "\\out.log";
  const std::string stderr_log = root + "\\err.log";

  const std::string cmd = "\"C:\\Windows\\System32\\cmd.exe\" /c ping -n 6 127.0.0.1 >nul";
  const DetachedSpawn spawned = spawn_detached(cmd, root, stdout_log, stderr_log);
  REQUIRE(spawned.launched);
  ::CloseHandle(write_end);
  write_end = nullptr;

  // If the child inherited the write end, the pipe stays open (no EOF) until it
  // exits; with the handle list in place it is broken immediately.
  ::Sleep(150);
  char buffer[8] = {};
  DWORD available = 0;
  const BOOL peek = ::PeekNamedPipe(read_end, buffer, sizeof(buffer), nullptr, &available,
                                    nullptr);
  const DWORD error = ::GetLastError();
  CHECK(peek == FALSE);
  CHECK(error == ERROR_BROKEN_PIPE);

  CHECK(terminate_process(spawned.pid, 3000));
  ::CloseHandle(read_end);
  std::error_code ignored;
  std::filesystem::remove_all(path_from_utf8(root), ignored);
}

TEST_CASE("process: process_alive and terminate_process follow the real process") {
  const std::string root = path_to_utf8(
      std::filesystem::temp_directory_path() / ("vmbridge-proc-" + text::new_id(8)));
  std::filesystem::create_directories(path_from_utf8(root));
  const std::string cmd = "\"C:\\Windows\\System32\\cmd.exe\" /c ping -n 8 127.0.0.1 >nul";
  const DetachedSpawn spawned = spawn_detached(cmd, root, root + "\\out.log",
                                               root + "\\err.log");
  REQUIRE(spawned.launched);
  CHECK(process_alive(spawned.pid));
  CHECK(terminate_process(spawned.pid, 3000));
  ::Sleep(100);
  CHECK_FALSE(process_alive(spawned.pid));
  std::error_code ignored;
  std::filesystem::remove_all(path_from_utf8(root), ignored);
}
