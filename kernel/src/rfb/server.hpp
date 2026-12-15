// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "rfb/frame.hpp"

namespace vmb::rfb {

// In-process RFB 3.8 server used to verify the client and to give the mock
// backend a real screen without a hypervisor. It serves `make_test_frame()`
// updates and records the pointer/key events it receives.
class TestServer {
 public:
  TestServer(int width = 64, int height = 48, int frames_to_serve = 4,
             std::uint8_t seed = 0x5A);
  ~TestServer();

  TestServer(const TestServer&) = delete;
  TestServer& operator=(const TestServer&) = delete;

  // `requested_port` 0 lets the OS pick a port; a fixed port is used by the
  // fake-QEMU integration test which has to listen on QEMU's VNC display port.
  void start(int requested_port = 0);
  void stop();

  int port() const { return port_; }
  const std::string& desktop_name() const { return desktop_name_; }

  std::vector<PointerRecord> pointer_events() const;
  std::vector<KeyRecord> key_events() const;
  bool client_connected() const { return client_connected_; }

 private:
  void run();
  // Takes the raw handle as an integer so <winsock2.h> stays out of this header.
  void serve_client(std::uintptr_t socket_handle);

  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::thread thread_;
  std::atomic<bool> stopping_{false};
  std::atomic<bool> client_connected_{false};
  int port_ = 0;
  int width_ = 64;
  int height_ = 48;
  int frames_to_serve_ = 4;
  std::uint8_t seed_ = 0x5A;
  std::string desktop_name_ = "vmbridge-test";
};

}  // namespace vmb::rfb
