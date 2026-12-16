// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <cstdint>
#include <string>

namespace vmb::rfb {

// Initialises Winsock once per process (idempotent, thread-safe).
void ensure_winsock();

// Byte-stream transport used by the RFB client. TCP is the default; the PVE
// backend attaches a WebSocket implementation instead.
class Transport {
 public:
  virtual ~Transport() = default;

  virtual void send_all(const void* data, std::size_t size) = 0;
  virtual void recv_all(void* data, std::size_t size) = 0;

  // Returns bytes received (0 = peer closed) with a bounded wait.
  virtual std::size_t recv_some(void* data, std::size_t size, int timeout_ms) = 0;

  virtual bool valid() const = 0;
  virtual void close() = 0;
};

// Thin TCP client socket. Keeps <winsock2.h> out of the public headers.
class Socket : public Transport {
 public:
  Socket();
  ~Socket();

  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;

  void connect_to(const std::string& host, int port, int timeout_ms);
  void send_all(const void* data, std::size_t size) override;
  void recv_all(void* data, std::size_t size) override;

  // Returns bytes received (0 = peer closed) with a bounded wait.
  std::size_t recv_some(void* data, std::size_t size, int timeout_ms) override;

  bool valid() const override { return handle_ != kInvalid; }
  void close() override;
  std::uintptr_t native() const { return handle_; }

 private:
  static constexpr std::uintptr_t kInvalid = static_cast<std::uintptr_t>(~0ull);
  std::uintptr_t handle_ = kInvalid;
};

std::string socket_error_text(int code);

}  // namespace vmb::rfb
