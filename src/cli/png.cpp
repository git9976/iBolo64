// SPDX-License-Identifier: GPL-3.0-or-later

#include "cli/png.h"

#include <windows.h>
#include <wincodec.h>

namespace idw::png {
namespace {

template <typename T>
struct Held {
  T* p = nullptr;
  ~Held() {
    if (p) p->Release();
  }
  T* operator->() const { return p; }
};

}  // namespace

bool write(const wchar_t* file, uint32_t width, uint32_t height, const void* pixels) {
  static const HRESULT ready = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(ready)) return false;
  Held<IWICImagingFactory> factory;
  Held<IWICStream> stream;
  Held<IWICBitmap> bitmap;
  Held<IWICBitmapEncoder> encoder;
  Held<IWICBitmapFrameEncode> frame;
  const UINT row = width * 4;
  WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
  return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                                    reinterpret_cast<void**>(&factory.p))) &&
         SUCCEEDED(factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppBGR, row, row * height,
                                                   static_cast<BYTE*>(const_cast<void*>(pixels)), &bitmap.p)) &&
         SUCCEEDED(factory->CreateStream(&stream.p)) && SUCCEEDED(stream->InitializeFromFilename(file, GENERIC_WRITE)) &&
         SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder.p)) &&
         SUCCEEDED(encoder->Initialize(stream.p, WICBitmapEncoderNoCache)) && SUCCEEDED(encoder->CreateNewFrame(&frame.p, nullptr)) &&
         SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->SetSize(width, height)) && SUCCEEDED(frame->SetPixelFormat(&format)) &&
         SUCCEEDED(frame->WriteSource(bitmap.p, nullptr)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

bool encode(uint32_t width, uint32_t height, const void* pixels, std::vector<uint8_t>* out) {
  static const HRESULT ready = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(ready) || !out) return false;
  Held<IWICImagingFactory> factory;
  Held<IStream> mem;
  Held<IWICBitmap> bitmap;
  Held<IWICBitmapEncoder> encoder;
  Held<IWICBitmapFrameEncode> frame;
  const UINT row = width * 4;
  WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                              reinterpret_cast<void**>(&factory.p))) ||
      FAILED(factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppBGR, row, row * height,
                                             static_cast<BYTE*>(const_cast<void*>(pixels)), &bitmap.p)) ||
      FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem.p)) ||
      FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder.p)) ||
      FAILED(encoder->Initialize(mem.p, WICBitmapEncoderNoCache)) ||
      FAILED(encoder->CreateNewFrame(&frame.p, nullptr)) ||
      FAILED(frame->Initialize(nullptr)) ||
      FAILED(frame->SetSize(width, height)) ||
      FAILED(frame->SetPixelFormat(&format)) ||
      FAILED(frame->WriteSource(bitmap.p, nullptr)) ||
      FAILED(frame->Commit()) ||
      FAILED(encoder->Commit())) {
    return false;
  }
  STATSTG stat{};
  if (FAILED(mem->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart > (64u << 20)) return false;
  const LARGE_INTEGER zero{};
  if (FAILED(mem->Seek(zero, STREAM_SEEK_SET, nullptr))) return false;
  out->resize(static_cast<size_t>(stat.cbSize.QuadPart));
  ULONG got = 0;
  return SUCCEEDED(mem->Read(out->data(), static_cast<ULONG>(out->size()), &got)) && got == out->size();
}

}  // namespace idw::png
