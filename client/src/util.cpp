#include "rdp_client/util.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "rdp/net.h"
#include "rdp/paths.h"
#include "rdp/utf.h"

namespace rdpc {
namespace {

constexpr size_t kMaxPath = 32768;

bool GetExePath(std::wstring* out) {
  std::wstring buf(kMaxPath, L'\0');
  DWORD n = ::GetModuleFileNameW(nullptr, &buf[0], static_cast<DWORD>(buf.size()));
  if (n == 0 || n >= buf.size()) return false;
  buf.resize(n);
  *out = buf;
  return true;
}

// Writes a 32bpp BGRA top-down buffer as a bottom-up BMP (no third party libs).
bool WriteBmp32(const std::wstring& path, int width, int height, const std::vector<uint8_t>& bgra,
                std::string* err) {
  if (width <= 0 || height <= 0 || bgra.size() < static_cast<size_t>(width) * height * 4) {
    if (err) *err = "invalid bitmap dimensions";
    return false;
  }
  const uint32_t rowBytes = static_cast<uint32_t>(width) * 4;
  const uint32_t imageSize = rowBytes * static_cast<uint32_t>(height);
  BITMAPFILEHEADER fh = {};
  fh.bfType = 0x4D42;  // 'BM'
  fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
  fh.bfSize = fh.bfOffBits + imageSize;
  BITMAPINFOHEADER ih = {};
  ih.biSize = sizeof(ih);
  ih.biWidth = width;
  ih.biHeight = height;  // positive => bottom-up
  ih.biPlanes = 1;
  ih.biBitCount = 32;
  ih.biCompression = BI_RGB;
  ih.biSizeImage = imageSize;

  std::vector<uint8_t> out(static_cast<size_t>(fh.bfOffBits) + imageSize, 0);
  std::memcpy(out.data(), &fh, sizeof(fh));
  std::memcpy(out.data() + sizeof(fh), &ih, sizeof(ih));
  for (int y = 0; y < height; ++y) {
    std::memcpy(out.data() + fh.bfOffBits + static_cast<size_t>(height - 1 - y) * rowBytes,
                bgra.data() + static_cast<size_t>(y) * rowBytes, rowBytes);
  }

  HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    if (err) *err = "CreateFileW failed: " + std::to_string(::GetLastError());
    return false;
  }
  DWORD written = 0;
  BOOL ok = ::WriteFile(h, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
  ::CloseHandle(h);
  if (!ok || written != out.size()) {
    if (err) *err = "WriteFile failed: " + std::to_string(::GetLastError());
    return false;
  }
  return true;
}

}  // namespace

std::wstring JoinPath(const std::wstring& a, const std::wstring& b) {
  if (a.empty()) return b;
  if (b.empty()) return a;
  if (IsAbsolutePath(b)) return b;
  wchar_t last = a.back();
  if (last == L'\\' || last == L'/') return a + b;
  return a + L"\\" + b;
}

std::wstring DirName(const std::wstring& path) {
  if (path.empty()) return std::wstring();
  size_t p = path.find_last_of(L"\\/");
  if (p == std::wstring::npos) return std::wstring();
  if (p == 0) return path.substr(0, 1);
  if (p == 2 && path.size() > 2 && path[1] == L':') return path.substr(0, 3);
  return path.substr(0, p);
}

bool IsAbsolutePath(const std::wstring& p) {
  if (p.size() >= 2 && p[1] == L':') return true;                  // C:\...
  if (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\') return true;  // UNC
  if (!p.empty() && (p[0] == L'\\' || p[0] == L'/')) return true;    // rooted
  return false;
}

std::wstring ExeDir() {
  std::wstring exe;
  if (!GetExePath(&exe)) return L".";
  std::wstring dir = DirName(exe);
  return dir.empty() ? std::wstring(L".") : dir;
}

std::wstring ResolveFromExeDir(const std::wstring& p) {
  if (p.empty() || IsAbsolutePath(p)) return p;
  return JoinPath(ExeDir(), p);
}

bool FileExists(const std::wstring& path) {
  if (path.empty()) return false;
  DWORD attrs = ::GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

uint64_t FileSize(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA data = {};
  if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return 0;
  if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
  return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

bool ReadFileBytes(const std::wstring& path, size_t maxBytes, std::string* out, std::string* err) {
  if (out) out->clear();
  HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    if (err) *err = "无法打开文件: " + std::to_string(::GetLastError());
    return false;
  }
  LARGE_INTEGER size = {};
  if (!::GetFileSizeEx(h, &size)) {
    ::CloseHandle(h);
    if (err) *err = "GetFileSizeEx failed";
    return false;
  }
  if (size.QuadPart < 0 || static_cast<uint64_t>(size.QuadPart) > maxBytes) {
    ::CloseHandle(h);
    if (err) *err = "文件过大";
    return false;
  }
  std::string data(static_cast<size_t>(size.QuadPart), '\0');
  size_t done = 0;
  bool ok = true;
  while (done < data.size()) {
    DWORD got = 0;
    DWORD want = static_cast<DWORD>(data.size() - done);
    if (!::ReadFile(h, &data[done], want, &got, nullptr) || got == 0) {
      ok = false;
      break;
    }
    done += got;
  }
  ::CloseHandle(h);
  if (!ok) {
    if (err) *err = "ReadFile failed: " + std::to_string(::GetLastError());
    return false;
  }
  if (out) *out = std::move(data);
  return true;
}

bool EnsureDirectory(const std::wstring& dir) {
  if (dir.empty()) return false;
  std::wstring norm = dir;
  while (norm.size() > 3 && (norm.back() == L'\\' || norm.back() == L'/')) norm.pop_back();
  return rdp::path::EnsureDirectory(norm);
}

bool EnsureParentDirectory(const std::wstring& filePath) {
  std::wstring dir = DirName(filePath);
  if (dir.empty()) return true;
  return EnsureDirectory(dir);
}

std::string OsVersionString() {
  typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW*);
  OSVERSIONINFOW vi = {};
  vi.dwOSVersionInfoSize = sizeof(vi);
  bool filled = false;
  HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  if (ntdll) {
    RtlGetVersionFn fn = reinterpret_cast<RtlGetVersionFn>(
        reinterpret_cast<void*>(::GetProcAddress(ntdll, "RtlGetVersion")));
    if (fn && fn(&vi) == 0) filled = true;
  }
  if (!filled) {
#pragma warning(push)
#pragma warning(disable : 4996)  // GetVersionExW is deprecated but is the Win7 fallback
    if (!::GetVersionExW(&vi)) return "unknown";
#pragma warning(pop)
  }
  return std::to_string(vi.dwMajorVersion) + "." + std::to_string(vi.dwMinorVersion) + "." +
         std::to_string(vi.dwBuildNumber);
}

const char* ArchString() {
#ifdef _WIN64
  return "x64";
#else
  return "x86";
#endif
}

std::string HostName() {
  wchar_t buf[256] = {};
  DWORD len = static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]));
  if (!::GetComputerNameW(buf, &len)) return "client";
  return rdp::ToUtf8(std::wstring(buf, len));
}

