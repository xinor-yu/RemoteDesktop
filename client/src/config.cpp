#include "rdp_client/config.h"

#include <cstdlib>
#include <cwchar>

#include "rdp/protocol.h"
#include "rdp/utf.h"
#include "rdp_client/util.h"

namespace rdpc {
namespace {

constexpr const wchar_t* kDefaultKey = L"CHANGE-ME-1234";

std::wstring GetEnvW(const wchar_t* name) {
  DWORD n = ::GetEnvironmentVariableW(name, nullptr, 0);
  if (n == 0) return std::wstring();
  std::wstring buf(n, L'\0');
  DWORD got = ::GetEnvironmentVariableW(name, &buf[0], n);
  if (got == 0 || got >= n) return std::wstring();
  buf.resize(got);
  return buf;
}

std::wstring IniGetW(const std::wstring& ini, const wchar_t* section, const wchar_t* key,
                     const wchar_t* dflt) {
  wchar_t buf[2048] = {};
  ::GetPrivateProfileStringW(section, key, dflt, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])),
                             ini.c_str());
  return std::wstring(buf);
}

bool ParsePortText(const std::string& text, uint16_t* out) {
  std::string s = TrimAscii(text);
  if (s.empty() || s.size() > 5) return false;
  int v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + (c - '0');
  }
  if (v < 1 || v > 65535) return false;
  *out = static_cast<uint16_t>(v);
  return true;
}

bool ParseBoolText(const std::string& text, bool* out) {
  std::string s = ToLowerAscii(TrimAscii(text));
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

bool ParsePositiveInt(const std::string& text, int minValue, int maxValue, int* out) {
  std::string s = TrimAscii(text);
  if (s.empty() || s.size() > 9) return false;
  long v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + (c - '0');
  }
  if (v < minValue || v > maxValue) return false;
  *out = static_cast<int>(v);
  return true;
}

void AddNote(ClientConfig* cfg, const std::string& note) { cfg->notes.push_back(note); }

// Command-line paths are relative to the current directory (normal CLI behaviour);
// only the default client.ini and the log file follow the executable directory.
std::wstring ResolveFromCwd(const std::wstring& p) {
  if (p.empty() || IsAbsolutePath(p)) return p;
  wchar_t cwd[MAX_PATH] = {};
  if (::GetCurrentDirectoryW(MAX_PATH, cwd) == 0) return p;
  return JoinPath(cwd, p);
}

}  // namespace

bool ParseLogLevel(const std::string& name, rdp::LogLevel* level) {
  const std::string s = ToLowerAscii(TrimAscii(name));
  if (s == "trace") {
    *level = rdp::LogLevel::kTrace;
  } else if (s == "debug") {
    *level = rdp::LogLevel::kDebug;
  } else if (s == "info" || s.empty()) {
    *level = rdp::LogLevel::kInfo;
  } else if (s == "warn" || s == "warning") {
    *level = rdp::LogLevel::kWarn;
  } else if (s == "error") {
    *level = rdp::LogLevel::kError;
  } else if (s == "off" || s == "none") {
    *level = rdp::LogLevel::kOff;
  } else {
    return false;
  }
  return true;
}

bool IsValidDiagMode(const std::string& mode) {
  return mode.empty() || mode == "selfcheck" || mode == "relay" || mode == "viewer";
}

bool ValidateKey(const std::string& key, std::string* why) {
  if (rdp::proto::ValidKey(key)) return true;
  if (why) {
    if (key.size() < 8) {
      *why = "KEY 太短：必须为 8..64 个字符";
    } else if (key.size() > 64) {
      *why = "KEY 太长：必须为 8..64 个字符";
    } else {
      *why = "KEY 含非法字符：只允许 A-Z a-z 0-9 _ -";
    }
  }
  return false;
}

