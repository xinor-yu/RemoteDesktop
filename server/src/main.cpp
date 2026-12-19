// server/src/main.cpp — RdpServer.exe entry point.
//
// Responsibilities: process setup (DPI/common controls/sockets/logging), configuration,
// COM apartment lifetime, and dispatch to the native UI or a --diag mode. Every COM
// pointer is released inside the apartment scope (API_CONTRACTS §1.1).
#include <windows.h>

#include <commctrl.h>
#include <shellapi.h>

#include <cstdio>
#include <string>

#include "config.h"
#include "diag.h"
#include "main_window.h"
#include "rdp/log.h"
#include "rdp/net.h"
#include "rdp/paths.h"
#include "rdp/utf.h"

namespace {

const char* kVersion = "0.1.0";

const char* ArchText() { return sizeof(void*) == 8 ? "x64" : "x86"; }

std::string OsVersionText() {
  using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
  OSVERSIONINFOW vi = {};
  vi.dwOSVersionInfoSize = sizeof(vi);
  HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  if (ntdll) {
    auto fn = reinterpret_cast<RtlGetVersionFn>(::GetProcAddress(ntdll, "RtlGetVersion"));
    if (fn && fn(&vi) == 0) {
      return "Windows " + std::to_string(vi.dwMajorVersion) + "." +
             std::to_string(vi.dwMinorVersion) + "." + std::to_string(vi.dwBuildNumber);
    }
  }
  return "Windows";
}

bool HasArg(int argc, wchar_t** argv, const wchar_t* name) {
  for (int i = 1; i < argc; ++i) {
    if (argv[i] && std::wstring(argv[i]) == name) return true;
  }
  return false;
}

class ComApartment {
 public:
  ComApartment() : hr_(::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
  ~ComApartment() {
    if (SUCCEEDED(hr_)) ::CoUninitialize();
  }
  ComApartment(const ComApartment&) = delete;
  ComApartment& operator=(const ComApartment&) = delete;
  bool ok() const { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }
  HRESULT hr() const { return hr_; }

 private:
  HRESULT hr_ = E_FAIL;
};

void Report(const bool wants_diag, const std::wstring& text, UINT icon) {
  if (wants_diag) {
    rdp::server::DiagErr("ERROR " + rdp::ToUtf8(text) + "\n");
  } else {
    ::MessageBoxW(nullptr, text.c_str(), L"RdpServer", icon);
  }
}

void PrintUsage(const bool wants_diag) {
  using rdp::server::DiagOut;
  const std::string usage =
      "RdpServer.exe " + std::string(kVersion) + " (PROTO-1 v1.0.3)\n" +
      rdp::server::UsageText() +
      "  --diag sharing   : create sharing session, print invitation, write invitation.txt\n"
      "  --diag attendee  : wait up to 20s for one attendee and print its control level\n"
      "  --diag relay     : REG handshake, keep control channel 20s, print JOIN count\n"
      "  --diag selfcheck : config/log/common library self test\n"
      "  --diag serving   : extra QA aid: full headless serve for the diag timeout\n";
  DiagOut(usage);
  // Only show a message box when there is neither a console nor a redirected stdout
  // (i.e. the exe was double-clicked); `--help > file` must not block on a popup.
  const HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
  const DWORD outType = (out && out != INVALID_HANDLE_VALUE) ? ::GetFileType(out) : FILE_TYPE_UNKNOWN;
  if (!wants_diag && ::GetConsoleWindow() == nullptr && outType == FILE_TYPE_UNKNOWN) {
    ::MessageBoxW(nullptr, rdp::ToWide(usage).c_str(), L"RdpServer 用法", MB_ICONINFORMATION);
  }
}

}  // namespace

int APIENTRY wWinMain(HINSTANCE instance, HINSTANCE /*prev*/, LPWSTR /*cmdline*/, int show_cmd) {
  ::SetProcessDPIAware();
  INITCOMMONCONTROLSEX icc = {};
  icc.dwSize = sizeof(icc);
  icc.dwICC = ICC_WIN95_CLASSES | ICC_LISTVIEW_CLASSES;
  ::InitCommonControlsEx(&icc);
  rdp::InitializeSockets();

  int argc = 0;
  wchar_t** argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
  const bool wants_diag = HasArg(argc, argv, L"--diag");
  if (wants_diag) rdp::server::DiagSetupConsole();

  rdp::server::ServerConfig cfg;
  std::string cfgErr;
  const bool cfgOk = rdp::server::LoadServerConfig(argc, argv, &cfg, &cfgErr);
  if (argv) ::LocalFree(argv);

  rdp::Logger& log = rdp::Logger::Instance();
  log.SetLevel(cfgOk ? cfg.log_level : rdp::LogLevel::kInfo);
  log.SetConsole(false);
  log.SetEchoToDebugger(true);
  bool logFileOk = false;
  if (cfgOk && !cfg.log_file_w.empty()) {
    const size_t slash = cfg.log_file_w.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
      rdp::path::EnsureDirectory(cfg.log_file_w.substr(0, slash));
    }
    logFileOk = log.SetFile(cfg.log_file_w.c_str());
  }
  log.Info("app.start", rdp::Fields()
                            .Add("version", kVersion)
                            .Add("arch", ArchText())
                            .Add("os", OsVersionText())
                            .Add("pid", static_cast<long long>(::GetCurrentProcessId()))
                            .Add("diag", wants_diag ? cfg.diag_mode : std::string())
                            .str());
  if (cfgOk) {
    log.Info("cfg.loaded", rdp::Fields()
                               .Add("ini", cfg.ini_path)
                               .Add("iniLoaded", cfg.ini_loaded ? 1LL : 0LL)
                               .Add("relay", cfg.relay_host + ":" + std::to_string(cfg.relay_port))
                               .Add("keyHash", rdp::Sha8(cfg.key))
                               .Add("logLevel", rdp::server::LogLevelName(cfg.log_level))
                               .Add("logFile", cfg.log_file_display)
                               .Add("logFileOk", logFileOk ? 1LL : 0LL)
                               .Add("controlPolicy", rdp::server::ControlPolicyName(cfg.control_policy))
                               .Add("attendeeLimit", static_cast<long long>(cfg.attendee_limit))
                               .Add("downloadMaxMb", static_cast<long long>(cfg.download_max_mb))
                               .str());
  }