std::string PickLocalIPv4(const std::string& preferPeer) {
  // GetAdaptersAddresses would need iphlpapi.lib, which the fixed build script
  // does not link; gethostname + getaddrinfo only needs ws2_32.
  if (!rdp::InitializeSockets()) return "127.0.0.1";
  char host[256] = {};
  if (::gethostname(host, static_cast<int>(sizeof(host))) != 0) return "127.0.0.1";

  addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  if (::getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) return "127.0.0.1";

  auto parseIpv4 = [](const std::string& s, unsigned* a, unsigned* b, unsigned* c, unsigned* d) {
    unsigned v[4] = {};
    int part = 0;
    std::string cur;
    for (size_t i = 0; i <= s.size(); ++i) {
      const char ch = (i == s.size()) ? '.' : s[i];
      if (ch == '.') {
        if (cur.empty() || part > 3) return false;
        v[part++] = static_cast<unsigned>(std::strtoul(cur.c_str(), nullptr, 10));
        cur.clear();
      } else if (ch >= '0' && ch <= '9') {
        cur.push_back(ch);
      } else {
        return false;
      }
    }
    if (part != 4) return false;
    *a = v[0];
    *b = v[1];
    *c = v[2];
    *d = v[3];
    return true;
  };

  unsigned pa = 0, pb = 0, pc = 0, pd = 0;
  const bool havePeer = parseIpv4(preferPeer, &pa, &pb, &pc, &pd);

  std::string best;
  int bestScore = -1;
  for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
    if (p->ai_family != AF_INET || !p->ai_addr) continue;
    const sockaddr_in* sa = reinterpret_cast<const sockaddr_in*>(p->ai_addr);
    char text[INET_ADDRSTRLEN] = {};
    if (!::inet_ntop(AF_INET, &sa->sin_addr, text, sizeof(text))) continue;
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (!parseIpv4(text, &a, &b, &c, &d)) continue;
    if (a == 127 || a == 0) continue;                       // loopback / unset
    if (a == 169 && b == 254) continue;                     // link-local (APIPA)
    if (a >= 224) continue;                                 // multicast / reserved
    int score = 1;
    if (a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168)) score += 2;  // RFC1918
    if (havePeer && a == pa && b == pb && c == pc) score += 3;                              // same /24 as relay
    if (score > bestScore) {
      bestScore = score;
      best = text;
    }
  }
  ::freeaddrinfo(res);
  return best.empty() ? std::string("127.0.0.1") : best;
}

