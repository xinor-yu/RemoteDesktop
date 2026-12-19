// rdp/win32.h — single place that fixes Win32 include order and baseline macros.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

// winsock2.h MUST be included before windows.h
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objbase.h>

// Common Controls v6 (visual styles) for the native Win32 UI.
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' " \
                        "version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace rdp {

// Human readable HRESULT + Win32 error for logs. Never throws.
const char* HResultName(HRESULT hr);
// Last Win32/socket error as "code(name)".
char* FormatLastError(DWORD err);

template <typename T>
class ComPtr {
 public:
  ComPtr() = default;
  explicit ComPtr(T* p) : p_(p) {}
  ~ComPtr() { Reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;
  ComPtr(ComPtr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
  ComPtr& operator=(ComPtr&& o) noexcept {
    if (this != &o) { Reset(); p_ = o.p_; o.p_ = nullptr; }
    return *this;
  }
  T** Put() { Reset(); return &p_; }
  T* Get() const { return p_; }
  T* operator->() const { return p_; }
  explicit operator bool() const { return p_ != nullptr; }
  void Reset() {
    if (p_) { p_->Release(); p_ = nullptr; }
  }

 private:
  T* p_ = nullptr;
};

}  // namespace rdp
