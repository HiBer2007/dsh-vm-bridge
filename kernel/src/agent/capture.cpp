// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#include "agent/capture.hpp"

#include <cstring>
#include <fstream>
#include <system_error>

#include "util/error.hpp"
#include "util/png.hpp"

namespace vmb::agent {

namespace {

struct ScreenDc {
  HDC handle = nullptr;
  ~ScreenDc() {
    if (handle != nullptr) ::ReleaseDC(nullptr, handle);
  }
};

struct MemDc {
  HDC handle = nullptr;
  ~MemDc() {
    if (handle != nullptr) ::DeleteDC(handle);
  }
};

struct Bitmap {
  HBITMAP handle = nullptr;
  ~Bitmap() {
    if (handle != nullptr) ::DeleteObject(handle);
  }
};

struct SelectGuard {
  HDC dc = nullptr;
  HGDIOBJ previous = nullptr;
  ~SelectGuard() {
    if (dc != nullptr && previous != nullptr) ::SelectObject(dc, previous);
  }
};

struct TempPng {
  std::filesystem::path path;
  TempPng() = default;
  TempPng(const TempPng&) = delete;
  TempPng& operator=(const TempPng&) = delete;
  TempPng(TempPng&& other) noexcept : path(std::move(other.path)) {
    other.path.clear();
  }
  TempPng& operator=(TempPng&& other) noexcept {
    if (this != &other) {
      path = std::move(other.path);
      other.path.clear();
    }
    return *this;
  }
  ~TempPng() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove(path, ec);
    }
  }
};

TempPng make_temp_png() {
  TempPng temp;
  DWORD needed = ::GetTempPathW(0, nullptr);
  if (needed == 0) {
    fail_agent(500, "PNG_ENCODE_FAILED", "Cannot resolve the temporary directory",
               {{"win32_error", static_cast<int>(::GetLastError())}});
  }
  std::wstring directory(needed, L'\0');
  const DWORD written = ::GetTempPathW(needed, directory.data());
  if (written == 0 || written >= needed) {
    fail_agent(500, "PNG_ENCODE_FAILED", "Cannot resolve the temporary directory",
               {{"win32_error", static_cast<int>(::GetLastError())}});
  }
  directory.resize(written);
  wchar_t name[MAX_PATH] = {};
  if (::GetTempFileNameW(directory.c_str(), L"vma", 0, name) == 0) {
    fail_agent(500, "PNG_ENCODE_FAILED", "Cannot create a temporary PNG file",
               {{"win32_error", static_cast<int>(::GetLastError())}});
  }
  temp.path = std::filesystem::path(name);
  return temp;
}

}  // namespace

