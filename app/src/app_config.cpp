#include "rdp_unified/app_config.h"

#include <windows.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>

#include "rdp/protocol.h"
#include "rdp/utf.h"

namespace rdpu {
namespace {

std::wstring ExeDir() {
  wchar_t buf[MAX_PATH * 2] = {};
  const DWORD n = ::GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
  std::wstring p(buf, n);
  const size_t slash = p.find_last_of(L"\\/");
  return slash == std::wstring::npos ? L"." : p.substr(0, slash);
}

std::wstring LocalRoot() {
  wchar_t* base = nullptr;
  size_t len = 0;
  _wdupenv_s(&base, &len, L"LOCALAPPDATA");
  std::wstring root = (base && *base) ? base : ExeDir().c_str();
  if (base) free(base);
  root += L"\\RdpUnified";
  ::CreateDirectoryW(root.c_str(), nullptr);
  return root;
}
std::wstring ReadIni(const std::wstring& path, const wchar_t* section, const wchar_t* key,
                     const std::wstring& dflt, bool* found) {
  wchar_t buf[512] = {};
  ::GetPrivateProfileStringW(section, key, dflt.c_str(), buf, 511, path.c_str());
  const std::wstring v(buf);
  if (found) *found = !v.empty() && v != dflt;
  return v;
}

std::string SanitizeId(const std::string& raw) {
  std::string out;
  for (char c : raw) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
                    c == '-';
    if (ok) out.push_back(c);
    if (out.size() >= 32) break;
  }
  return out;
}

std::string RandomSuffix() {
  static const char* kHex = "0123456789ABCDEF";
  std::string s;
  for (int i = 0; i < 6; ++i) {
    const unsigned v = static_cast<unsigned>(::GetTickCount64() >> (i * 3)) ^
                       static_cast<unsigned>(::GetCurrentProcessId() * (i + 7)) ^
                       static_cast<unsigned>(::GetTickCount() >> (i + 1));
    s.push_back(kHex[v % 16]);
  }
  return s;
}

std::string HostName() {
  wchar_t buf[256] = {};
  DWORD n = 256;
  if (!::GetComputerNameW(buf, &n)) return "DEVICE";
  return rdp::ToUtf8(std::wstring(buf, n));
}

}  // namespace

std::string MakeDeviceId() {
  std::string host = SanitizeId(HostName());
  if (host.empty()) host = "DEVICE";
  if (host.size() > 20) host.resize(20);
  return host + "-" + RandomSuffix();
}

bool ValidDeviceId(const std::string& id, std::string* why) {
  if (!rdp::proto::ValidKey(id)) {
    if (why) *why = "设备 ID 必须是 8..64 位字母/数字/下划线/短横线";
    return false;
  }
  return true;
}

