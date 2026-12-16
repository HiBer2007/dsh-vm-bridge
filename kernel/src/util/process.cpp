// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "util/process.hpp"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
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

  // Drain both pipes while the child runs. Reading only after exit deadlocks
  // tools that print more than a pipe buffer (for example VBoxManage
  // showvminfo --machinereadable).
  std::string stdout_text;
  std::string stderr_text;
  std::thread stdout_reader([&] { stdout_text = read_pipe(stdout_read); });
  std::thread stderr_reader([&] { stderr_text = read_pipe(stderr_read); });

  const DWORD waited = ::WaitForSingleObject(process.hProcess, static_cast<DWORD>(timeout_ms));
  if (waited == WAIT_TIMEOUT) {
    result.timed_out = true;
    ::TerminateProcess(process.hProcess, 1);
    ::WaitForSingleObject(process.hProcess, 5000);
  }

  stdout_reader.join();
  stderr_reader.join();
  result.stdout_text = std::move(stdout_text);
  result.stderr_text = std::move(stderr_text);
  ::CloseHandle(stdout_read);
  ::CloseHandle(stderr_read);

  DWORD exit_code = 0;
  if (::GetExitCodeProcess(process.hProcess, &exit_code) != 0) {
    result.exit_code = static_cast<std::uint32_t>(exit_code);
  }
  return result;
}

namespace {

struct InheritableFile {
  HANDLE handle = INVALID_HANDLE_VALUE;
  InheritableFile() = default;
  InheritableFile(const std::wstring& wide_path, DWORD access, DWORD disposition) {
    open(wide_path, access, disposition);
  }
  void open(const std::wstring& wide_path, DWORD access, DWORD disposition) {
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    handle = ::CreateFileW(wide_path.c_str(), access,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           &attributes, disposition,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
  }
  ~InheritableFile() {
    if (handle != INVALID_HANDLE_VALUE) ::CloseHandle(handle);
  }
  bool valid() const { return handle != INVALID_HANDLE_VALUE; }
};

}  // namespace

DetachedSpawn spawn_detached(const std::string& command_line,
                             const std::string& utf8_cwd,
                             const std::string& stdout_path,
                             const std::string& stderr_path) {
  DetachedSpawn result;

  // A detached child must not inherit the caller's stdout/stderr pipes: tools
  // such as PowerShell otherwise wait for EOF until the long-lived child exits.
  // Restrict inheritance to exactly the handles listed below.
  InheritableFile null_input(L"NUL", GENERIC_READ, OPEN_EXISTING);
  if (!null_input.valid()) {
    result.last_error = ::GetLastError();
    return result;
  }

  InheritableFile stdout_file;
  InheritableFile stderr_file;
  InheritableFile null_output;
  HANDLE stdout_handle = INVALID_HANDLE_VALUE;
  HANDLE stderr_handle = INVALID_HANDLE_VALUE;
  if (!stdout_path.empty()) {
    stdout_file.open(text::to_wide(stdout_path), GENERIC_WRITE, CREATE_ALWAYS);
    if (!stdout_file.valid()) {
      result.last_error = ::GetLastError();
      return result;
    }
    stdout_handle = stdout_file.handle;
    if (!stderr_path.empty()) {
      stderr_file.open(text::to_wide(stderr_path), GENERIC_WRITE, CREATE_ALWAYS);
      if (!stderr_file.valid()) {
        result.last_error = ::GetLastError();
        return result;
      }
      stderr_handle = stderr_file.handle;
    } else {
      stderr_handle = stdout_handle;
    }
  } else if (!stderr_path.empty()) {
    stderr_file.open(text::to_wide(stderr_path), GENERIC_WRITE, CREATE_ALWAYS);
    if (!stderr_file.valid()) {
      result.last_error = ::GetLastError();
      return result;
    }
    stderr_handle = stderr_file.handle;
    stdout_handle = stderr_handle;
  } else {
    null_output.open(L"NUL", GENERIC_WRITE, OPEN_EXISTING);
    if (!null_output.valid()) {
      result.last_error = ::GetLastError();
      return result;
    }
    stdout_handle = null_output.handle;
    stderr_handle = null_output.handle;
  }

  std::vector<HANDLE> inherited{null_input.handle};
  if (std::find(inherited.begin(), inherited.end(), stdout_handle) == inherited.end()) {
    inherited.push_back(stdout_handle);
  }
  if (std::find(inherited.begin(), inherited.end(), stderr_handle) == inherited.end()) {
    inherited.push_back(stderr_handle);
  }

  SIZE_T attribute_size = 0;
  (void)::InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_size);
  std::vector<unsigned char> attribute_storage(attribute_size);
  auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
      attribute_storage.data());
  if (attribute_size == 0 ||
      ::InitializeProcThreadAttributeList(attributes, 1, 0, &attribute_size) == 0) {
    result.last_error = ::GetLastError();
    return result;
  }
  if (::UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  inherited.data(),
                                  inherited.size() * sizeof(HANDLE), nullptr,
                                  nullptr) == 0) {
    result.last_error = ::GetLastError();
    ::DeleteProcThreadAttributeList(attributes);
    return result;
  }

  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = null_input.handle;
  startup.StartupInfo.hStdOutput = stdout_handle;
  startup.StartupInfo.hStdError = stderr_handle;
  startup.lpAttributeList = attributes;

  PROCESS_INFORMATION process{};
  std::wstring mutable_command_line = text::to_wide(command_line);
  const std::wstring working_directory = text::to_wide(utf8_cwd);

  const BOOL created = ::CreateProcessW(
      nullptr, mutable_command_line.data(), nullptr, nullptr, TRUE,
      EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP |
          CREATE_UNICODE_ENVIRONMENT,
      nullptr, working_directory.empty() ? nullptr : working_directory.c_str(),
      &startup.StartupInfo, &process);
  const DWORD create_error = created == 0 ? ::GetLastError() : 0;
  ::DeleteProcThreadAttributeList(attributes);
  if (created == 0) {
    result.last_error = create_error;
    return result;
  }
  result.launched = true;
  result.pid = process.dwProcessId;
  ::CloseHandle(process.hThread);
  ::CloseHandle(process.hProcess);
  return result;
}

