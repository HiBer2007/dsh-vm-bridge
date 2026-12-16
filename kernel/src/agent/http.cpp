// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#include "agent/http.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>

#include "agent/capture.hpp"
#include "agent/exec.hpp"
#include "agent/files.hpp"
#include "agent/input.hpp"

namespace vmb::agent {

// ---- small string helpers -------------------------------------------------

std::string to_lower_ascii(std::string_view text) {
  std::string out(text);
  for (auto& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

std::string trim_ascii(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
                         text[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                         text[end - 1] == '\r' || text[end - 1] == '\n')) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

bool iequals_ascii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

std::string url_decode(std::string_view text, bool plus_as_space, bool* ok) {
  const auto hex_value = [](char ch) -> int {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
  };
  std::string out;
  out.reserve(text.size());
  bool valid = true;
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char ch = text[i];
    if (plus_as_space && ch == '+') {
      out.push_back(' ');
      continue;
    }
    if (ch == '%') {
      if (i + 2 >= text.size()) {
        valid = false;
        break;
      }
      const int high = hex_value(text[i + 1]);
      const int low = hex_value(text[i + 2]);
      if (high < 0 || low < 0) {
        valid = false;
        break;
      }
      out.push_back(static_cast<char>((high << 4) | low));
      i += 2;
      continue;
    }
    out.push_back(ch);
  }
  if (ok != nullptr) *ok = valid;
  return out;
}

QueryParams parse_query(std::string_view raw_query) {
  QueryParams params;
  if (raw_query.empty()) return params;
  std::size_t start = 0;
  while (start <= raw_query.size()) {
    const std::size_t ampersand = raw_query.find('&', start);
    const std::string_view pair =
        raw_query.substr(start, ampersand == std::string_view::npos
                                    ? std::string_view::npos
                                    : ampersand - start);
    if (!pair.empty()) {
      const std::size_t equals = pair.find('=');
      const std::string_view raw_name = pair.substr(0, equals);
      const std::string_view raw_value =
          equals == std::string_view::npos ? std::string_view() : pair.substr(equals + 1);
      bool name_ok = true;
      bool value_ok = true;
      std::string name = url_decode(raw_name, true, &name_ok);
      std::string value = url_decode(raw_value, true, &value_ok);
      if (!name_ok || !value_ok) {
        fail_agent(400, "INVALID_QUERY", "Malformed percent-encoding in the query string");
      }
      params.emplace_back(std::move(name), std::move(value));
    }
    if (ampersand == std::string_view::npos) break;
    start = ampersand + 1;
  }
  return params;
}

std::optional<std::string> query_get(const QueryParams& params, std::string_view name) {
  for (const auto& [key, value] : params) {
    if (key == name) return value;
  }
  return std::nullopt;
}

Json parse_json_object(std::string_view body) {
  if (body.empty()) {
    fail_agent(400, "INVALID_JSON", "Request body must be a JSON object",
               {{"reason", "empty_body"}});
  }
  Json parsed = Json::parse(body.begin(), body.end(), nullptr, false);
  if (parsed.is_discarded()) {
    fail_agent(400, "INVALID_JSON", "Request body is not valid JSON");
  }
  if (!parsed.is_object()) {
    fail_agent(400, "INVALID_ARGUMENT", "Request body must be a JSON object");
  }
  return parsed;
}

// ---- HTTP response helpers ------------------------------------------------

const char* reason_phrase(int status) {
  switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 417: return "Expectation Failed";
    case 422: return "Unprocessable Entity";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    case 505: return "HTTP Version Not Supported";
    default: return "Error";
  }
}

void send_all(SOCKET socket, const void* data, std::size_t size) {
  const auto* bytes = static_cast<const char*>(data);
  std::size_t offset = 0;
  while (offset < size) {
    const int chunk = static_cast<int>(std::min<std::size_t>(size - offset, 1u << 20));
    const int sent = ::send(socket, bytes + offset, chunk, 0);
    if (sent == SOCKET_ERROR || sent <= 0) {
      fail_agent(400, "CONNECTION_ERROR", "Socket send failed",
                 {{"win32_error", static_cast<int>(::WSAGetLastError())}});
    }
    offset += static_cast<std::size_t>(sent);
  }
}

void send_response(SOCKET socket, int status, const std::string& content_type,
                   std::string_view body, const Headers& extra_headers) {
  std::string head;
  head.reserve(256 + body.size() / 8);
  head += "HTTP/1.1 ";
  head += std::to_string(status);
  head += " ";
  head += reason_phrase(status);
  head += "\r\nContent-Type: ";
  head += content_type;
  head += "\r\nContent-Length: ";
  head += std::to_string(body.size());
  head += "\r\nConnection: close\r\nCache-Control: no-store\r\n"
          "X-Content-Type-Options: nosniff\r\n";
  for (const auto& [name, value] : extra_headers) {
    head += name;
    head += ": ";
    head += value;
    head += "\r\n";
  }
  head += "\r\n";
  send_all(socket, head.data(), head.size());
  if (!body.empty()) send_all(socket, body.data(), body.size());
}

void send_json(SOCKET socket, int status, const Json& body) {
  const std::string encoded = json_dump(body);
  send_response(socket, status, "application/json; charset=utf-8", encoded);
}

void send_error(SOCKET socket, int status, const std::string& code,
                const std::string& message, const Json& extra,
                const Headers& extra_headers) {
  Headers headers = extra_headers;
  if (status == 401) {
    const bool has_challenge =
        std::any_of(headers.begin(), headers.end(), [](const auto& header) {
          return iequals_ascii(header.first, "WWW-Authenticate");
        });
    if (!has_challenge) {
      headers.emplace_back("WWW-Authenticate", "Bearer realm=\"vmbr-agent\"");
    }
  }
  send_response(socket, status, "application/json; charset=utf-8",
                json_dump(make_error_json(code, message, extra)), headers);
}

// ---- request body reader --------------------------------------------------

BodyReader::BodyReader(SOCKET socket, std::string leftover, std::uint64_t length,
                       bool expect_continue)
    : socket_(socket),
      leftover_(std::move(leftover)),
      remaining_(length),
      continue_pending_(expect_continue && length > 0) {}

std::size_t BodyReader::read_some(char* destination, std::size_t capacity) {
  if (remaining_ == 0 || capacity == 0) return 0;
  if (leftover_offset_ < leftover_.size()) {
    const std::size_t available = leftover_.size() - leftover_offset_;
    const std::size_t amount = static_cast<std::size_t>(
        std::min<std::uint64_t>({capacity, available, remaining_}));
    std::memcpy(destination, leftover_.data() + leftover_offset_, amount);
    leftover_offset_ += amount;
    remaining_ -= amount;
    return amount;
  }
  if (continue_pending_ && !sent_continue_) {
    static constexpr char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
    send_all(socket_, kContinue, sizeof(kContinue) - 1);
    sent_continue_ = true;
    continue_pending_ = false;
  }
  const int wanted = static_cast<int>(
      std::min<std::uint64_t>({static_cast<std::uint64_t>(capacity), remaining_, 65536ull}));
  const int received = ::recv(socket_, destination, wanted, 0);
  if (received == 0) {
    fail_agent(400, "BAD_REQUEST",
               "Connection closed before the request body was complete",
               {{"remaining_bytes", remaining_}});
  }
  if (received == SOCKET_ERROR) {
    const int error = ::WSAGetLastError();
    if (error == WSAETIMEDOUT) {
      fail_agent(408, "REQUEST_TIMEOUT", "Timed out while reading the request body",
                 {{"remaining_bytes", remaining_}});
    }
    fail_agent(400, "BAD_REQUEST", "Failed to read the request body",
               {{"win32_error", error}, {"remaining_bytes", remaining_}});
  }
  remaining_ -= static_cast<std::uint64_t>(received);
  return static_cast<std::size_t>(received);
}

std::string BodyReader::read_all(std::size_t limit) {
  if (remaining_ > limit) {
    fail_agent(413, "PAYLOAD_TOO_LARGE", "Request body exceeds the endpoint limit",
               {{"content_length", remaining_}, {"limit_bytes", limit}});
  }
  std::string body;
  body.resize(static_cast<std::size_t>(remaining_));
  std::size_t offset = 0;
  while (remaining_ > 0) {
    const std::size_t got = read_some(body.data() + offset, body.size() - offset);
    if (got == 0) break;
    offset += got;
  }
  body.resize(offset);
  return body;
}

// ---- request parsing / routing --------------------------------------------

namespace {

bool read_request(SOCKET socket, HttpRequest& request) {
  std::string buffer;
  char chunk[4096];
  std::size_t header_end = std::string::npos;
  for (;;) {
    header_end = buffer.find("\r\n\r\n");
    if (header_end != std::string::npos) break;
    if (buffer.size() > kMaxHeaderBytes) {
      fail_agent(431, "HEADER_TOO_LARGE", "Request headers exceed the size limit",
                 {{"limit_bytes", kMaxHeaderBytes}});
    }
    const int received = ::recv(socket, chunk, static_cast<int>(sizeof(chunk)), 0);
    if (received == 0) {
      if (buffer.empty()) return false;
      fail_agent(400, "BAD_REQUEST",
                 "Connection closed before the request headers were complete");
    }
    if (received == SOCKET_ERROR) {
      const int error = ::WSAGetLastError();
      if (buffer.empty() && (error == WSAECONNRESET || error == WSAECONNABORTED ||
                             error == WSAENOTCONN)) {
        return false;
      }
      if (error == WSAETIMEDOUT) {
        fail_agent(408, "REQUEST_TIMEOUT", "Timed out while reading the request headers");
      }
      fail_agent(400, "BAD_REQUEST", "Failed to read the request headers",
                 {{"win32_error", error}});
    }
    buffer.append(chunk, static_cast<std::size_t>(received));
  }
  if (header_end > kMaxHeaderBytes) {
    fail_agent(431, "HEADER_TOO_LARGE", "Request headers exceed the size limit",
               {{"limit_bytes", kMaxHeaderBytes}});
  }
  const std::string block = buffer.substr(0, header_end);
  request.leftover = buffer.substr(header_end + 4);

  // Split the header block into lines.
  std::vector<std::string> lines;
  std::size_t start = 0;
  for (;;) {
    const std::size_t end = block.find("\r\n", start);
    if (end == std::string::npos) {
      lines.push_back(block.substr(start));
      break;
    }
    lines.push_back(block.substr(start, end - start));
    start = end + 2;
  }
  if (lines.empty() || lines[0].empty()) {
    fail_agent(400, "BAD_REQUEST", "Empty HTTP request line");
  }

  // Request line: METHOD SP request-target SP HTTP-version.
  const std::string& request_line = lines[0];
  if (request_line.find('\r') != std::string::npos ||
      request_line.find('\n') != std::string::npos) {
    fail_agent(400, "BAD_REQUEST", "Malformed HTTP request line");
  }
  const std::size_t first_space = request_line.find(' ');
  const std::size_t last_space = request_line.rfind(' ');
  if (first_space == std::string::npos || last_space == first_space) {
    fail_agent(400, "BAD_REQUEST", "Malformed HTTP request line");
  }
  request.method = request_line.substr(0, first_space);
  std::string target = request_line.substr(first_space + 1, last_space - first_space - 1);
  request.version = request_line.substr(last_space + 1);
  if (request.method.empty() || target.empty() || request.version.empty() ||
      target.find(' ') != std::string::npos) {
    fail_agent(400, "BAD_REQUEST", "Malformed HTTP request line");
  }
  for (const char ch : request.method) {
    if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z'))) {
      fail_agent(400, "BAD_REQUEST", "Malformed HTTP method");
    }
  }
  if (request.version != "HTTP/1.1" && request.version != "HTTP/1.0") {
    fail_agent(505, "HTTP_VERSION_NOT_SUPPORTED",
               "Only HTTP/1.0 and HTTP/1.1 are supported", {{"version", request.version}});
  }

