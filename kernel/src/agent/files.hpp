// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#pragma once

#include "agent/common.hpp"
#include "agent/http.hpp"

namespace vmb::agent::files {

// POST /upload?path=...&overwrite=0|1 : streams the request body into the
// destination through a temporary file and reports {ok,path,bytes,overwritten}.
Json receive_upload(const AgentConfig& config, const QueryParams& query, BodyReader& body);

// GET /download?path=... : sends a raw application/octet-stream response.
// Throws AgentError before any response bytes are sent; a read error in the
// middle of a transfer simply ends the connection.
void send_download(SOCKET socket, const AgentConfig& config, const QueryParams& query);

// Resolves and validates a user-supplied path. Relative paths are resolved
// against base_dir and may not contain ".." or escape it; absolute paths are
// accepted anywhere on the machine. Throws INVALID_PATH / PATH_OUTSIDE_BASE.
std::filesystem::path resolve_path(const std::filesystem::path& base_dir,
                                   const std::string& raw_utf8);

}  // namespace vmb::agent::files