std::string SanitizeClientName(const std::string& in, const char* fallback) {
  std::string out;
  out.reserve(32);
  for (char c : in) {
    bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
              c == '.';
    out.push_back(ok ? c : '-');
    if (out.size() >= 32) break;
  }
  if (out.empty()) out = fallback ? fallback : "client";
  return out;
}

std::string ToLowerAscii(const std::string& s) {
  std::string out = s;
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

std::string TrimAscii(const std::string& s) {
  size_t b = 0;
  size_t e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return s.substr(b, e - b);
}

std::string Num(long long v) { return std::to_string(v); }

std::string NumU(unsigned long long v) { return std::to_string(v); }

std::string FormatHr(HRESULT hr) {
  char buf[64];
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "0x%08lX (%s)", static_cast<unsigned long>(hr), rdp::HResultName(hr));
  return std::string(buf);
}

bool SplitHostPort(const std::string& text, std::string* host, uint16_t* port, std::string* err) {
  std::string s = TrimAscii(text);
  if (s.empty()) {
    if (err) *err = "中继地址为空";
    return false;
  }
  if (s[0] == '[') {
    size_t close = s.find(']');
    if (close == std::string::npos) {
      if (err) *err = "IPv6 地址缺少 ']'";
      return false;
    }
    std::string h = s.substr(1, close - 1);
    std::string rest = s.substr(close + 1);
    if (!rest.empty()) {
      if (rest[0] != ':') {
        if (err) *err = "IPv6 地址后应为 :端口";
        return false;
      }
      int v = 0;
      for (size_t i = 1; i < rest.size(); ++i) {
        if (rest[i] < '0' || rest[i] > '9') {
          if (err) *err = "端口不是数字";
          return false;
        }
        v = v * 10 + (rest[i] - '0');
      }
      if (v < 1 || v > 65535) {
        if (err) *err = "端口超出范围 1..65535";
        return false;
      }
      if (port) *port = static_cast<uint16_t>(v);
    }
    if (h.empty()) {
      if (err) *err = "IPv6 地址为空";
      return false;
    }
    if (host) *host = h;
    return true;
  }
  size_t first = s.find(':');
  size_t last = s.rfind(':');
  if (first != std::string::npos && first == last) {
    std::string h = s.substr(0, first);
    std::string p = s.substr(first + 1);
    if (h.empty() || p.empty()) {
      if (err) *err = "中继地址格式应为 host:port";
      return false;
    }
    int v = 0;
    for (char c : p) {
      if (c < '0' || c > '9') {
        if (err) *err = "端口不是数字";
        return false;
      }
      v = v * 10 + (c - '0');
    }
    if (v < 1 || v > 65535) {
      if (err) *err = "端口超出范围 1..65535";
      return false;
    }
    if (port) *port = static_cast<uint16_t>(v);
    if (host) *host = h;
    return true;
  }
  // Bare host (IPv4/hostname/IPv6 literal without brackets): keep the port.
  if (host) *host = s;
  return true;
}

// ---------------------------------------------------------------- DiagConsole
DiagConsole::~DiagConsole() {
  if (out_ != INVALID_HANDLE_VALUE && out_ != nullptr) {
    ::CloseHandle(out_);
    out_ = INVALID_HANDLE_VALUE;
  }
  if (ownsConsole_) {
    ::FreeConsole();
    ownsConsole_ = false;
  }
}

