// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "rfb/frame.hpp"

namespace vmb::rfb {

class Transport;

// Minimal RFB 3.8 client: enough to capture frames, stream updates and inject
// pointer/keyboard input. Encodings are limited to Raw on purpose — it is the
// one encoding every VNC server implements, and decoding correctness matters
// more here than bandwidth.
//
// Tests: rfb::TestServer speaks the server side in-process, so the whole
// handshake/update/input path is exercised without a hypervisor.
class Client {
 public:
  Client();
  ~Client();

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  void connect(const std::string& host, int port, int timeout_ms = 5000);
  // Uses an already-connected transport (for example WebSocket over HTTPS).
  void attach(std::unique_ptr<Transport> transport);
  bool connected() const;

  // Performs the protocol handshake and asks for a 32-bit true-colour format.
  void handshake();

  // Requests and decodes one full (non-incremental) framebuffer update.
  ScreenFrame capture();

  // Requests and decodes one incremental update (used for streaming).
  bool poll(ScreenFrame* frame);

  int width() const { return width_; }
  int height() const { return height_; }
  const std::string& desktop_name() const { return desktop_name_; }

  void pointer(int x, int y, std::uint8_t mask);
  void key(std::uint32_t keysym, bool down);
  void click(int x, int y, MouseButton button, bool double_click = false);
  void wheel(int x, int y, int steps);

  // Types ASCII text, inserting Shift for upper-case letters.
  void type_text(const std::string& ascii);

  // Sends a chord such as "ctrl+alt+del" or "ctrl+s".
  void send_combo(const std::string& combo);

  void close();

 private:
  void send_bytes(const void* data, std::size_t size);
  void recv_bytes(void* data, std::size_t size);
  std::uint32_t recv_u32();
  std::uint16_t recv_u16();
  void request_update(bool incremental);
  bool read_update(ScreenFrame* frame);
  void read_exact_rect(ScreenFrame* frame, int x, int y, int w, int h);

  struct Impl;
  std::unique_ptr<Impl> impl_;
  int width_ = 0;
  int height_ = 0;
  std::string desktop_name_;
};

}  // namespace vmb::rfb
