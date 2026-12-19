// rdp/log.h — structured key=value logger (thread safe, file + optional console).
//
// Line format (single line, UTF-8, CRLF-terminated in the file):
//   ts=2026-12-02T10:55:01.123Z level=info event=pair session=... role=client ...
//
// Rules (docs/API_CONTRACTS.md §5):
//   * never log a KEY in clear text        -> use RedactKey()
//   * never log an invitation in clear text -> use RedactInvite()
//   * every field value is sanitized (no CR/LF/space runs, bounded length)
#pragma once

#include <string>

#include "rdp/win32.h"

namespace rdp {

enum class LogLevel : int { kTrace = 0, kDebug = 1, kInfo = 2, kWarn = 3, kError = 4, kOff = 5 };

class Logger {
 public:
  static Logger& Instance();

  // Opens (append) a UTF-8 log file. Empty path disables file output.
  bool SetFile(const wchar_t* path);
  void SetLevel(LogLevel level);
  LogLevel Level() const;
  void SetConsole(bool enabled);
  void SetEchoToDebugger(bool enabled);

  void Write(LogLevel level, const char* event, const std::string& fields);

  void Trace(const char* event, const std::string& fields = std::string());
  void Debug(const char* event, const std::string& fields = std::string());
  void Info(const char* event, const std::string& fields = std::string());
  void Warn(const char* event, const std::string& fields = std::string());
  void Error(const char* event, const std::string& fields = std::string());

  // Flushes and closes the file (safe to call repeatedly).
  void Shutdown();

 private:
  Logger();
  ~Logger();
  Logger(const Logger&) = delete;
  Logger& operator=(const Logger&) = delete;

  LogLevel level_ = LogLevel::kInfo;
  FILE* file_ = nullptr;
  bool console_ = true;
  bool debugger_ = false;
  CRITICAL_SECTION cs_{};
};

// "key=value" concatenation helper: Fields().Add("session", id).Add("role", "client").str()
class Fields {
 public:
  Fields& Add(const char* key, const std::string& value);
  Fields& Add(const char* key, const char* value);
  Fields& Add(const char* key, long long value);
  Fields& Add(const char* key, unsigned long long value);
  Fields& AddHr(const char* key, long hr);  // formats 0x%08lX(name)
  const std::string& str() const { return s_; }

 private:
  std::string s_;
};

// "abcdefgh" -> "abcd…" (first 4 chars + length). Never reveals the rest.
std::string RedactKey(const std::string& key);

// 8 hex chars of SHA-256 (used for keyHash / inviteSha8 / file digest display).
std::string Sha8(const std::string& data);
std::string Sha8(const void* data, size_t len);

// "<len=123 sha8=1a2b3c4d>" — the only form of an invitation allowed in logs.
std::string RedactInvite(const std::string& invitation);

// Replaces CR/LF/TAB with '|' (structural fields stay on one line) and caps length.
std::string Sanitize(const std::string& value);

}  // namespace rdp