bool LoadClientConfig(int argc, const wchar_t* const* argv, ClientConfig* cfg, ConfigResult* res) {
  if (!cfg || !res) return false;
  *cfg = ClientConfig();
  *res = ConfigResult();

  auto fail = [&](const std::string& message) {
    res->ok = false;
    res->error = message;
    return false;
  };

  // ---------------------------------------------------------------- INI path
  // --ini must win over the default location, so scan argv for it first.
  std::wstring iniOverride;
  for (int i = 1; i < argc; ++i) {
    std::wstring a = argv[i] ? argv[i] : L"";
    if (a == L"--ini" && i + 1 < argc) {
      iniOverride = argv[i + 1];
    } else if (a.rfind(L"--ini=", 0) == 0) {
      iniOverride = a.substr(6);
    }
  }
  cfg->iniPath = iniOverride.empty() ? ResolveFromExeDir(L"client.ini") : ResolveFromCwd(iniOverride);
  cfg->iniFound = FileExists(cfg->iniPath);
  if (!iniOverride.empty() && !cfg->iniFound) {
    AddNote(cfg, "指定的 INI 文件不存在，使用默认值: " + rdp::ToUtf8(cfg->iniPath));
  }

  // ---------------------------------------------------------------- INI values
  if (cfg->iniFound) {
    const std::wstring& ini = cfg->iniPath;
    std::string host = rdp::ToUtf8(IniGetW(ini, L"relay", L"host", L"127.0.0.1"));
    if (!host.empty()) cfg->relayHost = host;

    std::string port = rdp::ToUtf8(IniGetW(ini, L"relay", L"port", L"7443"));
    uint16_t p = 0;
    if (ParsePortText(port, &p)) {
      cfg->relayPort = p;
    } else {
      AddNote(cfg, "client.ini [relay] port 非法，已忽略: " + port);
    }

    std::string key = rdp::ToUtf8(IniGetW(ini, L"key", L"value", L""));
    if (!key.empty()) cfg->key = TrimAscii(key);

    std::string smart = rdp::ToUtf8(IniGetW(ini, L"viewer", L"smart_sizing", L"1"));
    bool b = true;
    if (ParseBoolText(smart, &b)) cfg->smartSizing = b;

    std::string control = rdp::ToUtf8(IniGetW(ini, L"viewer", L"request_control", L"0"));
    if (ParseBoolText(control, &b)) cfg->requestControl = b;

    std::string level = rdp::ToUtf8(IniGetW(ini, L"log", L"level", L"info"));
    if (!level.empty()) cfg->logLevelName = ToLowerAscii(TrimAscii(level));

    std::wstring logFile = IniGetW(ini, L"log", L"file", L"logs\\client.log");
    if (!logFile.empty()) cfg->logFile = logFile;

    std::wstring name = IniGetW(ini, L"client", L"name", L"");
    if (!name.empty()) {
      cfg->clientName = SanitizeClientName(rdp::ToUtf8(name), nullptr);
    }
  }
  if (cfg->key.empty()) {
    cfg->key = rdp::ToUtf8(kDefaultKey);
    cfg->keyFromDefault = true;
  }
  if (cfg->logLevelName.empty()) cfg->logLevelName = "info";
  if (cfg->logFile.empty()) cfg->logFile = L"logs\\client.log";

  // ---------------------------------------------------------------- environment
  std::wstring envHost = GetEnvW(L"RDP_RELAY_HOST");
  if (!envHost.empty()) cfg->relayHost = TrimAscii(rdp::ToUtf8(envHost));

  std::wstring envPort = GetEnvW(L"RDP_RELAY_PORT");
  if (!envPort.empty()) {
    uint16_t p = 0;
    if (ParsePortText(rdp::ToUtf8(envPort), &p)) {
      cfg->relayPort = p;
    } else {
      AddNote(cfg, "环境变量 RDP_RELAY_PORT 非法，已忽略");
    }
  }

  std::wstring envKey = GetEnvW(L"RDP_KEY");
  if (!envKey.empty()) {
    cfg->key = TrimAscii(rdp::ToUtf8(envKey));
    cfg->keyFromDefault = false;
  }

  std::wstring envLevel = GetEnvW(L"RDP_LOG_LEVEL");
  if (!envLevel.empty()) cfg->logLevelName = ToLowerAscii(TrimAscii(rdp::ToUtf8(envLevel)));

  std::wstring envDiagTimeout = GetEnvW(L"RDP_DIAG_TIMEOUT_MS");
  if (!envDiagTimeout.empty()) {
    int ms = 0;
    if (ParsePositiveInt(rdp::ToUtf8(envDiagTimeout), 100, 600000, &ms)) {
      cfg->diagTimeoutMs = ms;
    } else {
      AddNote(cfg, "环境变量 RDP_DIAG_TIMEOUT_MS 非法，已忽略");
    }
  }

  // ---------------------------------------------------------------- command line
  bool relayFromCli = false;
  for (int i = 1; i < argc; ++i) {
    std::wstring arg = argv[i] ? argv[i] : L"";
    std::wstring value;
    bool hasValue = false;
    const size_t eq = arg.find(L'=');
    if (arg.rfind(L"--", 0) == 0 && eq != std::wstring::npos) {
      value = arg.substr(eq + 1);
      arg = arg.substr(0, eq);
      hasValue = true;
    }
    auto takeValue = [&](const wchar_t* what) -> bool {
      if (hasValue) return true;
      if (i + 1 < argc) {
        value = argv[++i] ? argv[i] : L"";
        return true;
      }
      res->error = std::string("参数缺少取值: ") + rdp::ToUtf8(what);
      return false;
    };

    if (arg == L"--relay") {
      if (!takeValue(L"--relay")) return fail(res->error);
      std::string host;
      uint16_t port = cfg->relayPort;
      std::string perr;
      if (!SplitHostPort(rdp::ToUtf8(value), &host, &port, &perr)) return fail("--relay 非法: " + perr);
      cfg->relayHost = host;
      cfg->relayPort = port;
      relayFromCli = true;
    } else if (arg == L"--key") {
      if (!takeValue(L"--key")) return fail(res->error);
      cfg->key = TrimAscii(rdp::ToUtf8(value));
      cfg->keyFromDefault = false;
    } else if (arg == L"--ini") {
      if (!takeValue(L"--ini")) return fail(res->error);  // already handled above
    } else if (arg == L"--log-level") {
      if (!takeValue(L"--log-level")) return fail(res->error);
      cfg->logLevelName = ToLowerAscii(TrimAscii(rdp::ToUtf8(value)));
    } else if (arg == L"--diag") {
      if (!takeValue(L"--diag")) return fail(res->error);
      cfg->diagMode = ToLowerAscii(TrimAscii(rdp::ToUtf8(value)));
    } else if (arg == L"--invite") {
      if (!takeValue(L"--invite")) return fail(res->error);
      cfg->invitePath = ResolveFromCwd(value);
    } else if (arg == L"--out") {
      if (!takeValue(L"--out")) return fail(res->error);
      cfg->outDir = ResolveFromCwd(value);
    } else if (arg == L"--client-name") {
      if (!takeValue(L"--client-name")) return fail(res->error);
      cfg->clientName = SanitizeClientName(rdp::ToUtf8(value), nullptr);
    } else if (arg == L"--auto-connect") {
      cfg->autoConnect = true;
    } else if (arg == L"--direct") {
      cfg->directConnect = true;
    } else if (arg == L"--diag-timeout") {
      if (!takeValue(L"--diag-timeout")) return fail(res->error);
      int ms = 0;
      if (!ParsePositiveInt(rdp::ToUtf8(value), 100, 600000, &ms)) return fail("--diag-timeout 非法");
      cfg->diagTimeoutMs = ms;
    } else if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
      return fail("HELP");
    } else if (arg == L"--version") {
      return fail("VERSION");
    } else if (!arg.empty()) {
      AddNote(cfg, "忽略未知参数: " + rdp::ToUtf8(arg));
    }
  }
  if (relayFromCli) AddNote(cfg, "中继地址来自命令行");

  // ---------------------------------------------------------------- derive + validate
  if (cfg->clientName.empty()) {
    cfg->clientName = SanitizeClientName(HostName(), "client");
  }
  if (!cfg->clientName.empty() && !rdp::proto::ValidName(cfg->clientName)) {
    cfg->clientName = SanitizeClientName(cfg->clientName, "client");
  }

  if (cfg->relayHost.empty()) return fail("中继地址为空（--relay host:port 或 client.ini [relay] host）");
  if (cfg->relayPort == 0) return fail("中继端口非法（1..65535）");

  std::string why;
  if (!ValidateKey(cfg->key, &why)) {
    // BUG-004: --diag relay must fail with 6 (protocol/relay error), not 2 (config).
    // The KEY is sent verbatim so the relay answers ERR 1003, which the relay diag
    // reports with exit code 6; the UI still refuses to connect with a bad KEY.
    if (cfg->diagMode == "relay") {
      AddNote(cfg, std::string("KEY 非法，交由中继判定（--diag relay）: ") + why);
    } else {
      return fail(std::string("KEY 非法: ") + why);
    }
  }

  if (!ParseLogLevel(cfg->logLevelName, &cfg->logLevel)) {
    return fail("日志级别非法: " + cfg->logLevelName + "（trace|debug|info|warn|error|off）");
  }
  if (!IsValidDiagMode(cfg->diagMode)) {
    return fail("--diag 模式非法: " + cfg->diagMode + "（selfcheck|relay|viewer）");
  }
  if (cfg->diagMode == "viewer") {
    if (cfg->invitePath.empty()) return fail("--diag viewer 需要 --invite <invitation 文件>");
    if (!FileExists(cfg->invitePath)) {
      return fail("invitation 文件不存在: " + rdp::ToUtf8(cfg->invitePath));
    }
  }

  // Log file: relative paths resolve against the executable directory.
  if (cfg->logFile != L"none") {
    cfg->logFile = ResolveFromExeDir(cfg->logFile);
  } else {
    cfg->logFile.clear();
  }

  if (cfg->outDir.empty()) {
    cfg->outDir = L"artifacts\\C-client";
    if (!IsAbsolutePath(cfg->outDir)) {
      wchar_t cwd[MAX_PATH] = {};
      if (::GetCurrentDirectoryW(MAX_PATH, cwd) > 0) {
        cfg->outDir = JoinPath(cwd, cfg->outDir);
      } else {
        cfg->outDir = ResolveFromExeDir(cfg->outDir);
      }
    }
  }

  res->ok = true;
  return true;
}

}  // namespace rdpc
