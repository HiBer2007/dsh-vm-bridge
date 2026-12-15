// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// Test double for qemu-system-x86_64.exe. It parses the flags the QEMU backend
// emits, serves a real RFB 3.8 screen on the requested VNC port (through the
// production TestServer) and a minimal QMP server on the requested QMP port.
// That lets the integration test exercise process handling, RFB capture/input
// and QMP pause/resume without a real QEMU installation.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "rfb/server.hpp"
#include "rfb/socket.hpp"
#include "util/json.hpp"
#include "util/text.hpp"

namespace {

void send_line(SOCKET socket, const std::string& line) {
  const std::string framed = line + "\r\n";
  ::send(socket, framed.data(), static_cast<int>(framed.size()), 0);
}

void serve_qmp(int port) {
  vmb::rfb::ensure_winsock();
  SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == INVALID_SOCKET) return;
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(static_cast<u_short>(port));
  if (::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) ==
          SOCKET_ERROR ||
      ::listen(listener, 4) == SOCKET_ERROR) {
    ::closesocket(listener);
    return;
  }
  for (;;) {
    SOCKET client = ::accept(listener, nullptr, nullptr);
    if (client == INVALID_SOCKET) continue;
    send_line(client, "{\"QMP\":{\"version\":{\"qemu\":{\"major\":11,\"minor\":1,\"micro\":0}},"
                      "\"capabilities\":[]}}");
    std::string buffer;
    char chunk[1024];
    bool open = true;
    while (open) {
      const int got = ::recv(client, chunk, sizeof(chunk), 0);
      if (got <= 0) break;
      buffer.append(chunk, static_cast<std::size_t>(got));
      for (;;) {
        const auto newline = buffer.find('\n');
        if (newline == std::string::npos) break;
        const std::string line =
            vmb::text::trim(buffer.substr(0, newline));
        buffer.erase(0, newline + 1);
        if (line.empty()) continue;
        std::string command;
        try {
          const vmb::Json payload = vmb::Json::parse(line);
          command = payload.value("execute", std::string());
        } catch (...) {
          send_line(client, "{\"error\":{\"desc\":\"invalid json\"}}");
          continue;
        }
        if (command == "qmp_capabilities" || command == "stop" || command == "cont" ||
            command == "system_powerdown") {
          send_line(client, "{\"return\":{}}");
        } else if (command == "quit") {
          send_line(client, "{\"return\":{}}");
          open = false;
          break;
        } else {
          send_line(client, "{\"error\":{\"desc\":\"fake qmp: unsupported command\"}}");
        }
      }
    }
    ::shutdown(client, SD_BOTH);
    ::closesocket(client);
  }
}

int vnc_port_from_display(const std::string& value) {
  const auto colon = value.rfind(':');
  if (colon == std::string::npos) return 0;
  try {
    return 5900 + std::stoi(value.substr(colon + 1));
  } catch (...) {
    return 0;
  }
}

int qmp_port_from_value(const std::string& value) {
  std::string spec = value;
  const auto comma = spec.find(',');
  if (comma != std::string::npos) spec = spec.substr(0, comma);
  const auto colon = spec.rfind(':');
  if (colon == std::string::npos) return 0;
  try {
    return std::stoi(spec.substr(colon + 1));
  } catch (...) {
    return 0;
  }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) args.push_back(vmb::text::to_utf8(argv[i]));
  if (args.size() == 1 && args[0] == "--version") {
    std::cout << "QEMU emulator version 11.1.0-fake\n";
    return 0;
  }

  int vnc_port = 0;
  int qmp_port = 0;
  for (std::size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == "-vnc") vnc_port = vnc_port_from_display(args[i + 1]);
    if (args[i] == "-qmp") qmp_port = qmp_port_from_value(args[i + 1]);
  }
  if (vnc_port <= 0) {
    std::cerr << "fake qemu-system: missing -vnc\n";
    return 2;
  }

  std::thread qmp_thread;
  if (qmp_port > 0) qmp_thread = std::thread([qmp_port] { serve_qmp(qmp_port); });
  qmp_thread.detach();

  if (qmp_port > 0) {
    // Give the QMP listener a moment so the first management command connects.
    ::Sleep(100);
  }

  try {
    vmb::rfb::TestServer server(320, 240, 1000, 0x42);
    server.start(vnc_port);
    for (;;) ::Sleep(200);
  } catch (const std::exception& error) {
    std::cerr << "fake qemu-system: " << error.what() << "\n";
    return 1;
  }
}
