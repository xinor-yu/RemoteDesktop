// rdp/utf.h — UTF-8 <-> UTF-16 helpers (Win32 APIs are W-only; wire/log format is UTF-8).
#pragma once

#include <cstdint>
#include <string>

namespace rdp {

// UTF-16 -> UTF-8. Invalid surrogates are replaced with U+FFFD.
std::string ToUtf8(const std::wstring& s);

// UTF-8 -> UTF-16. Invalid sequences are replaced with U+FFFD.
std::wstring ToWide(const std::string& s);

// Narrow to the ANSI code page (only for legacy APIs that cannot take wide chars).
std::string ToAcp(const std::wstring& s);

// Format a Win32 message id with its substituted text, UTF-8.
std::string FormatMessageText(uint32_t messageId);

}  // namespace rdp

