// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
//
// Proxmox VE backend over the HTTPS API (WinHTTP). API tokens are encrypted
// with DPAPI by util/credentials. VM lifecycle uses the qemu endpoints. Screen
// capture and input use the PVE VNC WebSocket endpoint, bridged into the RFB
// client through rfb::Transport.

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "backends/common.hpp"
#include "backends/vnc.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "rfb/client.hpp"
#include "rfb/socket.hpp"
#include "util/credentials.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb {

namespace {

struct PveConfig {
  std::string endpoint;
  std::string token;
  bool insecure = false;
  std::string node;
  std::string storage = "local-lvm";
  std::string bridge = "vmbr0";
  std::string import_storage = "local";
};

PveConfig load_config(const BackendEnv& env) {
  PveConfig config;
  if (env.store != nullptr) {
    config.endpoint = env.store->meta_get("pve.endpoint");
    config.insecure = env.store->meta_get("pve.insecure", "0") == "1";
    config.node = env.store->meta_get("pve.node");
    config.storage = env.store->meta_get("pve.storage", "local-lvm");
    config.bridge = env.store->meta_get("pve.bridge", "vmbr0");
    config.import_storage = env.store->meta_get("pve.import_storage", "local");
  }
  while (!config.endpoint.empty() && config.endpoint.back() == '/') {
    config.endpoint.pop_back();
  }
  if (env.paths != nullptr) {
    if (const auto token = credentials::load(*env.paths, "pve.token"); token.has_value()) {
      config.token = *token;
    }
  }
  if (config.token.empty()) config.token = probe::environment_utf8(L"VMBRIDGE_PVE_TOKEN");
  return config;
}

std::string url_encode(const std::string& value) {
  std::ostringstream out;
  out << std::uppercase << std::hex;
  for (const char c : value) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if ((byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
        (byte >= '0' && byte <= '9') || byte == '-' || byte == '_' || byte == '.' ||
        byte == '~') {
      out << static_cast<char>(byte);
    } else {
      out << '%' << (byte < 16 ? "0" : "") << static_cast<int>(byte);
    }
  }
  return out.str();
}

std::string form_body(const Json& params) {
  if (!params.is_object()) return {};
  std::string out;
  bool first = true;
  for (const auto& [key, value] : params.items()) {
    if (!first) out.push_back('&');
    first = false;
    out += url_encode(key);
    out.push_back('=');
    if (value.is_string()) {
      out += url_encode(value.get<std::string>());
    } else if (value.is_boolean()) {
      out += value.get<bool>() ? "1" : "0";
    } else if (value.is_number()) {
      out += value.dump();
    } else if (!value.is_null()) {
      out += url_encode(value.dump());
    }
  }
  return out;
}

struct Url {
  bool https = false;
  std::wstring host;
  std::wstring base_path;
  INTERNET_PORT port = 0;
};

Url parse_endpoint(const std::string& endpoint) {
  if (endpoint.empty()) {
    fail(ErrorCode::BackendUnavailable, "PVE endpoint is not configured",
         {{"backend", "pve"}});
  }
  const std::wstring wide = text::to_wide(endpoint);
  URL_COMPONENTS components{};
  components.dwStructSize = sizeof(components);
  wchar_t host[512] = {};
  wchar_t path[4096] = {};
  components.lpszHostName = host;
  components.dwHostNameLength = static_cast<DWORD>(std::size(host));
  components.lpszUrlPath = path;
  components.dwUrlPathLength = static_cast<DWORD>(std::size(path));
  components.dwExtraInfoLength = 0;
  if (::WinHttpCrackUrl(wide.c_str(), static_cast<DWORD>(wide.size()), 0, &components) == 0) {
    fail(ErrorCode::InvalidArgument, "PVE endpoint is not a valid URL: " + endpoint,
         {{"endpoint", endpoint}});
  }
  if (components.nScheme != INTERNET_SCHEME_HTTPS &&
      components.nScheme != INTERNET_SCHEME_HTTP) {
    fail(ErrorCode::InvalidArgument, "PVE endpoint must use http or https: " + endpoint,
         {{"endpoint", endpoint}});
  }
  Url url;
  url.https = components.nScheme == INTERNET_SCHEME_HTTPS;
  url.host = host;
  url.port = components.nPort;
  url.base_path = path;
  std::wstring& base = url.base_path;
  while (!base.empty() && base.back() == L'/') base.pop_back();
  const std::wstring api = L"/api2/json";
  if (base.size() >= api.size() &&
      base.compare(base.size() - api.size(), api.size(), api) == 0) {
    base.erase(base.size() - api.size());
  }
  return url;
}

struct WinHttpHandle {
  HINTERNET handle = nullptr;
  WinHttpHandle() = default;
  explicit WinHttpHandle(HINTERNET h) : handle(h) {}
  ~WinHttpHandle() {
    if (handle != nullptr) ::WinHttpCloseHandle(handle);
  }
  WinHttpHandle(const WinHttpHandle&) = delete;
  WinHttpHandle& operator=(const WinHttpHandle&) = delete;
  WinHttpHandle(WinHttpHandle&& other) noexcept : handle(other.handle) {
    other.handle = nullptr;
  }
  WinHttpHandle& operator=(WinHttpHandle&& other) noexcept {
    if (this != &other) {
      if (handle != nullptr) ::WinHttpCloseHandle(handle);
      handle = other.handle;
      other.handle = nullptr;
    }
    return *this;
  }
  bool valid() const { return handle != nullptr; }
};

void apply_security(WinHttpHandle& request, bool insecure) {
  if (!insecure) return;
  DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
  (void)::WinHttpSetOption(request.handle, WINHTTP_OPTION_SECURITY_FLAGS, &flags,
                           sizeof(flags));
}

Json pve_call(const BackendEnv& env, const std::string& method,
              const std::string& path, const Json& params = Json::object()) {
  const PveConfig config = load_config(env);
  if (config.endpoint.empty() || config.token.empty()) {
    fail(ErrorCode::BackendUnavailable,
         "PVE needs both an endpoint and an API token (setup --backend pve --endpoint "
         "<url> --token <user@realm!tokenid=secret>)",
         {{"backend", "pve"}});
  }
  const Url url = parse_endpoint(config.endpoint);
  const std::string form = form_body(params);
  std::string request_path = text::to_utf8(url.base_path) + "/api2/json" + path;
  if (method == "GET" && !form.empty()) request_path += "?" + form;
  const std::wstring wmethod = text::to_wide(method);
  const std::wstring wpath = text::to_wide(request_path);

  WinHttpHandle session(::WinHttpOpen(L"vmbridge/0.1", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
  if (!session.valid()) {
    fail(ErrorCode::BackendError, "WinHttpOpen failed",
         {{"last_error", ::GetLastError()}});
  }
  (void)::WinHttpSetTimeouts(session.handle, 5000, 5000, 30000, 60000);
  WinHttpHandle connection(::WinHttpConnect(session.handle, url.host.c_str(), url.port, 0));
  if (!connection.valid()) {
    fail(ErrorCode::BackendError, "Cannot connect to the PVE endpoint",
         {{"endpoint", config.endpoint}, {"last_error", ::GetLastError()}});
  }
  WinHttpHandle request(::WinHttpOpenRequest(
      connection.handle, wmethod.c_str(), wpath.c_str(), nullptr, WINHTTP_NO_REFERER,
      WINHTTP_DEFAULT_ACCEPT_TYPES, url.https ? WINHTTP_FLAG_SECURE : 0));
  if (!request.valid()) {
    fail(ErrorCode::BackendError, "WinHttpOpenRequest failed",
         {{"last_error", ::GetLastError()}});
  }
  apply_security(request, config.insecure);

  const std::string header_utf8 =
      "Authorization: PVEAPIToken=" + config.token + "\r\nAccept: application/json\r\n" +
      ((method != "GET" && !form.empty())
           ? "Content-Type: application/x-www-form-urlencoded\r\n"
           : "");
  const std::wstring headers = text::to_wide(header_utf8);
  if (::WinHttpSendRequest(request.handle, headers.c_str(),
                           static_cast<DWORD>(headers.size()),
                           method != "GET" && !form.empty()
                               ? const_cast<char*>(form.data())
                               : WINHTTP_NO_REQUEST_DATA,
                           method != "GET" ? static_cast<DWORD>(form.size()) : 0,
                           method != "GET" ? static_cast<DWORD>(form.size()) : 0, 0) == 0) {
    fail(ErrorCode::BackendError, "PVE request failed to send",
         {{"endpoint", config.endpoint}, {"path", path}, {"last_error", ::GetLastError()}});
  }
  if (::WinHttpReceiveResponse(request.handle, nullptr) == 0) {
    fail(ErrorCode::BackendError, "PVE response failed",
         {{"endpoint", config.endpoint}, {"path", path}, {"last_error", ::GetLastError()}});
  }
  DWORD status = 0;
  DWORD status_size = sizeof(status);
  if (::WinHttpQueryHeaders(request.handle,
                            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                            WINHTTP_NO_HEADER_INDEX) == 0) {
    fail(ErrorCode::BackendError, "Cannot read the PVE HTTP status",
         {{"last_error", ::GetLastError()}});
  }
  std::string response;
  for (;;) {
    DWORD available = 0;
    if (::WinHttpQueryDataAvailable(request.handle, &available) == 0) break;
    if (available == 0) break;
    std::string chunk(available, '\0');
    DWORD read = 0;
    if (::WinHttpReadData(request.handle, chunk.data(), available, &read) == 0) break;
    chunk.resize(read);
    response += chunk;
  }
  if (status < 200 || status >= 300) {
    fail(ErrorCode::BackendError,
         "PVE API returned HTTP " + std::to_string(status) + " for " + path,
         {{"status", status}, {"path", path}, {"body", response}});
  }
  Json document;
  try {
    document = Json::parse(response);
  } catch (...) {
    fail(ErrorCode::BackendError, "PVE API returned malformed JSON",
         {{"path", path}, {"body", response}});
  }
  if (document.is_object() && document.contains("data")) return document["data"];
  return document;
}

// PVE's upload endpoint accepts exactly two multipart parts: the text field
// "content" (import for VM disk images) and a file part named "filename".
// The file is streamed with WinHttpWriteData so a multi-GB preset is not loaded
// into memory. The caller waits for the returned UPID with wait_task().
Json pve_upload_file(const BackendEnv& env, const std::string& node,
                     const std::string& storage, const std::string& content,
                     const std::string& filename, const std::string& local_path) {
  const PveConfig config = load_config(env);
  if (config.endpoint.empty() || config.token.empty()) {
    fail(ErrorCode::BackendUnavailable,
         "PVE needs both an endpoint and an API token before uploading a preset",
         {{"backend", "pve"}});
  }
  const auto file_path = path_from_utf8(local_path);
  std::error_code ec;
  const std::uintmax_t file_size = std::filesystem::file_size(file_path, ec);
  if (ec) {
    fail(ErrorCode::NotFound, "Cannot read the preset image for PVE upload",
         {{"path", local_path}, {"reason", ec.message()}});
  }
  std::ifstream input(file_path, std::ios::binary);
  if (!input) {
    fail(ErrorCode::NotFound, "Cannot open the preset image for PVE upload",
         {{"path", local_path}});
  }

  std::string safe_name;
  for (const char c : filename) {
    const unsigned char byte = static_cast<unsigned char>(c);
    safe_name += ((byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
                  (byte >= '0' && byte <= '9') || c == '.' || c == '-' || c == '_')
                     ? c
                     : '_';
  }
  if (safe_name.empty()) safe_name = "vmbridge-image";

  const std::string boundary = "----vmbridge-" + text::new_id(24);
  const std::string prefix =
      "--" + boundary +
      "\r\nContent-Disposition: form-data; name=\"content\"\r\n\r\n" + content +
      "\r\n--" + boundary +
      "\r\nContent-Disposition: form-data; name=\"filename\"; filename=\"" +
      safe_name + "\"\r\nContent-Type: application/octet-stream\r\n\r\n";
  const std::string suffix = "\r\n--" + boundary + "--\r\n";

  const std::uintmax_t total = prefix.size() + file_size + suffix.size();
  if (total > 0xFFFFFFFFULL) {
    fail(ErrorCode::BackendUnsupported,
         "The preset image is too large for a single PVE upload request",
         {{"bytes", file_size}});
  }

  const std::string path = "/nodes/" + url_encode(node) + "/storage/" +
                           url_encode(storage) + "/upload";
  const Url url = parse_endpoint(config.endpoint);
  const std::string request_path = text::to_utf8(url.base_path) + "/api2/json" + path;
  const std::wstring wpath = text::to_wide(request_path);

  WinHttpHandle session(::WinHttpOpen(L"vmbridge/0.1", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
  if (!session.valid()) {
    fail(ErrorCode::BackendError, "WinHttpOpen failed",
         {{"last_error", ::GetLastError()}});
  }
  (void)::WinHttpSetTimeouts(session.handle, 5000, 5000, 600000, 600000);
  WinHttpHandle connection(::WinHttpConnect(session.handle, url.host.c_str(), url.port, 0));
  if (!connection.valid()) {
    fail(ErrorCode::BackendError, "Cannot connect to the PVE endpoint",
         {{"endpoint", config.endpoint}, {"last_error", ::GetLastError()}});
  }
  WinHttpHandle request(::WinHttpOpenRequest(
      connection.handle, L"POST", wpath.c_str(), nullptr, WINHTTP_NO_REFERER,
      WINHTTP_DEFAULT_ACCEPT_TYPES, url.https ? WINHTTP_FLAG_SECURE : 0));
  if (!request.valid()) {
    fail(ErrorCode::BackendError, "WinHttpOpenRequest failed for the PVE upload",
         {{"last_error", ::GetLastError()}});
  }
  apply_security(request, config.insecure);

  const std::string header_utf8 =
      "Authorization: PVEAPIToken=" + config.token +
      "\r\nAccept: application/json\r\nContent-Type: multipart/form-data; boundary=" +
      boundary + "\r\n";
  const std::wstring headers = text::to_wide(header_utf8);
  const DWORD total_length = static_cast<DWORD>(total);
  if (::WinHttpSendRequest(request.handle, headers.c_str(),
                           static_cast<DWORD>(headers.size()), WINHTTP_NO_REQUEST_DATA, 0,
                           total_length, 0) == 0) {
    fail(ErrorCode::BackendError, "PVE upload failed to send the request headers",
         {{"path", path}, {"last_error", ::GetLastError()}});
  }
  auto write_chunk = [&](const char* data, std::size_t size) {
    DWORD written = 0;
    if (size == 0) return;
    if (::WinHttpWriteData(request.handle, data, static_cast<DWORD>(size), &written) == 0 ||
        written != size) {
      fail(ErrorCode::BackendError, "PVE upload failed while streaming the image",
           {{"path", path}, {"last_error", ::GetLastError()}});
    }
  };
  write_chunk(prefix.data(), prefix.size());
  std::vector<char> buffer(64 * 1024);
  while (input) {
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const std::streamsize got = input.gcount();
    if (got > 0) write_chunk(buffer.data(), static_cast<std::size_t>(got));
  }
  if (!input.eof()) {
    fail(ErrorCode::NotFound, "Failed while reading the preset image for PVE upload",
         {{"path", local_path}});
  }
  write_chunk(suffix.data(), suffix.size());
  if (::WinHttpReceiveResponse(request.handle, nullptr) == 0) {
    fail(ErrorCode::BackendError, "PVE upload response failed",
         {{"path", path}, {"last_error", ::GetLastError()}});
  }
  DWORD status = 0;
  DWORD status_size = sizeof(status);
  if (::WinHttpQueryHeaders(request.handle,
                            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                            WINHTTP_NO_HEADER_INDEX) == 0) {
    fail(ErrorCode::BackendError, "Cannot read the PVE upload HTTP status",
         {{"last_error", ::GetLastError()}});
  }
  std::string response;
  for (;;) {
    DWORD available = 0;
    if (::WinHttpQueryDataAvailable(request.handle, &available) == 0) break;
    if (available == 0) break;
    std::string chunk(available, '\0');
    DWORD read = 0;
    if (::WinHttpReadData(request.handle, chunk.data(), available, &read) == 0) break;
    chunk.resize(read);
    response += chunk;
  }
  if (status < 200 || status >= 300) {
    fail(ErrorCode::BackendError,
         "PVE upload returned HTTP " + std::to_string(status) + " for " + path,
         {{"status", status}, {"path", path}, {"body", response},
          {"import_storage", storage}});
  }
  Json document;
  try {
    document = Json::parse(response);
  } catch (...) {
    fail(ErrorCode::BackendError, "PVE upload returned malformed JSON",
         {{"path", path}, {"body", response}});
  }
  if (document.is_object() && document.contains("data")) return document["data"];
  return document;
}

std::string endpoint_url(const PveConfig& config) {
  std::string base = config.endpoint;
  while (!base.empty() && base.back() == '/') base.pop_back();
  const std::string suffix = "/api2/json";
  if (base.size() >= suffix.size() &&
      base.compare(base.size() - suffix.size(), suffix.size(), suffix) == 0) {
    base.erase(base.size() - suffix.size());
  }
  return base;
}

// Build the direct API VNC WebSocket URL (the same endpoint open_vnc uses)
// from the configured PVE host and the port returned by vncproxy. PVE serves
// this on the node's own TLS port unless the endpoint is plain HTTP.
std::string vncwebsocket_url(const PveConfig& config, const std::string& ticket,
                             const std::string& node, const std::string& vmid,
                             int proxy_port) {
  const Url url = parse_endpoint(config.endpoint);
  std::string host = text::to_utf8(url.host);
  if (host.empty()) {
    fail(ErrorCode::InvalidArgument,
         "PVE endpoint does not contain a host for the VNC WebSocket",
         {{"endpoint", config.endpoint}});
  }
  if (host.find(':') != std::string::npos && host.front() != '[') {
    host = "[" + host + "]";
  }
  return std::string(url.https ? "wss://" : "ws://") + host + ":" +
         std::to_string(proxy_port) + "/api2/json/nodes/" + url_encode(node) +
         "/qemu/" + url_encode(vmid) + "/vncwebsocket?port=" +
         std::to_string(proxy_port) + "&vncticket=" + url_encode(ticket);
}

std::string resolve_node(const BackendEnv& env, const PveConfig& config,
                         const Json& extra) {
  if (extra.contains("node") && extra["node"].is_string()) {
    return extra["node"].get<std::string>();
  }
  if (!config.node.empty()) return config.node;
  const Json nodes = pve_call(env, "GET", "/nodes");
  if (!nodes.is_array() || nodes.empty()) {
    fail(ErrorCode::BackendError, "PVE reports no cluster nodes");
  }
  for (const auto& node : nodes) {
    if (node.value("status", std::string("online")) == "online") {
      return node.value("node", std::string());
    }
  }
  return nodes.front().value("node", std::string());
}

void wait_task(const BackendEnv& env, const std::string& node, const std::string& upid,
               int timeout_ms = 180000) {
  if (upid.empty() || upid.rfind("UPID:", 0) != 0) return;
  const int attempts = std::max(1, timeout_ms / 300);
  for (int attempt = 0; attempt < attempts; ++attempt) {
    const Json task = pve_call(env, "GET",
                               "/nodes/" + url_encode(node) + "/tasks/" +
                                   url_encode(upid) + "/status");
    const std::string status = task.value("status", std::string());
    const std::string exit = task.value("exitstatus", std::string());
    if (status == "stopped" || !exit.empty()) {
      if (!exit.empty() && exit != "OK") {
        fail(ErrorCode::BackendError, "PVE task failed: " + exit,
             {{"node", node}, {"upid", upid}, {"exitstatus", exit}});
      }
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
  }
  fail(ErrorCode::BackendError, "PVE task did not finish in time",
       {{"node", node}, {"upid", upid}});
}

std::string task_from(const Json& data) {
  return data.is_string() ? data.get<std::string>() : std::string();
}

// Remove an import volume created by create_child_disk() after it has been
// copied into the VM disk. Only volumes under the configured import storage
// are touched, and cleanup is best-effort so a successful VM creation is not
// rolled back just because PVE refused to delete the temporary upload.
void remove_import_volume(const BackendEnv& env, const std::string& node,
                          const PveConfig& config, const std::string& volume) {
  const std::size_t colon = volume.find(':');
  if (colon == std::string::npos) return;
  const std::string storage = volume.substr(0, colon);
  if (storage != config.import_storage) return;
  if (volume.compare(colon + 1, 7, "import/") != 0) return;
  try {
    const Json data =
        pve_call(env, "DELETE", "/nodes/" + url_encode(node) + "/storage/" +
                                    url_encode(storage) + "/content/" +
                                    url_encode(volume),
                 Json::object());
    wait_task(env, node, task_from(data), 60000);
  } catch (const Error&) {
  }
}

std::string mapped_status(const Json& current) {
  const std::string status = current.value("status", std::string());
  if (status == "stopped") return "off";
  if (status == "running") {
    const std::string qmp = current.value("qmpstatus", std::string());
    if (qmp == "paused" || qmp == "prelaunch") return "paused";
    return "running";
  }
  if (status == "paused") return "paused";
  if (status == "suspended") return "saved";
  return "unknown";
}

Json vm_current(const BackendEnv& env, const std::string& node, const std::string& vmid) {
  return pve_call(env, "GET", "/nodes/" + url_encode(node) + "/qemu/" + vmid +
                                  "/status/current");
}

std::string vm_state(const BackendEnv& env, const std::string& node,
                     const std::string& vmid) {
  return mapped_status(vm_current(env, node, vmid));
}

std::string snapshot_path(const Json& record) {
  return "/nodes/" + url_encode(record.value("node", std::string())) + "/qemu/" +
         url_encode(record.value("vmid", std::string())) + "/snapshot";
}

bool json_truthy(const Json& value) {
  if (value.is_boolean()) return value.get<bool>();
  if (value.is_number_integer()) return value.get<long long>() != 0;
  if (value.is_string()) {
    const std::string lowered = text::to_lower(value.get<std::string>());
    return lowered == "1" || lowered == "true" || lowered == "yes" || lowered == "on";
  }
  return false;
}

std::vector<SnapshotInfo> list_pve_snapshots(const BackendEnv& env, const Json& record) {
  const std::string node = record.value("node", std::string());
  const std::string vmid = record.value("vmid", std::string());
  const Json data = pve_call(env, "GET", snapshot_path(record));
  if (!data.is_array()) {
    fail(ErrorCode::BackendError, "PVE snapshot listing was not an array",
         {{"node", node}, {"vmid", vmid}, {"response", data.dump()}});
  }
  const Json metadata =
      record.contains("snapshots") && record["snapshots"].is_object()
          ? record["snapshots"]
          : Json::object();
  std::vector<SnapshotInfo> out;
  for (const auto& item : data) {
    if (!item.is_object()) continue;
    const std::string name = item.value("name", std::string());
    if (name.empty() || name == "current") continue;
    SnapshotInfo info;
    info.name = name;
    info.description = item.value("description", std::string());
    if (item.contains("snaptime") && item["snaptime"].is_number_integer()) {
      info.created_at = text::to_iso8601(item["snaptime"].get<std::int64_t>());
    }
    if (item.contains("vmstate")) info.extra["vmstate"] = json_truthy(item["vmstate"]);
    if (item.contains("parent") && !item["parent"].is_null()) {
      info.extra["parent"] = item["parent"];
    }
    if (item.contains("running")) {
      const bool running = json_truthy(item["running"]);
      info.extra["running"] = running;
      if (running) info.state = "running";
    }
    if (metadata.contains(name) && metadata[name].is_object()) {
      const Json& meta = metadata[name];
      const std::string description = meta.value("description", std::string());
      if (!description.empty()) info.description = description;
      const std::string created_at = meta.value("created_at", std::string());
      if (!created_at.empty()) info.created_at = created_at;
      const std::string state = meta.value("state", std::string());
      if (!state.empty()) info.state = state;
    }
    out.push_back(std::move(info));
  }
  return out;
}

const SnapshotInfo* find_snapshot(const std::vector<SnapshotInfo>& snapshots,
                                  const std::string& name) {
  for (const auto& snapshot : snapshots) {
    if (snapshot.name == name) return &snapshot;
  }
  return nullptr;
}

void vm_action(const BackendEnv& env, const std::string& node, const std::string& vmid,
               const std::string& action, const Json& params = Json::object()) {
  const Json data = pve_call(env, "POST", "/nodes/" + url_encode(node) + "/qemu/" +
                                              vmid + "/status/" + action, params);
  wait_task(env, node, task_from(data));
}

std::filesystem::path record_dir(const BackendEnv& env, const std::string& ref) {
  return env.paths->images_dir / "pve" / ref;
}

Json load_record(const BackendEnv& env, const std::string& ref) {
  const auto path = record_dir(env, ref) / "vm.json";
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    fail(ErrorCode::BackendError, "PVE VM record is missing: " + ref,
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  try {
    const Json document = Json::parse(buffer.str());
    if (!document.is_object()) throw std::runtime_error("not an object");
    return document;
  } catch (const std::exception&) {
    fail(ErrorCode::BackendError, "PVE VM record is corrupt: " + ref, {{"ref", ref}});
  }
}

void save_record(const BackendEnv& env, const std::string& ref, Json& document) {
  const auto path = record_dir(env, ref) / "vm.json";
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    fail(ErrorCode::BackendError, "Cannot write the PVE VM record",
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  document["updated_at"] = text::now_iso8601();
  out << document.dump(2);
}

class PveWebSocket final : public rfb::Transport {
 public:
  PveWebSocket(const Url& url, const std::string& path, const std::string& token,
               bool insecure) {
    session_ = ::WinHttpOpen(L"vmbridge/0.1", WINHTTP_ACCESS_TYPE_NO_PROXY,
                             WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session_ == nullptr) fail(ErrorCode::BackendError, "WinHttpOpen failed for VNC");
    (void)::WinHttpSetTimeouts(session_, 5000, 5000, 15000, 15000);
    connection_ = ::WinHttpConnect(session_, url.host.c_str(), url.port, 0);
    if (connection_ == nullptr) fail(ErrorCode::BackendError, "Cannot connect to PVE VNC");
    const std::wstring wpath = text::to_wide(path);
    const std::wstring wtoken = text::to_wide(token);
    WinHttpHandle request(::WinHttpOpenRequest(
        connection_, L"GET", wpath.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, url.https ? WINHTTP_FLAG_SECURE : 0));
    if (!request.valid()) fail(ErrorCode::BackendError, "Cannot open PVE VNC websocket request");
    if (insecure) {
      DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                    SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                    SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                    SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
      (void)::WinHttpSetOption(request.handle, WINHTTP_OPTION_SECURITY_FLAGS, &flags,
                               sizeof(flags));
    }
    if (::WinHttpSetOption(request.handle, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) == 0) {
      fail(ErrorCode::BackendError, "Cannot request a WebSocket upgrade",
           {{"last_error", ::GetLastError()}});
    }
    const std::wstring headers = L"Authorization: PVEAPIToken=" + wtoken +
                                 L"\r\nSec-WebSocket-Protocol: binary\r\n";
    (void)::WinHttpAddRequestHeaders(request.handle, headers.c_str(),
                                     static_cast<DWORD>(-1),
                                     WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    if (::WinHttpSendRequest(request.handle, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                             WINHTTP_NO_REQUEST_DATA, 0, 0, 0) == 0 ||
        ::WinHttpReceiveResponse(request.handle, nullptr) == 0) {
      fail(ErrorCode::BackendError, "PVE VNC WebSocket handshake failed",
           {{"last_error", ::GetLastError()}});
    }
    websocket_ = ::WinHttpWebSocketCompleteUpgrade(request.handle, 0);
    if (websocket_ == nullptr) {
      fail(ErrorCode::BackendError, "PVE VNC WebSocket upgrade failed",
           {{"last_error", ::GetLastError()}});
    }
  }

  ~PveWebSocket() override { close(); }

  void send_all(const void* data, std::size_t size) override {
    if (websocket_ == nullptr) fail(ErrorCode::BackendError, "PVE VNC WebSocket is closed");
    const DWORD status = ::WinHttpWebSocketSend(
        websocket_, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
        const_cast<void*>(data), static_cast<DWORD>(size));
    if (status != ERROR_SUCCESS) {
      fail(ErrorCode::BackendError, "PVE VNC send failed", {{"error", status}});
    }
  }

  void recv_all(void* data, std::size_t size) override {
    auto* bytes = static_cast<unsigned char*>(data);
    std::size_t received = 0;
    while (received < size) {
      const std::size_t got = recv_some(bytes + received, size - received, 15000);
      if (got == 0) fail(ErrorCode::BackendError, "PVE VNC connection closed");
      received += got;
    }
  }

  std::size_t recv_some(void* data, std::size_t size, int timeout_ms) override {
    if (websocket_ == nullptr) return 0;
    while (pending_.empty()) {
      (void)::WinHttpSetTimeouts(session_, 5000, 5000, 15000, std::max(1000, timeout_ms));
      unsigned char buffer[65536];
      DWORD read = 0;
      WINHTTP_WEB_SOCKET_BUFFER_TYPE type = WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE;
      const DWORD status =
          ::WinHttpWebSocketReceive(websocket_, buffer, sizeof(buffer), &read, &type);
      if (status != ERROR_SUCCESS) {
        fail(ErrorCode::BackendError, "PVE VNC receive failed", {{"error", status}});
      }
      if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
        close();
        return 0;
      }
      if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
          type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) {
        fail(ErrorCode::BackendError, "PVE VNC returned unexpected text WebSocket data");
      }
      pending_.insert(pending_.end(), buffer, buffer + read);
    }
    const std::size_t take = std::min(size, pending_.size());
    std::copy(pending_.begin(), pending_.begin() + take, static_cast<unsigned char*>(data));
    pending_.erase(pending_.begin(), pending_.begin() + take);
    return take;
  }

  bool valid() const override { return websocket_ != nullptr; }

  void close() override {
    if (websocket_ != nullptr) {
      ::WinHttpCloseHandle(websocket_);
      websocket_ = nullptr;
    }
    if (connection_ != nullptr) {
      ::WinHttpCloseHandle(connection_);
      connection_ = nullptr;
    }
    if (session_ != nullptr) {
      ::WinHttpCloseHandle(session_);
      session_ = nullptr;
    }
  }

 private:
  HINTERNET session_ = nullptr;
  HINTERNET connection_ = nullptr;
  HINTERNET websocket_ = nullptr;
  std::vector<unsigned char> pending_;
};

std::unique_ptr<rfb::Transport> open_vnc(const BackendEnv& env, const Json& record) {
  const PveConfig config = load_config(env);
  const std::string node = record.value("node", std::string());
  const std::string vmid = record.value("vmid", std::string());
  const Json proxy = pve_call(env, "POST", "/nodes/" + url_encode(node) + "/qemu/" +
                                                vmid + "/vncproxy", Json{{"websocket", 1}});
  const std::string ticket = proxy.value("ticket", std::string());
  const int port = proxy.value("port", 0);
  if (ticket.empty() || port == 0) {
    fail(ErrorCode::BackendError, "PVE did not return a VNC proxy ticket/port",
         {{"node", node}, {"vmid", vmid}});
  }
  const Url url = parse_endpoint(config.endpoint);
  const std::string path = text::to_utf8(url.base_path) + "/api2/json/nodes/" +
                           url_encode(node) + "/qemu/" + vmid +
                           "/vncwebsocket?port=" + std::to_string(port) +
                           "&vncticket=" + url_encode(ticket);
  return std::make_unique<PveWebSocket>(url, path, config.token, config.insecure);
}

class PveBackend final : public Backend {
 public:
  std::string id() const override { return "pve"; }
  std::string display_key() const override { return "backend.pve"; }
  std::vector<std::string> modes() const override { return {"remote"}; }
  bool implemented() const override { return true; }

  bool available(std::string* reason) const override {
    const PveConfig config = load_config(env_);
    if (config.endpoint.empty()) {
      if (reason != nullptr) {
        *reason = "PVE endpoint is not configured (`vmbridge setup --backend pve --endpoint <url> --token <token>`)";
      }
      return false;
    }
    if (config.token.empty()) {
      if (reason != nullptr) {
        *reason = "PVE API token is not configured (`setup --backend pve --token <user@realm!tokenid=secret>`)";
      }
      return false;
    }
    if (reason != nullptr) reason->clear();
    return true;
  }

  std::string version() const override { return "pve"; }

  Capabilities capabilities() const override {
    Capabilities caps;
    caps.create = true;
    caps.configure = true;
    caps.snapshot = true;
    caps.remote_connect = true;
    caps.sandbox_disks = true;
    caps.screenshot = ScreenshotLevel::Full;
    caps.input = InputLevel::Full;
    caps.preset_style = "import-volume";
    caps.extra = Json{
        {"note", "PVE HTTPS API (API token stored with DPAPI) with qemu snapshots, "
                 "rollback and RFB over the PVE VNC WebSocket. Options: --extra "
                 "node=<node> --extra storage=<storage> --extra bridge=<bridge> "
                 "--extra ostype=<pve ostype>; --extra template=<template vmid> "
                 "creates a storage-native linked clone; --extra "
                 "import_from=<pve volume or node path> uses PVE import-from on "
                 "scsi0 for an image already available to PVE (requires a PVE "
                 "version/storage with import support, e.g. an import-content "
                 "volume such as local:import/disk.qcow2). Local --preset image "
                 "files are uploaded as multipart content=import to the storage "
                 "named by `setup --import-storage <storage>` (default local; it "
                 "must have the Import content type enabled), then imported into "
                 "scsi0 with import-from and the temporary import volume is "
                 "removed. PVE import supports qcow2/vmdk/raw; this is an "
                 "independent imported disk, not a linked clone. Exporting a VM "
                 "to a local preset is not supported."}};
    return caps;
  }

  PrivilegeLevel required_privilege(const std::string& op) const override {
    (void)op;
    return PrivilegeLevel::None;
  }

  std::string create(const BackendEnv& env, const VmSpec& spec) override {
    const PveConfig config = load_config(env);
    std::string reason;
    if (!available(&reason)) {
      fail(ErrorCode::BackendUnavailable, "PVE is not available: " + reason,
           {{"backend", id()}, {"reason", reason}, {"available", false}});
    }
    if (!spec.iso.empty() && spec.iso.size() > 2 && spec.iso[1] == ':') {
      fail(ErrorCode::BackendUnsupported,
           "PVE --iso expects a Proxmox volume id such as local:iso/image.iso, not a "
           "local Windows path",
           {{"iso", spec.iso}});
    }
    std::string uploaded_volume;
    if (const auto it = spec.extra.find("disk_path"); it != spec.extra.end()) {
      if (!it->is_string()) {
        fail(ErrorCode::InvalidArgument,
             "PVE preset upload produced no import volume id",
             {{"option", "disk_path"}});
      }
      uploaded_volume = text::trim(it->get<std::string>());
      for (const char raw_char : uploaded_volume) {
        const unsigned char c = static_cast<unsigned char>(raw_char);
        if (c < 0x20 || c == 0x7f || c == ',') {
          uploaded_volume.clear();
          break;
        }
      }
      if (uploaded_volume.empty()) {
        fail(ErrorCode::InvalidArgument,
             "PVE preset upload produced an invalid import volume id",
             {{"option", "disk_path"}});
      }
    }
    if (!spec.preset_id.empty() && uploaded_volume.empty()) {
      fail(ErrorCode::BackendUnsupported,
           "PVE could not use the local preset because no import volume was "
           "uploaded; re-run `vm create --preset` after checking the import "
           "storage configuration",
           {{"backend", id()}, {"preset_id", spec.preset_id}});
    }
    auto numeric_vmid = [](const Json& value, const char* option) {
      std::string raw;
      if (value.is_string()) {
        raw = text::trim(value.get<std::string>());
      } else if (value.is_number_integer()) {
        raw = value.dump();
      }
      bool digits = !raw.empty() && raw.size() <= 9;
      long long parsed = 0;
      if (digits) {
        for (const char c : raw) {
          if (c < '0' || c > '9') {
            digits = false;
            break;
          }
          parsed = parsed * 10 + (c - '0');
        }
      }
      if (!digits || parsed < 100) {
        fail(ErrorCode::InvalidArgument,
             std::string("PVE --extra ") + option +
                 " must be a numeric VMID between 100 and 999999999",
             Json{{"option", std::string(option)}, {"value", value}});
      }
      return std::to_string(parsed);
    };
    std::string template_id;
    if (const auto it = spec.extra.find("template"); it != spec.extra.end()) {
      template_id = numeric_vmid(*it, "template");
    }
    std::string import_from;
    if (const auto it = spec.extra.find("import_from"); it != spec.extra.end()) {
      if (!it->is_string()) {
        fail(ErrorCode::InvalidArgument,
             "PVE --extra import_from needs a PVE volume id or node path",
             {{"option", "import_from"}});
      }
      import_from = text::trim(it->get<std::string>());
      for (const char raw_char : import_from) {
        const unsigned char c = static_cast<unsigned char>(raw_char);
        if (c < 0x20 || c == 0x7f || c == ',') {
          import_from.clear();
          break;
        }
      }
      if (import_from.empty()) {
        fail(ErrorCode::InvalidArgument,
             "PVE --extra import_from needs a PVE volume id or node path without "
             "commas or control characters (for example local:import/disk.qcow2)",
             {{"option", "import_from"}});
      }
    }
    if (!template_id.empty() && !import_from.empty()) {
      fail(ErrorCode::InvalidArgument,
           "PVE --extra template and --extra import_from cannot be combined",
           {{"template", template_id}, {"import_from", import_from}});
    }
    const std::string node = resolve_node(env, config, spec.extra);
    if (!uploaded_volume.empty() && !template_id.empty()) {
      remove_import_volume(env, node, config, uploaded_volume);
      fail(ErrorCode::InvalidArgument,
           "PVE --preset and --extra template cannot be combined",
           {{"preset_id", spec.preset_id}, {"template", template_id}});
    }
    if (!uploaded_volume.empty() && !import_from.empty()) {
      remove_import_volume(env, node, config, uploaded_volume);
      fail(ErrorCode::InvalidArgument,
           "PVE --preset and --extra import_from cannot be combined",
           {{"preset_id", spec.preset_id}, {"import_from", import_from}});
    }
    if (!uploaded_volume.empty()) import_from = uploaded_volume;
    // Check the source before asking for a new VMID: a failed validation must
    // not trigger a cleanup DELETE for an ID that was never allocated.
    if (!template_id.empty()) {
      const Json template_config = pve_call(
          env, "GET", "/nodes/" + url_encode(node) + "/qemu/" +
                          url_encode(template_id) + "/config");
      const bool is_template =
          template_config.is_object() && template_config.contains("template") &&
          json_truthy(template_config["template"]);
      if (!is_template) {
        fail(ErrorCode::InvalidArgument,
             "PVE VM " + template_id + " is not a template; convert it with the PVE "
             "UI/CLI before using --extra template",
             {{"option", "template"}, {"template", template_id}, {"node", node},
              {"hint", "Convert the source VM to a template first"}});
      }
    }
    const Json next = pve_call(env, "GET", "/cluster/nextid");
    const std::string vmid = next.is_string() ? next.get<std::string>() : next.dump();
    if (vmid.empty() || vmid == "null") {
      fail(ErrorCode::BackendError, "PVE did not return a free VM id");
    }
    const std::string ref = text::new_id(12);
    try {
      if (!template_id.empty()) {
        const Json data = pve_call(
            env, "POST", "/nodes/" + url_encode(node) + "/qemu/" +
                             url_encode(template_id) + "/clone",
            Json{{"newid", vmid}, {"name", spec.name}, {"full", 0}, {"target", node}});
        wait_task(env, node, task_from(data), 600000);
        Json update = Json::object();
        update["name"] = spec.name;
        update["memory"] = spec.mem_mb;
        update["cores"] = spec.cpu;
        if (!spec.iso.empty()) update["ide2"] = spec.iso + ",media=cdrom";
        (void)pve_call(env, "PUT", "/nodes/" + url_encode(node) + "/qemu/" + vmid +
                                       "/config", update);
      } else {
        const std::string storage =
            spec.extra.value("storage", config.storage);
        const std::string bridge = spec.extra.value("bridge", config.bridge);
        const std::string ostype = spec.extra.value("ostype", std::string("l26"));
        Json params = Json::object();
        params["vmid"] = vmid;
        params["name"] = spec.name;
        params["memory"] = spec.mem_mb;
        params["cores"] = spec.cpu;
        params["sockets"] = 1;
        params["ostype"] = ostype;
        params["scsihw"] = "virtio-scsi-pci";
        params["scsi0"] =
            import_from.empty()
                ? storage + ":" + std::to_string(spec.disk_gb)
                : storage + ":0,import-from=" + import_from;
        if (spec.net != "none") {
          params["net0"] = "virtio,bridge=" + bridge;
        }
        if (!spec.iso.empty()) {
          params["ide2"] = spec.iso + ",media=cdrom";
        }
        const Json data = pve_call(env, "POST", "/nodes/" + url_encode(node) + "/qemu",
                                   params);
        wait_task(env, node, task_from(data), 600000);
      }
      Json record = Json::object();
      record["ref"] = ref;
      record["name"] = spec.name;
      record["node"] = node;
      record["vmid"] = vmid;
      record["state"] = "off";
      record["disk_key"] = "scsi0";
      record["cpu"] = spec.cpu;
      record["mem_mb"] = spec.mem_mb;
      record["disk_gb"] = spec.disk_gb;
      record["net"] = spec.net == "none" ? "none" : "nat";
      record["iso"] = spec.iso;
      record["ostype"] = spec.extra.value("ostype", std::string("l26"));
      if (!template_id.empty()) record["template_vmid"] = template_id;
      if (!import_from.empty()) record["import_from"] = import_from;
      record["preset_id"] = spec.preset_id;
      record["created_at"] = text::now_iso8601();
      save_record(env, ref, record);
      if (!uploaded_volume.empty()) {
        remove_import_volume(env, node, config, uploaded_volume);
        uploaded_volume.clear();
      }
      return ref;
    } catch (...) {
      try {
        const Json data = pve_call(env, "DELETE", "/nodes/" + url_encode(node) +
                                                       "/qemu/" + vmid,
                                   Json{{"purge", 1}});
        (void)data;
      } catch (const Error&) {
      }
      if (!uploaded_volume.empty()) {
        remove_import_volume(env, node, config, uploaded_volume);
      }
      throw;
    }
  }

  void destroy(const BackendEnv& env, const std::string& ref) override {
    if (std::filesystem::exists(record_dir(env, ref) / "vm.json")) {
      const Json record = load_record(env, ref);
      const std::string node = record.value("node", std::string());
      const std::string vmid = record.value("vmid", std::string());
      if (!node.empty() && !vmid.empty()) {
        try {
          const Json data = pve_call(
              env, "DELETE", "/nodes/" + url_encode(node) + "/qemu/" + vmid,
              Json{{"purge", 1}, {"destroy-unreferenced-disks", 1}});
          wait_task(env, node, task_from(data), 300000);
        } catch (const Error&) {
        }
      }
    }
    std::error_code ec;
    std::filesystem::remove_all(record_dir(env, ref), ec);
    if (ec && std::filesystem::exists(record_dir(env, ref))) {
      fail(ErrorCode::BackendError, "Cannot remove the PVE VM record directory",
           {{"ref", ref}, {"path", path_to_utf8(record_dir(env, ref))}});
    }
  }

  void power(const BackendEnv& env, const std::string& ref,
             const std::string& action) override {
    Json record = load_record(env, ref);
    const std::string node = record.value("node", std::string());
    const std::string vmid = record.value("vmid", std::string());
    const std::string current = vm_state(env, node, vmid);
    if (action == "start") {
      if (current == "running") {
        record["state"] = "running";
      } else if (current == "paused" || current == "saved") {
        vm_action(env, node, vmid, "resume");
        record["state"] = vm_state(env, node, vmid);
      } else {
        vm_action(env, node, vmid, "start");
        record["state"] = vm_state(env, node, vmid);
      }
    } else if (action == "pause") {
      if (current != "running") {
        fail(ErrorCode::Conflict, "The PVE VM is not running",
             {{"ref", ref}, {"state", current}});
      }
      vm_action(env, node, vmid, "suspend");
      record["state"] = vm_state(env, node, vmid);
    } else if (action == "resume") {
      if (current == "paused" || current == "saved") {
        vm_action(env, node, vmid, "resume");
      } else if (current == "off") {
        vm_action(env, node, vmid, "start");
      } else if (current != "running") {
        fail(ErrorCode::Conflict, "The PVE VM cannot be resumed from state " + current,
             {{"ref", ref}, {"state", current}});
      }
      record["state"] = vm_state(env, node, vmid);
    } else if (action == "shutdown") {
      if (current == "running" || current == "paused") {
        vm_action(env, node, vmid, "shutdown");
      }
      record["state"] = vm_state(env, node, vmid);
    } else if (action == "stop" || action == "force-stop") {
      if (current == "running" || current == "paused") {
        vm_action(env, node, vmid, "stop");
      }
      record["state"] = vm_state(env, node, vmid);
    } else {
      fail(ErrorCode::InvalidArgument, "Unsupported PVE power action: " + action,
           {{"action", action}});
    }
    save_record(env, ref, record);
  }

  VmRuntimeState state(const BackendEnv& env, const std::string& ref) override {
    Json record = load_record(env, ref);
    const std::string next = vm_state(env, record.value("node", std::string()),
                                      record.value("vmid", std::string()));
    if (record.value("state", std::string()) != next) {
      record["state"] = next;
      save_record(env, ref, record);
    }
    VmRuntimeState runtime;
    runtime.state = next;
    runtime.detail = Json{{"ref", ref},
                          {"node", record.value("node", std::string())},
                          {"vmid", record.value("vmid", std::string())}};
    return runtime;
  }

  void configure(const BackendEnv& env, const std::string& ref,
                 const Json& changes) override {
    Json record = load_record(env, ref);
    const std::string node = record.value("node", std::string());
    const std::string vmid = record.value("vmid", std::string());
    if (vm_state(env, node, vmid) != "off") {
      fail(ErrorCode::Conflict, "Stop the PVE VM before configuring it",
           {{"ref", ref}, {"hint", "vmbridge vm stop " + ref}});
    }
    Json params = Json::object();
    for (const auto& [key, value] : changes.items()) {
      if (key == "name" && value.is_string()) {
        params["name"] = value;
        record["name"] = value;
      } else if (key == "cpu" && value.is_number_integer()) {
        if (value.get<int>() <= 0) {
          fail(ErrorCode::InvalidArgument, "cpu must be positive",
               {{"cpu", value.get<int>()}});
        }
        params["cores"] = value;
        record["cpu"] = value;
      } else if (key == "mem_mb" && value.is_number_integer()) {
        if (value.get<int>() < 128) {
          fail(ErrorCode::InvalidArgument, "mem_mb must be at least 128",
               {{"mem_mb", value.get<int>()}});
        }
        params["memory"] = value;
        record["mem_mb"] = value;
      } else if (key == "disk_gb" && value.is_number_integer()) {
        const int requested = value.get<int>();
        const int old = record.value("disk_gb", 0);
        if (requested <= 0) {
          fail(ErrorCode::InvalidArgument, "disk_gb must be positive",
               {{"disk_gb", requested}});
        }
        if (requested < old) {
          fail(ErrorCode::BackendUnsupported, "PVE disks can grow but not shrink",
               {{"current_gb", old}, {"requested_gb", requested}});
        }
        if (requested > old) {
          const Json data = pve_call(env, "POST", "/nodes/" + url_encode(node) + "/qemu/" +
                                                     vmid + "/resize",
                                     Json{{"disk", record.value("disk_key", std::string("scsi0"))},
                                          {"size", std::to_string(requested) + "G"}});
          wait_task(env, node, task_from(data), 300000);
        }
        record["disk_gb"] = requested;
      } else if (key == "net" && value.is_string()) {
        const std::string net = value.get<std::string>() == "none" ? "none" : "nat";
        params["net0"] = net == "none" ? "" :
                         "virtio,bridge=" + load_config(env).bridge;
        record["net"] = net;
      } else {
        fail(ErrorCode::BackendUnsupported,
             "PVE backend cannot change '" + key + "'",
             {{"backend", id()}, {"option", key}});
      }
    }
    if (!params.empty()) {
      (void)pve_call(env, "PUT", "/nodes/" + url_encode(node) + "/qemu/" + vmid +
                                    "/config", params);
    }
    save_record(env, ref, record);
  }

  // -- snapshots ----------------------------------------------------------
  // PVE qemu snapshot API: GET/POST /snapshot, POST /snapshot/<name>/rollback
  // and DELETE /snapshot/<name>. Asynchronous operations return a UPID, which
  // wait_task follows exactly like start/stop/resize.
  SnapshotInfo snapshot_create(const BackendEnv& env, const std::string& ref,
                               const std::string& name,
                               const std::string& description) override {
    require_valid_snapshot_name(name);
    Json record = load_record(env, ref);
    const std::string node = record.value("node", std::string());
    const std::string vmid = record.value("vmid", std::string());
    const std::string current = vm_state(env, node, vmid);
    const std::vector<SnapshotInfo> existing = list_pve_snapshots(env, record);
    if (find_snapshot(existing, name) != nullptr) {
      fail(ErrorCode::AlreadyExists, "Snapshot already exists: " + name,
           {{"name", name}, {"ref", ref}, {"vmid", vmid}});
    }
    Json params = Json::object();
    params["snapname"] = name;
    if (!description.empty()) params["description"] = description;
    params["vmstate"] = (current == "running" || current == "paused") ? 1 : 0;
    const Json data = pve_call(env, "POST", snapshot_path(record), params);
    wait_task(env, node, task_from(data), 300000);

    Json metadata =
        record.contains("snapshots") && record["snapshots"].is_object()
            ? record["snapshots"]
            : Json::object();
    const std::string created_at = text::now_iso8601();
    metadata[name] = Json{{"description", description},
                          {"created_at", created_at},
                          {"state", current}};
    record["snapshots"] = metadata;
    save_record(env, ref, record);

    SnapshotInfo info;
    info.name = name;
    info.description = description;
    info.created_at = created_at;
    info.state = current;
    info.extra["vmid"] = vmid;
    return info;
  }

  std::vector<SnapshotInfo> snapshot_list(const BackendEnv& env,
                                          const std::string& ref) override {
    const Json record = load_record(env, ref);
    return list_pve_snapshots(env, record);
  }

  SnapshotInfo snapshot_restore(const BackendEnv& env, const std::string& ref,
                                const std::string& name) override {
    require_valid_snapshot_name(name);
    const Json record = load_record(env, ref);
    const std::string node = record.value("node", std::string());
    const std::string vmid = record.value("vmid", std::string());
    const std::vector<SnapshotInfo> snapshots = list_pve_snapshots(env, record);
    const SnapshotInfo* found = find_snapshot(snapshots, name);
    if (found == nullptr) {
      fail(ErrorCode::NotFound, "Snapshot not found: " + name,
           {{"name", name}, {"ref", ref}, {"vmid", vmid}});
    }
    const SnapshotInfo info = *found;
    const Json data = pve_call(env, "POST",
                               snapshot_path(record) + "/" + url_encode(name) + "/rollback",
                               Json::object());
    wait_task(env, node, task_from(data), 300000);
    (void)state(env, ref);
    return info;
  }

  void snapshot_delete(const BackendEnv& env, const std::string& ref,
                       const std::string& name) override {
    require_valid_snapshot_name(name);
    Json record = load_record(env, ref);
    const std::string node = record.value("node", std::string());
    const std::string vmid = record.value("vmid", std::string());
    const std::vector<SnapshotInfo> snapshots = list_pve_snapshots(env, record);
    if (find_snapshot(snapshots, name) == nullptr) {
      fail(ErrorCode::NotFound, "Snapshot not found: " + name,
           {{"name", name}, {"ref", ref}, {"vmid", vmid}});
    }
    const Json data = pve_call(env, "DELETE",
                               snapshot_path(record) + "/" + url_encode(name),
                               Json::object());
    wait_task(env, node, task_from(data), 300000);
    if (record.contains("snapshots") && record["snapshots"].is_object() &&
        record["snapshots"].contains(name)) {
      record["snapshots"].erase(name);
      save_record(env, ref, record);
    }
  }

  std::string create_child_disk(const BackendEnv& env, const std::string& parent_path,
                                const std::string& child_path) override {
    (void)child_path;
    const PveConfig config = load_config(env);
    std::string reason;
    if (!available(&reason)) {
      fail(ErrorCode::BackendUnavailable, "PVE is not available: " + reason,
           {{"backend", id()}, {"reason", reason}, {"available", false}});
    }
    std::string extension = path_from_utf8(parent_path).extension().string();
    extension = text::to_lower(extension);
    if (extension == ".img") extension = ".raw";
    if (extension != ".qcow2" && extension != ".vmdk" && extension != ".raw") {
      fail(ErrorCode::BackendUnsupported,
           "PVE import supports qcow2, vmdk and raw disk images; this preset has "
           "extension '" + extension + "' and cannot be uploaded",
           {{"backend", id()}, {"parent", parent_path}, {"extension", extension}});
    }
    const std::string node = resolve_node(env, config, Json::object());
    const std::string filename = "vmbridge-" + text::new_id(16) + extension;
    const Json upload = pve_upload_file(env, node, config.import_storage, "import",
                                        filename, parent_path);
    std::string volume = config.import_storage + ":import/" + filename;
    try {
      wait_task(env, node, task_from(upload), 1800000);
      // PVE normally keeps the safe upload filename. Look it up through the
      // storage content API in case the server normalized or shortened it.
      const Json content = pve_call(
          env, "GET", "/nodes/" + url_encode(node) + "/storage/" +
                          url_encode(config.import_storage) + "/content",
          Json{{"content", "import"}});
      if (content.is_array()) {
        for (const auto& entry : content) {
          if (!entry.is_object()) continue;
          const std::string volid = entry.value("volid", std::string());
          if (volid == volume) break;
          if (volid.size() > filename.size() &&
              volid.compare(volid.size() - filename.size(), filename.size(), filename) ==
                  0 &&
              volid.rfind(config.import_storage + ":import/", 0) == 0) {
            volume = volid;
            break;
          }
        }
      }
    } catch (...) {
      remove_import_volume(env, node, config, volume);
      throw;
    }
    return volume;
  }

  bool supports_screen() const override { return true; }

  rfb::ScreenFrame screenshot(const BackendEnv& env, const std::string& ref) override {
    const Json record = load_record(env, ref);
    if (vm_state(env, record.value("node", std::string()), record.value("vmid", std::string())) !=
        "running") {
      fail(ErrorCode::Conflict, "The PVE VM is not running", {{"ref", ref}});
    }
    rfb::Client client;
    try {
      client.attach(open_vnc(env, record));
      client.handshake();
      const rfb::ScreenFrame frame = client.capture();
      client.close();
      return frame;
    } catch (...) {
      client.close();
      throw;
    }
  }

  void send_input(const BackendEnv& env, const std::string& ref,
                  const InputEvent& event) override {
    const Json record = load_record(env, ref);
    if (vm_state(env, record.value("node", std::string()), record.value("vmid", std::string())) !=
        "running") {
      fail(ErrorCode::Conflict, "The PVE VM is not running", {{"ref", ref}});
    }
    rfb::Client client;
    try {
      client.attach(open_vnc(env, record));
      client.handshake();
      vnc::send_event(client, event);
      client.close();
    } catch (...) {
      client.close();
      throw;
    }
  }

  Json connect_info(const BackendEnv& env, const std::string& ref) override {
    const Json record = load_record(env, ref);
    const PveConfig config = load_config(env);
    const std::string node = record.value("node", std::string());
    const std::string vmid = record.value("vmid", std::string());
    bool running = false;
    try {
      running = vm_state(env, node, vmid) == "running";
    } catch (const Error&) {
      running = false;
    }
    const std::string base = endpoint_url(config);
    Json out = Json::object();
    out["kind"] = "novnc";
    out["address"] = base;
    out["url"] = base + "/?console=kvm&novnc=1&vmid=" + url_encode(vmid) +
                 "&node=" + url_encode(node) + "&resize=off";
    out["one_time_credential"] = Json(nullptr);
    out["vncticket"] = Json(nullptr);
    out["port"] = Json(nullptr);
    out["password"] = Json(nullptr);
    out["websocket_url"] = Json(nullptr);
    out["expires_at"] = Json(nullptr);
    out["running"] = running;
    if (running) {
      const Json proxy = pve_call(
          env, "POST", "/nodes/" + url_encode(node) + "/qemu/" + vmid + "/vncproxy",
          Json{{"websocket", 1}});
      const std::string ticket = proxy.value("ticket", std::string());
      const int port = proxy.value("port", 0);
      if (ticket.empty() || port < 1 || port > 65535) {
        fail(ErrorCode::BackendError, "PVE did not return a VNC proxy ticket/port",
             {{"node", node}, {"vmid", vmid}});
      }
      out["one_time_credential"] = ticket;
      out["vncticket"] = ticket;
      out["port"] = port;
      if (proxy.contains("password") && proxy["password"].is_string() &&
          !proxy["password"].get<std::string>().empty()) {
        out["password"] = proxy["password"];
      }
      out["websocket_url"] = vncwebsocket_url(config, ticket, node, vmid, port);
    }
    out["note"] =
        "Open url in a browser after signing in to the Proxmox VE web UI; the API "
        "token is not a browser cookie. websocket_url is the PVE API vncwebsocket "
        "endpoint carrying the short-lived vncproxy ticket (vncticket) and port; a "
        "browser/noVNC WebSocket still needs an authenticated PVE web session and the "
        "ticket is not a replacement for login. Treat one_time_credential, vncticket "
        "and password as sensitive; expires_at is not reported by PVE (null).";
    if (!running) {
      out["note"] = out["note"].get<std::string>() +
                    " No vncproxy ticket/websocket_url was requested because the VM "
                    "is not running or its state could not be read.";
    }
    return out;
  }
};

}  // namespace

std::unique_ptr<Backend> make_pve_backend() {
  return std::make_unique<PveBackend>();
}

}  // namespace vmb
