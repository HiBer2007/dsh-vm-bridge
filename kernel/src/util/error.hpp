// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <optional>
#include <stdexcept>
#include <string>

#include "util/json.hpp"

namespace vmb {

// Stable machine-readable error codes. The wire names never change; human
// messages are localized separately (see core/i18n).
enum class ErrorCode {
  Ok = 0,
  InvalidArgument,
  NotFound,
  AlreadyExists,
  NoGrant,
  PermissionInsufficient,
  ElevationDenied,
  ElevationFailed,
  BackendUnsupported,
  BackendError,
  BackendUnavailable,
  PresetRequiredFields,
  PresetInUse,
  PresetIntegrityFailed,
  SandboxExpired,
  SandboxOnly,
  ReadOnlyViolation,
  Conflict,
  NotImplemented,
  Internal,
};

// UPPER_SNAKE wire name of a code, e.g. "PERMISSION_INSUFFICIENT".
const char* error_code_name(ErrorCode code) noexcept;

// Inverse of error_code_name; nullopt for unknown names (used when relaying an
// elevated child process result).
std::optional<ErrorCode> error_code_from_name(const std::string& name) noexcept;

class Error : public std::runtime_error {
 public:
  explicit Error(ErrorCode code, std::string message, Json extra = Json::object());

  ErrorCode code() const noexcept { return code_; }
  const Json& extra() const noexcept { return extra_; }

 private:
  ErrorCode code_;
  Json extra_;
};

// Throws Error with the given code. Never returns.
[[noreturn]] void fail(ErrorCode code, std::string message, Json extra = Json::object());

}  // namespace vmb