bool LoadAppConfig(int argc, wchar_t** argv, AppConfig* cfg, std::string* err) {
  if (!cfg) return false;
  const std::wstring dir = ExeDir();
  // Portable mode: an ini next to the exe wins (dev / green build). Otherwise all
  // user data lives under %LOCALAPPDATA%\RdpUnified so a read-only install dir or a
  // single-file EXE still works.
  const std::wstring portableIni = dir + L"\\remotedesktop.ini";
  const bool portable = ::GetFileAttributesW(portableIni.c_str()) != INVALID_FILE_ATTRIBUTES;
  const std::wstring dataRoot = portable ? dir : LocalRoot();
  const std::wstring ini = dataRoot + L"\\remotedesktop.ini";
  cfg->iniPath = rdp::ToUtf8(ini);

  bool found = false;
  cfg->relayHost = rdp::ToUtf8(ReadIni(ini, L"relay", L"host", L"", &found));
  const std::wstring portW = ReadIni(ini, L"relay", L"port", L"7443", nullptr);
  cfg->relayPort = static_cast<uint16_t>(_wtoi(portW.c_str()));
  const std::wstring tlsW = ReadIni(ini, L"relay", L"tls", L"0", nullptr);
  cfg->relayTls = (tlsW == L"1" || tlsW == L"true" || tlsW == L"yes");
  cfg->relayToken = rdp::ToUtf8(ReadIni(ini, L"relay", L"token", L"", nullptr));
  cfg->relayTlsPin = rdp::ToUtf8(ReadIni(ini, L"relay", L"tls_pin", L"", nullptr));

  cfg->deviceId = rdp::ToUtf8(ReadIni(ini, L"device", L"id", L"", &found));
  cfg->displayName = rdp::ToUtf8(ReadIni(ini, L"device", L"name", L"", &found));
  const std::wstring approvalW = ReadIni(ini, L"session", L"require_approval", L"1", nullptr);
  cfg->requireApproval = (approvalW == L"1" || approvalW == L"true" || approvalW == L"yes");
  const std::wstring smartW = ReadIni(ini, L"session", L"smart_sizing", L"1", nullptr);
  cfg->smartSizing = (smartW == L"1" || smartW == L"true" || smartW == L"yes");
  cfg->logLevel = rdp::ToUtf8(ReadIni(ini, L"log", L"level", L"info", nullptr));
  const std::wstring logW = ReadIni(ini, L"log", L"file", L"logs\\remotedesktop.log", nullptr);
  std::wstring logPath = logW;
  if (logPath.find(L':') == std::wstring::npos && logPath.rfind(L"\\\\", 0) != 0) {
    logPath = dataRoot + L"\\" + logPath;
  }
  cfg->logFile = rdp::ToUtf8(logPath);

  // ---- environment overrides -------------------------------------------------
  auto envW = [](const wchar_t* name) -> std::wstring {
    wchar_t buf[512] = {};
    const DWORD n = ::GetEnvironmentVariableW(name, buf, 511);
    return n > 0 ? std::wstring(buf, n) : std::wstring();
  };
  const std::wstring envHost = envW(L"RDP_RELAY_HOST");
  if (!envHost.empty()) cfg->relayHost = rdp::ToUtf8(envHost);
  const std::wstring envPort = envW(L"RDP_RELAY_PORT");
  if (!envPort.empty()) cfg->relayPort = static_cast<uint16_t>(_wtoi(envPort.c_str()));
  const std::wstring envTls = envW(L"RDP_RELAY_TLS");
  if (!envTls.empty()) cfg->relayTls = (envTls == L"1" || envTls == L"true" || envTls == L"yes");
  const std::wstring envToken = envW(L"RDP_RELAY_TOKEN");
  if (!envToken.empty()) cfg->relayToken = rdp::ToUtf8(envToken);
  const std::wstring envPin = envW(L"RDP_RELAY_TLS_PIN");
  if (!envPin.empty()) cfg->relayTlsPin = rdp::ToUtf8(envPin);
  const std::wstring envId = envW(L"RDP_DEVICE_ID");
  if (!envId.empty()) cfg->deviceId = rdp::ToUtf8(envId);
  const std::wstring envName = envW(L"RDP_DISPLAY_NAME");
  if (!envName.empty()) cfg->displayName = rdp::ToUtf8(envName);

  // ---- command line ----------------------------------------------------------
  for (int i = 1; i < argc; ++i) {
    const std::wstring a = argv[i] ? argv[i] : L"";
    auto next = [&](std::wstring* out) -> bool {
      if (i + 1 >= argc) return false;
      *out = argv[++i] ? argv[i] : L"";
      return true;
    };
    std::wstring v;
    if (a == L"--relay" && next(&v)) {
      const std::string s = rdp::ToUtf8(v);
      const size_t colon = s.rfind(':');
      if (colon != std::string::npos) {
        cfg->relayHost = s.substr(0, colon);
        cfg->relayPort = static_cast<uint16_t>(std::atoi(s.substr(colon + 1).c_str()));
      } else {
        cfg->relayHost = s;
      }
    } else if (a == L"--device-id" && next(&v)) {
      cfg->deviceId = rdp::ToUtf8(v);
    } else if (a == L"--name" && next(&v)) {
      cfg->displayName = rdp::ToUtf8(v);
    } else if (a == L"--log-level" && next(&v)) {
      cfg->logLevel = rdp::ToUtf8(v);
    } else if (a == L"--no-sharing") {
      cfg->enableSharing = false;
    } else if (a == L"--connect" && next(&v)) {
      cfg->autoConnectId = rdp::ToUtf8(v);
    } else if (a == L"--relay-tls") {
      cfg->relayTls = true;
    } else if (a == L"--relay-token" && next(&v)) {
      cfg->relayToken = rdp::ToUtf8(v);
    } else if (a == L"--relay-tls-pin" && next(&v)) {
      cfg->relayTlsPin = rdp::ToUtf8(v);
    } else if (a == L"--no-approval") {
      cfg->requireApproval = false;
    }
  }

  if (cfg->displayName.empty()) cfg->displayName = HostName();
  if (cfg->deviceId.empty()) {
    cfg->deviceId = MakeDeviceId();
    cfg->generatedDeviceId = true;
    cfg->notes.push_back("已生成新的设备 ID 并写入 remotedesktop.ini");
  }
  std::string why;
  if (!ValidDeviceId(cfg->deviceId, &why)) {
    if (err) *err = "设备 ID 非法: " + why + "（当前: " + cfg->deviceId + "）";
    return false;
  }
  if (cfg->relayHost.empty()) {
    cfg->notes.push_back("未配置中转地址：请在界面填写 Relay 地址或写入 remotedesktop.ini [relay] host");
  }
  if (err) err->clear();
  return true;
}

