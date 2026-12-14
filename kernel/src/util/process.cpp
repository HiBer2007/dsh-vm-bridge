// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "util/process.hpp"

#include <windows.h>

#include <array>
#include <cstring>
#include <memory>
#include <thread>

#include "util/text.hpp"

namespace vmb {

namespace {
struct HandleCloser {
  void operator()(HANDLE handle) const {
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE) ::CloseHandle(handle);
  }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;

std::string read_pipe(HANDLE pipe) {
  std::string out;
  std::array<char, 4096> buffer{};
  DWORD read = 0;
  for (;;) {
    const BOOL ok = ::ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &read,
                               nullptr);
    if (ok == 0 || read == 0) break;
    out.append(buffer.data(), read);
  }
  return out;
}
}  // namespace

std::string quote_argument(const std::string& utf8_arg) {
  if (!utf8_arg.empty() &&
      utf8_arg.find_first_of(" \t\n\v\"") == std::string::npos) {
    return utf8_arg;
  }

  // CommandLineToArgvW-compatible quoting: backslashes are literal unless they
  // precede a quote, where they must be doubled (plus one to escape the quote).
  std::string quoted = "\"";
  std::size_t backslashes = 0;
  for (const char c : utf8_arg) {
    if (c == '\\') {
      ++backslashes;
      continue;
    }
    if (c == '"') {
      quoted.append(backslashes * 2 + 1, '\\');
      quoted.push_back('"');
      backslashes = 0;
      continue;
    }
    quoted.append(backslashes, '\\');
    backslashes = 0;
    quoted.push_back(c);
  }
  quoted.append(backslashes * 2, '\\');
  quoted.push_back('"');
  return quoted;
}

std::string join_arguments(const std::vector<std::string>& tokens) {
  std::string out;
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    if (i > 0) out.push_back(' ');
    out.append(quote_argument(tokens[i]));
  }
  return out;
}

std::string current_executable_path() {
  std::wstring buffer(MAX_PATH, L'\0');
  for (;;) {
    const DWORD written =
        ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (written == 0) return {};
    if (written < buffer.size()) {
      buffer.resize(written);
      break;
    }
    buffer.resize(buffer.size() * 2);
  }
  return text::to_utf8(buffer);
}

ProcessResult run_process(const std::string& command_line, const std::string& utf8_cwd,
                          const std::vector<std::string>& extra_env, int timeout_ms) {
  ProcessResult result;

  SECURITY_ATTRIBUTES attributes{};
  attributes.nLength = sizeof(attributes);
  attributes.bInheritHandle = TRUE;

  HANDLE stdout_read = nullptr;
  HANDLE stdout_write = nullptr;
  HANDLE stderr_read = nullptr;
  HANDLE stderr_write = nullptr;
  if (::CreatePipe(&stdout_read, &stdout_write, &attributes, 0) == 0) {
    result.last_error = ::GetLastError();
    return result;
  }
  if (::CreatePipe(&stderr_read, &stderr_write, &attributes, 0) == 0) {
    result.last_error = ::GetLastError();
    ::CloseHandle(stdout_read);
    ::CloseHandle(stdout_write);
    return result;
  }
  ::SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);
  ::SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = stdout_write;
  startup.hStdError = stderr_write;
  startup.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);

  PROCESS_INFORMATION process{};

  // CreateProcessW may modify the command line buffer.
  std::wstring mutable_command_line = text::to_wide(command_line);
  const std::wstring working_directory = text::to_wide(utf8_cwd);

  // Build a temporary environment block with the extra variables appended.
  std::wstring environment;
  if (!extra_env.empty()) {
    LPWCH current = ::GetEnvironmentStringsW();
    if (current != nullptr) {
      for (const wchar_t* entry = current; *entry != L'\0';
           entry += std::wcslen(entry) + 1) {
        environment.append(entry);
        environment.push_back(L'\0');
      }
      ::FreeEnvironmentStringsW(current);
    }
    for (const auto& pair : extra_env) {
      environment.append(text::to_wide(pair));
      environment.push_back(L'\0');
    }
    environment.push_back(L'\0');
  }

  const BOOL created =
      ::CreateProcessW(nullptr, mutable_command_line.data(), nullptr, nullptr, TRUE,
                       CREATE_UNICODE_ENVIRONMENT,
                       environment.empty() ? nullptr : environment.data(),
                       working_directory.empty() ? nullptr : working_directory.c_str(),
                       &startup, &process);
  ::CloseHandle(stdout_write);
  ::CloseHandle(stderr_write);

  if (created == 0) {
    result.last_error = ::GetLastError();
    ::CloseHandle(stdout_read);
    ::CloseHandle(stderr_read);
    return result;
  }

  result.launched = true;
  const UniqueHandle process_handle(process.hProcess);
  const UniqueHandle thread_handle(process.hThread);

  // Drain the pipes on the calling thread after the child exits to avoid a
  // deadlock on filled pipe buffers: wait first with a bounded timeout.
  const DWORD waited = ::WaitForSingleObject(process.hProcess, static_cast<DWORD>(timeout_ms));
  if (waited == WAIT_TIMEOUT) {
    result.timed_out = true;
    ::TerminateProcess(process.hProcess, 1);
    ::WaitForSingleObject(process.hProcess, 5000);
  }

  result.stdout_text = read_pipe(stdout_read);
  result.stderr_text = read_pipe(stderr_read);
  ::CloseHandle(stdout_read);
  ::CloseHandle(stderr_read);

  DWORD exit_code = 0;
  if (::GetExitCodeProcess(process.hProcess, &exit_code) != 0) {
    result.exit_code = static_cast<std::uint32_t>(exit_code);
  }
  return result;
}

}  // namespace vmb
