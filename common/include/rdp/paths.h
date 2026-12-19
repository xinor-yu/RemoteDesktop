// rdp/paths.h — safe path handling for file transfer / download to the controlled side.
//
// Rule: every remote-supplied path is RELATIVE and is resolved under a fixed base
// directory. Absolute paths, drive letters, "..", reserved device names and
// control characters are rejected — never silently sanitised.
#pragma once

#include <string>

namespace rdp {
namespace path {

enum class PathError {
  kNone = 0,
  kEmpty,
  kTooLong,
  kAbsolute,
  kDriveLetter,
  kTraversal,
  kInvalidChar,
  kReservedName,
  kTrailingDotOrSpace,
};

const char* PathErrorName(PathError e);

// Normalises a relative path into "a\b\c" form.
// Accepts both '/' and '\' as separators, collapses "." and empty segments.
bool NormalizeRelative(const std::string& input, std::string* out, PathError* err);

// Resolves a remote-supplied relative path under baseDir and verifies the result
// stays inside baseDir (double check on the final absolute path).
bool JoinUnder(const std::wstring& baseDir, const std::string& relative, std::wstring* full, PathError* err);

// True when fullPath is baseDir itself or strictly inside it (case-insensitive).
bool IsWithin(const std::wstring& baseDir, const std::wstring& fullPath);

// Creates the directory tree (like mkdir -p). True when it exists afterwards.
bool EnsureDirectory(const std::wstring& dir);

// Directory of the running executable, without a trailing backslash.
std::wstring ExecutableDirectory();

}  // namespace path
}  // namespace rdp
