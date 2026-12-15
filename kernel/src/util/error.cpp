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
    case ErrorCode::ElevationDenied: return "ELEVATION_DENIED";
    case ErrorCode::ElevationFailed: return "ELEVATION_FAILED";
    case ErrorCode::BackendUnsupported: return "BACKEND_UNSUPPORTED";
    case ErrorCode::BackendError: return "BACKEND_ERROR";
    case ErrorCode::BackendUnavailable: return "BACKEND_UNAVAILABLE";
    case ErrorCode::PresetRequiredFields: return "PRESET_REQUIRED_FIELDS";
    case ErrorCode::PresetInUse: return "PRESET_IN_USE";
    case ErrorCode::PresetIntegrityFailed: return "PRESET_INTEGRITY_FAILED";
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

std::optional<ErrorCode> error_code_from_name(const std::string& name) noexcept {
  static const ErrorCode kAll[] = {
      ErrorCode::Ok,
      ErrorCode::InvalidArgument,
      ErrorCode::NotFound,
      ErrorCode::AlreadyExists,
      ErrorCode::NoGrant,
      ErrorCode::PermissionInsufficient,
      ErrorCode::ElevationDenied,
      ErrorCode::ElevationFailed,
      ErrorCode::BackendUnsupported,
      ErrorCode::BackendError,
      ErrorCode::BackendUnavailable,
      ErrorCode::PresetRequiredFields,
      ErrorCode::PresetInUse,
      ErrorCode::PresetIntegrityFailed,
      ErrorCode::SandboxExpired,
      ErrorCode::SandboxOnly,
      ErrorCode::ReadOnlyViolation,
      ErrorCode::Conflict,
      ErrorCode::NotImplemented,
      ErrorCode::Internal,
  };
  for (const ErrorCode code : kAll) {
    if (name == error_code_name(code)) return code;
  }
  return std::nullopt;
}

void fail(ErrorCode code, std::string message, Json extra) {
  throw Error(code, std::move(message), std::move(extra));
}

}  // namespace vmb
