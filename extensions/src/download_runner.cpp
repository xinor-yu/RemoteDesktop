// extensions/src/download_runner.cpp — "command triggers a URL pull" download on the
// controlled side, implemented with WinHTTP (API_CONTRACTS §11.2).
//
// Security rules:
//   * https only; the host must match an allow list entry (exact or "*.suffix");
//   * redirects are never followed (a redirect would escape the host allow list);
//   * the target path always goes through rdp::path::JoinUnder(download_dir, ...);
//   * a pre-existing target is refused (v1 has no overwrite flag);
//   * data is written to "<name>.part" with a hard byte limit, hashed while streaming,
//     verified (size + SHA-256) and only then atomically renamed into place;
//   * every failure deletes the temporary file; logs never contain the URL query
//     string, the target path or file contents.
// Never throws.
#include "rdp_ext/download_runner.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "rdp/win32.h"  // must precede <winhttp.h>: defines HINTERNET / LPHINTERNET

#include <winhttp.h>

#include "rdp/log.h"
#include "rdp/paths.h"
#include "rdp/sha256.h"
#include "rdp/utf.h"

namespace rdp {
namespace ext {
namespace {

constexpr size_t kMaxUrlBytes = 2048;
constexpr size_t kMaxTargetChars = 4096;
constexpr size_t kReadChunk = 16384;

class WinHttpHandle {
 public:
  WinHttpHandle() = default;
  ~WinHttpHandle() { Reset(); }
  WinHttpHandle(const WinHttpHandle&) = delete;
  WinHttpHandle& operator=(const WinHttpHandle&) = delete;

  HINTERNET Get() const { return handle_; }
  void Reset(HINTERNET handle = nullptr) {
    if (handle_ != nullptr) ::WinHttpCloseHandle(handle_);
    handle_ = handle;
  }
  explicit operator bool() const { return handle_ != nullptr; }

 private:
  HINTERNET handle_ = nullptr;
};

class FileHandle {
 public:
  FileHandle() = default;
  explicit FileHandle(HANDLE handle) : handle_(handle) {}
  ~FileHandle() { Reset(); }
  FileHandle(const FileHandle&) = delete;
  FileHandle& operator=(const FileHandle&) = delete;

  HANDLE Get() const { return handle_; }
  void Reset(HANDLE handle = INVALID_HANDLE_VALUE) {
    if (handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr) ::CloseHandle(handle_);
    handle_ = handle;
  }
  explicit operator bool() const { return handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr; }

