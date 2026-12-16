// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#include "agent/exec.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cwchar>
#include <cstring>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>

namespace vmb::agent {

namespace {

constexpr int kDrainGraceMs = 1500;
constexpr int kCancelWaitMs = 2500;

std::string quote_argument(const std::string& argument) {
  if (!argument.empty() &&
      argument.find_first_of(" \t\n\v\"") == std::string::npos) {
    return argument;
  }
  // CommandLineToArgvW-compatible quoting: backslashes are literal unless they
  // precede a quote, where they must be doubled (plus one to escape the quote).
  std::string quoted = "\"";
  std::size_t backslashes = 0;
  for (const char c : argument) {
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

bool contains_nul(const std::string& text) {
  return text.find('\0') != std::string::npos;
}

bool is_valid_utf8(const std::string& text) {
  if (text.empty()) return true;
  return ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                               static_cast<int>(text.size()), nullptr, 0) > 0;
}

// Inherit the agent's environment except for the agent token. The launcher
// passes VMBRIDGE_AGENT_TOKEN to the agent; child commands have no need for it
// and might otherwise leak it through diagnostics or logs.
std::wstring build_child_environment() {
  LPWCH block = ::GetEnvironmentStringsW();
  if (block == nullptr) return {};
  std::vector<std::wstring> entries;
  for (const wchar_t* cursor = block; *cursor != L'\0';
       cursor += std::wcslen(cursor) + 1) {
    std::wstring entry(cursor);
    const std::size_t equals = entry.find(L'=');
    const std::wstring name = equals == std::wstring::npos ? entry : entry.substr(0, equals);
    if (_wcsicmp(name.c_str(), L"VMBRIDGE_AGENT_TOKEN") == 0) continue;
    entries.push_back(std::move(entry));
  }
  ::FreeEnvironmentStringsW(block);
  std::sort(entries.begin(), entries.end(), [](const std::wstring& left,
                                               const std::wstring& right) {
    return _wcsicmp(left.c_str(), right.c_str()) < 0;
  });
  std::wstring environment;
  for (const auto& entry : entries) {
    environment.append(entry);
    environment.push_back(L'\0');
  }
  environment.push_back(L'\0');
  return environment;
}

std::string decode_utf16(const char* data, std::size_t bytes, bool big_endian) {
  const std::size_t units = bytes / 2;
  if (units == 0) return {};
  std::wstring wide(units, L'\0');
  const auto* raw = reinterpret_cast<const unsigned char*>(data);
  for (std::size_t i = 0; i < units; ++i) {
    const unsigned int first = raw[i * 2];
    const unsigned int second = raw[i * 2 + 1];
    wide[i] = static_cast<wchar_t>(big_endian ? (first << 8) | second : first | (second << 8));
  }
  return wide_to_utf8(wide);
}

// Child processes print in UTF-8, the active code page or the OEM code page
// depending on the program. Keep valid UTF-8 untouched, decode UTF-16 BOM
// output, then try OEM and ANSI code pages, and only then fall back to a lossy
// UTF-8 pass so the JSON response is always valid UTF-8.
std::string decode_process_output(const std::string& raw) {
  if (raw.empty()) return {};
  const auto byte = [&](std::size_t index) {
    return static_cast<unsigned char>(raw[index]);
  };
  if (raw.size() >= 3 && byte(0) == 0xEF && byte(1) == 0xBB && byte(2) == 0xBF) {
    const std::string rest = raw.substr(3);
    if (is_valid_utf8(rest)) return rest;
  }
  if (raw.size() >= 2 && byte(0) == 0xFF && byte(1) == 0xFE) {
    return decode_utf16(raw.data() + 2, raw.size() - 2, false);
  }
  if (raw.size() >= 2 && byte(0) == 0xFE && byte(1) == 0xFF) {
    return decode_utf16(raw.data() + 2, raw.size() - 2, true);
  }
  if (is_valid_utf8(raw)) return raw;

  const UINT candidates[] = {::GetOEMCP(), ::GetACP()};
  for (const UINT codepage : candidates) {
    if (codepage == CP_UTF8 || codepage == 0) continue;
    const int needed = ::MultiByteToWideChar(codepage, MB_ERR_INVALID_CHARS, raw.data(),
                                             static_cast<int>(raw.size()), nullptr, 0);
    if (needed <= 0) continue;
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    if (::MultiByteToWideChar(codepage, MB_ERR_INVALID_CHARS, raw.data(),
                              static_cast<int>(raw.size()), wide.data(), needed) > 0) {
      return wide_to_utf8(wide);
    }
  }

  std::string out;
  out.reserve(raw.size() + 16);
  std::size_t i = 0;
  while (i < raw.size()) {
    const unsigned char c = byte(i);
    std::size_t length = 0;
    if (c < 0x80) {
      length = 1;
    } else if ((c & 0xE0) == 0xC0) {
      length = 2;
    } else if ((c & 0xF0) == 0xE0) {
      length = 3;
    } else if ((c & 0xF8) == 0xF0) {
      length = 4;
    }
    bool valid = length > 0 && i + length <= raw.size();
    if (valid) {
      for (std::size_t j = 1; j < length; ++j) {
        if ((byte(i + j) & 0xC0) != 0x80) {
          valid = false;
          break;
        }
      }
    }
    if (valid) {
      // MultiByteToWideChar with MB_ERR_INVALID_CHARS rejects overlong forms
      // and UTF-16 surrogates encoded directly as UTF-8.
      valid = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data() + i,
                                    static_cast<int>(length), nullptr, 0) > 0;
    }
    if (valid) {
      out.append(raw, i, length);
      i += length;
    } else {
      out.append("\xEF\xBF\xBD");
      ++i;
    }
  }
  return out;
}

struct StreamCapture {
  HANDLE pipe = nullptr;
  HANDLE thread_handle = nullptr;
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  std::string data;
  bool truncated = false;
};

void reader_main(std::shared_ptr<StreamCapture> capture) {
  HANDLE duplicate = nullptr;
  if (::DuplicateHandle(::GetCurrentProcess(), ::GetCurrentThread(), ::GetCurrentProcess(),
                        &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS) != 0) {
    std::lock_guard<std::mutex> lock(capture->mutex);
    capture->thread_handle = duplicate;
  }

  std::array<char, 16384> buffer{};
  for (;;) {
    DWORD read = 0;
    const BOOL ok = ::ReadFile(capture->pipe, buffer.data(),
                               static_cast<DWORD>(buffer.size()), &read, nullptr);
    if (ok == 0 || read == 0) break;
    std::lock_guard<std::mutex> lock(capture->mutex);
    const std::size_t room = capture->data.size() < kMaxOutputBytes
                                 ? kMaxOutputBytes - capture->data.size()
                                 : 0;
    if (read <= room) {
      capture->data.append(buffer.data(), read);
    } else {
      if (room > 0) capture->data.append(buffer.data(), room);
      capture->truncated = true;
    }
  }
  ::CloseHandle(capture->pipe);
  capture->pipe = nullptr;
  {
    std::lock_guard<std::mutex> lock(capture->mutex);
    if (capture->thread_handle != nullptr) {
      ::CloseHandle(capture->thread_handle);
      capture->thread_handle = nullptr;
    }
    capture->done = true;
  }
  capture->cv.notify_all();
}

bool wait_stream(const std::shared_ptr<StreamCapture>& capture, int timeout_ms) {
  std::unique_lock<std::mutex> lock(capture->mutex);
  return capture->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                              [&] { return capture->done; });
}

// Waits for a pipe reader to hit EOF. A grandchild can keep the inherited write
// end open after the direct child exits or is terminated; cancel the blocking
// read instead of wedging the HTTP response forever.
void drain_stream(const std::shared_ptr<StreamCapture>& capture, std::thread& thread) {
  if (!thread.joinable()) return;
  if (wait_stream(capture, kDrainGraceMs)) {
    thread.join();
    return;
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(kCancelWaitMs);
  while (std::chrono::steady_clock::now() < deadline) {
    {
      std::lock_guard<std::mutex> lock(capture->mutex);
      // Hold the mutex while cancelling: the reader closes this handle under
      // the same mutex before it reports completion.
      if (capture->thread_handle != nullptr) {
        (void)::CancelSynchronousIo(capture->thread_handle);
      }
    }
    if (wait_stream(capture, 100)) {
      thread.join();
      return;
    }
  }
  if (wait_stream(capture, 200)) {
    thread.join();
    return;
  }
  // Extremely unlikely: the kernel read is stuck despite cancellation. Let the
  // detached reader finish on its own; its shared state stays alive.
  thread.detach();
}

struct HandleGuard {
  HANDLE value = nullptr;
  HandleGuard() = default;
  explicit HandleGuard(HANDLE handle) : value(handle) {}
  HandleGuard(const HandleGuard&) = delete;
  HandleGuard& operator=(const HandleGuard&) = delete;
  ~HandleGuard() { reset(); }
  void reset(HANDLE handle = nullptr) {
    if (value != nullptr && value != INVALID_HANDLE_VALUE) ::CloseHandle(value);
    value = handle;
  }
  // Give up ownership without closing the handle.
  HANDLE release() {
    const HANDLE handle = value;
    value = nullptr;
    return handle;
  }
  void close() { reset(nullptr); }
  explicit operator bool() const {
    return value != nullptr && value != INVALID_HANDLE_VALUE;
  }
};

}  // namespace

Json execute_command(const Json& request, const AgentConfig&) {
  if (!request.is_object()) {
    fail_agent(400, "INVALID_ARGUMENT", "Request body must be a JSON object");
  }

  const auto command_iterator = request.find("command");
  if (command_iterator == request.end() || !command_iterator->is_string() ||
      command_iterator->get_ref<const std::string&>().empty()) {
    fail_agent(400, "INVALID_ARGUMENT", "Field 'command' must be a non-empty string",
               {{"field", "command"}});
  }
  const std::string command = command_iterator->get<std::string>();
  if (contains_nul(command)) {
    fail_agent(400, "INVALID_ARGUMENT", "Field 'command' contains a NUL character",
               {{"field", "command"}});
  }

  std::vector<std::string> arguments;
  if (const auto it = request.find("args"); it != request.end() && !it->is_null()) {
    if (!it->is_array()) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'args' must be an array of strings",
                 {{"field", "args"}});
    }
    if (it->size() > 4096) {
      fail_agent(400, "INVALID_ARGUMENT", "Too many arguments",
                 {{"field", "args"}, {"limit", 4096}});
    }
    arguments.reserve(it->size());
    for (const auto& item : *it) {
      if (!item.is_string()) {
        fail_agent(400, "INVALID_ARGUMENT", "Every entry in 'args' must be a string",
                   {{"field", "args"}});
      }
      const std::string value = item.get<std::string>();
      if (contains_nul(value)) {
        fail_agent(400, "INVALID_ARGUMENT", "An argument contains a NUL character",
                   {{"field", "args"}});
      }
      arguments.push_back(value);
    }
  }

  std::string cwd_utf8;
  if (const auto it = request.find("cwd"); it != request.end() && !it->is_null()) {
    if (!it->is_string()) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'cwd' must be a string",
                 {{"field", "cwd"}});
    }
    cwd_utf8 = it->get<std::string>();
    if (contains_nul(cwd_utf8)) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'cwd' contains a NUL character",
                 {{"field", "cwd"}});
    }
  }

  int timeout_ms = kDefaultExecTimeoutMs;
  if (const auto it = request.find("timeout_ms"); it != request.end() && !it->is_null()) {
    if (!it->is_number_integer()) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'timeout_ms' must be an integer",
                 {{"field", "timeout_ms"}});
    }
    const std::int64_t requested = it->get<std::int64_t>();
    if (requested < 1 || requested > kMaxExecTimeoutMs) {
      fail_agent(400, "INVALID_ARGUMENT",
                 "Field 'timeout_ms' must be between 1 and " +
                     std::to_string(kMaxExecTimeoutMs),
                 {{"field", "timeout_ms"}, {"value", requested}});
    }
    timeout_ms = static_cast<int>(requested);
  }

  std::wstring command_line;
  const auto append_argument = [&](const std::string& argument) {
    const std::optional<std::wstring> wide = utf8_to_wide(quote_argument(argument));
    if (!wide.has_value()) {
      fail_agent(400, "INVALID_ARGUMENT", "The command line is not valid UTF-8");
    }
    if (!command_line.empty()) command_line.push_back(L' ');
    command_line.append(*wide);
    if (command_line.size() >= 32767) {
      fail_agent(400, "INVALID_ARGUMENT", "The command line exceeds the Windows limit",
                 {{"limit_chars", 32766}});
    }
  };
  append_argument(command);
  for (const auto& argument : arguments) append_argument(argument);

  std::wstring cwd_wide;
  if (!cwd_utf8.empty()) {
    const std::optional<std::wstring> wide = utf8_to_wide(cwd_utf8);
    if (!wide.has_value()) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'cwd' is not valid UTF-8",
                 {{"field", "cwd"}});
    }
    const DWORD needed = ::GetFullPathNameW(wide->c_str(), 0, nullptr, nullptr);
    if (needed == 0) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'cwd' is not a valid path",
                 {{"field", "cwd"}, {"cwd", cwd_utf8}});
    }
    std::wstring full(static_cast<std::size_t>(needed), L'\0');
    const DWORD written = ::GetFullPathNameW(wide->c_str(), needed, full.data(), nullptr);
    if (written == 0 || written >= needed) {
      fail_agent(400, "INVALID_ARGUMENT", "Field 'cwd' is not a valid path",
                 {{"field", "cwd"}, {"cwd", cwd_utf8}});
    }
    full.resize(written);
    const DWORD attributes = ::GetFileAttributesW(full.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
      fail_agent(400, "INVALID_ARGUMENT",
                 "Field 'cwd' must name an existing directory",
                 {{"field", "cwd"},
                  {"cwd", cwd_utf8},
                  {"win32_error", static_cast<int>(::GetLastError())}});
    }
    cwd_wide = std::move(full);
  }

  SECURITY_ATTRIBUTES inheritable{};
  inheritable.nLength = sizeof(inheritable);
  inheritable.bInheritHandle = TRUE;

  HandleGuard null_input;
  {
    HANDLE handle = ::CreateFileW(L"NUL", GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      fail_agent(500, "EXEC_FAILED", "Cannot open NUL for the child process stdin",
                 {{"stage", "stdin"}, {"win32_error", static_cast<int>(::GetLastError())}});
    }
    null_input.reset(handle);
  }

  HandleGuard out_read, out_write, err_read, err_write;
  {
    HANDLE read_end = nullptr;
    HANDLE write_end = nullptr;
    if (::CreatePipe(&read_end, &write_end, &inheritable, 64 * 1024) == 0) {
      fail_agent(500, "EXEC_FAILED", "Cannot create the stdout pipe",
                 {{"stage", "stdout_pipe"},
                  {"win32_error", static_cast<int>(::GetLastError())}});
    }
    out_read.reset(read_end);
    out_write.reset(write_end);
    ::SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

    read_end = nullptr;
    write_end = nullptr;
    if (::CreatePipe(&read_end, &write_end, &inheritable, 64 * 1024) == 0) {
      fail_agent(500, "EXEC_FAILED", "Cannot create the stderr pipe",
                 {{"stage", "stderr_pipe"},
                  {"win32_error", static_cast<int>(::GetLastError())}});
    }
    err_read.reset(read_end);
    err_write.reset(write_end);
    ::SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
  }

  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  startup.wShowWindow = SW_HIDE;
  startup.hStdInput = null_input.value;
  startup.hStdOutput = out_write.value;
  startup.hStdError = err_write.value;

  PROCESS_INFORMATION process{};
  std::wstring mutable_command_line = command_line;
  std::wstring child_environment = build_child_environment();
  const auto started_at = std::chrono::steady_clock::now();
  // No shell: the executable is resolved by CreateProcess search rules and the
  // child parses the quoted argv itself. CREATE_NO_WINDOW keeps console programs
  // from opening a visible window in the guest session.
  const BOOL created = ::CreateProcessW(
      nullptr, mutable_command_line.data(), nullptr, nullptr, TRUE,
      CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
      child_environment.empty() ? nullptr : child_environment.data(),
      cwd_wide.empty() ? nullptr : cwd_wide.c_str(), &startup, &process);
  const DWORD create_error = created ? 0 : ::GetLastError();
  out_write.close();
  err_write.close();
  null_input.close();
  if (created == 0) {
    fail_agent(500, "EXEC_FAILED",
               "CreateProcess failed for '" + command + "': " +
                   win32_error_message(create_error),
               {{"stage", "CreateProcess"}, {"win32_error", static_cast<int>(create_error)}});
  }
  HandleGuard process_handle(process.hProcess);
  ::CloseHandle(process.hThread);

  auto stdout_capture = std::make_shared<StreamCapture>();
  auto stderr_capture = std::make_shared<StreamCapture>();
  stdout_capture->pipe = out_read.release();
  stderr_capture->pipe = err_read.release();

  std::thread stdout_thread;
  std::thread stderr_thread;
  try {
    stdout_thread = std::thread(reader_main, stdout_capture);
    stderr_thread = std::thread(reader_main, stderr_capture);
  } catch (const std::system_error& error) {
    ::TerminateProcess(process_handle.value, 1);
    ::WaitForSingleObject(process_handle.value, 1000);
    if (stdout_thread.joinable()) {
      drain_stream(stdout_capture, stdout_thread);
    } else {
      ::CloseHandle(stdout_capture->pipe);
    }
    if (stderr_thread.joinable()) {
      drain_stream(stderr_capture, stderr_thread);
    } else {
      ::CloseHandle(stderr_capture->pipe);
    }
    fail_agent(500, "EXEC_FAILED", "Cannot start the output reader threads",
               {{"stage", "reader_threads"}, {"win32_error", error.code().value()}});
  }

  DWORD wait_result = ::WaitForSingleObject(process_handle.value,
                                            static_cast<DWORD>(timeout_ms));
  bool timed_out = false;
  bool wait_failed = false;
  if (wait_result == WAIT_TIMEOUT) {
    timed_out = true;
    ::TerminateProcess(process_handle.value, 1);
    ::WaitForSingleObject(process_handle.value, 5000);
  } else if (wait_result == WAIT_FAILED) {
    wait_failed = true;
    ::TerminateProcess(process_handle.value, 1);
    ::WaitForSingleObject(process_handle.value, 1000);
  }

  DWORD exit_code_raw = 0xFFFFFFFFu;
  bool have_exit_code = ::GetExitCodeProcess(process_handle.value, &exit_code_raw) != 0;
  const std::int64_t exit_code =
      have_exit_code ? static_cast<std::int64_t>(exit_code_raw) : -1;
  const auto finished_at = std::chrono::steady_clock::now();

  // Make sure the pipes cannot stay open just because a grandchild inherited
  // them; drain_stream cancels a blocked read after the grace period.
  drain_stream(stdout_capture, stdout_thread);
  drain_stream(stderr_capture, stderr_thread);

  std::string stdout_raw;
  std::string stderr_raw;
  bool stdout_truncated = false;
  bool stderr_truncated = false;
  {
    std::lock_guard<std::mutex> lock(stdout_capture->mutex);
    stdout_raw = stdout_capture->data;
    stdout_truncated = stdout_capture->truncated;
  }
  {
    std::lock_guard<std::mutex> lock(stderr_capture->mutex);
    stderr_raw = stderr_capture->data;
    stderr_truncated = stderr_capture->truncated;
  }

  Json response = Json::object();
  response["ok"] = !timed_out && !wait_failed && have_exit_code && exit_code == 0;
  response["exit_code"] = exit_code;
  response["stdout"] = decode_process_output(stdout_raw);
  response["stderr"] = decode_process_output(stderr_raw);
  response["timed_out"] = timed_out;
  response["stdout_truncated"] = stdout_truncated;
  response["stderr_truncated"] = stderr_truncated;
  response["duration_ms"] = static_cast<std::int64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(finished_at - started_at)
          .count());
  if (wait_failed) {
    response["wait_failed"] = true;
  }
  return response;
}

}  // namespace vmb::agent
