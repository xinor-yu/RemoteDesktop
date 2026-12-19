#include "rdp/paths.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

#include "rdp/utf.h"
#include "rdp/win32.h"

namespace rdp {
namespace path {
namespace {

constexpr size_t kMaxRelative = 240;

std::string LowerAscii(const std::string& s) {
  std::string o(s);
  for (char& c : o) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return o;
}

bool IsReservedName(const std::string& segment) {
  std::string base = LowerAscii(segment);
  const size_t dot = base.find('.');
  if (dot != std::string::npos) base = base.substr(0, dot);
  while (!base.empty() && base.back() == ' ') base.pop_back();
  static const char* kReserved[] = {"con",  "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4", "com5",
                                   "com6", "com7", "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5",
                                   "lpt6", "lpt7", "lpt8", "lpt9"};
  for (const char* r : kReserved) {
    if (base == r) return true;
  }
  return false;
}

}  // namespace

const char* PathErrorName(PathError e) {
  switch (e) {
    case PathError::kNone: return "NONE";
    case PathError::kEmpty: return "EMPTY";
    case PathError::kTooLong: return "TOO_LONG";
    case PathError::kAbsolute: return "ABSOLUTE";
    case PathError::kDriveLetter: return "DRIVE_LETTER";
    case PathError::kTraversal: return "TRAVERSAL";
    case PathError::kInvalidChar: return "INVALID_CHAR";
    case PathError::kReservedName: return "RESERVED_NAME";
    case PathError::kTrailingDotOrSpace: return "TRAILING_DOT_OR_SPACE";
    default: return "UNKNOWN";
  }
}

bool NormalizeRelative(const std::string& input, std::string* out, PathError* err) {
  auto fail = [&](PathError e) {
    if (err) *err = e;
    if (out) out->clear();
    return false;
  };
  if (err) *err = PathError::kNone;
  if (!out) return fail(PathError::kEmpty);
  out->clear();
  if (input.empty()) return fail(PathError::kEmpty);
  if (input.size() > kMaxRelative) return fail(PathError::kTooLong);
  if (input[0] == '/' || input[0] == '\\') return fail(PathError::kAbsolute);
  // UNC form \\server\share is also absolute; covered above.
  if (input.size() >= 2 && std::isalpha(static_cast<unsigned char>(input[0])) && input[1] == ':') {
    return fail(PathError::kDriveLetter);
  }

  std::vector<std::string> segments;
  std::string current;
  for (size_t i = 0; i <= input.size(); ++i) {
    const bool atEnd = (i == input.size());
    const char c = atEnd ? '\\' : input[i];
    if (!atEnd && c != '/' && c != '\\') {
      current.push_back(c);
      continue;
    }
    if (!current.empty()) {
      if (current == "..") return fail(PathError::kTraversal);
      if (current != ".") {
        for (char ch : current) {
          const unsigned char u = static_cast<unsigned char>(ch);
          if (u < 0x20 || ch == '<' || ch == '>' || ch == ':' || ch == '"' || ch == '|' || ch == '?' ||
              ch == '*') {
            return fail(PathError::kInvalidChar);
          }
        }
        if (current.back() == '.' || current.back() == ' ') return fail(PathError::kTrailingDotOrSpace);
        if (IsReservedName(current)) return fail(PathError::kReservedName);
        segments.push_back(current);
      }
      current.clear();
    }
  }
  if (segments.empty()) return fail(PathError::kEmpty);

  std::string joined;
  for (size_t i = 0; i < segments.size(); ++i) {
    if (i) joined.push_back('\\');
    joined.append(segments[i]);
  }
  *out = joined;
  return true;
}

bool JoinUnder(const std::wstring& baseDir, const std::string& relative, std::wstring* full, PathError* err) {
  auto fail = [&](PathError e) {
    if (err) *err = e;
    if (full) full->clear();
    return false;
  };
  if (err) *err = PathError::kNone;
  std::string normalized;
  if (!NormalizeRelative(relative, &normalized, err)) {
    if (err) *err = (*err == PathError::kNone) ? PathError::kInvalidChar : *err;
    return false;
  }
  std::wstring joined = baseDir;
  if (!joined.empty() && joined.back() != L'\\' && joined.back() != L'/') joined.push_back(L'\\');
  joined.append(ToWide(normalized));
  if (!IsWithin(baseDir, joined)) return fail(PathError::kTraversal);
  if (full) *full = joined;
  return true;
}

bool IsWithin(const std::wstring& baseDir, const std::wstring& fullPath) {
  if (baseDir.empty() || fullPath.empty()) return false;

  wchar_t baseBuf[MAX_PATH * 2] = {};
  wchar_t fullBuf[MAX_PATH * 2] = {};
  if (::GetFullPathNameW(baseDir.c_str(), MAX_PATH * 2, baseBuf, nullptr) == 0) return false;
  if (::GetFullPathNameW(fullPath.c_str(), MAX_PATH * 2, fullBuf, nullptr) == 0) return false;

  std::wstring base = baseBuf;
  std::wstring full = fullBuf;
  while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
  while (!full.empty() && (full.back() == L'\\' || full.back() == L'/')) full.pop_back();

  auto lower = [](std::wstring s) {
    for (wchar_t& c : s) c = static_cast<wchar_t>(::towlower(c));
    return s;
  };
  base = lower(base);
  full = lower(full);

  if (full.size() < base.size()) return false;
  if (full.compare(0, base.size(), base) != 0) return false;
  if (full.size() == base.size()) return true;
  return full[base.size()] == L'\\' || full[base.size()] == L'/';
}

bool EnsureDirectory(const std::wstring& dir) {
  if (dir.empty()) return false;
  const DWORD attrs = ::GetFileAttributesW(dir.c_str());
  if (attrs != INVALID_FILE_ATTRIBUTES) return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
  std::wstring parent = dir;
  while (!parent.empty() && (parent.back() == L'\\' || parent.back() == L'/')) parent.pop_back();
  const size_t slash = parent.find_last_of(L"\\/");
  if (slash != std::wstring::npos && slash > 0) {
    if (!EnsureDirectory(parent.substr(0, slash))) return false;
  }
  if (::CreateDirectoryW(dir.c_str(), nullptr)) return true;
  const DWORD err = ::GetLastError();
  if (err == ERROR_ALREADY_EXISTS) return true;
  return false;
}

std::wstring ExecutableDirectory() {
  wchar_t buf[MAX_PATH * 2] = {};
  const DWORD n = ::GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
  if (n == 0) return std::wstring();
  std::wstring path(buf, n);
  const size_t slash = path.find_last_of(L"\\/");
  if (slash == std::wstring::npos) return std::wstring();
  return path.substr(0, slash);
}

}  // namespace path
}  // namespace rdp
