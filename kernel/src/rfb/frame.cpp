// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "rfb/frame.hpp"

namespace vmb::rfb {

void ScreenFrame::set(int x, int y, std::uint8_t b, std::uint8_t g, std::uint8_t r,
                      std::uint8_t a) {
  if (x < 0 || y < 0 || x >= width || y >= height) return;
  const std::size_t offset = (static_cast<std::size_t>(y) * width + x) * 4;
  if (offset + 4 > pixels.size()) return;
  pixels[offset + 0] = b;
  pixels[offset + 1] = g;
  pixels[offset + 2] = r;
  pixels[offset + 3] = a;
}

void ScreenFrame::get(int x, int y, std::uint8_t* b, std::uint8_t* g, std::uint8_t* r,
                      std::uint8_t* a) const {
  const std::size_t offset = (static_cast<std::size_t>(y) * width + x) * 4;
  if (offset + 4 > pixels.size()) {
    if (b != nullptr) *b = 0;
    if (g != nullptr) *g = 0;
    if (r != nullptr) *r = 0;
    if (a != nullptr) *a = 0;
    return;
  }
  if (b != nullptr) *b = pixels[offset + 0];
  if (g != nullptr) *g = pixels[offset + 1];
  if (r != nullptr) *r = pixels[offset + 2];
  if (a != nullptr) *a = pixels[offset + 3];
}

ScreenFrame make_test_frame(int width, int height, std::uint8_t seed) {
  ScreenFrame frame;
  frame.width = width;
  frame.height = height;
  frame.pixels.assign(static_cast<std::size_t>(width) * height * 4, 0);

  const int last_x = width > 1 ? width - 1 : 1;
  const int last_y = height > 1 ? height - 1 : 1;
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const auto red = static_cast<std::uint8_t>((x * 255) / last_x);
      const auto green = static_cast<std::uint8_t>((y * 255) / last_y);
      // Mark the top-left corner so a consumer can tell the frame from noise.
      const bool corner = x < 2 && y < 2;
      frame.set(x, y, corner ? seed : static_cast<std::uint8_t>(seed ^ 0xFF), green, red);
    }
  }
  return frame;
}

std::uint8_t button_mask(MouseButton button) {
  return static_cast<std::uint8_t>(button);
}

}  // namespace vmb::rfb
