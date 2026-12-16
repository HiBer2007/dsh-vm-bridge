// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#include "agent/files.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cwctype>
#include <system_error>
#include <vector>

namespace vmb::agent::files {

namespace {

bool is_reserved_device_name(const std::wstring& component) {
  const std::size_t dot = component.find(L'.');
  std::wstring base = component.substr(0, dot == std::wstring::npos ? component.size() : dot);
  while (!base.empty() && base.back() == L' ') base.pop_back();
  for (auto& ch : base) ch = static_cast<wchar_t>(std::towupper(ch));
  if (base == L"CON" || base == L"PRN" || base == L"AUX" || base == L"NUL") return true;
  if (base.size() == 4 && (base.rfind(L"COM", 0) == 0 || base.rfind(L"LPT", 0) == 0) &&
      base[3] >= L'1' && base[3] <= L'9') {
    return true;
  }
  if (base.size() == 5 && (base.rfind(L"COM", 0) == 0 || base.rfind(L"LPT", 0) == 0) &&
      base[3] == L'^' && base[4] >= L'1' && base[4] <= L'9') {
    return true;  // superscript digits (COM¹ etc.)
  }
  return false;
}

void validate_component(const std::wstring& component, const std::string& raw) {
  if (component.empty() || component == L".") return;
  for (const wchar_t ch : component) {
    if (ch < 0x20 || ch == 0x7F || ch == L'<' || ch == L'>' || ch == L':' ||
        ch == L'"' || ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' ||
        ch == L'*') {
      fail_agent(400, "INVALID_PATH", "The path contains characters that are not allowed",
                 {{"path", raw}});
    }
  }
  if (component.back() == L'.' || component.back() == L' ') {
    fail_agent(400, "INVALID_PATH",
               "Path components may not end with a dot or a space", {{"path", raw}});
  }
  if (is_reserved_device_name(component)) {
    fail_agent(400, "INVALID_PATH", "The path uses a reserved Windows device name",
               {{"path", raw}});
  }
}

void parse_overwrite(const std::optional<std::string>& raw, bool& value) {
  if (!raw.has_value()) {
    value = false;
    return;
  }
  std::string lowered = to_lower_ascii(*raw);
  if (lowered == "1" || lowered == "true" || lowered == "yes") {
    value = true;
    return;
  }
  if (lowered == "0" || lowered == "false" || lowered == "no") {
    value = false;
    return;
  }
  fail_agent(400, "INVALID_ARGUMENT", "overwrite must be 0 or 1",
             {{"parameter", "overwrite"}, {"value", *raw}});
}

std::wstring make_temp_name(const std::filesystem::path& destination) {
  static std::atomic<std::uint64_t> counter{0};
  const std::uint64_t sequence = ++counter;
  const std::uint64_t tick = static_cast<std::uint64_t>(::GetTickCount64());
  return destination.filename().wstring() + L".vmbr-upload-" +
         std::to_wstring(::GetCurrentProcessId()) + L"-" +
         std::to_wstring(::GetCurrentThreadId()) + L"-" + std::to_wstring(tick) + L"-" +
         std::to_wstring(sequence) + L".tmp";
}

void write_all(HANDLE handle, const char* data, std::size_t size, const char* stage) {
  std::size_t offset = 0;
  while (offset < size) {
    const std::size_t chunk = std::min<std::size_t>(size - offset, 1u << 30);
    DWORD written = 0;
    if (::WriteFile(handle, data + offset, static_cast<DWORD>(chunk), &written, nullptr) == 0 ||
        written == 0) {
      const DWORD error = ::GetLastError();
      fail_agent(500, "UPLOAD_FAILED", "Failed to write the uploaded file",
                 {{"stage", stage}, {"win32_error", static_cast<int>(error)}});
    }
    offset += written;
  }
}

struct TempUpload {
  std::filesystem::path path;
  HANDLE handle = INVALID_HANDLE_VALUE;
  bool committed = false;

  TempUpload() = default;
  TempUpload(const TempUpload&) = delete;
  TempUpload& operator=(const TempUpload&) = delete;

  void close_handle() {
    if (handle != INVALID_HANDLE_VALUE) {
      ::CloseHandle(handle);
      handle = INVALID_HANDLE_VALUE;
    }
  }

