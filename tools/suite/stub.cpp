// tools/suite/stub.cpp — RdpSuite.exe: one self-contained executable that bundles
// RdpClient.exe, RdpServer.exe and relayd.exe as RT_RCDATA resources, extracts them
// to %LOCALAPPDATA%\RdpSuite\<version>\ at first run and launches what you ask for.
//
// This is the "single exe" packaging step for this project. The reference packaging
// note (vs qt 打包发布方法.md) uses windeployqt + Enigma Virtual Box; windeployqt is
// not applicable here because the product is native Win32 with a statically linked
// CRT (no Qt, no VC runtime DLLs — verified with dumpbin), so this stub replaces the
// Enigma step with a dependency-free equivalent.
//
// Usage:
//   RdpSuite.exe                     one-click demo: relay + server + client (loopback)
//   RdpSuite.exe --role relay [args] run the bundled relayd with extra args
//   RdpSuite.exe --role server [args]
//   RdpSuite.exe --role client [args]
//   RdpSuite.exe --list              list embedded payloads
//   RdpSuite.exe --extract [dir]     extract only
//   RdpSuite.exe --version
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <string>
#include <vector>

namespace {

constexpr int kResClient = 101;
constexpr int kResServer = 102;
constexpr int kResRelay = 103;
const wchar_t* kVersion = L"0.1.2";

struct Payload {
  int id;
  const wchar_t* name;
};

const Payload kPayloads[] = {
    {kResClient, L"RdpClient.exe"},
    {kResServer, L"RdpServer.exe"},
    {kResRelay, L"relayd.exe"},
};

void Say(const std::wstring& s) {
  std::wprintf(L"%s\n", s.c_str());
  std::fflush(stdout);
}

std::wstring ExeDir() {
  wchar_t buf[MAX_PATH * 2] = {};
  GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
  std::wstring p(buf);
  const size_t slash = p.find_last_of(L"\\/");
  return slash == std::wstring::npos ? L"." : p.substr(0, slash);
}

std::wstring ExtractDir() {
  wchar_t* base = nullptr;
  size_t len = 0;
  _wdupenv_s(&base, &len, L"LOCALAPPDATA");
  std::wstring root = (base && *base) ? base : ExeDir().c_str();
  if (base) free(base);
  std::wstring dir = root + L"\\RdpSuite\\" + std::wstring(L"0.1.2");
  CreateDirectoryW((root + L"\\RdpSuite").c_str(), nullptr);
  CreateDirectoryW(dir.c_str(), nullptr);
  return dir;
}

bool ReadResource(int id, std::vector<unsigned char>* out) {
  HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
  if (!res) return false;
  HGLOBAL handle = LoadResource(nullptr, res);
  if (!handle) return false;
  const DWORD size = SizeofResource(nullptr, res);
  const void* data = LockResource(handle);
  if (!data || size == 0) return false;
  out->assign(static_cast<const unsigned char*>(data), static_cast<const unsigned char*>(data) + size);
  return true;
}

bool WriteFileBytes(const std::wstring& path, const std::vector<unsigned char>& data) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  const BOOL ok = WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
  CloseHandle(h);
  return ok && written == data.size();
}

// Extracts every payload; returns the directory (empty on failure).
std::wstring ExtractAll(const std::wstring& targetDir, bool verbose) {
  std::wstring dir = targetDir.empty() ? ExtractDir() : targetDir;
  if (!dir.empty()) { CreateDirectoryW(dir.c_str(), nullptr); }
  for (const auto& p : kPayloads) {
    std::vector<unsigned char> data;
    if (!ReadResource(p.id, &data)) {
      Say(std::wstring(L"ERR 资源缺失: ") + p.name);
      return std::wstring();
    }
    const std::wstring path = dir + L"\\" + p.name;
    // Overwrite always: payload upgrades must not be shadowed by an old extract.
    if (!WriteFileBytes(path, data)) {
      Say(std::wstring(L"ERR 写入失败: ") + path);
      return std::wstring();
    }
    if (verbose) Say(std::wstring(L"  ok ") + p.name + L" (" + std::to_wstring(data.size()) + L" bytes)");
  }
  return dir;
}

int PickFreePort() {
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 7443;
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) { WSACleanup(); return 7443; }
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  int port = 7443;
  if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
    int len = sizeof(addr);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0) port = ntohs(addr.sin_port);
  }
  closesocket(s);
  WSACleanup();
  return port;
}

std::wstring Quote(const std::wstring& s) { return L"\"" + s + L"\""; }