  // Accept origin-form and absolute-form request targets.
  if (target.rfind("http://", 0) == 0 || target.rfind("https://", 0) == 0) {
    const std::size_t scheme = target.find("://");
    const std::size_t slash = target.find('/', scheme + 3);
    target = slash == std::string::npos ? "/" : target.substr(slash);
  }
  if (target.empty() || target[0] != '/') {
    fail_agent(400, "BAD_REQUEST", "The request target must be an origin-form path");
  }
  if (target.size() > 8192) {
    fail_agent(400, "BAD_REQUEST", "The request target is too long");
  }
  const std::size_t question = target.find('?');
  if (question == std::string::npos) {
    request.path = target;
    request.query.clear();
  } else {
    request.path = target.substr(0, question);
    request.query = target.substr(question + 1);
  }
  request.target = target;

  for (std::size_t i = 1; i < lines.size(); ++i) {
    const std::string& line = lines[i];
    if (line.empty()) continue;
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos || colon == 0) {
      fail_agent(400, "BAD_REQUEST", "Malformed HTTP header line");
    }
    const std::string name = to_lower_ascii(trim_ascii(line.substr(0, colon)));
    if (name.empty() ||
        name.find_first_of(" \t\r\n") != std::string::npos) {
      fail_agent(400, "BAD_REQUEST", "Malformed HTTP header name");
    }
    const std::string value = trim_ascii(line.substr(colon + 1));
    if (name == "content-length") {
      if (value.empty() || value.size() > 19 ||
          !std::all_of(value.begin(), value.end(),
                       [](unsigned char c) { return c >= '0' && c <= '9'; })) {
        fail_agent(400, "BAD_REQUEST", "Invalid Content-Length header",
                   {{"header", "Content-Length"}});
      }
      std::uint64_t length = 0;
      for (const char digit : value) {
        const std::uint64_t next = length * 10 + static_cast<std::uint64_t>(digit - '0');
        if (next < length) {
          fail_agent(400, "BAD_REQUEST", "Content-Length is too large");
        }
        length = next;
      }
      if (request.has_content_length && request.content_length != length) {
        fail_agent(400, "BAD_REQUEST", "Conflicting Content-Length headers");
      }
      if (length > (1ull << 62)) {
        fail_agent(413, "PAYLOAD_TOO_LARGE", "Content-Length is too large");
      }
      request.has_content_length = true;
      request.content_length = length;
      request.headers[name] = value;
      continue;
    }
    if (name == "transfer-encoding") {
      const std::string lowered = to_lower_ascii(trim_ascii(value));
      if (lowered != "identity") {
        fail_agent(501, "UNSUPPORTED_TRANSFER_ENCODING",
                   "Chunked or other transfer encodings are not supported; send "
                   "Content-Length with the request body",
                   {{"transfer_encoding", value}});
      }
      request.headers[name] = value;
      continue;
    }
    if (name == "expect") {
      const std::string lowered = to_lower_ascii(trim_ascii(value));
      if (lowered == "100-continue") {
        request.expect_continue = true;
        request.headers[name] = value;
        continue;
      }
      fail_agent(417, "EXPECTATION_FAILED", "Unsupported Expect header value",
                 {{"expect", value}});
    }
    request.headers.emplace(name, value);
  }
  return true;
}

