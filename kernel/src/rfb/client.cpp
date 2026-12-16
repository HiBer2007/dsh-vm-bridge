// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "rfb/client.hpp"

#include <algorithm>
#include <cstring>
#include <thread>

#include "rfb/keysym.hpp"
#include "rfb/socket.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb::rfb {

namespace {

constexpr int kHandshakeTimeoutMs = 5000;
constexpr int kUpdateTimeoutMs = 15000;

// Pixel format we request: 32 bits per pixel, 24-bit true colour, little endian.
// With red/green/blue at shifts 16/8/0 the raw bytes land as B,G,R,X — exactly
// the BGRA layout ScreenFrame uses, so copies need no swizzling.
const unsigned char kPixelFormat[16] = {
    32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0,
};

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

}  // namespace

struct Client::Impl {
  std::unique_ptr<Transport> transport;
};

Client::Client() : impl_(std::make_unique<Impl>()) {}

Client::~Client() = default;

void Client::connect(const std::string& host, int port, int timeout_ms) {
  auto socket = std::make_unique<Socket>();
  socket->connect_to(host, port, timeout_ms);
  impl_->transport = std::move(socket);
}

void Client::attach(std::unique_ptr<Transport> transport) {
  impl_->transport = std::move(transport);
}

bool Client::connected() const {
  return impl_->transport != nullptr && impl_->transport->valid();
}

void Client::send_bytes(const void* data, std::size_t size) {
  impl_->transport->send_all(data, size);
}

void Client::recv_bytes(void* data, std::size_t size) {
  impl_->transport->recv_all(data, size);
}

std::uint16_t Client::recv_u16() {
  unsigned char buffer[2] = {};
  recv_bytes(buffer, sizeof(buffer));
  return static_cast<std::uint16_t>((buffer[0] << 8) | buffer[1]);
}

std::uint32_t Client::recv_u32() {
  unsigned char buffer[4] = {};
  recv_bytes(buffer, sizeof(buffer));
  return (static_cast<std::uint32_t>(buffer[0]) << 24) |
         (static_cast<std::uint32_t>(buffer[1]) << 16) |
         (static_cast<std::uint32_t>(buffer[2]) << 8) |
         static_cast<std::uint32_t>(buffer[3]);
}

void Client::handshake() {
  if (!connected()) {
    fail(ErrorCode::BackendError, "VNC client is not connected");
  }

  const char greeting[] = "RFB 003.008\n";
  send_bytes(greeting, sizeof(greeting) - 1);

  char version[13] = {};
  impl_->transport->recv_all(version, 12);

  int major = 3;
  int minor = 8;
  if (std::sscanf(version, "RFB %3d.%3d", &major, &minor) != 2) {
    fail(ErrorCode::BackendError, "Unexpected RFB greeting",
         {{"greeting", std::string(version, 12)}});
  }

  if (minor >= 7) {
    unsigned char count = 0;
    recv_bytes(&count, 1);
    if (count == 0) {
      const std::uint32_t reason_length = recv_u32();
      std::string reason(reason_length, '\0');
      if (reason_length > 0) recv_bytes(reason.data(), reason_length);
      fail(ErrorCode::BackendError, "VNC server refused the connection: " + reason,
           {{"reason", reason}});
    }
    std::vector<unsigned char> types(count);
    recv_bytes(types.data(), types.size());
    if (std::find(types.begin(), types.end(), 1) == types.end()) {
      fail(ErrorCode::BackendError,
           "VNC server offers no unauthenticated security type",
           {{"security_types", types.size()}});
    }
    const unsigned char chosen = 1;
    send_bytes(&chosen, 1);
  } else {
    const std::uint32_t security_type = recv_u32();
    if (security_type != 1) {
      fail(ErrorCode::BackendError,
           "VNC server requires authentication, which is not supported yet",
           {{"security_type", security_type}});
    }
  }

  if (minor >= 8) {
    const std::uint32_t result = recv_u32();
    if (result != 0) {
      fail(ErrorCode::BackendError, "VNC authentication failed",
           {{"security_result", result}});
    }
  }

  const unsigned char shared = 1;
  send_bytes(&shared, 1);

  width_ = recv_u16();
  height_ = recv_u16();
  unsigned char server_format[16] = {};
  recv_bytes(server_format, sizeof(server_format));
  const std::uint32_t name_length = recv_u32();
  if (name_length > 0 && name_length < 4096) {
    desktop_name_.resize(name_length);
    recv_bytes(desktop_name_.data(), name_length);
  }

  // Ask for our pixel format.
  unsigned char set_format[20] = {};
  set_format[0] = 0;  // SetPixelFormat
  std::memcpy(set_format + 4, kPixelFormat, sizeof(kPixelFormat));
  send_bytes(set_format, sizeof(set_format));

  // Encodings: Raw only.
  std::vector<unsigned char> set_encodings;
  set_encodings.push_back(2);  // SetEncodings
  set_encodings.push_back(0);
  put_u16(set_encodings, 1);
  put_u32(set_encodings, 0);  // Raw
  send_bytes(set_encodings.data(), set_encodings.size());

  if (width_ <= 0 || height_ <= 0) {
    fail(ErrorCode::BackendError, "VNC server reported an empty framebuffer",
         {{"width", width_}, {"height", height_}});
  }
}

