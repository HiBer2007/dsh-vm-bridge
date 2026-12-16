// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "rfb/server.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <cstring>
#include <mutex>
#include <vector>

#include "rfb/socket.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb::rfb {

namespace {

void send_all(SOCKET socket, const void* data, std::size_t size) {
  const auto* bytes = static_cast<const char*>(data);
  std::size_t sent = 0;
  while (sent < size) {
    const int rc = ::send(socket, bytes + sent, static_cast<int>(size - sent), 0);
    if (rc == SOCKET_ERROR || rc == 0) {
      fail(ErrorCode::BackendError, "Test RFB server send failed");
    }
    sent += static_cast<std::size_t>(rc);
  }
}

// Returns false when the peer closed the connection.
bool recv_all(SOCKET socket, void* data, std::size_t size) {
  auto* bytes = static_cast<char*>(data);
  std::size_t received = 0;
  while (received < size) {
    const int rc = ::recv(socket, bytes + received, static_cast<int>(size - received), 0);
    if (rc == 0) return false;
    if (rc == SOCKET_ERROR) return false;
    received += static_cast<std::size_t>(rc);
  }
  return true;
}

void put_u16(std::vector<unsigned char>& out, std::uint16_t value) {
  out.push_back(static_cast<unsigned char>(value >> 8));
  out.push_back(static_cast<unsigned char>(value & 0xFF));
}

void put_u32(std::vector<unsigned char>& out, std::uint32_t value) {
  out.push_back(static_cast<unsigned char>((value >> 24) & 0xFF));
  out.push_back(static_cast<unsigned char>((value >> 16) & 0xFF));
  out.push_back(static_cast<unsigned char>((value >> 8) & 0xFF));
  out.push_back(static_cast<unsigned char>(value & 0xFF));
}

const unsigned char kPixelFormat[16] = {
    32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0,
};

}  // namespace

struct TestServer::Impl {
  SOCKET listen_socket = INVALID_SOCKET;
  SOCKET client_socket = INVALID_SOCKET;
  mutable std::mutex mutex;
  std::vector<PointerRecord> pointers;
  std::vector<KeyRecord> keys;
};

TestServer::TestServer(int width, int height, int frames_to_serve, std::uint8_t seed)
    : impl_(std::make_unique<Impl>()),
      width_(width),
      height_(height),
      frames_to_serve_(frames_to_serve),
      seed_(seed) {}

TestServer::~TestServer() { stop(); }

void TestServer::start(int requested_port) {
  ensure_winsock();

  impl_->listen_socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (impl_->listen_socket == INVALID_SOCKET) {
    fail(ErrorCode::Internal, "Test RFB server could not create a socket");
  }

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
  address.sin_port = ::htons(static_cast<u_short>(requested_port));
  if (::bind(impl_->listen_socket, reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) == SOCKET_ERROR) {
    fail(ErrorCode::Internal, "Test RFB server could not bind");
  }
  if (::listen(impl_->listen_socket, 1) == SOCKET_ERROR) {
    fail(ErrorCode::Internal, "Test RFB server could not listen");
  }

  int length = sizeof(address);
  if (::getsockname(impl_->listen_socket, reinterpret_cast<sockaddr*>(&address), &length) ==
      SOCKET_ERROR) {
    fail(ErrorCode::Internal, "Test RFB server could not read its port");
  }
  port_ = ::ntohs(address.sin_port);

  stopping_ = false;
  thread_ = std::thread([this] { run(); });
}

void TestServer::stop() {
  stopping_ = true;
  if (impl_->listen_socket != INVALID_SOCKET) {
    ::shutdown(impl_->listen_socket, SD_BOTH);
    ::closesocket(impl_->listen_socket);
    impl_->listen_socket = INVALID_SOCKET;
  }
  if (impl_->client_socket != INVALID_SOCKET) {
    ::shutdown(impl_->client_socket, SD_BOTH);
    ::closesocket(impl_->client_socket);
    impl_->client_socket = INVALID_SOCKET;
  }
  if (thread_.joinable()) thread_.join();
}

void TestServer::run() {
  while (!stopping_) {
    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(impl_->listen_socket, &read_set);
    timeval timeout{};
    timeout.tv_sec = 0;
    timeout.tv_usec = 100 * 1000;
    const int ready = ::select(0, &read_set, nullptr, nullptr, &timeout);
    if (stopping_) break;
    if (ready <= 0) continue;

    SOCKET client = ::accept(impl_->listen_socket, nullptr, nullptr);
    if (client == INVALID_SOCKET) {
      if (stopping_) break;
      continue;
    }
    impl_->client_socket = client;
    client_connected_ = true;

    try {
      serve_client(client);
    } catch (const Error&) {
      // A test server must never propagate: the client already saw the failure.
    } catch (...) {
    }

    ::shutdown(client, SD_BOTH);
    ::closesocket(client);
    impl_->client_socket = INVALID_SOCKET;
  }
}

