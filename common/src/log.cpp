#include "rdp/log.h"

#include <cstdio>
#include <cstring>
#include <string>

#include "rdp/sha256.h"
#include "rdp/utf.h"
#include "rdp/win32.h"

namespace rdp {
namespace {

const char* LevelName(LogLevel level) {
  switch (level) {
    case LogLevel::kTrace: return "trace";
    case LogLevel::kDebug: return "debug";
    case LogLevel::kInfo: return "info";
    case LogLevel::kWarn: return "warn";
    case LogLevel::kError: return "error";
    default: return "off";
  }
}

void TimestampNow(char* out, size_t cap) {
  SYSTEMTIME st;
  ::GetSystemTime(&st);
  _snprintf_s(out, cap, _TRUNCATE, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ", st.wYear, st.wMonth, st.wDay,
              st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
}

}  // namespace

// ---------------------------------------------------------------- Fields
Fields& Fields::Add(const char* key, const std::string& value) {
  if (!s_.empty()) s_.push_back(' ');
  s_.append(key);
  s_.push_back('=');
  s_.append(Sanitize(value));
  return *this;
}

Fields& Fields::Add(const char* key, const char* value) { return Add(key, std::string(value ? value : "")); }

Fields& Fields::Add(const char* key, long long value) { return Add(key, std::to_string(value)); }

Fields& Fields::Add(const char* key, unsigned long long value) { return Add(key, std::to_string(value)); }

Fields& Fields::AddHr(const char* key, long hr) {
  char buf[64];
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "0x%08lX(%s)", static_cast<unsigned long>(hr),
              HResultName(static_cast<HRESULT>(hr)));
  return Add(key, buf);
}

// ---------------------------------------------------------------- redaction
std::string Sanitize(const std::string& value) {
  std::string out;
  out.reserve(value.size() > 160 ? 160 : value.size());
  bool truncated = false;
  for (size_t i = 0; i < value.size(); ++i) {
    if (out.size() >= 160) { truncated = true; break; }
    unsigned char c = static_cast<unsigned char>(value[i]);
    if (c == '\r') {
      out.push_back('|');
      if (i + 1 < value.size() && value[i + 1] == '\n') ++i;  // CRLF collapses to one '|'
    } else if (c == '\n' || c == '\t') {
      out.push_back('|');
    } else if (c < 0x20 || c == 0x7F) {
      out.push_back('?');
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  if (truncated) out.append("~");
  return out;
}

std::string RedactKey(const std::string& key) {
  if (key.empty()) return "<empty>";
  size_t keep = key.size() < 4 ? key.size() : 4;
  char buf[32];
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.4s#%u", key.c_str(), static_cast<unsigned>(key.size()));
  (void)keep;
  return buf;
}

std::string Sha8(const std::string& data) { return Sha8(data.data(), data.size()); }

std::string Sha8(const void* data, size_t len) {
  Sha256Digest d = Sha256(data, len);
  std::string hex = d.Hex();
  return hex.substr(0, 8);
}

std::string RedactInvite(const std::string& invitation) {
  char buf[96];
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "<len=%u sha8=%s>", static_cast<unsigned>(invitation.size()),
              Sha8(invitation).c_str());
  return buf;
}

// ---------------------------------------------------------------- Logger
Logger::Logger() { ::InitializeCriticalSection(&cs_); }

Logger& Logger::Instance() {
  static Logger instance;
  return instance;
}

Logger::~Logger() {
  Shutdown();
  ::DeleteCriticalSection(&cs_);
}

void Logger::SetLevel(LogLevel level) { level_ = level; }

LogLevel Logger::Level() const { return level_; }

void Logger::SetConsole(bool enabled) { console_ = enabled; }

void Logger::SetEchoToDebugger(bool enabled) { debugger_ = enabled; }

bool Logger::SetFile(const wchar_t* path) {
  if (file_) {
    ::fclose(file_);
    file_ = nullptr;
  }
  if (!path || !*path) return true;
  // _SH_DENYNO: log files must stay readable by operators / test harnesses while
  // the process runs (tail -f, QA log assertions). fopen_s defaults to deny-write.
  file_ = _wfsopen(path, L"ab", _SH_DENYNO);
  if (!file_) {
    return false;
  }
  return true;
}

void Logger::Shutdown() {
  if (file_) {
    ::fflush(file_);
    ::fclose(file_);
    file_ = nullptr;
  }
}

void Logger::Write(LogLevel level, const char* event, const std::string& fields) {
  if (level < level_ || level_ == LogLevel::kOff) return;
  char ts[40];
  TimestampNow(ts, sizeof(ts));
  std::string line;
  line.reserve(200 + fields.size());
  line.append("ts=").append(ts);
  line.append(" level=").append(LevelName(level));
  line.append(" event=").append(event && *event ? event : "unknown");
  if (!fields.empty()) line.append(" ").append(fields);
  line.append("\r\n");

  ::EnterCriticalSection(&cs_);
  if (file_) {
    ::fwrite(line.data(), 1, line.size(), file_);
    ::fflush(file_);
  }
  if (console_) {
    ::fwrite(line.data(), 1, line.size(), stderr);
    ::fflush(stderr);
  }
  ::LeaveCriticalSection(&cs_);
  if (debugger_) ::OutputDebugStringA(line.c_str());
}

void Logger::Trace(const char* event, const std::string& fields) { Write(LogLevel::kTrace, event, fields); }
void Logger::Debug(const char* event, const std::string& fields) { Write(LogLevel::kDebug, event, fields); }
void Logger::Info(const char* event, const std::string& fields) { Write(LogLevel::kInfo, event, fields); }
void Logger::Warn(const char* event, const std::string& fields) { Write(LogLevel::kWarn, event, fields); }
void Logger::Error(const char* event, const std::string& fields) { Write(LogLevel::kError, event, fields); }

}  // namespace rdp


