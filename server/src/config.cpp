#include "config.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cwchar>
#include <string>

#include "rdp/paths.h"
#include "rdp/protocol.h"
#include "rdp/utf.h"

namespace rdp {
namespace server {
namespace {

constexpr const wchar_t* kIniName = L"server.ini";

std::string LowerAscii(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

std::wstring TrimW(std::wstring s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == L' ' || s[b] == L'\t' || s[b] == L'\r' || s[b] == L'\n')) ++b;
  size_t e = s.size();
  while (e > b && (s[e - 1] == L' ' || s[e - 1] == L'\t' || s[e - 1] == L'\r' || s[e - 1] == L'\n')) --e;
  return s.substr(b, e - b);
}

// GetPrivateProfileString returns inline comments verbatim; strip them so the
// documented "value=CHANGE-ME-1234   ; comment" form works.
std::wstring StripInlineComment(const std::wstring& v) {
  for (size_t i = 1; i < v.size(); ++i) {
    if ((v[i] == L';' || v[i] == L'#') && (v[i - 1] == L' ' || v[i - 1] == L'\t')) {
      return TrimW(v.substr(0, i));
    }
  }
  return TrimW(v);
}

std::wstring IniString(const std::wstring& ini, const wchar_t* section, const wchar_t* key,
                       const wchar_t* dflt) {
  wchar_t buf[4096] = {};
  DWORD n = ::GetPrivateProfileStringW(section, key, dflt ? dflt : L"", buf,
                                       static_cast<DWORD>(_countof(buf)), ini.c_str());
  if (n == 0) return dflt ? std::wstring(dflt) : std::wstring();
  return StripInlineComment(std::wstring(buf, n));
}

bool ParseBoolW(const std::wstring& v, bool* out) {
  std::string s = LowerAscii(ToUtf8(v));
  if (s == "1" || s == "true" || s == "yes" || s == "on") {
    *out = true;
    return true;
  }
  if (s == "0" || s == "false" || s == "no" || s == "off") {
    *out = false;
    return true;
  }
  return false;
}

bool ParseDecimalW(const std::wstring& v, uint64_t minV, uint64_t maxV, uint64_t* out) {
  std::wstring t = TrimW(v);
  if (t.empty() || t.size() > 12) return false;
  uint64_t acc = 0;
  for (wchar_t c : t) {
    if (c < L'0' || c > L'9') return false;
    acc = acc * 10 + static_cast<uint64_t>(c - L'0');
  }
  if (acc < minV || acc > maxV) return false;
  *out = acc;
  return true;
}

bool IsAbsolutePathW(const std::wstring& p) {
  if (p.size() >= 2 && p[1] == L':') return true;
  if (!p.empty() && (p[0] == L'\\' || p[0] == L'/')) return true;
  return false;
}

std::wstring ResolveUnderExe(const std::wstring& exeDir, const std::wstring& p) {
  if (p.empty()) return p;
  if (IsAbsolutePathW(p)) return p;
  return exeDir + L"\\" + p;
}

std::wstring FileNameOf(const std::wstring& p) {
  size_t pos = p.find_last_of(L"\\/");
  return pos == std::wstring::npos ? p : p.substr(pos + 1);
}

// GetPrivateProfileStringW does not skip a UTF-8 BOM, which would hide the first
// section (very common when QA writes server.ini with PowerShell 5.1). Convert such a
// file to a temporary UTF-16LE INI (which the API reads natively) and use that.
bool HasUtf8Bom(const std::wstring& path) {
  HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  unsigned char head[3] = {};
  DWORD got = 0;
  const BOOL ok = ::ReadFile(h, head, 3, &got, nullptr);
  ::CloseHandle(h);
  return ok && got == 3 && head[0] == 0xEF && head[1] == 0xBB && head[2] == 0xBF;
}

std::wstring ConvertBomIniToTemp(const std::wstring& path) {
  HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return std::wstring();
  LARGE_INTEGER size = {};
  if (!::GetFileSizeEx(h, &size) || size.QuadPart <= 3 || size.QuadPart > 1024 * 1024) {
    ::CloseHandle(h);
    return std::wstring();
  }
  std::string bytes(static_cast<size_t>(size.QuadPart), '\0');
  DWORD read = 0;
  const BOOL ok = ::ReadFile(h, &bytes[0], static_cast<DWORD>(bytes.size()), &read, nullptr);
  ::CloseHandle(h);
  if (!ok || read <= 3) return std::wstring();
  const int bodyBytes = static_cast<int>(read) - 3;
  const int wlen = ::MultiByteToWideChar(CP_UTF8, 0, bytes.data() + 3, bodyBytes, nullptr, 0);
  if (wlen <= 0) return std::wstring();
  std::wstring text(static_cast<size_t>(wlen), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, bytes.data() + 3, bodyBytes, &text[0], wlen);

  wchar_t tempDir[MAX_PATH] = {};
  if (::GetTempPathW(MAX_PATH, tempDir) == 0) return std::wstring();
  const std::wstring out =
      std::wstring(tempDir) + L"rdp-server-ini-" + std::to_wstring(::GetCurrentProcessId()) + L".ini";
  HANDLE oh = ::CreateFileW(out.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (oh == INVALID_HANDLE_VALUE) return std::wstring();
  const WORD bom = 0xFEFF;
  DWORD wrote = 0;
  ::WriteFile(oh, &bom, sizeof(bom), &wrote, nullptr);
  ::WriteFile(oh, text.data(), static_cast<DWORD>(text.size() * sizeof(wchar_t)), &wrote, nullptr);
  ::CloseHandle(oh);
  return out;
}

bool ParseRelay(const std::string& value, std::string* host, uint16_t* port, std::string* err) {
  std::string v = value;
  if (v.empty()) {
    *err = "relay address is empty (expected host:port)";
    return false;
  }
  std::string h;
  std::string p;
  if (v[0] == '[') {
    size_t close = v.find(']');
    if (close == std::string::npos || close + 2 > v.size() || v[close + 1] != ':') {
      *err = "relay address must be [ipv6]:port";
      return false;
    }
    h = v.substr(1, close - 1);
    p = v.substr(close + 2);
  } else {
    size_t colon = v.rfind(':');
    if (colon == std::string::npos) {
      *err = "relay address must be host:port";
      return false;
    }
    h = v.substr(0, colon);
    p = v.substr(colon + 1);
  }
  if (h.empty() || h.find(' ') != std::string::npos) {
    *err = "relay host is empty or contains spaces";
    return false;
  }
  for (char c : h) {
    if (static_cast<unsigned char>(c) < 0x21 || static_cast<unsigned char>(c) > 0x7e) {
      *err = "relay host has non printable characters";
      return false;
    }
  }
  if (p.empty() || p.size() > 5) {
    *err = "relay port must be 1..65535";
    return false;
  }
  uint32_t portVal = 0;
  for (char c : p) {
    if (c < '0' || c > '9') {
      *err = "relay port must be decimal";
      return false;
    }
    portVal = portVal * 10 + static_cast<uint32_t>(c - '0');
  }
  if (portVal == 0 || portVal > 65535) {
    *err = "relay port must be 1..65535";
    return false;
  }
  *host = h;
  *port = static_cast<uint16_t>(portVal);
  return true;
}

bool ParseControlPolicyW(const std::wstring& v, ControlPolicy* out) {
  std::string s = LowerAscii(ToUtf8(TrimW(v)));
  if (s == "prompt") {
    *out = ControlPolicy::kPrompt;
    return true;
  }
  if (s == "allow") {
    *out = ControlPolicy::kAllow;
    return true;
  }
  if (s == "deny") {
    *out = ControlPolicy::kDeny;
    return true;
  }
  return false;
}

bool ParseLogLevelStr(const std::string& raw, LogLevel* out) {
  std::string s = LowerAscii(raw);
  if (s == "trace") {
    *out = LogLevel::kTrace;
  } else if (s == "debug") {
    *out = LogLevel::kDebug;
  } else if (s == "info") {
    *out = LogLevel::kInfo;
  } else if (s == "warn" || s == "warning") {
    *out = LogLevel::kWarn;
  } else if (s == "error") {
    *out = LogLevel::kError;
  } else if (s == "off") {
    *out = LogLevel::kOff;
  } else {
    return false;
  }
  return true;
}

std::vector<std::string> SplitHosts(const std::wstring& v) {
  std::vector<std::string> out;
  std::string s = ToUtf8(v);
  size_t start = 0;
  while (start <= s.size()) {
    size_t sep = s.find_first_of(";, ", start);
    std::string item = s.substr(start, sep == std::string::npos ? std::string::npos : sep - start);
    if (!item.empty()) out.push_back(LowerAscii(item));
    if (sep == std::string::npos) break;
    start = sep + 1;
  }
  return out;
}

struct CliOverrides {
  bool has_relay = false;
  std::string relay;
  bool has_key = false;
  std::string key;
  bool has_ini = false;
  std::wstring ini;
  bool has_log_level = false;
  std::string log_level;
  bool has_diag = false;
  std::string diag;
  bool has_invite_out = false;
  std::wstring invite_out;
  bool has_hold_sec = false;
  int hold_sec = 60;
};

bool ParseCli(int argc, wchar_t** argv, CliOverrides* cli, ServerConfig* cfg, std::string* err) {
  for (int i = 1; i < argc; ++i) {
    std::wstring arg = argv[i] ? argv[i] : L"";
    std::wstring value;
    bool hasValue = false;
    size_t eq = arg.find(L'=');
    if (arg.rfind(L"--", 0) == 0 && eq != std::wstring::npos) {
      value = arg.substr(eq + 1);
      arg = arg.substr(0, eq);
      hasValue = true;
    }
    auto needValue = [&](std::wstring* out) -> bool {
      if (hasValue) {
        *out = value;
        return true;
      }
      if (i + 1 >= argc) {
        *err = "missing value for option " + ToUtf8(arg);
        return false;
      }
      *out = argv[++i] ? argv[i] : L"";
      return true;
    };
    if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
      cfg->help = true;
    } else if (arg == L"--relay") {
      std::wstring v;
      if (!needValue(&v)) return false;
      cli->has_relay = true;
      cli->relay = ToUtf8(v);
    } else if (arg == L"--key") {
      std::wstring v;
      if (!needValue(&v)) return false;
      cli->has_key = true;
      cli->key = ToUtf8(v);
    } else if (arg == L"--ini") {
      std::wstring v;
      if (!needValue(&v)) return false;
      cli->has_ini = true;
      cli->ini = v;
    } else if (arg == L"--log-level") {
      std::wstring v;
      if (!needValue(&v)) return false;
      cli->has_log_level = true;
      cli->log_level = ToUtf8(v);
    } else if (arg == L"--diag") {
      std::wstring v;
      if (!needValue(&v)) return false;
      cli->has_diag = true;
      cli->diag = LowerAscii(ToUtf8(v));
    } else if (arg == L"--invite-out") {
      std::wstring v;
      if (!needValue(&v)) return false;
      cli->has_invite_out = true;
      cli->invite_out = v;
    } else if (arg == L"--hold-sec") {
      std::wstring v;
      if (!needValue(&v)) return false;
      uint64_t sec = 0;
      if (!ParseDecimalW(v, 1, 3600, &sec)) {
        *err = "--hold-sec must be 1..3600";
        return false;
      }
      cli->has_hold_sec = true;
      cli->hold_sec = static_cast<int>(sec);
    } else if (arg == L"--auto-start") {
      cfg->auto_start = true;
    } else {
      *err = "unknown option: " + ToUtf8(arg);
      return false;
    }
  }
  return true;
}

}  // namespace

const char* ControlPolicyName(ControlPolicy p) {
  switch (p) {
    case ControlPolicy::kPrompt: return "prompt";
    case ControlPolicy::kAllow: return "allow";
    case ControlPolicy::kDeny: return "deny";
  }
  return "prompt";
}

const char* LogLevelName(LogLevel level) {
  switch (level) {
    case LogLevel::kTrace: return "trace";
    case LogLevel::kDebug: return "debug";
    case LogLevel::kInfo: return "info";
    case LogLevel::kWarn: return "warn";
    case LogLevel::kError: return "error";
    case LogLevel::kOff: return "off";
  }
  return "info";
}

std::string DefaultServerName() {
  wchar_t name[256] = {};
  DWORD len = static_cast<DWORD>(_countof(name));
  if (!::GetComputerNameW(name, &len)) return "rdp-server";
  std::string s;
  for (DWORD i = 0; i < len; ++i) {
    wchar_t c = name[i];
    bool ok = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') ||
              c == L'_' || c == L'-' || c == L'.';
    if (ok) {
      s.push_back(static_cast<char>(c));
    } else {
      s.push_back('-');
    }
    if (s.size() >= 32) break;
  }
  if (s.empty()) s = "rdp-server";
  return s;
}

std::string UsageText() {
  return "RdpServer.exe [--relay host:port] [--key K] [--ini path] [--log-level L]\n"
         "             [--diag sharing|attendee|relay|selfcheck|serving] [--auto-start]\n"
         "             [--invite-out path] [--hold-sec N]\n"
         "  environment: RDP_RELAY_HOST RDP_RELAY_PORT RDP_KEY RDP_LOG_LEVEL RDP_DIAG_TIMEOUT_MS\n"
         "  --diag attendee: --invite-out writes the unmodified UTF-8 invitation,\n"
         "                   --hold-sec N keeps the session open N seconds (default 60).\n";
}

bool ValidateKey(const std::string& key, std::string* why) {
  if (key.empty()) {
    if (why) *why = "KEY is empty (set [key] value in server.ini, RDP_KEY, or --key)";
    return false;
  }
  if (!proto::ValidKey(key)) {
    if (why) *why = "KEY must be 8..64 chars of [A-Za-z0-9_-]";
    return false;
  }
  return true;
}

bool LoadServerConfig(int argc, wchar_t** argv, ServerConfig* cfg, std::string* err) {
  if (!cfg) {
    if (err) *err = "null config";
    return false;
  }
  CliOverrides cli;
  std::string localErr;
  if (!ParseCli(argc, argv, &cli, cfg, &localErr)) {
    if (err) *err = localErr;
    return false;
  }

  cfg->exe_dir_w = path::ExecutableDirectory();
  cfg->scripts_dir_w = L"C:\\ProgramData\\RdpRemote\\scripts";
  cfg->server_name = DefaultServerName();

  // ---- defaults ------------------------------------------------------
  cfg->relay_host = "127.0.0.1";
  cfg->relay_port = 7443;
  cfg->attendee_limit = 5;
  cfg->control_policy = ControlPolicy::kPrompt;
  cfg->auth_group = "rdp-share";
  cfg->download_max_mb = 256;
  cfg->log_level = LogLevel::kInfo;
  cfg->diag_timeout_ms = 20000;

  // ---- INI -----------------------------------------------------------
  std::wstring iniPath;
  if (cli.has_ini) {
    iniPath = IsAbsolutePathW(cli.ini) ? cli.ini : (cfg->exe_dir_w + L"\\" + cli.ini);
    if (::GetFileAttributesW(iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
      if (err) *err = "--ini file not found: " + ToUtf8(cli.ini);
      return false;
    }
  } else {
    iniPath = cfg->exe_dir_w + L"\\" + kIniName;
  }
  cfg->ini_path_w = iniPath;
  cfg->ini_path = ToUtf8(FileNameOf(iniPath));
  cfg->ini_loaded = ::GetFileAttributesW(iniPath.c_str()) != INVALID_FILE_ATTRIBUTES;

  std::wstring readIniPath = iniPath;
  std::wstring tempIni;
  if (cfg->ini_loaded && HasUtf8Bom(iniPath)) {
    tempIni = ConvertBomIniToTemp(iniPath);
    if (!tempIni.empty()) readIniPath = tempIni;
  }
  struct TempIniGuard {
    std::wstring path;
    ~TempIniGuard() {
      if (!path.empty()) ::DeleteFileW(path.c_str());
    }
  } tempIniGuard{tempIni};

  if (cfg->ini_loaded) {
    std::wstring host = IniString(readIniPath, L"relay", L"host", L"127.0.0.1");
    std::wstring port = IniString(readIniPath, L"relay", L"port", L"7443");
    cfg->relay_host = ToUtf8(host);
    uint64_t portVal = 0;
    if (!ParseDecimalW(port, 1, 65535, &portVal)) {
      if (err) *err = "server.ini [relay] port must be 1..65535";
      return false;
    }
    cfg->relay_port = static_cast<uint16_t>(portVal);

    cfg->key = ToUtf8(IniString(readIniPath, L"key", L"value", L""));

    std::wstring srvName = IniString(readIniPath, L"server", L"name", L"");
    if (!srvName.empty()) cfg->server_name = ToUtf8(srvName);

    std::wstring limit = IniString(readIniPath, L"sharing", L"attendee_limit", L"5");
    uint64_t limitVal = 0;
    if (!ParseDecimalW(limit, 1, 8, &limitVal)) {
      if (err) *err = "server.ini [sharing] attendee_limit must be 1..8";
      return false;
    }
    cfg->attendee_limit = static_cast<int>(limitVal);

    std::wstring policy = IniString(readIniPath, L"sharing", L"allow_control", L"prompt");
    if (!ParseControlPolicyW(policy, &cfg->control_policy)) {
      if (err) *err = "server.ini [sharing] allow_control must be prompt|allow|deny";
      return false;
    }
    std::wstring group = IniString(readIniPath, L"sharing", L"group", L"rdp-share");
    if (!group.empty()) cfg->auth_group = ToUtf8(group);

    std::wstring dlDir = IniString(readIniPath, L"download", L"dir", L"downloads");
    std::wstring dlMax = IniString(readIniPath, L"download", L"max_mb", L"256");
    uint64_t mbVal = 0;
    if (!ParseDecimalW(dlMax, 1, 65536, &mbVal)) {
      if (err) *err = "server.ini [download] max_mb must be 1..65536";
      return false;
    }
    cfg->download_max_mb = mbVal;
    std::wstring allow = IniString(readIniPath, L"download", L"allow_hosts", L"");
    cfg->download_allow_hosts = SplitHosts(allow);
    cfg->download_dir_w = ResolveUnderExe(cfg->exe_dir_w, dlDir);

    std::wstring logLevel = IniString(readIniPath, L"log", L"level", L"info");
    if (!ParseLogLevelStr(LowerAscii(ToUtf8(logLevel)), &cfg->log_level)) {
      if (err) *err = "server.ini [log] level must be trace|debug|info|warn|error|off";
      return false;
    }
    std::wstring logFile = IniString(readIniPath, L"log", L"file", L"logs\\server.log");
    cfg->log_file_w = logFile.empty() ? std::wstring() : ResolveUnderExe(cfg->exe_dir_w, logFile);
  } else {
    cfg->download_dir_w = cfg->exe_dir_w + L"\\downloads";
    cfg->log_file_w = cfg->exe_dir_w + L"\\logs\\server.log";
  }
  if (cfg->download_dir_w.empty()) cfg->download_dir_w = cfg->exe_dir_w + L"\\downloads";
  cfg->download_dir_display = ToUtf8(FileNameOf(cfg->download_dir_w));
  cfg->log_file_display = cfg->log_file_w.empty() ? "" : ToUtf8(FileNameOf(cfg->log_file_w));

  // ---- environment ---------------------------------------------------
  if (const wchar_t* v = _wgetenv(L"RDP_RELAY_HOST")) {
    std::wstring t = TrimW(v);
    if (!t.empty()) cfg->relay_host = ToUtf8(t);
  }
  if (const wchar_t* v = _wgetenv(L"RDP_RELAY_PORT")) {
    uint64_t p = 0;
    if (!ParseDecimalW(v, 1, 65535, &p)) {
      if (err) *err = "RDP_RELAY_PORT must be 1..65535";
      return false;
    }
    cfg->relay_port = static_cast<uint16_t>(p);
  }
  if (const wchar_t* v = _wgetenv(L"RDP_KEY")) {
    std::wstring t = TrimW(v);
    if (!t.empty()) cfg->key = ToUtf8(t);
  }
  if (const wchar_t* v = _wgetenv(L"RDP_LOG_LEVEL")) {
    if (!ParseLogLevelStr(LowerAscii(ToUtf8(TrimW(v))), &cfg->log_level)) {
      if (err) *err = "RDP_LOG_LEVEL must be trace|debug|info|warn|error|off";
      return false;
    }
  }
  if (const wchar_t* v = _wgetenv(L"RDP_DIAG_TIMEOUT_MS")) {
    uint64_t ms = 0;
    if (!ParseDecimalW(v, 100, 600000, &ms)) {
      if (err) *err = "RDP_DIAG_TIMEOUT_MS must be 100..600000";
      return false;
    }
    cfg->diag_timeout_ms = static_cast<int>(ms);
    cfg->diag_timeout_from_env = true;
  }

  // ---- command line (highest precedence) -----------------------------
  if (cli.has_relay) {
    if (!ParseRelay(cli.relay, &cfg->relay_host, &cfg->relay_port, &localErr)) {
      if (err) *err = "--relay: " + localErr;
      return false;
    }
  }
  if (cli.has_key) cfg->key = cli.key;
  if (cli.has_log_level) {
    if (!ParseLogLevelStr(cli.log_level, &cfg->log_level)) {
      if (err) *err = "--log-level must be trace|debug|info|warn|error|off";
      return false;
    }
  }
  if (cli.has_diag) {
    const std::string& d = cli.diag;
    if (d != "sharing" && d != "attendee" && d != "relay" && d != "selfcheck" && d != "serving") {
      if (err) *err = "--diag must be sharing|attendee|relay|selfcheck|serving";
      return false;
    }
    cfg->diag_mode = d;
  }
  if (cli.has_hold_sec) {
    cfg->hold_sec = cli.hold_sec;
    cfg->hold_sec_set = true;
  }
  if (cli.has_invite_out) {
    if (cli.invite_out.empty()) {
      if (err) *err = "--invite-out path is empty";
      return false;
    }
    if (IsAbsolutePathW(cli.invite_out)) {
      cfg->invite_out_w = cli.invite_out;
    } else {
      wchar_t cwd[MAX_PATH] = {};
      if (::GetCurrentDirectoryW(MAX_PATH, cwd) == 0) {
        if (err) *err = "cannot resolve --invite-out against the current directory";
        return false;
      }
      cfg->invite_out_w = std::wstring(cwd) + L"\\" + cli.invite_out;
    }
    cfg->invite_out_display = ToUtf8(FileNameOf(cfg->invite_out_w));
  }

  // relay address may also come from a bare "<host>:<port>" --relay value already parsed;
  // validate the merged result so a bad INI/env value is caught before use.
  {
    std::string host;
    uint16_t port = 0;
    if (!ParseRelay(cfg->relay_host + ":" + std::to_string(cfg->relay_port), &host, &port,
                    &localErr)) {
      if (err) *err = "invalid relay address: " + localErr;
      return false;
    }
    cfg->relay_host = host;
    cfg->relay_port = port;
  }
  if (!proto::ValidName(cfg->server_name)) {
    cfg->server_name = "rdp-server";
  }
  return true;
}

}  // namespace server
}  // namespace rdp