PROCESS_INFORMATION Launch(const std::wstring& exe, const std::wstring& args, const std::wstring& cwd) {
  std::wstring cmd = Quote(exe);
  if (!args.empty()) cmd += L" " + args;
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi = {};
  std::vector<wchar_t> buffer(cmd.begin(), cmd.end());
  buffer.push_back(L'\0');
  if (!CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, FALSE, 0, nullptr, cwd.c_str(), &si, &pi)) {
    Say(L"ERR CreateProcess: " + exe + L" (" + std::to_wstring(GetLastError()) + L")");
    return {};
  }
  return pi;
}

void StopQuiet(const PROCESS_INFORMATION& pi) {
  if (pi.hProcess) {
    TerminateProcess(pi.hProcess, 0);
    CloseHandle(pi.hProcess);
    if (pi.hThread) CloseHandle(pi.hThread);
  }
}

int RunRole(const std::wstring& dir, const std::wstring& role, const std::wstring& extraArgs) {
  std::wstring exe;
  if (role == L"client") exe = dir + L"\\RdpClient.exe";
  else if (role == L"server") exe = dir + L"\\RdpServer.exe";
  else if (role == L"relay") exe = dir + L"\\relayd.exe";
  else {
    Say(L"ERR unknown role: " + role + L" (relay|server|client)");
    return 2;
  }
  // relay is a console program: inherit our console so its log is visible.
  std::wstring cmd = Quote(exe);
  if (!extraArgs.empty()) cmd += L" " + extraArgs;
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi = {};
  std::vector<wchar_t> buffer(cmd.begin(), cmd.end());
  buffer.push_back(L'\0');
  if (!CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, TRUE, 0, nullptr, dir.c_str(), &si, &pi)) {
    Say(L"ERR launch failed: " + std::to_wstring(GetLastError()));
    return 3;
  }
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 0;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  if (pi.hThread) CloseHandle(pi.hThread);
  return static_cast<int>(code);
}

int RunDemo(const std::wstring& dir) {
  const int port = PickFreePort();
  const std::wstring key = L"DEMO-KEY-2026";
  const std::wstring relayArgs = L"-listen 127.0.0.1:" + std::to_wstring(port) + L" -log-level info";
  Say(L"[1/3] relay  : 127.0.0.1:" + std::to_wstring(port));
  PROCESS_INFORMATION relay = Launch(dir + L"\\relayd.exe", relayArgs, dir);
  if (!relay.hProcess) return 3;
  Sleep(800);

  const std::wstring relayAddr = L"127.0.0.1:" + std::to_wstring(port);
  Say(L"[2/3] server : key=" + key);
  PROCESS_INFORMATION server =
      Launch(dir + L"\\RdpServer.exe", L"--relay " + relayAddr + L" --key " + key + L" --auto-start --log-level info", dir);
  if (!server.hProcess) { StopQuiet(relay); return 3; }
  Sleep(2500);

  Say(L"[3/3] client : 自动连接（关闭客户端窗口即结束演示）");
  PROCESS_INFORMATION client =
      Launch(dir + L"\\RdpClient.exe", L"--relay " + relayAddr + L" --key " + key + L" --auto-connect --log-level info", dir);
  if (!client.hProcess) { StopQuiet(server); StopQuiet(relay); return 3; }

  WaitForSingleObject(client.hProcess, INFINITE);
  Say(L"客户端已退出，正在停止 server / relay …");
  StopQuiet(server);
  StopQuiet(relay);
  return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  Say(std::wstring(L"RdpSuite ") + kVersion + L" - bundled relay + server + client");

  if (argc > 1 && std::wstring(argv[1]) == L"--version") {
    Say(kVersion);
    return 0;
  }

  if (argc > 1 && std::wstring(argv[1]) == L"--list") {
    for (const auto& p : kPayloads) {
      std::vector<unsigned char> data;
      if (ReadResource(p.id, &data)) Say(std::wstring(L"  ") + p.name + L" " + std::to_wstring(data.size()) + L" bytes");
      else Say(std::wstring(L"  ") + p.name + L" MISSING");
    }
    return 0;
  }

  if (argc > 1 && std::wstring(argv[1]) == L"--extract") {
    const std::wstring dir = ExtractAll(argc > 2 ? std::wstring(argv[2]) : std::wstring(), true);
    if (dir.empty()) return 4;
    Say(L"extracted to: " + dir);
    return 0;
  }

  const std::wstring dir = ExtractAll(std::wstring(), false);
  if (dir.empty()) {
    Say(L"ERR 释放内置程序失败");
    return 4;
  }

  if (argc > 2 && std::wstring(argv[1]) == L"--role") {
    std::wstring extra;
    for (int i = 3; i < argc; ++i) {
      if (!extra.empty()) extra += L" ";
      extra += argv[i];
    }
    return RunRole(dir, argv[2], extra);
  }

  return RunDemo(dir);
}



