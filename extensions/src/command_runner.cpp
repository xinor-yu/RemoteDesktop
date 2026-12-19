// extensions/src/command_runner.cpp — allow-listed task execution on the controlled side.
//
// Interface: extensions/include/rdp_ext/command_runner.h (frozen, API_CONTRACTS §11.1).
// Security rules (AGENTS.md §8.3 / API_CONTRACTS §8):
//   * no user supplied shell string is ever executed: only *.bat files that already
//     exist DIRECTLY inside scripts_dir, plus individually validated and quoted args;
//   * proc.kill only touches PIDs the current user may terminate (OpenProcess decides);
//   * sys.info returns a fixed, redacted field set (no host name, no paths, no env);
//   * stdout/stderr are captured through anonymous pipes, truncated to 3000 bytes,
//     and the child is killed (job object) after 30 s.
// Never throws: every failure is reported through ExecResult.
#include "rdp_ext/command_runner.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "rdp/log.h"
#include "rdp/paths.h"
#include "rdp/utf.h"
#include "rdp/win32.h"

#include <winreg.h>

namespace rdp {
namespace ext {
namespace {

constexpr DWORD kTimeoutMs = 30000;
constexpr size_t kMaxOutputBytes = 3000;
constexpr size_t kMaxArguments = 16;  // args[1..]; args[0] is the script name
constexpr size_t kMaxArgumentBytes = 512;
constexpr size_t kMaxScriptNameBytes = 128;

// ---------------------------------------------------------------- small helpers

class WinHandle {
 public:
  WinHandle() = default;
  explicit WinHandle(HANDLE handle) : handle_(handle) {}
  ~WinHandle() { Reset(); }
  WinHandle(const WinHandle&) = delete;
  WinHandle& operator=(const WinHandle&) = delete;

  HANDLE Get() const { return handle_; }
  HANDLE* Put() {
    Reset();
    return &handle_;
  }
  void Reset() {
    if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) ::CloseHandle(handle_);
    handle_ = nullptr;
  }
  explicit operator bool() const { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }

