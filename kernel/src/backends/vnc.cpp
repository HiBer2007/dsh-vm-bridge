// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
#include "backends/vnc.hpp"

#include <chrono>
#include <thread>

#include "rfb/client.hpp"
#include "rfb/keysym.hpp"
#include "util/error.hpp"

namespace vmb::vnc {

namespace {

template <typename Body>
void with_retry(int attempts, const char* what, Body body) {
  Error last(ErrorCode::BackendError, std::string("VNC ") + what + " failed");
  for (int attempt = 0; attempt < std::max(1, attempts); ++attempt) {
    try {
      body();
      return;
    } catch (const Error& error) {
      last = error;
      if (attempt + 1 < std::max(1, attempts)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
      }
    }
  }
  throw last;
}

}  // namespace

rfb::ScreenFrame capture(int port, int attempts, int timeout_ms) {
  rfb::ScreenFrame frame;
  with_retry(attempts, "capture", [&] {
    rfb::Client client;
    try {
      client.connect("127.0.0.1", port, timeout_ms);
      client.handshake();
      frame = client.capture();
      client.close();
    } catch (...) {
      client.close();
      throw;
    }
  });
  return frame;
}

void send_event(rfb::Client& client, const InputEvent& event) {
  switch (event.kind) {
    case InputEvent::Kind::Move:
      client.pointer(event.x, event.y, 0);
      break;
    case InputEvent::Kind::Click:
      client.click(event.x, event.y, event.button, event.double_click);
      break;
    case InputEvent::Kind::Wheel:
      client.wheel(event.x, event.y, event.dy != 0 ? event.dy : event.dx);
      break;
    case InputEvent::Kind::Text:
      client.type_text(event.text);
      break;
    case InputEvent::Kind::Key: {
      const auto keysym = rfb::keysym_for_name(event.key);
      if (!keysym.has_value()) {
        fail(ErrorCode::InvalidArgument, "Unknown key name: " + event.key,
             {{"key", event.key}});
      }
      client.key(*keysym, true);
      client.key(*keysym, false);
      break;
    }
    case InputEvent::Kind::Combo:
      client.send_combo(event.combo);
      break;
  }
}

void send_input(int port, const InputEvent& event, int attempts, int timeout_ms) {
  with_retry(attempts, "input", [&] {
    rfb::Client client;
    try {
      client.connect("127.0.0.1", port, timeout_ms);
      client.handshake();
      send_event(client, event);
      client.close();
    } catch (...) {
      client.close();
      throw;
    }
  });
}

Json connect_info(int port, bool running, const char* note) {
  Json out = Json::object();
  out["kind"] = "vnc";
  out["address"] = "127.0.0.1:" + std::to_string(port);
  out["url"] = "vnc://127.0.0.1:" + std::to_string(port);
  out["one_time_credential"] = Json(nullptr);
  out["expires_at"] = Json(nullptr);
  out["running"] = running;
  out["note"] = note;
  return out;
}

}  // namespace vmb::vnc
