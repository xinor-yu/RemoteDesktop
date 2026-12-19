#include "relay_manager.h"

#include <windows.h>

#include <cstdio>
#include <vector>

#include "rdp/log.h"
#include "rdp/net.h"
#include "rdp/protocol.h"
#include "rdp/sha256.h"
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

std::string RandomProbeKey() {
  char buf[32] = {};
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "probe-%08lX%04X",
              static_cast<unsigned long>(::GetTickCount64() & 0xFFFFFFFF),
              static_cast<unsigned>(::GetCurrentProcessId() & 0xFFFF));
  return buf;
}

}  // namespace

namespace {

constexpr int kRelayResId = 104;

std::wstring LocalAppDataDir() {
  wchar_t* base = nullptr;
  size_t len = 0;
  _wdupenv_s(&base, &len, L"LOCALAPPDATA");
  std::wstring root = (base && *base) ? base : ExeDir().c_str();
  if (base) free(base);
  return root + L"\\RdpUnified";
}

bool ReadEmbeddedRelay(std::vector<unsigned char>* out) {
  HRSRC res = ::FindResourceW(nullptr, MAKEINTRESOURCEW(kRelayResId), RT_RCDATA);
  if (!res) return false;
  HGLOBAL h = ::LoadResource(nullptr, res);
  if (!h) return false;
  const DWORD size = ::SizeofResource(nullptr, res);
  const void* data = ::LockResource(h);
  if (!data || size < 4096) return false;
  out->assign(static_cast<const unsigned char*>(data), static_cast<const unsigned char*>(data) + size);
  return true;
}

bool FileSha256(const std::wstring& path, std::string* hex) {
  HANDLE f = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  std::vector<unsigned char> buf(1 << 20);
  rdp::Sha256Ctx ctx;
  DWORD read = 0;
  bool ok = true;
  while (::ReadFile(f, buf.data(), static_cast<DWORD>(buf.size()), &read, nullptr) && read > 0) {
    ctx.Update(buf.data(), read);
  }
  ::CloseHandle(f);
  if (!ok) return false;
  *hex = ctx.FinalHex();
  return true;
}

}  // namespace

bool RelayManager::EnsureRelayBinary(std::string* path, std::string* err) {
  std::vector<unsigned char> bytes;
  if (!ReadEmbeddedRelay(&bytes)) {
    if (err) *err = "内置 Relay 组件缺失（EXE 未正确打包）";
    return false;
  }
  const std::string want = rdp::Sha256(bytes.data(), bytes.size()).Hex();
  const std::wstring dir = LocalAppDataDir() + L"\\bin";
  ::CreateDirectoryW((LocalAppDataDir()).c_str(), nullptr);
  ::CreateDirectoryW(dir.c_str(), nullptr);
  std::wstring target = dir + L"\\relayd-x64.exe";

  std::string have;
  if (::GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES && FileSha256(target, &have) &&
      have == want) {
    *path = rdp::ToUtf8(target);
    if (err) err->clear();
    return true;
  }

  // Unique temp file per process: two instances must never corrupt each other.
  const std::wstring tmp = dir + L"\\relayd-x64." + std::to_wstring(::GetCurrentProcessId()) + L".tmp";
  HANDLE f = ::CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) {
    if (err) *err = "无法在用户目录写入 Relay 组件（" + std::to_string(::GetLastError()) + "）";
    return false;
  }
  DWORD written = 0;
  const BOOL wrote = ::WriteFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
  ::CloseHandle(f);
  if (!wrote || written != bytes.size()) {
    ::DeleteFileW(tmp.c_str());
    if (err) *err = "写入 Relay 组件失败";
    return false;
  }
  std::string check;
  if (!FileSha256(tmp, &check) || check != want) {
    ::DeleteFileW(tmp.c_str());
    if (err) *err = "Relay 组件校验失败（写入损坏）";
    return false;
  }
  if (!::MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    ::DeleteFileW(tmp.c_str());
    if (err) *err = "安装 Relay 组件失败（" + std::to_string(::GetLastError()) + "）";
    return false;
  }
  *path = rdp::ToUtf8(target);
  if (err) err->clear();
  return true;
}

const char* RelayManager::StateName(State s) {
  switch (s) {
    case State::kStopped: return "STOPPED";
    case State::kStarting: return "STARTING";
    case State::kHealthCheck: return "HEALTH_CHECK";
    case State::kReady: return "READY";
    case State::kFailed: return "FAILED";
    case State::kRestarting: return "RESTARTING";
  }
  return "UNKNOWN";
}

std::string RelayManager::LocateExe() {
  const std::wstring dir = ExeDir();
  const std::wstring candidates[] = {
      dir + L"\\relayd.exe",
      dir + L"\\Relay\\relayd.exe",
      dir + L"\\..\\relay\\relayd.exe",
      dir + L"\\..\\..\\relay\\relayd.exe",
      dir + L"\\..\\..\\build\\relay\\relayd.exe",
      dir + L"\\..\\build\\relay\\relayd.exe",
  };
  for (const auto& c : candidates) {
    if (::GetFileAttributesW(c.c_str()) != INVALID_FILE_ATTRIBUTES) return rdp::ToUtf8(c);
  }
  return std::string();
}

