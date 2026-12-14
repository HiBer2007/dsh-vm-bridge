// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "util/error.hpp"

#include <utility>

namespace vmb {

const char* error_code_name(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::Ok: return "OK";
    case ErrorCode::InvalidArgument: return "INVALID_ARGUMENT";
    case ErrorCode::NotFound: return "NOT_FOUND";
    case ErrorCode::AlreadyExists: return "ALREADY_EXISTS";
    case ErrorCode::NoGrant: return "NO_GRANT";
    case ErrorCode::PermissionInsufficient: return "PERMISSION_INSUFFICIENT";
    case ErrorCode::BackendUnsupported: return "BACKEND_UNSUPPORTED";
    case ErrorCode::BackendError: return "BACKEND_ERROR";
    case ErrorCode::PresetRequiredFields: return "PRESET_REQUIRED_FIELDS";
    case ErrorCode::PresetInUse: return "PRESET_IN_USE";
    case ErrorCode::SandboxExpired: return "SANDBOX_EXPIRED";
    case ErrorCode::SandboxOnly: return "SANDBOX_ONLY";
    case ErrorCode::ReadOnlyViolation: return "READ_ONLY_VIOLATION";
    case ErrorCode::Conflict: return "CONFLICT";
    case ErrorCode::NotImplemented: return "NOT_IMPLEMENTED";
    case ErrorCode::Internal: return "INTERNAL";
  }
  return "INTERNAL";
}

Error::Error(ErrorCode code, std::string message, Json extra)
    : std::runtime_error(std::move(message)), code_(code), extra_(std::move(extra)) {}

void fail(ErrorCode code, std::string message, Json extra) {
  throw Error(code, std::move(message), std::move(extra));
}

}  // namespace vmb
