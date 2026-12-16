// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#pragma once

#include "agent/common.hpp"

namespace vmb::agent {

using QueryParams = std::vector<std::pair<std::string, std::string>>;

struct HttpRequest {
  std::string method;
  std::string target;
  std::string path;     // raw path without the query string
  std::string query;    // raw query string
  std::string version;
  std::map<std::string, std::string> headers;  // names lowercased
  bool has_content_length = false;
  std::uint64_t content_length = 0;
  bool expect_continue = false;
  std::string leftover;  // body bytes that arrived along with the headers
};

// ---- parsing helpers ------------------------------------------------------
std::string to_lower_ascii(std::string_view text);
std::string trim_ascii(std::string_view text);
bool iequals_ascii(std::string_view a, std::string_view b);
std::string url_decode(std::string_view text, bool plus_as_space, bool* ok);
QueryParams parse_query(std::string_view raw_query);
std::optional<std::string> query_get(const QueryParams& params, std::string_view name);

// ---- socket / response helpers -------------------------------------------
void send_all(SOCKET socket, const void* data, std::size_t size);
void send_json(SOCKET socket, int status, const Json& body);
void send_response(SOCKET socket, int status, const std::string& content_type,
                   std::string_view body, const Headers& extra_headers = {});
void send_error(SOCKET socket, int status, const std::string& code,
                const std::string& message, const Json& extra = Json::object(),
                const Headers& extra_headers = {});
const char* reason_phrase(int status);

// Reads exactly Content-Length bytes from a connection and turns wire failures
// into stable AgentError values. Handles Expect: 100-continue lazily, on the
// first body read, so handlers can validate the request before the client sends
// a large body.
class BodyReader {
 public:
  BodyReader(SOCKET socket, std::string leftover, std::uint64_t length,
             bool expect_continue);

  BodyReader(const BodyReader&) = delete;
  BodyReader& operator=(const BodyReader&) = delete;

  std::uint64_t remaining() const { return remaining_; }
  std::size_t read_some(char* destination, std::size_t capacity);
  std::string read_all(std::size_t limit);

 private:
  SOCKET socket_;
  std::string leftover_;
  std::size_t leftover_offset_ = 0;
  std::uint64_t remaining_ = 0;
  bool continue_pending_ = false;
  bool sent_continue_ = false;
};

// Parses JSON request bytes into an object or throws INVALID_JSON /
// INVALID_ARGUMENT with an HTTP 400 response.
Json parse_json_object(std::string_view body);

// True while the calling thread's console has not been asked to stop.
bool shutdown_requested();

// Reads headers (returns false for a clean EOF before a request starts), then
// dispatches one request and closes the connection. Never throws.
void handle_connection(SOCKET socket, const AgentContext& context);

}  // namespace vmb::agent