bool RelayManager::PickPort(uint16_t* port) {
  rdp::NetError err;
  rdp::Socket listener;
  if (!rdp::ListenTcp("0.0.0.0", 0, 4, &listener, &err)) return false;
  *port = listener.LocalPort();
  listener.Close();
  return true;
}

bool RelayManager::HealthCheckTcp(uint16_t port, std::string* why) {
  rdp::NetError err;
  rdp::Socket s;
  if (!rdp::ConnectTcp("127.0.0.1", port, 1200, &s, &err)) {
    if (why) *why = "connect: " + err.text;
    return false;
  }
  s.Close();
  return true;
}

bool RelayManager::HealthCheck(uint16_t port, std::string* why) {
  rdp::NetError err;
  rdp::Socket s;
  if (!rdp::ConnectTcp("127.0.0.1", port, 1500, &s, &err)) {
    if (why) *why = "connect: " + err.text;
    return false;
  }
  const std::string reg = rdp::proto::BuildReg(RandomProbeKey(), "probe");
  if (!rdp::SendAll(s, reg.data(), reg.size(), 1500, &err)) {
    if (why) *why = "send REG: " + err.text;
    return false;
  }
  std::string line;
  const rdp::IoResult r = rdp::ReadLine(s, &line, 512, 1500, &err);
  s.Close();
  if (r != rdp::IoResult::kOk) {
    if (why) *why = "read OK: " + err.text;
    return false;
  }
  rdp::proto::Message m;
  rdp::proto::Err perr = rdp::proto::Err::kNone;
  std::string pdetail;
  if (!rdp::proto::ParseMessage(line, &m, &perr, &pdetail) || m.type != "OK") {
    if (why) *why = "unexpected reply: " + line;
    return false;
  }
  return true;
}

bool RelayManager::Spawn(uint16_t port, std::string* err) {
  // One log file per relay instance: two app instances must not truncate each
  // other's evidence (this is what hid the first 10054 root cause).
  log_file_ = rdp::ToUtf8(LocalAppDataDir() + L"\\logs\\relay-auto-" + std::to_wstring(port) + L".log");
  ::CreateDirectoryW((LocalAppDataDir() + L"\\logs").c_str(), nullptr);
  std::wstring cmd = L"\"" + rdp::ToWide(exe_) + L"\" -listen 0.0.0.0:" + std::to_wstring(port) +
                     L" -log-level info -log-file \"" + rdp::ToWide(log_file_) + L"\"";
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi = {};
  std::vector<wchar_t> buffer(cmd.begin(), cmd.end());
  buffer.push_back(L'\0');
  const std::wstring cwd = ExeDir();
  if (!::CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, cwd.c_str(),
                        &si, &pi)) {
    if (err) *err = "CreateProcess relayd 失败 (" + std::to_string(::GetLastError()) + ")";
    return false;
  }
  ::CloseHandle(pi.hThread);
  if (process_) ::CloseHandle(static_cast<HANDLE>(process_));
  process_ = pi.hProcess;
  pid_ = pi.dwProcessId;
  rdp::Logger::Instance().Info(
      "relay.proc_start",
      rdp::Fields().Add("pid", static_cast<long long>(pid_.load()))
          .Add("port", static_cast<long long>(port))
          .Add("exe", exe_)
          .Add("cmdline", rdp::ToUtf8(cmd)).str());
  return true;
}

bool RelayManager::Start(std::string* err) {
  // Single-file build: the relay binary is an RCDATA resource; materialise it in
  // the user data directory (verified by SHA-256) and run that real file.
  std::string extractErr;
  std::string extracted;
  if (EnsureRelayBinary(&extracted, &extractErr)) {
    exe_ = extracted;
    rdp::Logger::Instance().Info("relay.binary", rdp::Fields().Add("source", "embedded").Add("path", exe_).str());
  } else {
    exe_ = LocateExe();  // portable/dev layout fallback
    if (exe_.empty()) {
      state_ = static_cast<int>(State::kFailed);
      if (err) *err = "无法准备 Relay 组件：" + extractErr;
      rdp::Logger::Instance().Error("relay.binary_missing", rdp::Fields().Add("detail", extractErr).str());
      return false;
    }
    rdp::Logger::Instance().Info("relay.binary", rdp::Fields().Add("source", "file").Add("path", exe_).str());
  }
  state_ = static_cast<int>(State::kStarting);
  rdp::Logger::Instance().Info("relay.state", rdp::Fields().Add("state", "STARTING").str());

  std::string last;
  for (int attempt = 0; attempt < 5; ++attempt) {
    uint16_t port = 0;
    if (!PickPort(&port)) { last = "无法选择空闲端口"; continue; }
    if (!Spawn(port, &last)) continue;
    state_ = static_cast<int>(State::kHealthCheck);
    rdp::Logger::Instance().Info("relay.state", rdp::Fields().Add("state", "HEALTH_CHECK").str());
    bool ok = false;
    for (int i = 0; i < 20; ++i) {
      ::Sleep(150);
      if (HealthCheck(port, &last)) { ok = true; break; }
    }
    if (!ok) {
      if (process_) {
        ::TerminateProcess(static_cast<HANDLE>(process_), 0);
        ::CloseHandle(static_cast<HANDLE>(process_));
        process_ = nullptr;
      }
      continue;
    }
    port_ = port;
    healthy_ = true;
    running_ = true;
    state_ = static_cast<int>(State::kReady);
    rdp::Logger::Instance().Info("relay.state",
                                 rdp::Fields().Add("state", "READY").Add("port", static_cast<long long>(port)).str());
    thread_ = std::thread([this]() { Monitor(); });
    if (onReady_) onReady_(port);
    if (err) err->clear();
    return true;
  }
  state_ = static_cast<int>(State::kFailed);
  rdp::Logger::Instance().Error("relay.state", rdp::Fields().Add("state", "FAILED").Add("detail", last).str());
  if (err) *err = "relayd 无法启动或健康检查失败: " + last;
  return false;
}