bool authorized(const HttpRequest& request, const std::string& token) {
  if (token.empty()) return false;
  if (const auto it = request.headers.find("authorization"); it != request.headers.end()) {
    std::string_view value = trim_ascii(it->second);
    if (value.size() >= 6 && iequals_ascii(value.substr(0, 6), "bearer")) {
      value.remove_prefix(6);
      while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
      }
      if (!value.empty() && constant_time_equal(value, token)) return true;
    }
  }
  if (const auto it = request.headers.find("x-vmbr-agent-token");
      it != request.headers.end()) {
    const std::string value = trim_ascii(it->second);
    if (!value.empty() && constant_time_equal(value, token)) return true;
  }
  return false;
}

void require_method(const HttpRequest& request, const std::string& allowed) {
  if (request.method != allowed) {
    throw AgentError(405, "METHOD_NOT_ALLOWED",
                     "Method not allowed for " + request.path + "; use " + allowed,
                     {{"method", request.method}, {"allowed", allowed}},
                     {{"Allow", allowed}});
  }
}

void require_body_length(const HttpRequest& request, std::uint64_t limit) {
  if (!request.has_content_length) {
    fail_agent(411, "LENGTH_REQUIRED",
               "A Content-Length header is required for this request");
  }
  if (request.content_length > limit) {
    fail_agent(413, "PAYLOAD_TOO_LARGE", "Request body exceeds the endpoint limit",
               {{"content_length", request.content_length}, {"limit_bytes", limit}});
  }
}