bool DiagConsole::Attach() {
  if (attached_) return true;

  // 1. An inherited stdout handle (pipe/file/console) always wins: this is what
  //    `RdpClient.exe --diag ... | Out-String` in a QA script sees.
  HANDLE stdOut = ::GetStdHandle(STD_OUTPUT_HANDLE);
  if (stdOut && stdOut != INVALID_HANDLE_VALUE && ::GetFileType(stdOut) != FILE_TYPE_UNKNOWN) {
    out_ = stdOut;
    attached_ = true;
    return true;
  }

  // 2. Attach to the launching console (GUI subsystem process started from cmd).
  if (::GetConsoleWindow() != nullptr || ::AttachConsole(ATTACH_PARENT_PROCESS)) {
    HANDLE con = ::CreateFileW(L"CONOUT$", GENERIC_WRITE | GENERIC_READ, FILE_SHARE_WRITE | FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, 0, nullptr);
    if (con != INVALID_HANDLE_VALUE) {
      out_ = con;
      attached_ = true;
      return true;
    }
  }

  // 3. Last resort: allocate our own console (visible to the local user).
  if (::AllocConsole()) {
    ownsConsole_ = true;
    HANDLE con = ::CreateFileW(L"CONOUT$", GENERIC_WRITE | GENERIC_READ, FILE_SHARE_WRITE | FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, 0, nullptr);
    if (con != INVALID_HANDLE_VALUE) {
      out_ = con;
      attached_ = true;
      return true;
    }
  }
  return false;
}

void DiagConsole::Line(const std::string& text) const {
  if (out_ == INVALID_HANDLE_VALUE || out_ == nullptr) return;
  std::string line = text;
  line.append("\r\n");
  DWORD written = 0;
  ::WriteFile(out_, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
}

// ---------------------------------------------------------------- window capture
bool HasUsableWindowSize(HWND hwnd, int* width, int* height) {
  if (!hwnd || !::IsWindow(hwnd)) return false;
  RECT rc = {};
  if (!::GetClientRect(hwnd, &rc)) return false;
  const int w = rc.right - rc.left;
  const int h = rc.bottom - rc.top;
  if (width) *width = w;
  if (height) *height = h;
  return w > 0 && h > 0;
}

bool SaveWindowToBmp(HWND hwnd, const std::wstring& path, bool clientOnly, int* width, int* height,
                     std::string* err) {
  if (!hwnd || !::IsWindow(hwnd)) {
    if (err) *err = "invalid HWND";
    return false;
  }
  RECT rc = {};
  if (clientOnly) {
    if (!::GetClientRect(hwnd, &rc)) {
      if (err) *err = "GetClientRect failed";
      return false;
    }
  } else {
    if (!::GetWindowRect(hwnd, &rc)) {
      if (err) *err = "GetWindowRect failed";
      return false;
    }
  }
  const int w = rc.right - rc.left;
  const int h = rc.bottom - rc.top;
  if (w <= 0 || h <= 0) {
    if (err) *err = "window has no drawable size";
    return false;
  }

  BITMAPINFO bi = {};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h;  // top-down DIB
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;

  HDC screen = ::GetDC(nullptr);
  if (!screen) {
    if (err) *err = "GetDC failed";
    return false;
  }
  void* bits = nullptr;
  HBITMAP dib = ::CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!dib || !bits) {
    ::ReleaseDC(nullptr, screen);
    if (dib) ::DeleteObject(dib);
    if (err) *err = "CreateDIBSection failed";
    return false;
  }
  HDC mem = ::CreateCompatibleDC(screen);
  HGDIOBJ old = ::SelectObject(mem, dib);

  // Fill with a neutral background so a failed PrintWindow is visible in the BMP.
  RECT fill = {0, 0, w, h};
  HBRUSH brush = ::CreateSolidBrush(RGB(24, 24, 24));
  ::FillRect(mem, &fill, brush);
  ::DeleteObject(brush);

  // PW_RENDERFULLCONTENT is 0x2 (Windows 8.1+); Windows 7 ignores/rejects it, so
  // fall back to a plain PrintWindow and finally to WM_PRINT.
  BOOL printed = ::PrintWindow(hwnd, mem, 0x2u);
  if (!printed) printed = ::PrintWindow(hwnd, mem, 0);
  if (!printed) {
    ::SendMessageW(hwnd, WM_PRINT, reinterpret_cast<WPARAM>(mem),
                   PRF_CLIENT | PRF_CHILDREN | PRF_ERASEBKGND | PRF_NONCLIENT);
    printed = TRUE;  // best effort; the bitmap still shows the fill colour
  }
  ::GdiFlush();

  std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
  std::memcpy(pixels.data(), bits, pixels.size());

  ::SelectObject(mem, old);
  ::DeleteDC(mem);
  ::DeleteObject(dib);
  ::ReleaseDC(nullptr, screen);

  if (!WriteBmp32(path, w, h, pixels, err)) return false;
  if (width) *width = w;
  if (height) *height = h;
  return true;
}

}  // namespace rdpc
