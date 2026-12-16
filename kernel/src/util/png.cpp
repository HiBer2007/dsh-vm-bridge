// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "util/png.hpp"

#include <windows.h>
#include <objbase.h>
#include <wincodec.h>

#include <cstdio>
#include <filesystem>

#include "core/paths.hpp"
#include "util/error.hpp"

namespace vmb::png {

namespace {

// Minimal COM holder: MinGW has no WRL, and the kernel only needs Release.
template <typename T>
class ComPtr {
 public:
  ComPtr() = default;
  ~ComPtr() {
    if (ptr_ != nullptr) ptr_->Release();
  }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;

  T** put() { return &ptr_; }
  T* get() const { return ptr_; }
  T* operator->() const { return ptr_; }
  explicit operator bool() const { return ptr_ != nullptr; }

 private:
  T* ptr_ = nullptr;
};

// Balances CoInitializeEx. Declare this *before* any ComPtr: members are
// destroyed in reverse order, so the interfaces are always released while COM is
// still initialised. Releasing them after CoUninitialize crashes.
class ComScope {
 public:
  ComScope() {
    const HRESULT result = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    active_ = SUCCEEDED(result);
  }
  ~ComScope() {
    if (active_) ::CoUninitialize();
  }
  ComScope(const ComScope&) = delete;
  ComScope& operator=(const ComScope&) = delete;

 private:
  bool active_ = false;
};

void check(HRESULT result, const char* what) {
  if (FAILED(result)) {
    fail(ErrorCode::Internal, std::string("PNG encoding failed: ") + what,
         {{"step", what}, {"hresult", static_cast<std::int64_t>(result)}});
  }
}

// Opt-in tracing: the PNG path touches COM and cannot be stepped through from
// the test harness, so a failing step needs to be identifiable from the log.
void trace(const char* step) {
  if (::GetEnvironmentVariableW(L"VMBRIDGE_DEBUG_PNG", nullptr, 0) > 0) {
    std::fprintf(stderr, "[png] %s\n", step);
    std::fflush(stderr);
  }
}

}  // namespace

std::size_t write_png(const std::filesystem::path& path, const rfb::ScreenFrame& frame) {
  if (!frame.valid()) {
    fail(ErrorCode::InvalidArgument, "Cannot write an empty screen frame");
  }

  const ComScope com;
  trace("com");

  ComPtr<IWICImagingFactory> factory;
  check(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                           IID_IWICImagingFactory,
                           reinterpret_cast<void**>(factory.put())),
        "CoCreateInstance(IWICImagingFactory)");
  trace("factory");

  ComPtr<IWICStream> stream;
  check(factory->CreateStream(stream.put()), "CreateStream");
  check(stream->InitializeFromFilename(path.wstring().c_str(), GENERIC_WRITE),
        "InitializeFromFilename");
  trace("stream");

  ComPtr<IWICBitmapEncoder> encoder;
  check(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put()),
        "CreateEncoder(PNG)");
  check(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache), "encoder Initialize");
  trace("encoder");

  ComPtr<IWICBitmapFrameEncode> frame_encode;
  ComPtr<IPropertyBag2> properties;
  check(encoder->CreateNewFrame(frame_encode.put(), properties.put()), "CreateNewFrame");
  check(frame_encode->Initialize(properties.get()), "frame Initialize");
  trace("frame");

  check(frame_encode->SetSize(static_cast<UINT>(frame.width),
                              static_cast<UINT>(frame.height)),
        "SetSize");
  trace("size");

  WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
  check(frame_encode->SetPixelFormat(&format), "SetPixelFormat");
  trace("pixelformat");
  if (!(format == GUID_WICPixelFormat32bppBGRA)) {
    fail(ErrorCode::Internal, "PNG encoder rejected 32bpp BGRA input");
  }

  const UINT stride = static_cast<UINT>(frame.width) * 4;
  const UINT total = stride * static_cast<UINT>(frame.height);
  check(frame_encode->WritePixels(static_cast<UINT>(frame.height), stride, total,
                                  const_cast<BYTE*>(frame.pixels.data())),
        "WritePixels");
  trace("pixels");
  check(frame_encode->Commit(), "frame Commit");
  check(encoder->Commit(), "encoder Commit");
  trace("committed");

  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec) return 0;
  return static_cast<std::size_t>(size);
}

rfb::ScreenFrame read_png(const std::filesystem::path& path) {
  const ComScope com;
  ComPtr<IWICImagingFactory> factory;
  check(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                           IID_IWICImagingFactory,
                           reinterpret_cast<void**>(factory.put())),
        "CoCreateInstance(IWICImagingFactory)");

  ComPtr<IWICBitmapDecoder> decoder;
  check(factory->CreateDecoderFromFilename(path.wstring().c_str(), nullptr, GENERIC_READ,
                                           WICDecodeMetadataCacheOnLoad, decoder.put()),
        "CreateDecoderFromFilename");
  ComPtr<IWICBitmapFrameDecode> source;
  check(decoder->GetFrame(0, source.put()), "GetFrame");

  UINT width = 0;
  UINT height = 0;
  check(source->GetSize(&width, &height), "GetSize");
  if (width == 0 || height == 0 || width > 16384 || height > 16384) {
    fail(ErrorCode::BackendError, "Decoded PNG has an unsupported size",
         {{"width", width}, {"height", height}});
  }

  ComPtr<IWICFormatConverter> converter;
  check(factory->CreateFormatConverter(converter.put()), "CreateFormatConverter");
  check(converter->Initialize(source.get(), GUID_WICPixelFormat32bppBGRA,
                              WICBitmapDitherTypeNone, nullptr, 0.0,
                              WICBitmapPaletteTypeCustom),
        "FormatConverter Initialize");

  rfb::ScreenFrame frame;
  frame.width = static_cast<int>(width);
  frame.height = static_cast<int>(height);
  const UINT stride = width * 4;
  frame.pixels.resize(static_cast<std::size_t>(stride) * height);
  check(converter->CopyPixels(nullptr, stride, static_cast<UINT>(frame.pixels.size()),
                              frame.pixels.data()),
        "CopyPixels");
  return frame;
}

}  // namespace vmb::png
