// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vmb::rfb {

// A decoded framebuffer frame: 32-bit BGRA, row-major, top-down.
struct ScreenFrame {
  int width = 0;
  int height = 0;
  std::vector<std::uint8_t> pixels;  // width * height * 4

  bool valid() const {
    return width > 0 && height > 0 &&
           pixels.size() == static_cast<std::size_t>(width) * height * 4;
  }

  // Offsets a pixel as BGRA.
  void set(int x, int y, std::uint8_t b, std::uint8_t g, std::uint8_t r,
           std::uint8_t a = 255);
  void get(int x, int y, std::uint8_t* b, std::uint8_t* g, std::uint8_t* r,
           std::uint8_t* a = nullptr) const;
};

// Deterministic test pattern shared by the test RFB server and the assertions
// that read it back: a red/green gradient with a blue channel derived from
// `seed`, so a frame can be traced to its source.
ScreenFrame make_test_frame(int width, int height, std::uint8_t seed);

// Mouse button bits as defined by the RFB PointerEvent mask.
enum class MouseButton { Left = 1, Middle = 2, Right = 4 };

std::uint8_t button_mask(MouseButton button);

// A pointer event as the server sees it (used by tests and the mock backend).
struct PointerRecord {
  int x = 0;
  int y = 0;
  std::uint8_t mask = 0;
};

// A key event as the server sees it: X11 keysym and press/release.
struct KeyRecord {
  std::uint32_t keysym = 0;
  bool down = false;
};

}  // namespace vmb::rfb
