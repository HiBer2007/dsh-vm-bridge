// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
#include "util/net.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include "rfb/socket.hpp"
#include "util/error.hpp"

namespace vmb::net {

int pick_free_loopback_port(int first, int last) {
  rfb::ensure_winsock();
  for (int port = first; port <= last; ++port) {
    const SOCKET socket_handle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_handle == INVALID_SOCKET) continue;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<u_short>(port));
    const int bound = ::bind(socket_handle, reinterpret_cast<sockaddr*>(&address),
                             sizeof(address));
    ::closesocket(socket_handle);
    if (bound == 0) return port;
  }
  fail(ErrorCode::BackendError,
       "No free local TCP port in " + std::to_string(first) + ".." + std::to_string(last),
       {{"range", std::to_string(first) + "-" + std::to_string(last)}});
}

}  // namespace vmb::net