Json health_json(const AgentContext& context) {
  Json body = Json::object();
  body["ok"] = true;
  body["version"] = kAgentVersion;
  body["protocol"] = kProtocolVersion;
  body["user"] = current_user_name();
  body["session"] = current_session_id();
  body["pid"] = static_cast<std::uint64_t>(::GetCurrentProcessId());
  body["uptime_ms"] = static_cast<std::int64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - context.started_at)
          .count());
  return body;
}

Json info_json(const AgentContext& context) {
  Json body = Json::object();
  body["ok"] = true;
  body["version"] = kAgentVersion;
  body["protocol"] = kProtocolVersion;
  body["user"] = current_user_name();
  body["session"] = current_session_id();
  body["pid"] = static_cast<std::uint64_t>(::GetCurrentProcessId());

  Json screen = Json::object();
  screen["x"] = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
  screen["y"] = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
  screen["width"] = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
  screen["height"] = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
  body["screen"] = std::move(screen);
  body["base_dir"] = path_to_utf8(context.config.base_dir);
  body["bind"] = context.config.bind;
  body["port"] = context.config.port;

  Json limits = Json::object();
  limits["max_upload_bytes"] = context.config.max_upload_bytes;
  limits["max_json_body_bytes"] = kMaxJsonBodyBytes;
  limits["max_output_bytes_per_stream"] = kMaxOutputBytes;
  limits["default_exec_timeout_ms"] = kDefaultExecTimeoutMs;
  limits["max_exec_timeout_ms"] = kMaxExecTimeoutMs;
  body["limits"] = std::move(limits);

  body["capabilities"] = Json::array({"screen", "input", "exec", "upload", "download"});
  return body;
}

