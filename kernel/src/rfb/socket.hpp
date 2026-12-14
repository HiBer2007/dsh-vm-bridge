// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <cstdint>
#include <string>

namespace vmb::rfb {

// Initialises Winsock once per process (idempotent, thread-safe).
void ensure_winsock();

// Thin TCP client socket. Keeps <winsock2.h> out of the public headers.
class Socket {
 public:
  Socket();
  ~Socket();

  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;

  void connect_to(const std::string& host, int port, int timeout_ms);
  void send_all(const void* data, std::size_t size);
  void recv_all(void* data, std::size_t size);

  // Returns bytes received (0 = peer closed) with a bounded wait.
  std::size_t recv_some(void* data, std::size_t size, int timeout_ms);

  bool valid() const { return handle_ != kInvalid; }
  void close();
  std::uintptr_t native() const { return handle_; }

 private:
  static constexpr std::uintptr_t kInvalid = static_cast<std::uintptr_t>(~0ull);
  std::uintptr_t handle_ = kInvalid;
};

std::string socket_error_text(int code);

}  // namespace vmb::rfb