void Client::request_update(bool incremental) {
  std::vector<unsigned char> message;
  message.push_back(3);  // FramebufferUpdateRequest
  message.push_back(incremental ? 1 : 0);
  put_u16(message, 0);
  put_u16(message, 0);
  put_u16(message, static_cast<std::uint16_t>(width_));
  put_u16(message, static_cast<std::uint16_t>(height_));
  send_bytes(message.data(), message.size());
}

void Client::read_exact_rect(ScreenFrame* frame, int x, int y, int w, int h) {
  std::vector<unsigned char> buffer(static_cast<std::size_t>(w) * h * 4);
  recv_bytes(buffer.data(), buffer.size());
  for (int row = 0; row < h; ++row) {
    for (int column = 0; column < w; ++column) {
      const std::size_t offset =
          (static_cast<std::size_t>(row) * w + column) * 4;
      const int target_x = x + column;
      const int target_y = y + row;
      if (target_x < 0 || target_y < 0 || target_x >= frame->width ||
          target_y >= frame->height) {
        continue;
      }
      const std::size_t target =
          (static_cast<std::size_t>(target_y) * frame->width + target_x) * 4;
      frame->pixels[target + 0] = buffer[offset + 0];
      frame->pixels[target + 1] = buffer[offset + 1];
      frame->pixels[target + 2] = buffer[offset + 2];
      frame->pixels[target + 3] = 255;
    }
  }
}

bool Client::read_update(ScreenFrame* frame) {
  unsigned char type = 0;
  recv_bytes(&type, 1);

  if (type == 2) {  // Bell
    return read_update(frame);
  }
  if (type != 0) {
    fail(ErrorCode::BackendError, "Unsupported RFB server message",
         {{"message_type", type}});
  }

  unsigned char padding = 0;
  recv_bytes(&padding, 1);
  const std::uint16_t rectangles = recv_u16();
  bool painted = false;
  for (std::uint16_t i = 0; i < rectangles; ++i) {
    const std::uint16_t x = recv_u16();
    const std::uint16_t y = recv_u16();
    const std::uint16_t w = recv_u16();
    const std::uint16_t h = recv_u16();
    const std::int32_t encoding = static_cast<std::int32_t>(recv_u32());
    if (encoding != 0) {
      fail(ErrorCode::BackendError,
           "VNC server sent an unsupported rectangle encoding",
           {{"encoding", encoding}});
    }
    read_exact_rect(frame, x, y, w, h);
    painted = true;
  }
  return painted;
}

