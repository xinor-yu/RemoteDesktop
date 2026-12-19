// client/include/rdp_client/util.h — small Win32 helpers shared by the client modules.
//
// Rules honoured here:
//   * no exceptions cross module boundaries; failures are reported via bool + err
//   * strings are UTF-8 inside the client, UTF-16 only at the Win32 boundary
//   * every HANDLE/GDI object has a deterministic release path
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "rdp/win32.h"

namespace rdpc {

// Directory of the running executable, with no trailing backslash.
std::wstring ExeDir();

// Directory part of an absolute or relative path (no trailing backslash).
std::wstring DirName(const std::wstring& path);

// "a" + "\" + "b" (adds no separator when b is absolute).
std::wstring JoinPath(const std::wstring& a, const std::wstring& b);

// True for "C:\x", "\\server\share", "\x".
bool IsAbsolutePath(const std::wstring& p);

// Resolves a possibly relative path against the executable directory.
std::wstring ResolveFromExeDir(const std::wstring& p);

bool FileExists(const std::wstring& path);
uint64_t FileSize(const std::wstring& path);  // 0 when missing/unreadable

// Reads a whole file (bounded by maxBytes). Returns false and fills err on failure.
bool ReadFileBytes(const std::wstring& path, size_t maxBytes, std::string* out, std::string* err);

// Creates every missing directory in `dir`. True when it exists afterwards.
bool EnsureDirectory(const std::wstring& dir);

// Creates the parent directory of `filePath` when needed.
bool EnsureParentDirectory(const std::wstring& filePath);

// "10.0.26200" (RtlGetVersion, works on Windows 7 through 11).
std::string OsVersionString();

// "x64" / "x86".
const char* ArchString();

// NetBIOS computer name as UTF-8.
std::string HostName();

// Picks a non-loopback local IPv4 address for the loopback-proxy rewrite.
// RDPViewer is known not to connect to 127.0.0.1, so the invitation is rewritten
// to this address instead. Preference: same /24 as `preferPeer` (when it is an
// IPv4), then RFC1918 private ranges, then any non-link-local address.
// Returns "127.0.0.1" only when nothing better exists.
std::string PickLocalIPv4(const std::string& preferPeer);

// Forces the value into the PROTOCOL.md §3 clientName charset [A-Za-z0-9_.-]{1,32}.
std::string SanitizeClientName(const std::string& in, const char* fallback);

std::string ToLowerAscii(const std::string& s);
std::string TrimAscii(const std::string& s);

// std::to_string wrapper: keeps rdp::Fields().Add("k", Num(v)) unambiguous for
// every integer width (Fields only offers long long / unsigned long long).
std::string Num(long long v);
std::string NumU(unsigned long long v);

// "0x80004005 (E_FAIL)" for logs / diagnostics.
std::string FormatHr(HRESULT hr);

// Parses "host:port", "[v6]:port" or "host" (port left untouched when absent).
bool SplitHostPort(const std::string& text, std::string* host, uint16_t* port, std::string* err);

// Minimal console/stdout attachment for --diag modes (the UI build is
// /SUBSYSTEM:WINDOWS). Output first uses an inherited stdout handle (works with
// pipes/redirection), then the parent console, then a freshly allocated console.
class DiagConsole {
 public:
  ~DiagConsole();
  // Returns true when lines can be written somewhere (console or inherited pipe).
  bool Attach();
  // Writes one line (ignored when nothing is writable).
  void Line(const std::string& text) const;
  bool attached() const { return attached_; }

 private:
  bool attached_ = false;
  HANDLE out_ = INVALID_HANDLE_VALUE;
  bool ownsConsole_ = false;
};

// Captures a window (or its client area) with PrintWindow into a 32bpp BMP.
// `width`/`height` receive the captured pixel size. PW_RENDERFULLCONTENT is
// tried first (Windows 8.1+) and the call is retried without it on Windows 7.
bool SaveWindowToBmp(HWND hwnd, const std::wstring& path, bool clientOnly, int* width, int* height,
                     std::string* err);

// True when the HWND is a real, visible-or-not, non-minimised window with a size.
bool HasUsableWindowSize(HWND hwnd, int* width, int* height);

}  // namespace rdpc