 private:
  HANDLE handle_ = INVALID_HANDLE_VALUE;
};

std::string LowerAscii(const std::string& value) {
  std::string out(value);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool StartsWithAsciiNoCase(const std::string& value, const char* prefix) {
  const size_t len = std::strlen(prefix);
  if (value.size() < len) return false;
  for (size_t i = 0; i < len; ++i) {
    char a = value[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (a != prefix[i]) return false;
  }
  return true;
}

bool IsHex64(const std::string& value) {
  if (value.size() != 64) return false;
  for (unsigned char c : value) {
    const bool digit = c >= '0' && c <= '9';
    const bool lower = c >= 'a' && c <= 'f';
    const bool upper = c >= 'A' && c <= 'F';
    if (!digit && !lower && !upper) return false;
  }
  return true;
}

bool IsHostCharAllowed(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' ||
         c == '_';
}

// Parses an already scheme-checked URL into host / port / request target.
// Deliberately strict: printable ASCII only, no userinfo, no IPv6 literal, no fragment.
bool ParseHttpsUrl(const std::string& url, std::string* host, uint16_t* port, std::wstring* target,
                   std::string* err) {
  auto fail = [&](const char* why) {
    if (err != nullptr) *err = why;
    return false;
  };
  if (url.size() < 9 || url.size() > kMaxUrlBytes) return fail("url length");
  for (unsigned char c : url) {
    if (c < 0x21 || c > 0x7E) return fail("url must be printable ascii");
  }
  const std::string rest = url.substr(8);  // after "https://"
  if (rest.empty()) return fail("empty authority");
  const size_t authorityEnd = rest.find_first_of("/?#");
  const std::string authority = rest.substr(0, authorityEnd == std::string::npos ? rest.size() : authorityEnd);
  if (authority.empty()) return fail("empty authority");
  if (authority.find('@') != std::string::npos) return fail("userinfo is not allowed");
  if (authority[0] == '[') return fail("ipv6 literal is not supported");

  std::string hostPart = authority;
  std::string portPart;
  const size_t colon = authority.find(':');
  if (colon != std::string::npos) {
    if (authority.find(':', colon + 1) != std::string::npos) return fail("multiple colons");
    hostPart = authority.substr(0, colon);
    portPart = authority.substr(colon + 1);
    if (portPart.empty()) return fail("empty port");
  }

  std::string normalizedHost = LowerAscii(hostPart);
  while (!normalizedHost.empty() && normalizedHost.back() == '.') normalizedHost.pop_back();
  if (normalizedHost.empty() || normalizedHost.size() > 253) return fail("host length");
  for (char c : normalizedHost) {
    if (!IsHostCharAllowed(c)) return fail("host characters");
  }
  if (normalizedHost.front() == '-' || normalizedHost.front() == '.' || normalizedHost.back() == '-') {
    return fail("host shape");
  }
  if (normalizedHost.find("..") != std::string::npos) return fail("empty host label");

  unsigned long parsedPort = 443;
  if (!portPart.empty()) {
    if (portPart.size() > 5) return fail("port length");
    for (char c : portPart) {
      if (c < '0' || c > '9') return fail("port digits");
    }
    parsedPort = std::strtoul(portPart.c_str(), nullptr, 10);
    if (parsedPort == 0 || parsedPort > 65535) return fail("port range");
  }

  std::string requestTarget;
  if (authorityEnd == std::string::npos) {
    requestTarget = "/";
  } else {
    requestTarget = rest.substr(authorityEnd);
    const size_t fragment = requestTarget.find('#');
    if (fragment != std::string::npos) requestTarget = requestTarget.substr(0, fragment);
    if (requestTarget.empty()) requestTarget = "/";
    if (requestTarget[0] == '?') requestTarget.insert(requestTarget.begin(), '/');
  }
  if (requestTarget.size() > kMaxTargetChars) return fail("request target too long");

  *host = normalizedHost;
  *port = static_cast<uint16_t>(parsedPort);
  *target = rdp::ToWide(requestTarget);
  return true;
}

bool HostAllowed(const std::string& host, const std::vector<std::string>& allow_hosts) {
  const std::string lowered = LowerAscii(host);
  for (const std::string& raw : allow_hosts) {
    std::string pattern = LowerAscii(raw);
    while (!pattern.empty() && pattern.back() == '.') pattern.pop_back();
    if (pattern.empty()) continue;
    if (pattern.size() > 2 && pattern[0] == '*' && pattern[1] == '.') {
      const std::string suffix = pattern.substr(1);  // ".example.com"
      if (lowered.size() > suffix.size() &&
          lowered.compare(lowered.size() - suffix.size(), suffix.size(), suffix) == 0) {
        return true;
      }
      continue;
    }
    if (lowered == pattern) return true;
  }
  return false;
}

std::string Win32Code() { return std::to_string(static_cast<unsigned long>(::GetLastError())); }

}  // namespace

DownloadResult DownloadToFile(const DownloadRequest& req, const std::wstring& download_dir, uint64_t max_bytes,
                              const std::vector<std::string>& allow_hosts) {
  DownloadResult res;
  std::string host = "-";
  std::wstring partPath;
  FileHandle file;

  auto log_result = [&](const char* event, rdp::LogLevel level) {
    rdp::Logger::Instance().Write(
        level, event,
        rdp::Fields()
            .Add("task", req.task_id)
            .Add("host", host)
            .Add("bytes", static_cast<unsigned long long>(res.size))
            .Add("result", sc::ResultName(res.result))
            .str());
  };

  auto bail = [&](sc::Result code, const std::string& message) {
    file.Reset();
    if (!partPath.empty()) ::DeleteFileW(partPath.c_str());
    partPath.clear();
    res.result = code;
    res.message = message;
    res.size = 0;
    res.sha256_hex.clear();
    res.saved_path.clear();
    log_result("sc.download.fail", rdp::LogLevel::kWarn);
    return res;
  };

  if (!req.task_id.empty() && !sc::Message::ValidTaskId(req.task_id)) return bail(sc::Result::kBadRequest, "bad task id");
  if (max_bytes == 0) return bail(sc::Result::kBadRequest, "max_bytes must be greater than zero");
  if (!req.sha256_expect_hex.empty() && !IsHex64(req.sha256_expect_hex)) {
    return bail(sc::Result::kBadRequest, "expected sha256 must be 64 hex chars");
  }
  if (req.expect_size > max_bytes) return bail(sc::Result::kTooLarge, "expected size exceeds the limit");
  if (req.url.empty() || req.url.size() > kMaxUrlBytes) return bail(sc::Result::kBadRequest, "bad url length");
  if (!StartsWithAsciiNoCase(req.url, "https://")) return bail(sc::Result::kNotAllowed, "only https is allowed");

  std::string parseError;
  uint16_t port = 0;
  std::wstring requestTarget;
  if (!ParseHttpsUrl(req.url, &host, &port, &requestTarget, &parseError)) {
    return bail(sc::Result::kBadRequest, "bad url: " + parseError);
  }
  if (!HostAllowed(host, allow_hosts)) return bail(sc::Result::kNotAllowed, "host not in allow_hosts");

  rdp::Logger::Instance().Info("sc.download.start",
                               rdp::Fields()
                                   .Add("task", req.task_id)
                                   .Add("host", host)
                                   .Add("pathLen", static_cast<unsigned long long>(requestTarget.size()))
                                   .str());

  std::wstring finalPath;
  rdp::path::PathError pathError = rdp::path::PathError::kNone;
  if (!rdp::path::JoinUnder(download_dir, req.relative_path, &finalPath, &pathError)) {
    return bail(sc::Result::kNotAllowed, std::string("path not allowed: ") + rdp::path::PathErrorName(pathError));
  }
  if (::GetFileAttributesW(finalPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
    return bail(sc::Result::kNotAllowed, "target already exists (overwrite refused)");
  }
  const size_t slash = finalPath.find_last_of(L"\\/");
  if (slash != std::wstring::npos && !rdp::path::EnsureDirectory(finalPath.substr(0, slash))) {
    return bail(sc::Result::kFailed, "cannot create target directory");
  }
  partPath = finalPath + L".part";

  // Direct connection: a user-configured proxy would add a hop that is outside the
  // host allow list. TLS still validates the server certificate against the store.
  WinHttpHandle session;
  session.Reset(::WinHttpOpen(L"RdpRemote/1.0 (ext; winhttp)", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0));
  if (!session) return bail(sc::Result::kFailed, "WinHttpOpen failed: " + Win32Code());
  ::WinHttpSetTimeouts(session.Get(), 10000, 10000, 15000, 20000);

  const std::wstring wideHost = rdp::ToWide(host);
  WinHttpHandle connection;
  connection.Reset(::WinHttpConnect(session.Get(), wideHost.c_str(), port, 0));
  if (!connection) return bail(sc::Result::kFailed, "WinHttpConnect failed: " + Win32Code());

  WinHttpHandle request;
  request.Reset(::WinHttpOpenRequest(connection.Get(), L"GET", requestTarget.c_str(), nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
  if (!request) return bail(sc::Result::kFailed, "WinHttpOpenRequest failed: " + Win32Code());

  DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
  ::WinHttpSetOption(request.Get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

  if (!::WinHttpSendRequest(request.Get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
    return bail(sc::Result::kFailed, "WinHttpSendRequest failed: " + Win32Code());
  }
  if (!::WinHttpReceiveResponse(request.Get(), nullptr)) {
    return bail(sc::Result::kFailed, "WinHttpReceiveResponse failed: " + Win32Code());
  }

  DWORD statusCode = 0;
  DWORD statusBytes = static_cast<DWORD>(sizeof(statusCode));
  if (!::WinHttpQueryHeaders(request.Get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusBytes, WINHTTP_NO_HEADER_INDEX)) {
    return bail(sc::Result::kFailed, "cannot query http status");
  }
  if (statusCode < 200 || statusCode > 299) {
    return bail(sc::Result::kFailed, "http status " + std::to_string(static_cast<unsigned long>(statusCode)));
  }

  uint64_t contentLength = 0;
  DWORD contentLengthBytes = static_cast<DWORD>(sizeof(contentLength));
  if (::WinHttpQueryHeaders(request.Get(), WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER64,
                            WINHTTP_HEADER_NAME_BY_INDEX, &contentLength, &contentLengthBytes,
                            WINHTTP_NO_HEADER_INDEX)) {
    if (contentLength > max_bytes) {
      return bail(sc::Result::kTooLarge,
                  "content-length " + std::to_string(static_cast<unsigned long long>(contentLength)) +
                      " exceeds the limit");
    }
  }

  file.Reset(::CreateFileW(partPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!file) return bail(sc::Result::kFailed, "cannot create .part file: " + Win32Code());

  rdp::Sha256Ctx hash;
  uint64_t total = 0;
  std::vector<unsigned char> buffer(kReadChunk);
  for (;;) {
    DWORD got = 0;
    if (!::WinHttpReadData(request.Get(), buffer.data(), static_cast<DWORD>(buffer.size()), &got)) {
      return bail(sc::Result::kFailed, "WinHttpReadData failed: " + Win32Code());
    }
    if (got == 0) break;
    total += got;
    if (total > max_bytes) {
      return bail(sc::Result::kTooLarge, "download exceeded the byte limit");
    }
    DWORD written = 0;
    if (!::WriteFile(file.Get(), buffer.data(), got, &written, nullptr) || written != got) {
      return bail(sc::Result::kFailed, "write to .part failed: " + Win32Code());
    }
    hash.Update(buffer.data(), got);
  }
  file.Reset();

  const std::string digest = hash.FinalHex();
  if (req.expect_size != 0 && total != req.expect_size) {
    return bail(sc::Result::kHashMismatch, "size mismatch: expected " +
                                               std::to_string(static_cast<unsigned long long>(req.expect_size)) +
                                               " got " + std::to_string(static_cast<unsigned long long>(total)));
  }
  if (!req.sha256_expect_hex.empty() && LowerAscii(req.sha256_expect_hex) != digest) {
    return bail(sc::Result::kHashMismatch, "sha256 mismatch: expected " + LowerAscii(req.sha256_expect_hex) +
                                               " got " + digest);
  }

  if (!::MoveFileExW(partPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    return bail(sc::Result::kFailed, "rename .part failed: " + Win32Code());
  }
  partPath.clear();

  res.result = sc::Result::kOk;
  res.message = "ok";
  res.size = total;
  res.sha256_hex = digest;
  res.saved_path = finalPath;
  log_result("sc.download.done", rdp::LogLevel::kInfo);
  return res;
}

}  // namespace ext
}  // namespace rdp
