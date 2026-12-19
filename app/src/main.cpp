// app/src/main.cpp — RemoteDesktop.exe: the single entry point of the unified client.
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <string>

#include "rdp/log.h"
#include "rdp/utf.h"
#include "rdp_unified/app_config.h"
#include "unified_window.h"

int APIENTRY wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR, int) {
  ::SetProcessDPIAware();

  int argc = 0;
  LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);

  rdpu::AppConfig cfg;
  std::string err;
  if (!rdpu::LoadAppConfig(argc, argv, &cfg, &err)) {
    ::MessageBoxW(nullptr, rdp::ToWide(err).c_str(), L"RemoteDesktop 配置错误", MB_OK | MB_ICONERROR);
    if (argv) ::LocalFree(argv);
    return 2;
  }
  if (argv) ::LocalFree(argv);

  {
    // A fresh install has no logs\ yet; create it before the logger opens the file.
    const std::wstring logPath = rdp::ToWide(cfg.logFile);
    const size_t slash = logPath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
      ::CreateDirectoryW(logPath.substr(0, slash).c_str(), nullptr);
    }
  }
  rdp::Logger::Instance().SetFile(rdp::ToWide(cfg.logFile).c_str());
  rdp::LogLevel level = rdp::LogLevel::kInfo;
  rdpc::ParseLogLevel(cfg.logLevel, &level);
  rdp::Logger::Instance().SetLevel(level);
  rdp::Logger::Instance().Info(
      "app.start",
      rdp::Fields().Add("device", cfg.deviceId).Add("relay", cfg.relayHost + ":" + std::to_string(cfg.relayPort)).str());

  if (cfg.generatedDeviceId) {
    std::string saveErr;
    rdpu::SaveAppConfig(cfg, &saveErr);
  }

  const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
    ::MessageBoxW(nullptr, L"COM 初始化失败", L"RemoteDesktop", MB_OK | MB_ICONERROR);
    return 3;
  }

  int rc = 0;
  {
    rdpu::UnifiedWindow window;
    if (!window.Create(instance, cfg, &err)) {
      ::MessageBoxW(nullptr, rdp::ToWide(err).c_str(), L"RemoteDesktop 启动失败", MB_OK | MB_ICONERROR);
      rc = 4;
    } else {
      rc = window.RunMessageLoop();
    }
    // The window shuts down ServerApp / ClientSession / ViewerHost in WM_CLOSE,
    // which guarantees every COM object is released before CoUninitialize().
  }
  ::CoUninitialize();
  rdp::Logger::Instance().Info("app.exit", rdp::Fields().Add("code", static_cast<long long>(rc)).str());
  return rc;
}