namespace {

bool WriteIniToPath(const std::wstring& ini, const AppConfig& cfg, DWORD* outErr, std::string* stage) {
  const size_t slash = ini.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    ::CreateDirectoryW(ini.substr(0, slash).c_str(), nullptr);
  }
  const std::wstring tmp = ini + L"." + std::to_wstring(::GetCurrentProcessId()) + L".tmp";
  auto w = [](const std::string& s) { return rdp::ToWide(s); };
  ::SetFileAttributesW(tmp.c_str(), FILE_ATTRIBUTE_NORMAL);
  ::DeleteFileW(tmp.c_str());
  if (::GetFileAttributesW(ini.c_str()) != INVALID_FILE_ATTRIBUTES) {
    ::CopyFileW(ini.c_str(), tmp.c_str(), FALSE);
    ::SetFileAttributesW(tmp.c_str(), FILE_ATTRIBUTE_NORMAL);
  }
  BOOL ok = TRUE;
  ok = ok && ::WritePrivateProfileStringW(L"device", L"id", w(cfg.deviceId).c_str(), tmp.c_str());
  ok = ok && ::WritePrivateProfileStringW(L"device", L"name", w(cfg.displayName).c_str(), tmp.c_str());
  ok = ok && ::WritePrivateProfileStringW(L"relay", L"host", w(cfg.relayHost).c_str(), tmp.c_str());
  wchar_t port[16] = {};
  _snwprintf_s(port, 16, _TRUNCATE, L"%u", static_cast<unsigned>(cfg.relayPort));
  ok = ok && ::WritePrivateProfileStringW(L"relay", L"port", port, tmp.c_str());
  ok = ok && ::WritePrivateProfileStringW(L"relay", L"tls", cfg.relayTls ? L"1" : L"0", tmp.c_str());
  ok = ok && ::WritePrivateProfileStringW(L"relay", L"token", w(cfg.relayToken).c_str(), tmp.c_str());
  ok = ok && ::WritePrivateProfileStringW(L"relay", L"tls_pin", w(cfg.relayTlsPin).c_str(), tmp.c_str());
  ok = ok && ::WritePrivateProfileStringW(L"session", L"require_approval", cfg.requireApproval ? L"1" : L"0", tmp.c_str());
  ok = ok && ::WritePrivateProfileStringW(L"session", L"smart_sizing", cfg.smartSizing ? L"1" : L"0", tmp.c_str());
  ok = ok && ::WritePrivateProfileStringW(L"log", L"level", w(cfg.logLevel).c_str(), tmp.c_str());
  const DWORD writeErr = ok ? 0 : ::GetLastError();
  ::WritePrivateProfileStringW(nullptr, nullptr, nullptr, tmp.c_str());
  ::WritePrivateProfileStringW(nullptr, nullptr, nullptr, ini.c_str());
  if (!ok) {
    if (outErr) *outErr = writeErr;
    if (stage) *stage = "write";
    ::DeleteFileW(tmp.c_str());
    return false;
  }
  ::SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_NORMAL);
  bool moved = false;
  DWORD lastErr = 0;
  for (int attempt = 0; attempt < 5; ++attempt) {
    if (::MoveFileExW(tmp.c_str(), ini.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      moved = true;
      break;
    }
    lastErr = ::GetLastError();
    ::Sleep(30);
  }
  if (!moved) {
    if (::CopyFileW(tmp.c_str(), ini.c_str(), FALSE)) {
      ::DeleteFileW(tmp.c_str());
      moved = true;
    } else {
      lastErr = ::GetLastError();
    }
  }
  if (!moved) {
    if (outErr) *outErr = lastErr;
    if (stage) *stage = "replace";
    ::DeleteFileW(tmp.c_str());
    return false;
  }
  return true;
}

}  // namespace

bool SaveAppConfig(const AppConfig& cfg, std::string* err) {
  const std::wstring ini = rdp::ToWide(cfg.iniPath);
  DWORD code = 0;
  std::string stage;
  if (WriteIniToPath(ini, cfg, &code, &stage)) {
    if (err) err->clear();
    return true;
  }
  // If the exe/portable directory is read-only (ERROR_ACCESS_DENIED = 5), fall back
  // to %LOCALAPPDATA%\RdpUnified\remotedesktop.ini which is always user-writable.
  const std::wstring fallbackIni = LocalRoot() + L"\\remotedesktop.ini";
  if (fallbackIni != ini) {
    DWORD fbCode = 0;
    std::string fbStage;
    if (WriteIniToPath(fallbackIni, cfg, &fbCode, &fbStage)) {
      if (err) err->clear();
      return true;
    }
    code = fbCode;
    stage = fbStage;
  }
  if (err) *err = stage + " failed: " + std::to_string(code);
  return false;
}

}  // namespace rdpu