 private:
  HANDLE handle_ = nullptr;
};

bool EqualsAsciiNoCase(const std::string& value, const char* literal) {
  const size_t len = std::strlen(literal);
  if (value.size() != len) return false;
  for (size_t i = 0; i < len; ++i) {
    char a = value[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (a != literal[i]) return false;
  }
  return true;
}

bool EndsWithAsciiNoCase(const std::string& value, const char* suffix) {
  const size_t len = std::strlen(suffix);
  if (value.size() < len) return false;
  return EqualsAsciiNoCase(value.substr(value.size() - len), suffix);
}

// A script name is a bare file name inside scripts_dir: no separators, no drive,
// no quotes/wildcards, and it must be an existing "*.bat" file (checked later).
bool ValidScriptName(const std::string& name) {
  if (name.empty() || name.size() > kMaxScriptNameBytes) return false;
  if (!EndsWithAsciiNoCase(name, ".bat")) return false;
  for (unsigned char c : name) {
    if (c < 0x20 || c == 0x7F) return false;
    if (c == '\\' || c == '/' || c == ':' || c == '"' || c == '<' || c == '>' || c == '|' || c == '?' ||
        c == '*') {
      return false;
    }
  }
  return true;
}

// Arguments are passed one by one and quoted with '"'. A double quote would end the
// quoting, and cmd.exe expands %VAR% / !VAR! even inside quotes. cmd metacharacters are
// refused as well: a batch script that interpolates %1 unquoted would otherwise re-parse
// them, so an argument could turn into a second command inside the (trusted) script.
// Nothing here is ever concatenated into an unquoted user supplied shell string.
bool ValidArgument(const std::string& arg) {
  if (arg.size() > kMaxArgumentBytes) return false;
  for (unsigned char c : arg) {
    if (c < 0x20 || c == 0x7F) return false;
    if (c == '"' || c == '%' || c == '!' || c == '&' || c == '|' || c == '<' || c == '>' || c == '^' ||
        c == '(' || c == ')') {
      return false;
    }
  }
  return true;
}

std::wstring QuoteArgument(const std::wstring& value) {
  std::wstring quoted;
  quoted.reserve(value.size() + 2);
  quoted.push_back(L'"');
  quoted.append(value);
  quoted.push_back(L'"');
  return quoted;
}

// Reads everything currently buffered in an anonymous pipe without blocking.
void DrainPipe(HANDLE pipe, std::string* sink, bool* eof, bool* truncated) {
  if (*eof || pipe == nullptr) return;
  for (;;) {
    DWORD available = 0;
    if (!::PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
      *eof = true;
      return;
    }
    if (available == 0) return;
    char buffer[4096];
    const DWORD want = available < sizeof(buffer) ? available : static_cast<DWORD>(sizeof(buffer));
    DWORD got = 0;
    if (!::ReadFile(pipe, buffer, want, &got, nullptr) || got == 0) {
      *eof = true;
      return;
    }
    const size_t room = sink->size() < kMaxOutputBytes ? kMaxOutputBytes - sink->size() : 0;
    const size_t take = got < room ? got : room;
    if (take > 0) sink->append(buffer, take);
    if (take < got) *truncated = true;
  }
}

// ---------------------------------------------------------------- sys.info

std::string BuildSysInfo() {
  std::string osName = "Windows";

  // Product name from the registry. No WOW64 subkey redirection flag: the SDK gates
  // RRF_SUBKEY_WOW64* behind _WIN32_WINNT_WINTHRESHOLD while we build for Win7, and the
  // Wow6432Node view mirrors the same CurrentVersion values on every supported OS.
  wchar_t product[128] = {};
  DWORD productBytes = static_cast<DWORD>(sizeof(product));
  if (::RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"ProductName",
                     RRF_RT_REG_SZ, nullptr, product, &productBytes) == ERROR_SUCCESS &&
      product[0] != L'\0') {
    osName = rdp::ToUtf8(product);
  }

  // RtlGetVersion is not affected by the manifest compatibility shims (GetVersionEx
  // reports 6.2 for anything newer without a Win10 manifest).
  using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
  OSVERSIONINFOW version = {};
  version.dwOSVersionInfoSize = sizeof(version);
  const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  const RtlGetVersionFn rtlGetVersion =
      ntdll ? reinterpret_cast<RtlGetVersionFn>(::GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
  if (rtlGetVersion != nullptr && rtlGetVersion(&version) == 0) {
    osName += " " + std::to_string(version.dwMajorVersion) + "." + std::to_string(version.dwMinorVersion) + "." +
              std::to_string(version.dwBuildNumber);
    // The registry still says "Windows 10 ..." on Windows 11 (build 22000+).
    if (version.dwBuildNumber >= 22000 && osName.compare(0, 10, "Windows 10") == 0) {
      osName.replace(0, 10, "Windows 11");
    }
  }

#if defined(_M_X64)
  const char* const arch = "x64";
#elif defined(_M_IX86)
  const char* const arch = "x86";
#elif defined(_M_ARM64)
  const char* const arch = "arm64";
#else
  const char* const arch = "unknown";
#endif

  // Current user only; the domain/machine prefix is stripped on purpose.
  std::string user;
  wchar_t userName[256] = {};
  DWORD userNameLen = static_cast<DWORD>(sizeof(userName) / sizeof(userName[0]));
  if (::GetUserNameW(userName, &userNameLen)) {
    std::wstring wide(userName, userNameLen > 0 ? userNameLen - 1 : 0);
    const size_t separator = wide.find_last_of(L"\\/");
    if (separator != std::wstring::npos) wide = wide.substr(separator + 1);
    user = rdp::ToUtf8(wide);
  }
  if (user.empty()) user = "<unknown>";

  unsigned long long memoryMb = 0;
  MEMORYSTATUSEX memory = {};
  memory.dwLength = sizeof(memory);
  if (::GlobalMemoryStatusEx(&memory)) memoryMb = memory.ullTotalPhys / (1024ull * 1024ull);

  std::string session = "unknown";
  DWORD sessionId = 0;
  if (::ProcessIdToSessionId(::GetCurrentProcessId(), &sessionId)) session = std::to_string(sessionId);

  std::string info;
  info += "os=" + osName + "\n";
  info += "arch=" + std::string(arch) + "\n";
  info += "user=" + user + "\n";
  info += "mem_mb=" + std::to_string(memoryMb) + "\n";
  info += "session=" + session;
  return info;
}

// ---------------------------------------------------------------- commands

ExecResult RunBatch(const ExecRequest& req, const std::wstring& scripts_dir) {
  ExecResult out;
  out.result = sc::Result::kBadRequest;

  auto deny = [&](const std::string& why) {
    out.result = sc::Result::kNotAllowed;
    out.message = why;
    rdp::Logger::Instance().Warn(
        "sc.denied", rdp::Fields().Add("task", req.task_id).Add("cmd", req.command).Add("why", why).str());
    return out;
  };
  auto failed = [&](const std::string& why, DWORD code) {
    out.result = sc::Result::kFailed;
    out.message = why + " (" + std::to_string(static_cast<unsigned long>(code)) + ")";
    rdp::Logger::Instance().Error(
        "sc.exec.error", rdp::Fields().Add("task", req.task_id).Add("cmd", req.command).Add("why", why).str());
    return out;
  };

  if (req.args.empty()) {
    out.message = "bat.run requires a script name in ARG[0]";
    return out;
  }
  if (req.args.size() > kMaxArguments + 1) return deny("too many arguments");

  const DWORD dirAttrs = ::GetFileAttributesW(scripts_dir.c_str());
  if (dirAttrs == INVALID_FILE_ATTRIBUTES || (dirAttrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
    return deny("scripts directory missing");
  }

  const std::string& name = req.args[0];
  if (!ValidScriptName(name)) return deny("invalid script name");

  rdp::path::PathError pathError = rdp::path::PathError::kNone;
  std::wstring scriptPath;
  if (!rdp::path::JoinUnder(scripts_dir, name, &scriptPath, &pathError)) {
    return deny(std::string("script path rejected: ") + rdp::path::PathErrorName(pathError));
  }
  if (!rdp::path::IsWithin(scripts_dir, scriptPath)) return deny("script outside scripts directory");

  const DWORD scriptAttrs = ::GetFileAttributesW(scriptPath.c_str());
  if (scriptAttrs == INVALID_FILE_ATTRIBUTES || (scriptAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    return deny("script not found");
  }

  // cmd.exe /c ""<absolute script>" "<arg1>" "<arg2>""
  // The outer quote pair is the documented form for a quoted script path.
  std::wstring commandLine = L"cmd.exe /c \"";
  commandLine += QuoteArgument(scriptPath);
  for (size_t i = 1; i < req.args.size(); ++i) {
    if (!ValidArgument(req.args[i])) return deny("argument rejected");
    commandLine.push_back(L' ');
    commandLine += QuoteArgument(rdp::ToWide(req.args[i]));
  }
  commandLine.push_back(L'"');

  wchar_t systemDirectory[MAX_PATH] = {};
  const UINT systemDirectoryLen = ::GetSystemDirectoryW(systemDirectory, MAX_PATH);
  if (systemDirectoryLen == 0 || systemDirectoryLen >= MAX_PATH) return failed("system directory unavailable", 0);
  std::wstring cmdExe(systemDirectory, systemDirectoryLen);
  cmdExe.append(L"\\cmd.exe");

  SECURITY_ATTRIBUTES inheritable = {};
  inheritable.nLength = sizeof(inheritable);
  inheritable.bInheritHandle = TRUE;

  WinHandle outRead;
  WinHandle outWrite;
  WinHandle errRead;
  WinHandle errWrite;
  if (!::CreatePipe(outRead.Put(), outWrite.Put(), &inheritable, 0)) {
    return failed("CreatePipe(stdout) failed", ::GetLastError());
  }
  if (!::CreatePipe(errRead.Put(), errWrite.Put(), &inheritable, 0)) {
    return failed("CreatePipe(stderr) failed", ::GetLastError());
  }
  if (!::SetHandleInformation(outRead.Get(), HANDLE_FLAG_INHERIT, 0) ||
      !::SetHandleInformation(errRead.Get(), HANDLE_FLAG_INHERIT, 0)) {
    return failed("SetHandleInformation failed", ::GetLastError());
  }

  WinHandle nulInput(::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                                   OPEN_EXISTING, 0, nullptr));

  STARTUPINFOW startup = {};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = nulInput ? nulInput.Get() : ::GetStdHandle(STD_INPUT_HANDLE);
  startup.hStdOutput = outWrite.Get();
  startup.hStdError = errWrite.Get();

  PROCESS_INFORMATION process = {};
  std::wstring mutableCommandLine = commandLine;  // CreateProcessW may write into the buffer.
  const BOOL created = ::CreateProcessW(cmdExe.c_str(), &mutableCommandLine[0], nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, scripts_dir.c_str(), &startup,
                                        &process);
  if (!created) return failed("CreateProcessW failed", ::GetLastError());

  WinHandle processHandle(process.hProcess);
  WinHandle threadHandle(process.hThread);
  outWrite.Reset();  // the child owns the only remaining write ends
  errWrite.Reset();
  nulInput.Reset();

  // Best effort process-tree containment; on Win7 a job may reject the assignment,
  // in which case we fall back to TerminateProcess on timeout.
  WinHandle job(::CreateJobObjectW(nullptr, nullptr));
  bool jobAssigned = false;
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (::SetInformationJobObject(job.Get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
      jobAssigned = ::AssignProcessToJobObject(job.Get(), processHandle.Get()) != FALSE;
    }
  }
  if (::ResumeThread(threadHandle.Get()) == static_cast<DWORD>(-1)) {
    if (jobAssigned) {
      ::TerminateJobObject(job.Get(), 1);
    } else {
      ::TerminateProcess(processHandle.Get(), 1);
    }
    return failed("ResumeThread failed", ::GetLastError());
  }

  std::string stdOut;
  std::string stdErr;
  bool outEof = false;
  bool errEof = false;
  bool outTruncated = false;
  bool errTruncated = false;
  bool exited = false;
  bool timedOut = false;
  ULONGLONG exitTick = 0;
  const ULONGLONG startTick = ::GetTickCount64();

  for (;;) {
    DrainPipe(outRead.Get(), &stdOut, &outEof, &outTruncated);
    DrainPipe(errRead.Get(), &stdErr, &errEof, &errTruncated);

    if (!exited && ::WaitForSingleObject(processHandle.Get(), 0) == WAIT_OBJECT_0) {
      exited = true;
      exitTick = ::GetTickCount64();
    }
    if (exited && outEof && errEof) break;
    // A grandchild may keep the pipe open after cmd.exe exits: do not wait forever.
    if (exited && ::GetTickCount64() - exitTick > 1000) break;
    if (::GetTickCount64() - startTick > kTimeoutMs) {
      timedOut = true;
      break;
    }
    ::Sleep(10);
  }

  if (timedOut) {
    if (jobAssigned) {
      ::TerminateJobObject(job.Get(), 1);
    } else {
      ::TerminateProcess(processHandle.Get(), 1);
    }
    ::WaitForSingleObject(processHandle.Get(), 3000);
    const ULONGLONG drainDeadline = ::GetTickCount64() + 500;
    while (::GetTickCount64() < drainDeadline && !(outEof && errEof)) {
      DrainPipe(outRead.Get(), &stdOut, &outEof, &outTruncated);
      DrainPipe(errRead.Get(), &stdErr, &errEof, &errTruncated);
      ::Sleep(10);
    }
  } else {
    DrainPipe(outRead.Get(), &stdOut, &outEof, &outTruncated);
    DrainPipe(errRead.Get(), &stdErr, &errEof, &errTruncated);
  }

  DWORD exitCode = 0;
  if (!::GetExitCodeProcess(processHandle.Get(), &exitCode)) exitCode = 0;

  out.exit_code = static_cast<uint32_t>(exitCode);
  out.std_out = std::move(stdOut);
  out.std_err = std::move(stdErr);

  if (timedOut) {
    out.result = sc::Result::kTimeout;
    out.message = "timeout after " + std::to_string(static_cast<unsigned long>(kTimeoutMs)) + " ms";
    rdp::Logger::Instance().Warn("sc.exec.timeout",
                                 rdp::Fields().Add("task", req.task_id).Add("cmd", req.command).str());
    return out;
  }

  out.result = sc::Result::kOk;
  out.message = (outTruncated || errTruncated) ? "ok (output truncated to 3000 bytes)" : "ok";
  rdp::Logger::Instance().Info(
      "sc.exec.done", rdp::Fields()
                          .Add("task", req.task_id)
                          .Add("cmd", req.command)
                          .Add("exit", static_cast<unsigned long long>(out.exit_code))
                          .Add("out_bytes", static_cast<unsigned long long>(out.std_out.size()))
                          .str());
  return out;
}

ExecResult RunKillProcess(const ExecRequest& req) {
  ExecResult out;
  out.result = sc::Result::kBadRequest;
  if (req.args.size() != 1) {
    out.message = "proc.kill takes exactly one argument (decimal PID)";
    return out;
  }
  const std::string& text = req.args[0];
  if (text.empty() || text.size() > 10) {
    out.message = "PID must be 1..10 decimal digits";
    return out;
  }
  for (char c : text) {
    if (c < '0' || c > '9') {
      out.message = "PID must be decimal digits";
      return out;
    }
  }
  const unsigned long long value = std::strtoull(text.c_str(), nullptr, 10);
  if (value == 0) {
    out.result = sc::Result::kNotAllowed;
    out.message = "PID 0 (idle) is not allowed";
    rdp::Logger::Instance().Warn("sc.denied", rdp::Fields().Add("task", req.task_id).Add("cmd", req.command).str());
    return out;
  }
  if (value > 0xFFFFFFFFull) {
    out.message = "PID out of range";
    return out;
  }
  const DWORD pid = static_cast<DWORD>(value);

  // Never let the task kill the agent itself or the kernel/idle pseudo processes.
  if (pid == 4 || pid == ::GetCurrentProcessId()) {
    out.result = sc::Result::kNotAllowed;
    out.message = "PID is not allowed";
    rdp::Logger::Instance().Warn(
        "sc.denied", rdp::Fields().Add("task", req.task_id).Add("cmd", req.command).Add("pid", (unsigned long long)pid).str());
    return out;
  }

  HANDLE process = ::OpenProcess(PROCESS_TERMINATE, FALSE, pid);
  if (process == nullptr) {
    out.result = sc::Result::kNotAllowed;
    out.message = "OpenProcess(PROCESS_TERMINATE) denied: " +
                  std::to_string(static_cast<unsigned long>(::GetLastError()));
    rdp::Logger::Instance().Warn(
        "sc.denied", rdp::Fields().Add("task", req.task_id).Add("cmd", req.command).Add("pid", (unsigned long long)pid).str());
    return out;
  }
  const BOOL terminated = ::TerminateProcess(process, 1);
  const DWORD terminateError = ::GetLastError();
  ::CloseHandle(process);

  if (!terminated) {
    out.result = sc::Result::kFailed;
    out.message = "TerminateProcess failed: " + std::to_string(static_cast<unsigned long>(terminateError));
    rdp::Logger::Instance().Error("sc.exec.error", rdp::Fields().Add("task", req.task_id).str());
    return out;
  }
  out.result = sc::Result::kOk;
  out.message = "terminated pid=" + std::to_string(static_cast<unsigned long>(pid));
  rdp::Logger::Instance().Info(
      "sc.exec.done", rdp::Fields().Add("task", req.task_id).Add("cmd", req.command).Add("pid", (unsigned long long)pid).str());
  return out;
}

ExecResult RunSysInfo(const ExecRequest& req) {
  ExecResult out;
  out.result = sc::Result::kOk;
  out.message = "ok";
  out.exit_code = 0;
  out.std_out = BuildSysInfo();
  rdp::Logger::Instance().Info("sc.exec.done",
                               rdp::Fields().Add("task", req.task_id).Add("cmd", req.command).str());
  return out;
}

}  // namespace

ExecResult RunCommand(const ExecRequest& req, const std::wstring& scripts_dir) {
  rdp::Logger::Instance().Info("sc.exec",
                               rdp::Fields()
                                   .Add("task", req.task_id)
                                   .Add("cmd", req.command)
                                   .Add("args", static_cast<unsigned long long>(req.args.size()))
                                   .str());
  if (!req.task_id.empty() && !sc::Message::ValidTaskId(req.task_id)) {
    ExecResult out;
    out.result = sc::Result::kBadRequest;
    out.message = "bad task id";
    rdp::Logger::Instance().Warn("sc.denied",
                                 rdp::Fields().Add("cmd", req.command).Add("why", out.message).str());
    return out;
  }
  if (EqualsAsciiNoCase(req.command, "bat.run")) return RunBatch(req, scripts_dir);
  if (EqualsAsciiNoCase(req.command, "proc.kill")) return RunKillProcess(req);
  if (EqualsAsciiNoCase(req.command, "sys.info")) return RunSysInfo(req);

  ExecResult out;
  out.result = sc::Result::kNotAllowed;
  out.message = "command not in whitelist";
  rdp::Logger::Instance().Warn("sc.denied",
                               rdp::Fields().Add("task", req.task_id).Add("cmd", req.command).Add("why", out.message).str());
  return out;
}

std::vector<std::string> AllowedCommands() {
  std::vector<std::string> commands;
  commands.push_back("bat.run");
  commands.push_back("proc.kill");
  commands.push_back("sys.info");
  return commands;
}

}  // namespace ext
}  // namespace rdp