  int exit_code = 0;
  {
    // The COM apartment must outlive every COM object (MainWindow/ServerApp release in
    // their destructors inside this scope).
    ComApartment com;
    if (!com.ok()) {
      Report(wants_diag,
             L"COM 初始化失败（CoInitializeEx hr=0x" + rdp::ToWide(rdp::HResultName(com.hr())) +
                 L"）",
             MB_ICONERROR);
      exit_code = 2;
    } else if (cfg.help) {
      PrintUsage(wants_diag);
      exit_code = 0;
    } else if (!cfgOk) {
      Report(wants_diag, L"配置错误：" + rdp::ToWide(cfgErr), MB_ICONERROR);
      exit_code = 2;
    } else if (!cfg.diag_mode.empty()) {
      if (cfg.diag_mode == "sharing") {
        exit_code = rdp::server::RunDiagSharing(cfg);
      } else if (cfg.diag_mode == "attendee") {
        exit_code = rdp::server::RunDiagAttendee(cfg);
      } else if (cfg.diag_mode == "relay") {
        exit_code = rdp::server::RunDiagRelay(cfg);
      } else if (cfg.diag_mode == "selfcheck") {
        exit_code = rdp::server::RunDiagSelfcheck(cfg);
      } else {
        exit_code = rdp::server::RunDiagServing(cfg);
      }
    } else {
      rdp::server::MainWindow window;
      if (!window.Create(instance, cfg)) {
        Report(false, L"创建主窗口失败", MB_ICONERROR);
        exit_code = 2;
      } else {
        window.Show(show_cmd);
        exit_code = window.RunMessageLoop();
      }
    }
  }

  log.Info("app.exit", rdp::Fields().Add("code", static_cast<long long>(exit_code)).str());
  log.Shutdown();
  rdp::ShutdownSockets();
  return exit_code;
}