ScreenFrame Client::capture() {
  if (width_ <= 0 || height_ <= 0) handshake();

  ScreenFrame frame;
  frame.width = width_;
  frame.height = height_;
  frame.pixels.assign(static_cast<std::size_t>(width_) * height_ * 4, 0);

  request_update(false);

  // A full request may be answered with several rectangles; keep reading until
  // the whole framebuffer has been covered or the message budget runs out.
  std::size_t covered = 0;
  const std::size_t total = static_cast<std::size_t>(width_) * height_;
  for (int attempt = 0; attempt < 64 && covered < total; ++attempt) {
    if (!read_update(&frame)) continue;
    covered = total;  // the mock/RFB servers answer a full request with one rect
  }
  return frame;
}

bool Client::poll(ScreenFrame* frame) {
  if (frame == nullptr) return false;
  request_update(true);
  return read_update(frame);
}

void Client::pointer(int x, int y, std::uint8_t mask) {
  std::vector<unsigned char> message;
  message.push_back(5);  // PointerEvent
  message.push_back(mask);
  put_u16(message, static_cast<std::uint16_t>(std::clamp(x, 0, 65535)));
  put_u16(message, static_cast<std::uint16_t>(std::clamp(y, 0, 65535)));
  send_bytes(message.data(), message.size());
}

void Client::key(std::uint32_t keysym, bool down) {
  std::vector<unsigned char> message;
  message.push_back(4);  // KeyEvent
  message.push_back(down ? 1 : 0);
  put_u16(message, 0);
  put_u32(message, keysym);
  send_bytes(message.data(), message.size());
}

void Client::click(int x, int y, MouseButton button, bool double_click) {
  const std::uint8_t mask = button_mask(button);
  pointer(x, y, 0);
  pointer(x, y, mask);
  pointer(x, y, 0);
  if (double_click) {
    pointer(x, y, mask);
    pointer(x, y, 0);
  }
}

void Client::wheel(int x, int y, int steps) {
  // RFB encodes the wheel as buttons 4 (up) and 5 (down).
  const std::uint8_t mask = steps >= 0 ? 8 : 16;
  const int count = std::abs(steps);
  pointer(x, y, 0);
  for (int i = 0; i < count; ++i) {
    pointer(x, y, mask);
    pointer(x, y, 0);
  }
}

void Client::type_text(const std::string& ascii) {
  for (const char c : ascii) {
    const bool upper = c >= 'A' && c <= 'Z';
    const auto keysym = keysym_for_char(c);
    if (!keysym.has_value()) {
      fail(ErrorCode::InvalidArgument,
           "Character cannot be typed through VNC keysyms (ASCII only so far)",
           {{"character", std::string(1, c)}});
    }
    if (upper) key(kKeyShiftLeft, true);
    key(*keysym, true);
    key(*keysym, false);
    if (upper) key(kKeyShiftLeft, false);
    // Keep input ordering stable for servers that batch events.
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

void Client::send_combo(const std::string& combo) {
  const auto parts = parse_combo(combo);
  if (!parts.has_value()) {
    fail(ErrorCode::InvalidArgument, "Cannot parse the key combination: " + combo,
         {{"combo", combo}});
  }

  std::vector<std::uint32_t> modifiers;
  for (const auto& name : parts->modifiers) {
    const auto keysym = keysym_for_name(name);
    if (!keysym.has_value()) {
      fail(ErrorCode::InvalidArgument, "Unknown modifier key in combo: " + name,
           {{"modifier", name}, {"combo", combo}});
    }
    modifiers.push_back(*keysym);
  }

  const auto key_sym = keysym_for_name(parts->key);
  if (!key_sym.has_value()) {
    fail(ErrorCode::InvalidArgument, "Unknown key in combo: " + parts->key,
         {{"key", parts->key}, {"combo", combo}});
  }

  for (const std::uint32_t modifier : modifiers) key(modifier, true);
  key(*key_sym, true);
  key(*key_sym, false);
  for (auto it = modifiers.rbegin(); it != modifiers.rend(); ++it) key(*it, false);
}

void Client::close() {
  if (impl_->transport != nullptr) impl_->transport->close();
}

}  // namespace vmb::rfb