void TestServer::serve_client(std::uintptr_t socket_handle) {
  const SOCKET socket = static_cast<SOCKET>(socket_handle);
  // Version handshake.
  const char greeting[] = "RFB 003.008\n";
  send_all(socket, greeting, sizeof(greeting) - 1);
  char client_version[13] = {};
  if (!recv_all(socket, client_version, 12)) return;

  // Security: offer None only.
  const unsigned char security_count = 1;
  const unsigned char security_none = 1;
  send_all(socket, &security_count, 1);
  send_all(socket, &security_none, 1);
  unsigned char chosen = 0;
  if (!recv_all(socket, &chosen, 1)) return;

  // SecurityResult: success.
  std::vector<unsigned char> ok;
  put_u32(ok, 0);
  send_all(socket, ok.data(), ok.size());

  // ClientInit.
  unsigned char shared = 0;
  if (!recv_all(socket, &shared, 1)) return;

  // ServerInit.
  std::vector<unsigned char> init;
  put_u16(init, static_cast<std::uint16_t>(width_));
  put_u16(init, static_cast<std::uint16_t>(height_));
  init.insert(init.end(), std::begin(kPixelFormat), std::end(kPixelFormat));
  put_u32(init, static_cast<std::uint32_t>(desktop_name_.size()));
  init.insert(init.end(), desktop_name_.begin(), desktop_name_.end());
  send_all(socket, init.data(), init.size());

  const ScreenFrame frame = make_test_frame(width_, height_, seed_);
  int frames_served = 0;

  while (!stopping_) {
    // Wait for a message with a bounded timeout so stop() stays responsive.
    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(socket, &read_set);
    timeval timeout{};
    timeout.tv_sec = 0;
    timeout.tv_usec = 200 * 1000;
    const int ready = ::select(0, &read_set, nullptr, nullptr, &timeout);
    if (stopping_) break;
    if (ready <= 0) continue;

    unsigned char type = 0;
    if (!recv_all(socket, &type, 1)) break;

    if (type == 3) {  // FramebufferUpdateRequest
      unsigned char body[9] = {};
      if (!recv_all(socket, body, sizeof(body))) break;
      ++frames_served;

      std::vector<unsigned char> update;
      update.push_back(0);  // FramebufferUpdate
      update.push_back(0);
      put_u16(update, 1);  // one rectangle
      put_u16(update, 0);
      put_u16(update, 0);
      put_u16(update, static_cast<std::uint16_t>(width_));
      put_u16(update, static_cast<std::uint16_t>(height_));
      put_u32(update, 0);  // Raw
      update.insert(update.end(), frame.pixels.begin(), frame.pixels.end());
      send_all(socket, update.data(), update.size());

      if (frames_to_serve_ > 0 && frames_served >= frames_to_serve_) {
        // Keep the connection open for input, but stop pushing frames.
      }
    } else if (type == 0) {  // SetPixelFormat: 3 pad + 16 bytes of format
      unsigned char body[19] = {};
      if (!recv_all(socket, body, sizeof(body))) break;
    } else if (type == 2) {  // SetEncodings: 1 pad + count + count*4
      unsigned char header[3] = {};
      if (!recv_all(socket, header, sizeof(header))) break;
      const std::uint16_t count =
          static_cast<std::uint16_t>((header[1] << 8) | header[2]);
      std::vector<unsigned char> encodings(static_cast<std::size_t>(count) * 4);
      if (!encodings.empty() && !recv_all(socket, encodings.data(), encodings.size())) break;
    } else if (type == 4) {  // KeyEvent
      unsigned char body[7] = {};
      if (!recv_all(socket, body, sizeof(body))) break;
      KeyRecord record;
      record.down = body[0] != 0;
      record.keysym = (static_cast<std::uint32_t>(body[3]) << 24) |
                      (static_cast<std::uint32_t>(body[4]) << 16) |
                      (static_cast<std::uint32_t>(body[5]) << 8) |
                      static_cast<std::uint32_t>(body[6]);
      const std::lock_guard<std::mutex> lock(impl_->mutex);
      impl_->keys.push_back(record);
    } else if (type == 5) {  // PointerEvent
      unsigned char body[5] = {};
      if (!recv_all(socket, body, sizeof(body))) break;
      PointerRecord record;
      record.mask = body[0];
      record.x = (body[1] << 8) | body[2];
      record.y = (body[3] << 8) | body[4];
      const std::lock_guard<std::mutex> lock(impl_->mutex);
      impl_->pointers.push_back(record);
    } else if (type == 6) {  // ClientCutText
      unsigned char header[7] = {};
      if (!recv_all(socket, header, sizeof(header))) break;
      const std::uint32_t length = (static_cast<std::uint32_t>(header[3]) << 24) |
                                   (static_cast<std::uint32_t>(header[4]) << 16) |
                                   (static_cast<std::uint32_t>(header[5]) << 8) |
                                   static_cast<std::uint32_t>(header[6]);
      std::vector<char> text(length, '\0');
      if (length > 0 && !recv_all(socket, text.data(), length)) break;
    } else {
      break;  // unexpected: close
    }
  }
}

std::vector<PointerRecord> TestServer::pointer_events() const {
  const std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->pointers;
}

std::vector<KeyRecord> TestServer::key_events() const {
  const std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->keys;
}

}  // namespace vmb::rfb