bool process_alive(std::uint32_t pid) {
  if (pid == 0) return false;
  HANDLE handle = ::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (handle == nullptr) return false;
  const DWORD waited = ::WaitForSingleObject(handle, 0);
  ::CloseHandle(handle);
  return waited == WAIT_TIMEOUT;
}

bool terminate_process(std::uint32_t pid, int wait_ms) {
  if (pid == 0) return true;
  HANDLE handle = ::OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                                FALSE, pid);
  if (handle == nullptr) {
    return !process_alive(pid);
  }
  bool ok = true;
  if (::WaitForSingleObject(handle, 0) == WAIT_TIMEOUT) {
    ok = ::TerminateProcess(handle, 1) != 0;
    if (ok && wait_ms > 0) {
      ::WaitForSingleObject(handle, static_cast<DWORD>(wait_ms));
    }
  }
  ::CloseHandle(handle);
  return ok || !process_alive(pid);
}

std::vector<std::uint32_t> child_process_ids(std::uint32_t parent_pid) {
  std::vector<std::uint32_t> children;
  if (parent_pid == 0) return children;
  HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return children;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (::Process32FirstW(snapshot, &entry) != 0) {
    do {
      if (entry.th32ParentProcessID == parent_pid && entry.th32ProcessID != parent_pid) {
        children.push_back(entry.th32ProcessID);
      }
    } while (::Process32NextW(snapshot, &entry) != 0);
  }
  ::CloseHandle(snapshot);
  return children;
}

}  // namespace vmb