void RelayManager::Monitor() {
  while (running_.load()) {
    // Interruptible wait: Stop() joins this thread, so a long blind Sleep would delay
    // shutdown by up to its full duration (measured 2.3s with the 5s sleep).
    for (int tick = 0; tick < 10 && running_.load(); ++tick) ::Sleep(200);
    if (!running_.load()) break;
    bool dead = false;
    if (process_) {
      dead = ::WaitForSingleObject(static_cast<HANDLE>(process_), 0) == WAIT_OBJECT_0;
    } else {
      dead = true;
    }
    if (!dead) {
      healthy_ = true;  // process alive; probing with short-lived connects is avoided
      continue;
    }
    // --- relay process died -------------------------------------------------
    DWORD exitCode = 0;
    if (process_) {
      ::GetExitCodeProcess(static_cast<HANDLE>(process_), &exitCode);
    }
    rdp::Logger::Instance().Warn(
        "relay.proc_exit",
        rdp::Fields().Add("pid", static_cast<long long>(pid_.load()))
            .Add("port", static_cast<long long>(port_.load()))
            .Add("exitCode", static_cast<long long>(exitCode)).str());
    healthy_ = false;
    state_ = static_cast<int>(State::kRestarting);
    rdp::Logger::Instance().Warn("relay.state", rdp::Fields().Add("state", "RESTARTING").str());
    if (restarts_.load() >= 3) {
      state_ = static_cast<int>(State::kFailed);
      rdp::Logger::Instance().Error("relay.state", rdp::Fields().Add("state", "FAILED").Add("detail", "restart limit").str());
      break;
    }
    ++restarts_;
    if (process_) { ::CloseHandle(static_cast<HANDLE>(process_)); process_ = nullptr; }

    // Prefer the original port so peers and our own REG keep addressing it.
    uint16_t port = port_.load();
    std::string spawnErr;
    bool spawned = Spawn(port, &spawnErr);
    if (!spawned) {
      if (PickPort(&port)) spawned = Spawn(port, &spawnErr);
    }
    if (!spawned) {
      rdp::Logger::Instance().Error("relay.restart_failed", rdp::Fields().Add("detail", spawnErr).str());
      continue;
    }
    state_ = static_cast<int>(State::kHealthCheck);
    bool ok = false;
    for (int i = 0; i < 20; ++i) {
      ::Sleep(150);
      if (HealthCheck(port, &spawnErr)) { ok = true; break; }
    }
    if (!ok) {
      rdp::Logger::Instance().Error("relay.restart_failed", rdp::Fields().Add("detail", spawnErr).str());
      continue;
    }
    port_ = port;
    healthy_ = true;
    state_ = static_cast<int>(State::kReady);
    rdp::Logger::Instance().Info(
        "relay.restarted",
        rdp::Fields().Add("port", static_cast<long long>(port)).Add("restarts", static_cast<long long>(restarts_.load())).str());
    if (onReady_) onReady_(port);
  }
}

void RelayManager::Stop() {
  if (!running_.exchange(false)) {
    if (process_) { ::TerminateProcess(static_cast<HANDLE>(process_), 0); ::CloseHandle(static_cast<HANDLE>(process_)); process_ = nullptr; }
    state_ = static_cast<int>(State::kStopped);
    return;
  }
  if (thread_.joinable()) thread_.join();
  if (process_) {
    ::TerminateProcess(static_cast<HANDLE>(process_), 0);
    ::WaitForSingleObject(static_cast<HANDLE>(process_), 2000);
    ::CloseHandle(static_cast<HANDLE>(process_));
    process_ = nullptr;
  }
  healthy_ = false;
  state_ = static_cast<int>(State::kStopped);
  rdp::Logger::Instance().Info("relay.proc_stop",
                               rdp::Fields().Add("pid", static_cast<long long>(pid_.load())).str());
  rdp::Logger::Instance().Info("relay.state", rdp::Fields().Add("state", "STOPPED").str());
}

}  // namespace rdpu