Json exec_endpoint(BodyReader& body, const AgentConfig& config) {
  const std::string raw = body.read_all(static_cast<std::size_t>(kMaxJsonBodyBytes));
  const Json parsed = parse_json_object(raw);
  return execute_command(parsed, config);
}

Json input_endpoint(BodyReader& body) {
  const std::string raw = body.read_all(static_cast<std::size_t>(kMaxJsonBodyBytes));
  const Json parsed = parse_json_object(raw);
  return perform_input(parsed);
}

}  // namespace

void handle_connection(SOCKET socket, const AgentContext& context) {
  try {
    HttpRequest request;
    if (!read_request(socket, request)) return;

    // /health (GET only) is the single unauthenticated probe. Everything else,
    // including unknown routes and wrong methods, requires the token first.
    if (request.method == "GET" && request.path == "/health") {
      send_json(socket, 200, health_json(context));
      return;
    }
    if (!authorized(request, context.config.token)) {
      throw AgentError(401, "UNAUTHORIZED", "Missing or invalid agent token", Json::object(),
                       {{"WWW-Authenticate", "Bearer realm=\"vmbr-agent\""}});
    }

    if (request.path == "/health") {
      require_method(request, "GET");
      send_json(socket, 200, health_json(context));
      return;
    }
    if (request.path == "/info") {
      require_method(request, "GET");
      send_json(socket, 200, info_json(context));
      return;
    }
    if (request.path == "/screen") {
      require_method(request, "GET");
      const ScreenPng png = capture_screen_png();
      Headers headers = {
          {"X-Vmbr-Agent-Width", std::to_string(png.width)},
          {"X-Vmbr-Agent-Height", std::to_string(png.height)},
          {"X-Vmbr-Agent-Origin-X", std::to_string(png.origin_x)},
          {"X-Vmbr-Agent-Origin-Y", std::to_string(png.origin_y)},
      };
      send_response(socket, 200, "image/png", png.bytes, headers);
      return;
    }
    if (request.path == "/input") {
      require_method(request, "POST");
      require_body_length(request, kMaxJsonBodyBytes);
      BodyReader body(socket, std::move(request.leftover), request.content_length,
                      request.expect_continue);
      send_json(socket, 200, input_endpoint(body));
      return;
    }
    if (request.path == "/exec") {
      require_method(request, "POST");
      require_body_length(request, kMaxJsonBodyBytes);
      BodyReader body(socket, std::move(request.leftover), request.content_length,
                      request.expect_continue);
      send_json(socket, 200, exec_endpoint(body, context.config));
      return;
    }
    if (request.path == "/upload") {
      require_method(request, "POST");
      require_body_length(request, context.config.max_upload_bytes);
      const QueryParams query = parse_query(request.query);
      BodyReader body(socket, std::move(request.leftover), request.content_length,
                      request.expect_continue);
      send_json(socket, 200, files::receive_upload(context.config, query, body));
      return;
    }
    if (request.path == "/download") {
      require_method(request, "GET");
      const QueryParams query = parse_query(request.query);
      files::send_download(socket, context.config, query);
      return;
    }
    fail_agent(404, "NOT_FOUND", "No such endpoint: " + request.path,
               {{"path", request.path}});
  } catch (const AgentError& error) {
    try {
      send_error(socket, error.status, error.code, error.what(), error.extra, error.headers);
    } catch (...) {
      // The peer disconnected; nothing else to do for this connection.
    }
  } catch (const std::exception& error) {
    try {
      send_error(socket, 500, "INTERNAL",
                 std::string("Internal agent error: ") + error.what());
    } catch (...) {
    }
  } catch (...) {
    try {
      send_error(socket, 500, "INTERNAL", "Unknown internal agent error");
    } catch (...) {
    }
  }
}

}  // namespace vmb::agent