void enable_dpi_awareness() {
  // Available since Windows 10 1703; resolve dynamically so older systems still
  // fall back to system DPI awareness.
  using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
  const HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
  if (user32 != nullptr) {
    const auto set_context = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
        ::GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (set_context != nullptr &&
        set_context(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != 0) {
      return;
    }
  }
  ::SetProcessDPIAware();
}

ScreenPng capture_screen_png() {
  int origin_x = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
  int origin_y = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
  int width = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
  int height = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
  if (width <= 0 || height <= 0) {
    origin_x = 0;
    origin_y = 0;
    width = ::GetSystemMetrics(SM_CXSCREEN);
    height = ::GetSystemMetrics(SM_CYSCREEN);
  }
  if (width <= 0 || height <= 0) {
    fail_agent(503, "DESKTOP_UNAVAILABLE",
               "No interactive desktop is available for screen capture",
               {{"reason", "invalid_screen_metrics"},
                {"width", width},
                {"height", height}});
  }
  if (width > 32768 || height > 32768 ||
      static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) >
          64ull * 1024 * 1024) {
    fail_agent(503, "DESKTOP_UNAVAILABLE",
               "The reported desktop dimensions are too large to capture",
               {{"reason", "unsupported_screen_size"},
                {"width", width},
                {"height", height}});
  }

  ScreenDc screen;
  screen.handle = ::GetDC(nullptr);
  if (screen.handle == nullptr) {
    fail_agent(503, "DESKTOP_UNAVAILABLE",
               "Cannot access the interactive desktop (GetDC failed); the session "
               "may be locked, disconnected or running without a desktop",
               {{"reason", "dc_unavailable"},
                {"win32_error", static_cast<int>(::GetLastError())}});
  }

  MemDc memory;
  memory.handle = ::CreateCompatibleDC(screen.handle);
  if (memory.handle == nullptr) {
    fail_agent(503, "DESKTOP_UNAVAILABLE", "CreateCompatibleDC failed for screen capture",
               {{"reason", "memory_dc_unavailable"},
                {"win32_error", static_cast<int>(::GetLastError())}});
  }

  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  info.bmiHeader.biWidth = width;
  info.bmiHeader.biHeight = -height;  // top-down rows
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;

  void* bits = nullptr;
  Bitmap bitmap;
  bitmap.handle =
      ::CreateDIBSection(screen.handle, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (bitmap.handle == nullptr || bits == nullptr) {
    fail_agent(503, "DESKTOP_UNAVAILABLE", "CreateDIBSection failed for screen capture",
               {{"reason", "dib_unavailable"},
                {"win32_error", static_cast<int>(::GetLastError())}});
  }

  const HGDIOBJ previous = ::SelectObject(memory.handle, bitmap.handle);
  SelectGuard guard{memory.handle, previous == HGDI_ERROR ? nullptr : previous};

  // CAPTUREBLT includes layered windows in the capture.
  if (::BitBlt(memory.handle, 0, 0, width, height, screen.handle, origin_x, origin_y,
               SRCCOPY | CAPTUREBLT) == 0) {
    const DWORD error = ::GetLastError();
    fail_agent(503, "DESKTOP_UNAVAILABLE",
               "BitBlt failed for screen capture; the desktop may be locked or "
               "disconnected, or the session may be non-interactive",
               {{"reason", "bitblt_failed"}, {"win32_error", static_cast<int>(error)}});
  }

  rfb::ScreenFrame frame;
  frame.width = width;
  frame.height = height;
  const std::size_t total =
      static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4;
  frame.pixels.resize(total);
  std::memcpy(frame.pixels.data(), bits, total);

  // GDI leaves the alpha byte of an RGB DIB undefined (usually zero). Force it
  // opaque so the PNG is not rendered as fully transparent, and detect an
  // entirely black frame, which is what a locked/headless desktop produces.
  bool has_non_black_pixel = false;
  for (std::size_t i = 0; i < total; i += 4) {
    const std::uint8_t blue = frame.pixels[i];
    const std::uint8_t green = frame.pixels[i + 1];
    const std::uint8_t red = frame.pixels[i + 2];
    if (blue != 0 || green != 0 || red != 0) has_non_black_pixel = true;
    frame.pixels[i + 3] = 0xFF;
  }
  if (!has_non_black_pixel) {
    fail_agent(503, "DESKTOP_UNAVAILABLE",
               "The captured desktop frame is entirely black; the desktop may be "
               "locked, disconnected or not yet composited",
               {{"reason", "black_frame"}, {"width", width}, {"height", height}});
  }

  TempPng temp = make_temp_png();
  std::size_t written = 0;
  try {
    written = ::vmb::png::write_png(temp.path, frame);
  } catch (const ::vmb::Error& error) {
    fail_agent(500, "PNG_ENCODE_FAILED",
               std::string("PNG encoding failed: ") + error.what(),
               {{"width", width}, {"height", height}});
  }
  if (written == 0) {
    fail_agent(500, "PNG_ENCODE_FAILED", "PNG encoding produced no output",
               {{"width", width}, {"height", height}});
  }

  std::ifstream input(temp.path, std::ios::binary);
  if (!input) {
    fail_agent(500, "PNG_ENCODE_FAILED", "Cannot read the encoded PNG file",
               {{"win32_error", static_cast<int>(::GetLastError())}});
  }
  ScreenPng result;
  result.width = width;
  result.height = height;
  result.origin_x = origin_x;
  result.origin_y = origin_y;
  result.bytes.assign(std::istreambuf_iterator<char>(input),
                      std::istreambuf_iterator<char>());
  if (result.bytes.size() < 8 ||
      static_cast<unsigned char>(result.bytes[0]) != 0x89 ||
      result.bytes.compare(1, 3, "PNG") != 0) {
    fail_agent(500, "PNG_ENCODE_FAILED", "Encoded screenshot is not a valid PNG stream");
  }
  return result;
}

}  // namespace vmb::agent
