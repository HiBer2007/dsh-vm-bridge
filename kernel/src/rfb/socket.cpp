// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "rfb/socket.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <mutex>

#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb::rfb {

namespace {
std::once_flag g_winsock_once;
int g_winsock_error = 0;

void init_winsock() {
  WSADATA data{};
  g_winsock_error = ::WSAStartup(MAKEWORD(2, 2), &data);
}
}  // namespace

void ensure_winsock() {
  std::call_once(g_winsock_once, init_winsock);
  if (g_winsock_error != 0) {
    fail(ErrorCode::Internal, "Winsock could not be initialised",
         {{"error", g_winsock_error}});
  }
}

std::string socket_error_text(int code) {
  return "Winsock error " + std::to_string(code);
}

Socket::Socket() { handle_ = static_cast<std::uintptr_t>(INVALID_SOCKET); }

Socket::~Socket() { close(); }

void Socket::connect_to(const std::string& host, int port, int timeout_ms) {
  ensure_winsock();

  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;

  addrinfo* result = nullptr;
  const std::string service = std::to_string(port);
  const int resolved = ::getaddrinfo(host.c_str(), service.c_str(), &hints, &result);
  if (resolved != 0 || result == nullptr) {
    fail(ErrorCode::BackendError,
         "Cannot resolve the VNC endpoint " + host + ":" + service,
         {{"host", host}, {"port", port}, {"error", resolved}});
  }

  SOCKET socket_handle = INVALID_SOCKET;
  for (addrinfo* entry = result; entry != nullptr; entry = entry->ai_next) {
    socket_handle = ::socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
    if (socket_handle == INVALID_SOCKET) continue;

    // Non-blocking connect with a bounded wait, so a dead host cannot hang the CLI.
    u_long non_blocking = 1;
    ::ioctlsocket(socket_handle, FIONBIO, &non_blocking);
    const int rc =
        ::connect(socket_handle, entry->ai_addr, static_cast<int>(entry->ai_addrlen));
    if (rc == 0) {
      non_blocking = 0;
      ::ioctlsocket(socket_handle, FIONBIO, &non_blocking);
      break;
    }
    if (::WSAGetLastError() == WSAEWOULDBLOCK) {
      fd_set write_set;
      FD_ZERO(&write_set);
      FD_SET(socket_handle, &write_set);
      timeval timeout{};
      timeout.tv_sec = timeout_ms / 1000;
      timeout.tv_usec = (timeout_ms % 1000) * 1000;
      const int ready = ::select(0, nullptr, &write_set, nullptr, &timeout);
      if (ready > 0) {
        int so_error = 0;
        int length = sizeof(so_error);
        ::getsockopt(socket_handle, SOL_SOCKET, SO_ERROR,
                     reinterpret_cast<char*>(&so_error), &length);
        if (so_error == 0) {
          non_blocking = 0;
          ::ioctlsocket(socket_handle, FIONBIO, &non_blocking);
          break;
        }
      }
    }
    ::closesocket(socket_handle);
    socket_handle = INVALID_SOCKET;
  }
  ::freeaddrinfo(result);

  if (socket_handle == INVALID_SOCKET) {
    fail(ErrorCode::BackendError,
         "Cannot connect to the VNC endpoint " + host + ":" + service,
         {{"host", host}, {"port", port}});
  }

  int receive_timeout = timeout_ms;
  ::setsockopt(socket_handle, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&receive_timeout), sizeof(receive_timeout));
  ::setsockopt(socket_handle, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&receive_timeout), sizeof(receive_timeout));

  handle_ = static_cast<std::uintptr_t>(socket_handle);
}

void Socket::send_all(const void* data, std::size_t size) {
  if (!valid()) fail(ErrorCode::BackendError, "VNC socket is not connected");
  const auto* bytes = static_cast<const char*>(data);
  std::size_t sent = 0;
  while (sent < size) {
    const int chunk = static_cast<int>(
        std::min<std::size_t>(size - sent, static_cast<std::size_t>(1 << 20)));
    const int rc = ::send(static_cast<SOCKET>(handle_), bytes + sent, chunk, 0);
    if (rc == SOCKET_ERROR) {
      fail(ErrorCode::BackendError, "VNC send failed",
           {{"error", ::WSAGetLastError()}});
    }
    sent += static_cast<std::size_t>(rc);
  }
}

std::size_t Socket::recv_some(void* data, std::size_t size, int timeout_ms) {
  if (!valid()) fail(ErrorCode::BackendError, "VNC socket is not connected");
  fd_set read_set;
  FD_ZERO(&read_set);
  FD_SET(static_cast<SOCKET>(handle_), &read_set);
  timeval timeout{};
  timeout.tv_sec = timeout_ms / 1000;
  timeout.tv_usec = (timeout_ms % 1000) * 1000;
  const int ready = ::select(0, &read_set, nullptr, nullptr, &timeout);
  if (ready <= 0) return 0;

  const int rc = ::recv(static_cast<SOCKET>(handle_), static_cast<char*>(data),
                        static_cast<int>(size), 0);
  if (rc == 0) return 0;
  if (rc == SOCKET_ERROR) {
    fail(ErrorCode::BackendError, "VNC receive failed",
         {{"error", ::WSAGetLastError()}});
  }
  return static_cast<std::size_t>(rc);
}

void Socket::recv_all(void* data, std::size_t size) {
  auto* bytes = static_cast<char*>(data);
  std::size_t received = 0;
  while (received < size) {
    const int rc = ::recv(static_cast<SOCKET>(handle_), bytes + received,
                          static_cast<int>(size - received), 0);
    if (rc == 0) {
      fail(ErrorCode::BackendError, "VNC connection closed by the server");
    }
    if (rc == SOCKET_ERROR) {
      fail(ErrorCode::BackendError, "VNC receive failed",
           {{"error", ::WSAGetLastError()}});
    }
    received += static_cast<std::size_t>(rc);
  }
}

void Socket::close() {
  if (valid()) {
    ::shutdown(static_cast<SOCKET>(handle_), SD_BOTH);
    ::closesocket(static_cast<SOCKET>(handle_));
    handle_ = kInvalid;
  }
}

}  // namespace vmb::rfb