  ~TempUpload() {
    close_handle();
    if (!committed && !path.empty()) {
      ::DeleteFileW(path.c_str());
    }
  }
};

}  // namespace

std::filesystem::path resolve_path(const std::filesystem::path& base_dir,
                                   const std::string& raw_utf8) {
  if (raw_utf8.empty()) {
    fail_agent(400, "INVALID_PATH", "The path must not be empty");
  }
  if (raw_utf8.size() > 32766) {
    fail_agent(400, "INVALID_PATH", "The path is too long");
  }
  const std::optional<std::wstring> wide = utf8_to_wide(raw_utf8);
  if (!wide.has_value()) {
    fail_agent(400, "INVALID_PATH", "The path is not valid UTF-8");
  }
  if (wide->size() > 32766) {
    fail_agent(400, "INVALID_PATH", "The path is too long");
  }
  if (wide->back() == L'\\' || wide->back() == L'/') {
    fail_agent(400, "INVALID_PATH", "The path must name a file, not a directory",
               {{"path", raw_utf8}});
  }

  const std::filesystem::path input(*wide);
  const bool absolute = input.is_absolute();
  const std::filesystem::path tail =
      input.has_root_path() ? input.lexically_relative(input.root_path()) : input;
  if (tail.empty() || tail == L".") {
    fail_agent(400, "INVALID_PATH", "The path must name a file, not a directory",
               {{"path", raw_utf8}});
  }

  for (const auto& part : tail) {
    const std::wstring component = part.wstring();
    if (component.empty() || component == L".") continue;
    if (component == L"..") {
      if (!absolute) {
        fail_agent(400, "PATH_OUTSIDE_BASE",
                   "Relative paths may not contain '..' components",
                   {{"path", raw_utf8}});
      }
      continue;
    }
    validate_component(component, raw_utf8);
  }

  std::filesystem::path resolved =
      absolute ? input.lexically_normal() : (base_dir / input).lexically_normal();
  if (resolved.empty() || resolved.filename().empty() || resolved == resolved.root_path()) {
    fail_agent(400, "INVALID_PATH", "The path must name a file, not a directory",
               {{"path", raw_utf8}});
  }
  return resolved;
}

Json receive_upload(const AgentConfig& config, const QueryParams& query, BodyReader& body) {
  const std::optional<std::string> raw_path = query_get(query, "path");
  if (!raw_path.has_value()) {
    fail_agent(400, "INVALID_ARGUMENT", "Missing query parameter 'path'",
               {{"parameter", "path"}});
  }
  bool overwrite = false;
  parse_overwrite(query_get(query, "overwrite"), overwrite);

  const std::filesystem::path destination = resolve_path(config.base_dir, *raw_path);
  const std::string destination_utf8 = path_to_utf8(destination);

  bool existed = false;
  const DWORD attributes = ::GetFileAttributesW(destination.c_str());
  if (attributes != INVALID_FILE_ATTRIBUTES) {
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
      fail_agent(400, "INVALID_PATH", "The destination is an existing directory",
                 {{"path", destination_utf8}});
    }
    if (!overwrite) {
      fail_agent(409, "ALREADY_EXISTS", "The destination file already exists",
                 {{"path", destination_utf8}});
    }
    existed = true;
  }

