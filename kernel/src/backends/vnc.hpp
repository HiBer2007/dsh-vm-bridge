// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
#pragma once

#include "core/backends.hpp"
#include "rfb/frame.hpp"

namespace vmb::rfb {
class Client;
}

namespace vmb::vnc {

// RFB operations shared by the QEMU, VMware and VirtualBox backends. VNC is
// bound to loopback with no authentication. `attempts` covers the short window
// between the hypervisor process starting and its VNC listener accepting.
rfb::ScreenFrame capture(int port, int attempts = 1, int timeout_ms = 5000);

void send_input(int port, const InputEvent& event, int attempts = 1,
                int timeout_ms = 5000);

// Sends one input event over an already-handshaken client.
void send_event(rfb::Client& client, const InputEvent& event);

// Common `connect info` payload for a loopback VNC endpoint.
Json connect_info(int port, bool running, const char* note);

}  // namespace vmb::vnc
