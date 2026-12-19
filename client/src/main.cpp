// client/src/main.cpp — RdpClient.exe entry point.
//
// UI mode: OleInitialize (STA) -> MainWindow -> message loop -> COM released ->
// OleUninitialize. Diagnostic modes never create the main window and return the
// contractual exit codes (API_CONTRACTS.md §4.2).
#include <cstdio>
#include <string>

#include "rdp/win32.h"

#include <shellapi.h>

#include "rdp/log.h"
#include "rdp/sha256.h"
#include "rdp/utf.h"
#include "rdp_client/config.h"
#include "rdp_client/diag.h"
#include "rdp_client/main_window.h"
#include "rdp_client/util.h"

namespace {

constexpr const wchar_t* kVersion = L"1.0.0";

std::string KeyHash8(const std::string& key) { return rdp::Sha8(key); }

void LogConfig(const rdpc::ClientConfig& cfg) {
  rdp::Logger::Instance().Info(
      "cfg.loaded",
      rdp::Fields()
          .Add("ini", cfg.iniFound ? rdp::ToUtf8(cfg.iniPath) : std::string("<none>"))
          .Add("ini_found", cfg.iniFound ? "1" : "0")
          .Add("relay", cfg.relayHost + ":" + std::to_string(cfg.relayPort))
          .Add("keyHash", KeyHash8(cfg.key))
          .Add("keyLen", rdpc::Num(static_cast<long long>(cfg.key.size())))
          .Add("client", cfg.clientName)
          .Add("log_level", cfg.logLevelName)
          .Add("log", cfg.logFile.empty() ? std::string("<none>") : rdp::ToUtf8(cfg.logFile))
          .Add("diag", cfg.diagMode.empty() ? std::string("-") : cfg.diagMode)
          .str());
  for (const std::string& note : cfg.notes) {
    rdp::Logger::Instance().Warn("cfg.note", rdp::Fields().Add("detail", note).str());
  }
}

void PrintUsage(const rdpc::DiagConsole& console) {
  console.Line("RdpClient 1.0.0 — 原生 Win32 RDP 主控端（" + std::string(rdpc::ArchString()) + "）");
  console.Line("");
  console.Line("用法: RdpClient.exe [选项]");
  console.Line("");
  console.Line("  --relay host:port     中继地址（默认 127.0.0.1:7443）");
  console.Line("  --key KEY             配对密钥，8..64 字符 [A-Za-z0-9_-]");
  console.Line("  --ini PATH            指定 client.ini（默认 <exe目录>\\client.ini）");
  console.Line("  --log-level L         trace|debug|info|warn|error|off");
  console.Line("  --client-name NAME    显示名（默认取计算机名）");
  console.Line("  --auto-connect        启动后自动连接");
  console.Line("  --diag MODE           selfcheck | relay | viewer");
  console.Line("  --invite FILE         --diag viewer 所需的 invitation 文件");
  console.Line("  --out DIR             --diag viewer 截图输出目录（默认 artifacts\\C-client）");
  console.Line("  --help                显示本帮助");
  console.Line("  --version             显示版本");
  console.Line("");
  console.Line("环境变量（覆盖 INI，命令行为最高优先级）:");
  console.Line("  RDP_RELAY_HOST RDP_RELAY_PORT RDP_KEY RDP_LOG_LEVEL RDP_DIAG_TIMEOUT_MS");
}

void PrintVersion(const rdpc::DiagConsole& console) {
  console.Line(std::string("RdpClient ") + rdp::ToUtf8(kVersion) + " (" + rdpc::ArchString() + ")");
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR, int) {
  int argc = 0;
  LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
  if (!argv) {
    ::MessageBoxW(nullptr, L"无法解析命令行", L"RDP 主控端", MB_ICONERROR | MB_OK);
    return 2;
  }

  rdpc::ClientConfig cfg;
  rdpc::ConfigResult cfgResult;
  const bool cfgOk = rdpc::LoadClientConfig(argc, argv, &cfg, &cfgResult);
  if (!cfgOk) {
    if (cfgResult.error == "HELP") {
      rdpc::DiagConsole console;
      console.Attach();
      PrintUsage(console);
      ::LocalFree(argv);
      return 0;
    }
    if (cfgResult.error == "VERSION") {
      rdpc::DiagConsole console;
      console.Attach();
      PrintVersion(console);
      ::LocalFree(argv);
      return 0;
    }
    // Configuration errors are logged even though the normal log path may be
    // unknown: fall back to <exe dir>\logs\client.log.
    const std::wstring fallbackLog = rdpc::ResolveFromExeDir(L"logs\\client.log");
    rdpc::EnsureParentDirectory(fallbackLog);
    rdp::Logger::Instance().SetLevel(rdp::LogLevel::kInfo);
    rdp::Logger::Instance().SetConsole(false);
    rdp::Logger::Instance().SetFile(fallbackLog.c_str());
    rdp::Logger::Instance().Error("app.config_error", rdp::Fields().Add("detail", cfgResult.error).str());
    rdp::Logger::Instance().Shutdown();
    {
      rdpc::DiagConsole console;
      console.Attach();
      console.Line("配置错误: " + cfgResult.error);
    }
    if (cfg.diagMode.empty()) {
      const std::wstring text = rdp::ToWide(cfgResult.error);
      ::MessageBoxW(nullptr, text.c_str(), L"RDP 主控端 - 配置错误", MB_ICONERROR | MB_OK);
    }
    ::LocalFree(argv);
    // --diag relay contract: 0/6 only (a broken config is a relay-diag failure).
    return cfg.diagMode == "relay" ? 6 : 2;
  }

  if (!cfg.logFile.empty()) {
    rdpc::EnsureParentDirectory(cfg.logFile);
    if (!rdp::Logger::Instance().SetFile(cfg.logFile.c_str())) {
      // Not fatal: the UI keeps working, but the failure must be visible.
      rdpc::DiagConsole console;
      console.Attach();
      console.Line("警告: 无法打开日志文件 " + rdp::ToUtf8(cfg.logFile));
    }
  }
  rdp::Logger::Instance().SetLevel(cfg.logLevel);
  rdp::Logger::Instance().SetConsole(false);  // GUI: no console noise (diag prints itself)

  rdp::Logger::Instance().Info("app.start", rdp::Fields().Add("version", rdp::ToUtf8(kVersion))
                                                  .Add("arch", rdpc::ArchString())
                                                  .Add("os", rdpc::OsVersionString())
                                                  .Add("pid", rdpc::Num(::GetCurrentProcessId()))
                                                  .Add("exe", cfg.diagMode.empty() ? "ui" : "diag")
                                                  .str());
  LogConfig(cfg);

  int exitCode = 0;
  if (!cfg.diagMode.empty()) {
    exitCode = rdpc::RunDiag(cfg);
  } else {
    HRESULT hr = ::OleInitialize(nullptr);
    if (FAILED(hr)) {
      rdp::Logger::Instance().Error("app.error",
                                    rdp::Fields().Add("stage", "oleinitialize").Add("hr", rdpc::FormatHr(hr)).str());
      ::MessageBoxW(nullptr, L"OLE 初始化失败，无法启动查看器", L"RDP 主控端", MB_ICONERROR | MB_OK);
      rdp::Logger::Instance().Shutdown();
      ::LocalFree(argv);
      return 2;
    }
    {
      rdpc::MainWindow window(instance);
      if (!window.Create(cfg)) {
        exitCode = 2;
      } else {
        exitCode = window.Run();
        if (exitCode == 0) exitCode = 0;
      }
    }  // MainWindow (and every COM interface it owns) is destroyed here.
    ::OleUninitialize();
  }

  rdp::Logger::Instance().Info("app.exit", rdp::Fields().Add("code", rdpc::Num(exitCode)).str());
  rdp::Logger::Instance().Shutdown();
  ::LocalFree(argv);
  return exitCode;
}