  const std::filesystem::path parent =
      destination.parent_path().empty() ? config.base_dir : destination.parent_path();
  {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      fail_agent(500, "UPLOAD_FAILED", "Cannot create the destination directory: " +
                                            ec.message(),
                 {{"stage", "create_directories"},
                  {"path", destination_utf8},
                  {"win32_error", ec.value()}});
    }
  }

  TempUpload temp;
  for (int attempt = 0; attempt < 8; ++attempt) {
    temp.path = parent / make_temp_name(destination);
    temp.handle = ::CreateFileW(
        temp.path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (temp.handle != INVALID_HANDLE_VALUE) break;
    const DWORD error = ::GetLastError();
    if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) break;
    temp.path.clear();
  }
  if (temp.handle == INVALID_HANDLE_VALUE) {
    fail_agent(500, "UPLOAD_FAILED", "Cannot create a temporary upload file",
               {{"stage", "create_temp"},
                {"path", destination_utf8},
                {"win32_error", static_cast<int>(::GetLastError())}});
  }

  const std::uint64_t expected = body.remaining();
  std::uint64_t received = 0;
  std::array<char, 64 * 1024> buffer{};
  while (body.remaining() > 0) {
    const std::size_t got = body.read_some(buffer.data(), buffer.size());
    if (got == 0) break;
    write_all(temp.handle, buffer.data(), got, "write");
    received += got;
  }
  if (received != expected) {
    fail_agent(400, "BAD_REQUEST", "The upload body ended early",
               {{"expected_bytes", expected}, {"received_bytes", received}});
  }
  if (::FlushFileBuffers(temp.handle) == 0) {
    const DWORD error = ::GetLastError();
    fail_agent(500, "UPLOAD_FAILED", "Failed to flush the uploaded file",
               {{"stage", "flush"}, {"win32_error", static_cast<int>(error)}});
  }
  temp.close_handle();

  const DWORD move_flags = MOVEFILE_WRITE_THROUGH | (overwrite ? MOVEFILE_REPLACE_EXISTING : 0);
  if (::MoveFileExW(temp.path.c_str(), destination.c_str(), move_flags) == 0) {
    const DWORD error = ::GetLastError();
    if (!overwrite && (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)) {
      fail_agent(409, "ALREADY_EXISTS", "The destination file already exists",
                 {{"path", destination_utf8}});
    }
    fail_agent(500, "UPLOAD_FAILED", "Failed to move the uploaded file into place",
               {{"stage", "rename"},
                {"path", destination_utf8},
                {"win32_error", static_cast<int>(error)}});
  }
  temp.committed = true;
  temp.path.clear();

  Json result = Json::object();
  result["ok"] = true;
  result["path"] = destination_utf8;
  result["bytes"] = received;
  result["overwritten"] = existed;
  return result;
}

void send_download(SOCKET socket, const AgentConfig& config, const QueryParams& query) {
  const std::optional<std::string> raw_path = query_get(query, "path");
  if (!raw_path.has_value()) {
    fail_agent(400, "INVALID_ARGUMENT", "Missing query parameter 'path'",
               {{"parameter", "path"}});
  }
  const std::filesystem::path source = resolve_path(config.base_dir, *raw_path);
  const std::string source_utf8 = path_to_utf8(source);

  struct FileHandle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~FileHandle() {
      if (value != INVALID_HANDLE_VALUE) ::CloseHandle(value);
    }
  } file;
  file.value = ::CreateFileW(source.c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (file.value == INVALID_HANDLE_VALUE) {
    const DWORD error = ::GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ||
        error == ERROR_INVALID_NAME) {
      fail_agent(404, "FILE_NOT_FOUND", "The file does not exist",
                 {{"path", source_utf8}});
    }
    if (error == ERROR_ACCESS_DENIED) {
      fail_agent(403, "ACCESS_DENIED", "The file cannot be read (access denied)",
                 {{"path", source_utf8}, {"win32_error", static_cast<int>(error)}});
    }
    fail_agent(500, "DOWNLOAD_FAILED", "Cannot open the file for reading",
               {{"path", source_utf8}, {"win32_error", static_cast<int>(error)}});
  }

  BY_HANDLE_FILE_INFORMATION information{};
  if (::GetFileInformationByHandle(file.value, &information) != 0 &&
      (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    fail_agent(400, "INVALID_PATH", "The download path is a directory",
               {{"path", source_utf8}});
  }
  LARGE_INTEGER size{};
  if (::GetFileSizeEx(file.value, &size) == 0 || size.QuadPart < 0) {
    fail_agent(500, "DOWNLOAD_FAILED", "Cannot determine the file size",
               {{"path", source_utf8},
                {"win32_error", static_cast<int>(::GetLastError())}});
  }

  const std::string header = "HTTP/1.1 200 OK\r\n"
                             "Content-Type: application/octet-stream\r\n"
                             "Content-Length: " +
                             std::to_string(static_cast<std::uint64_t>(size.QuadPart)) +
                             "\r\nConnection: close\r\nCache-Control: no-store\r\n"
                             "X-Content-Type-Options: nosniff\r\n"
                             "Content-Disposition: attachment\r\n\r\n";
  send_all(socket, header.data(), header.size());

  std::array<char, 64 * 1024> buffer{};
  for (;;) {
    DWORD read = 0;
    if (::ReadFile(file.value, buffer.data(), static_cast<DWORD>(buffer.size()), &read,
                   nullptr) == 0 ||
        read == 0) {
      break;
    }
    try {
      send_all(socket, buffer.data(), read);
    } catch (const AgentError&) {
      break;  // The peer went away mid-transfer; nothing left to report.
    }
  }
}

}  // namespace vmb::agent::files
