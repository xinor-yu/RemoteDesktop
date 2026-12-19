// extensions/tests/ext_tests.cpp — self contained tests for the extension modules.
//
// Build: scripts\build\build.ps1 -Target exttests -Arch both
// Run:   build\x64\Release\ext_tests.exe  /  build\x86\Release\ext_tests.exe
//
// The download tests use the real network (https://example.com/ and
// https://www.example.com/) because the contract requires a real WinHTTP pull:
// a successful run needs outbound HTTPS. The timeout test is opt-in through
// RDP_EXT_TEST_TIMEOUT=1 (it takes ~30 s per architecture).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "rdp/log.h"
#include "rdp/paths.h"
#include "rdp/sha256.h"
#include "rdp/sidechannel.h"
#include "rdp/utf.h"
#include "rdp/win32.h"
#include "rdp_ext/command_runner.h"
#include "rdp_ext/download_runner.h"
#include "rdp_ext/file_transfer.h"

namespace {

// ---------------------------------------------------------------- tiny test framework

int g_checks = 0;
int g_failures = 0;
const char* g_current = "";
std::wstring g_root;

void Fail(const char* file, int line, const std::string& what) {
  ++g_failures;
  std::printf("FAIL [%s] %s:%d  %s\n", g_current, file, line, what.c_str());
}

#define CHECK(cond)                                                        \
  do {                                                                     \
    ++g_checks;                                                            \
    if (!(cond)) Fail(__FILE__, __LINE__, std::string("CHECK(" #cond ")")); \
  } while (0)

#define CHECK_EQ_INT(a, b)                                                                    \
  do {                                                                                        \
    ++g_checks;                                                                               \
    const long long va = static_cast<long long>(a);                                            \
    const long long vb = static_cast<long long>(b);                                            \
    if (va != vb) {                                                                           \
      Fail(__FILE__, __LINE__,                                                                \
           std::string(#a " == ") + std::to_string(vb) + " (got " + std::to_string(va) + ")"); \
    }                                                                                         \
  } while (0)

#define CHECK_EQ_STR(a, b)                                                          \
  do {                                                                              \
    ++g_checks;                                                                     \
    const std::string va = (a);                                                     \
    const std::string vb = (b);                                                     \
    if (va != vb) Fail(__FILE__, __LINE__, "expected '" + vb + "' got '" + va + "'"); \
  } while (0)

#define TEST(name) static void test_##name()

void RunTest(const char* name, void (*fn)()) {
  g_current = name;
  const int before = g_failures;
  fn();
  std::printf("%-36s %s\n", name, g_failures == before ? "ok" : "FAILED");
}

// ---------------------------------------------------------------- file helpers

std::wstring RootPath(const wchar_t* relative) {
  std::wstring path = g_root;
  path.push_back(L'\\');
  path.append(relative);
  return path;
}

std::wstring ChildPath(const std::wstring& base, const wchar_t* name) {
  std::wstring path = base;
  path.push_back(L'\\');
  path.append(name);
  return path;
}

bool FileExists(const std::wstring& path) {
  const DWORD attributes = ::GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

uint64_t FileBytes(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA data = {};
  if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return 0;
  return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

bool WriteAll(const std::wstring& path, const void* data, size_t len) {
  HANDLE file = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  bool ok = true;
  if (len > 0) {
    DWORD written = 0;
    ok = ::WriteFile(file, data, static_cast<DWORD>(len), &written, nullptr) != FALSE && written == len;
  }
  ::CloseHandle(file);
  return ok;
}

bool WriteText(const std::wstring& path, const std::string& text) {
  return WriteAll(path, text.data(), text.size());
}

bool ReadAll(const std::wstring& path, std::string* out) {
  out->clear();
  HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  char buffer[8192];
  for (;;) {
    DWORD got = 0;
    if (!::ReadFile(file, buffer, sizeof(buffer), &got, nullptr)) {
      ::CloseHandle(file);
      return false;
    }
    if (got == 0) break;
    out->append(buffer, got);
  }
  ::CloseHandle(file);
  return true;
}

int CountEntries(const std::wstring& dir) {
  WIN32_FIND_DATAW data = {};
  HANDLE find = ::FindFirstFileW(ChildPath(dir, L"*").c_str(), &data);
  if (find == INVALID_HANDLE_VALUE) return 0;
  int count = 0;
  do {
    if (std::wcscmp(data.cFileName, L".") == 0 || std::wcscmp(data.cFileName, L"..") == 0) continue;
    ++count;
  } while (::FindNextFileW(find, &data));
  ::FindClose(find);
  return count;
}

void DeleteTree(const std::wstring& dir) {
  WIN32_FIND_DATAW data = {};
  HANDLE find = ::FindFirstFileW(ChildPath(dir, L"*").c_str(), &data);
  if (find != INVALID_HANDLE_VALUE) {
    do {
      if (std::wcscmp(data.cFileName, L".") == 0 || std::wcscmp(data.cFileName, L"..") == 0) continue;
      const std::wstring child = ChildPath(dir, data.cFileName);
      if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        DeleteTree(child);
      } else {
        ::DeleteFileW(child.c_str());
      }
    } while (::FindNextFileW(find, &data));
    ::FindClose(find);
  }
  ::RemoveDirectoryW(dir.c_str());
}

std::string Lower(std::string value) {
  for (char& c : value) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return value;
}

std::string RandomBytes(size_t count, uint32_t seed) {
  std::string out(count, '\0');
  uint32_t x = seed != 0 ? seed : 0x9E3779B9u;
  for (size_t i = 0; i < count; ++i) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    out[i] = static_cast<char>(x & 0xFFu);
  }
  return out;
}

std::wstring ScriptsDir() { return RootPath(L"scripts"); }

rdp::ext::ExecResult Run(const std::string& command, const std::vector<std::string>& args) {
  rdp::ext::ExecRequest request;
  request.task_id = "t00000001";
  request.command = command;
  request.args = args;
  return rdp::ext::RunCommand(request, ScriptsDir());
}

// ---------------------------------------------------------------- command runner

TEST(AllowedCommands) {
  const std::vector<std::string> commands = rdp::ext::AllowedCommands();
  CHECK_EQ_INT(commands.size(), 3u);
  const auto has = [&commands](const char* name) {
    for (const std::string& command : commands) {
      if (command == name) return true;
    }
    return false;
  };
  CHECK(has("bat.run"));
  CHECK(has("proc.kill"));
  CHECK(has("sys.info"));
}

TEST(CommandDenied) {
  CHECK(Run("shell.exec", {"dir"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("", {}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("cmd", {"dir"}).result == rdp::sc::Result::kNotAllowed);

  // bat.run argument shape
  CHECK(Run("bat.run", {}).result == rdp::sc::Result::kBadRequest);
  CHECK(Run("bat.run", {"..\\probe.bat"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("bat.run", {"sub\\probe.bat"}).result == rdp::sc::Result::kNotAllowed);  // exists but nested
  CHECK(Run("bat.run", {"C:\\Windows\\notepad.exe"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("bat.run", {"\\\\server\\share\\x.bat"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("bat.run", {"missing.bat"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("bat.run", {"probe.txt"}).result == rdp::sc::Result::kNotAllowed);       // not *.bat
  CHECK(Run("bat.run", {"probe.bat", "%USERPROFILE%"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("bat.run", {"probe.bat", "a!b"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("bat.run", {"probe.bat", "a\"b"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("bat.run", {"probe.bat", "line\nbreak"}).result == rdp::sc::Result::kNotAllowed);
  // cmd metacharacters: a script interpolating %1 unquoted must not be able to re-parse
  // an argument into a second command.
  CHECK(Run("bat.run", {"probe.bat", "x&echo PWNED"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("bat.run", {"probe.bat", "a|b"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("bat.run", {"probe.bat", "a>b"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("bat.run", {"probe.bat", "a^b"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("bat.run", {"probe.bat", "a(b)c"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("bat.run", {std::string(300, 'a') + ".bat"}).result == rdp::sc::Result::kNotAllowed);

  std::vector<std::string> tooMany(18, "x");
  tooMany[0] = "probe.bat";
  CHECK(Run("bat.run", tooMany).result == rdp::sc::Result::kNotAllowed);

  // task id validation
  rdp::ext::ExecRequest badTask;
  badTask.task_id = "bad id!";
  badTask.command = "sys.info";
  CHECK(rdp::ext::RunCommand(badTask, ScriptsDir()).result == rdp::sc::Result::kBadRequest);
}

TEST(BatRunExecutes) {
  const rdp::ext::ExecResult result = Run("bat.run", {"probe.bat", "alpha", "b c"});
  CHECK(result.result == rdp::sc::Result::kOk);
  CHECK_EQ_INT(result.exit_code, 7u);
  CHECK_EQ_STR(result.message, "ok");
  CHECK(result.std_out.find("stdout=hello") != std::string::npos);
  CHECK(result.std_out.find("arg1=[alpha]") != std::string::npos);
  // "b c" must arrive as ONE argument (quoting), not as %2=b and %3=c.
  CHECK(result.std_out.find("arg2=[b c]") != std::string::npos);
  CHECK(result.std_err.find("stderr=oops") != std::string::npos);
}

TEST(BatRunTruncates) {
  const rdp::ext::ExecResult result = Run("bat.run", {"big.bat"});
  CHECK(result.result == rdp::sc::Result::kOk);
  CHECK_EQ_INT(result.exit_code, 0u);
  CHECK_EQ_INT(result.std_out.size(), 3000u);
  CHECK(result.message.find("truncated") != std::string::npos);
}

TEST(SysInfo) {
  const rdp::ext::ExecResult result = Run("sys.info", {});
  CHECK(result.result == rdp::sc::Result::kOk);
  CHECK(result.std_out.find("os=") != std::string::npos);
  CHECK(result.std_out.find("arch=") != std::string::npos);
  CHECK(result.std_out.find("user=") != std::string::npos);
  CHECK(result.std_out.find("mem_mb=") != std::string::npos);
  CHECK(result.std_out.find("session=") != std::string::npos);
  // Nothing beyond the agreed fields: no host name, no paths.
  CHECK(result.std_out.find("host=") == std::string::npos);

  wchar_t computerName[256] = {};
  DWORD computerNameLen = static_cast<DWORD>(sizeof(computerName) / sizeof(computerName[0]));
  if (::GetComputerNameW(computerName, &computerNameLen)) {
    const std::string host = rdp::ToUtf8(std::wstring(computerName, computerNameLen));
    if (host.size() >= 4) CHECK(Lower(result.std_out).find(Lower(host)) == std::string::npos);
  }
  std::printf("[sys.info] %s\n", result.std_out.c_str());
}

TEST(ProcKillRejects) {
  CHECK(Run("proc.kill", {}).result == rdp::sc::Result::kBadRequest);
  CHECK(Run("proc.kill", {"abc"}).result == rdp::sc::Result::kBadRequest);
  CHECK(Run("proc.kill", {"-1"}).result == rdp::sc::Result::kBadRequest);
  CHECK(Run("proc.kill", {"1", "2"}).result == rdp::sc::Result::kBadRequest);
  CHECK(Run("proc.kill", {"0"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("proc.kill", {"4"}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("proc.kill", {std::to_string(::GetCurrentProcessId())}).result == rdp::sc::Result::kNotAllowed);
  CHECK(Run("proc.kill", {"4294967280"}).result == rdp::sc::Result::kNotAllowed);  // OpenProcess fails
}

// ---------------------------------------------------------------- path rules

TEST(PathJoins) {
  const std::wstring base = RootPath(L"dl");
  std::wstring full;
  rdp::path::PathError error = rdp::path::PathError::kNone;

  CHECK(!rdp::path::JoinUnder(base, "../x", &full, &error));
  CHECK(error == rdp::path::PathError::kTraversal);
  CHECK(!rdp::path::JoinUnder(base, "a/../../b", &full, &error));
  CHECK(error == rdp::path::PathError::kTraversal);
  CHECK(!rdp::path::JoinUnder(base, "C:\\Windows\\win.ini", &full, &error));
  CHECK(error == rdp::path::PathError::kDriveLetter);
  CHECK(!rdp::path::JoinUnder(base, "\\\\server\\share\\x", &full, &error));
  CHECK(error == rdp::path::PathError::kAbsolute);
  CHECK(!rdp::path::JoinUnder(base, "/etc/passwd", &full, &error));
  CHECK(error == rdp::path::PathError::kAbsolute);
  CHECK(!rdp::path::JoinUnder(base, "con.txt", &full, &error));
  CHECK(error == rdp::path::PathError::kReservedName);
  CHECK(!rdp::path::JoinUnder(base, "nul", &full, &error));
  CHECK(error == rdp::path::PathError::kReservedName);
  CHECK(!rdp::path::JoinUnder(base, "aux.log", &full, &error));
  CHECK(error == rdp::path::PathError::kReservedName);

  CHECK(rdp::path::JoinUnder(base, "sub/data.bin", &full, &error));
  CHECK(error == rdp::path::PathError::kNone);
  CHECK(rdp::path::IsWithin(base, full));
  CHECK(rdp::path::JoinUnder(base, "a/./b/c.txt", &full, &error));
  CHECK(error == rdp::path::PathError::kNone);
}

// ---------------------------------------------------------------- download runner

TEST(DownloadRejects) {
  const std::wstring dlDir = RootPath(L"dl");
  const auto attempt = [&dlDir](const std::string& url, const std::string& relative, uint64_t maxBytes,
                                const std::vector<std::string>& allow, const std::string& sha = std::string(),
                                uint64_t expect = 0, const std::string& task = "t00000001") {
    rdp::ext::DownloadRequest request;
    request.task_id = task;
    request.url = url;
    request.relative_path = relative;
    request.sha256_expect_hex = sha;
    request.expect_size = expect;
    return rdp::ext::DownloadToFile(request, dlDir, maxBytes, allow);
  };
  const uint64_t oneMb = 1024 * 1024;

  CHECK(attempt("http://example.com/", "reject.txt", oneMb, {"example.com"}).result ==
        rdp::sc::Result::kNotAllowed);
  CHECK(attempt("ftp://example.com/", "reject.txt", oneMb, {"example.com"}).result ==
        rdp::sc::Result::kNotAllowed);
  CHECK(attempt("https://evil.example.net/", "reject.txt", oneMb, {"example.com"}).result ==
        rdp::sc::Result::kNotAllowed);
  CHECK(attempt("https://example.com/", "reject.txt", oneMb, {}).result == rdp::sc::Result::kNotAllowed);
  // "*.example.com" matches subdomains only, not the bare domain.
  CHECK(attempt("https://example.com/", "reject.txt", oneMb, {"*.example.com"}).result ==
        rdp::sc::Result::kNotAllowed);
  CHECK(attempt("https://user@example.com/", "reject.txt", oneMb, {"example.com"}).result ==
        rdp::sc::Result::kBadRequest);
  CHECK(attempt("https://", "reject.txt", oneMb, {"example.com"}).result == rdp::sc::Result::kBadRequest);
  CHECK(attempt("https://example.com:0/", "reject.txt", oneMb, {"example.com"}).result ==
        rdp::sc::Result::kBadRequest);
  CHECK(attempt("https://exa mple.com/", "reject.txt", oneMb, {"example.com"}).result ==
        rdp::sc::Result::kBadRequest);
  CHECK(attempt("https://example.com/", "../escape.txt", oneMb, {"example.com"}).result ==
        rdp::sc::Result::kNotAllowed);
  CHECK(attempt("https://example.com/", "C:\\evil.txt", oneMb, {"example.com"}).result ==
        rdp::sc::Result::kNotAllowed);
  CHECK(attempt("https://example.com/", "con.txt", oneMb, {"example.com"}).result ==
        rdp::sc::Result::kNotAllowed);
  CHECK(attempt("https://example.com/", "reject.txt", 0, {"example.com"}).result ==
        rdp::sc::Result::kBadRequest);
  CHECK(attempt("https://example.com/", "reject.txt", oneMb, {"example.com"}, "xyz").result ==
        rdp::sc::Result::kBadRequest);
  CHECK(attempt("https://example.com/", "reject.txt", oneMb, {"example.com"}, std::string(), oneMb * 2).result ==
        rdp::sc::Result::kTooLarge);
  CHECK(attempt("https://example.com/", "reject.txt", oneMb, {"example.com"}, std::string(), 0, "bad id!").result ==
        rdp::sc::Result::kBadRequest);

  CHECK_EQ_INT(CountEntries(dlDir), 0);
  CHECK(!FileExists(ChildPath(dlDir, L"reject.txt")));
}

TEST(DownloadReal) {
  const std::wstring dlDir = RootPath(L"dl");
  rdp::ext::DownloadRequest request;
  request.task_id = "t00000010";
  request.url = "https://example.com/";
  request.relative_path = "example/index.html";
  const rdp::ext::DownloadResult result = rdp::ext::DownloadToFile(request, dlDir, 1024 * 1024, {"example.com"});

  CHECK(result.result == rdp::sc::Result::kOk);
  CHECK_EQ_STR(result.message, "ok");
  CHECK(result.size > 0);
  CHECK_EQ_INT(result.sha256_hex.size(), 64u);
  CHECK(!result.saved_path.empty());
  CHECK(FileExists(result.saved_path));
  CHECK(rdp::path::IsWithin(dlDir, result.saved_path));
  CHECK_EQ_INT(FileBytes(result.saved_path), result.size);
  CHECK(!FileExists(result.saved_path + L".part"));

  std::string body;
  CHECK(ReadAll(result.saved_path, &body));
  CHECK_EQ_INT(body.size(), result.size);
  CHECK_EQ_STR(rdp::Sha256(body).Hex(), result.sha256_hex);
  std::printf("[download] url=https://example.com/ bytes=%llu sha256=%s\n",
              static_cast<unsigned long long>(result.size), result.sha256_hex.c_str());

  // Overwrite is refused for an existing target (v1 has no overwrite flag).
  const rdp::ext::DownloadResult again = rdp::ext::DownloadToFile(request, dlDir, 1024 * 1024, {"example.com"});
  CHECK(again.result == rdp::sc::Result::kNotAllowed);
}

TEST(DownloadWildcardHost) {
  const std::wstring dlDir = RootPath(L"dl");
  rdp::ext::DownloadRequest request;
  request.task_id = "t00000011";
  request.url = "https://www.example.com/";
  request.relative_path = "wild/index.html";
  const rdp::ext::DownloadResult result = rdp::ext::DownloadToFile(request, dlDir, 1024 * 1024, {"*.example.com"});
  CHECK(result.result == rdp::sc::Result::kOk);
  CHECK(result.size > 0);
  CHECK_EQ_INT(result.sha256_hex.size(), 64u);
  CHECK(FileExists(result.saved_path));
  std::printf("[download] url=https://www.example.com/ allow=*.example.com bytes=%llu\n",
              static_cast<unsigned long long>(result.size));
}

TEST(DownloadTooLarge) {
  const std::wstring dlDir = RootPath(L"dl");
  rdp::ext::DownloadRequest request;
  request.task_id = "t00000012";
  request.url = "https://example.com/";
  request.relative_path = "limits/toolarge.txt";
  const rdp::ext::DownloadResult result = rdp::ext::DownloadToFile(request, dlDir, 16, {"example.com"});
  CHECK(result.result == rdp::sc::Result::kTooLarge);
  CHECK(!FileExists(ChildPath(dlDir, L"limits\\toolarge.txt")));
  CHECK(!FileExists(ChildPath(dlDir, L"limits\\toolarge.txt.part")));
  CHECK_EQ_INT(result.size, 0u);
}

TEST(DownloadHashMismatch) {
  const std::wstring dlDir = RootPath(L"dl");
  const auto attempt = [&dlDir](const std::string& relative, const std::string& sha, uint64_t expect) {
    rdp::ext::DownloadRequest request;
    request.task_id = "t00000013";
    request.url = "https://example.com/";
    request.relative_path = relative;
    request.sha256_expect_hex = sha;
    request.expect_size = expect;
    return rdp::ext::DownloadToFile(request, dlDir, 1024 * 1024, {"example.com"});
  };

  const std::string zeroHash(64, '0');
  const rdp::ext::DownloadResult badHash = attempt("limits/badhash.txt", zeroHash, 0);
  CHECK(badHash.result == rdp::sc::Result::kHashMismatch);
  CHECK(!FileExists(ChildPath(dlDir, L"limits\\badhash.txt")));
  CHECK(!FileExists(ChildPath(dlDir, L"limits\\badhash.txt.part")));

  // A wrong declared size is reported as HASH_MISMATCH too (contract §11.2).
  const rdp::ext::DownloadResult badSize = attempt("limits/badsize.txt", std::string(), 3);
  CHECK(badSize.result == rdp::sc::Result::kHashMismatch);
  CHECK(!FileExists(ChildPath(dlDir, L"limits\\badsize.txt")));
  CHECK(!FileExists(ChildPath(dlDir, L"limits\\badsize.txt.part")));
}

// ---------------------------------------------------------------- file transfer

constexpr uint64_t kPayloadBytes = 1024 * 1024;  // 1 MiB
constexpr size_t kChunkBytes = 3800;             // == sc::kMaxDataChunk

TEST(FileTransferRoundTrip) {
  const std::wstring sourcePath = RootPath(L"src\\payload.bin");
  const std::wstring recvDir = RootPath(L"recv");
  const std::string payload = RandomBytes(kPayloadBytes, 0xA5A5A5A5u);
  CHECK(WriteAll(sourcePath, payload.data(), payload.size()));

  rdp::ext::FileSender sender;
  std::string error;
  CHECK(sender.Open(sourcePath, &error));
  CHECK_EQ_INT(sender.size(), kPayloadBytes);
  CHECK_EQ_STR(sender.sha256_hex(), rdp::Sha256(payload).Hex());

  std::string first;
  CHECK(sender.ReadChunk(0, 100, &first, &error));
  CHECK_EQ_INT(first.size(), 100u);
  CHECK(first == payload.substr(0, 100));
  std::string tail;
  CHECK(sender.ReadChunk(kPayloadBytes - 10, 100, &tail, &error));
  CHECK_EQ_INT(tail.size(), 10u);
  CHECK(tail == payload.substr(kPayloadBytes - 10));
  std::string unused;
  CHECK(!sender.ReadChunk(kPayloadBytes, 10, &unused, &error));

  rdp::ext::FileReceiver receiver;
  CHECK(receiver.Begin("t00000020", "nested/copy.bin", kPayloadBytes, sender.sha256_hex(), recvDir, &error));
  CHECK(receiver.active());
  CHECK_EQ_INT(receiver.expected(), kPayloadBytes);
  CHECK_EQ_INT(receiver.received(), 0u);

  uint64_t offset = 0;
  bool wroteAll = true;
  while (offset < kPayloadBytes && wroteAll) {
    const size_t want = static_cast<size_t>(std::min<uint64_t>(kChunkBytes, kPayloadBytes - offset));
    std::string chunk;
    wroteAll = sender.ReadChunk(offset, want, &chunk, &error) && chunk.size() == want &&
               receiver.WriteChunk(offset, chunk, &error);
    offset += want;
  }
  CHECK(wroteAll);
  CHECK_EQ_INT(receiver.received(), kPayloadBytes);
  CHECK(receiver.Finish(&error));
  CHECK(error.empty());
  CHECK(!receiver.active());
  CHECK(FileExists(receiver.path()));
  CHECK(!FileExists(receiver.path() + L".part"));

  std::string written;
  CHECK(ReadAll(receiver.path(), &written));
  CHECK_EQ_INT(written.size(), kPayloadBytes);
  CHECK(written == payload);
  CHECK_EQ_STR(rdp::Sha256(written).Hex(), sender.sha256_hex());
}

TEST(FileTransferTamper) {
  const std::wstring recvDir = RootPath(L"recv");
  rdp::ext::FileSender sender;
  std::string error;
  CHECK(sender.Open(RootPath(L"src\\payload.bin"), &error));

  rdp::ext::FileReceiver receiver;
  CHECK(receiver.Begin("t00000021", "tamper.bin", kPayloadBytes, sender.sha256_hex(), recvDir, &error));
  const std::wstring finalPath = receiver.path();

  uint64_t offset = 0;
  bool wroteAll = true;
  while (offset < kPayloadBytes && wroteAll) {
    const size_t want = static_cast<size_t>(std::min<uint64_t>(kChunkBytes, kPayloadBytes - offset));
    std::string chunk;
    wroteAll = sender.ReadChunk(offset, want, &chunk, &error);
    if (!wroteAll) break;
    if (offset == kChunkBytes * 5) chunk[123] = static_cast<char>(chunk[123] ^ 0x01);  // one flipped byte
    wroteAll = receiver.WriteChunk(offset, chunk, &error);
    offset += want;
  }
  CHECK(wroteAll);

  CHECK(!receiver.Finish(&error));
  CHECK(error.find("HASH_MISMATCH") != std::string::npos);
  CHECK(!receiver.active());
  CHECK(!FileExists(finalPath));
  CHECK(!FileExists(finalPath + L".part"));
  std::printf("[tamper] %s\n", error.c_str());
}

TEST(FileOffsetGap) {
  const std::wstring recvDir = RootPath(L"recv");
  rdp::ext::FileReceiver receiver;
  std::string error;
  CHECK(receiver.Begin("t00000022", "gap.bin", 4096, std::string(), recvDir, &error));
  CHECK(receiver.WriteChunk(0, std::string(100, 'a'), &error));
  CHECK_EQ_INT(receiver.received(), 100u);
  CHECK(!receiver.WriteChunk(101, std::string(100, 'b'), &error));
  CHECK(error.find("OFFSET_GAP") != std::string::npos);
  CHECK(!receiver.active());
  CHECK(!FileExists(receiver.path() + L".part"));
}

TEST(FileReceiverRejects) {
  const std::wstring recvDir = RootPath(L"recv");
  rdp::ext::FileReceiver receiver;
  std::string error;

  CHECK(!receiver.Begin("t00000023", "../evil.bin", 10, std::string(), recvDir, &error));
  CHECK(error.find("PATH_NOT_ALLOWED") != std::string::npos);
  CHECK(!receiver.Begin("t00000023", "C:\\evil.bin", 10, std::string(), recvDir, &error));
  CHECK(error.find("PATH_NOT_ALLOWED") != std::string::npos);
  CHECK(!receiver.Begin("t00000023", "con.txt", 10, std::string(), recvDir, &error));
  CHECK(error.find("PATH_NOT_ALLOWED") != std::string::npos);
  CHECK(!receiver.Begin("bad id!", "x.bin", 10, std::string(), recvDir, &error));
  CHECK(error.find("BAD_TASK_ID") != std::string::npos);
  CHECK(!receiver.Begin("t00000023", "x.bin", 10, "xyz", recvDir, &error));
  CHECK(error.find("BAD_SHA256") != std::string::npos);

  CHECK(WriteText(ChildPath(recvDir, L"exists.bin"), "keep me"));
  CHECK(!receiver.Begin("t00000023", "exists.bin", 10, std::string(), recvDir, &error));
  CHECK(error.find("TARGET_EXISTS") != std::string::npos);
  CHECK_EQ_INT(FileBytes(ChildPath(recvDir, L"exists.bin")), 7u);

  // chunk bigger than sc::kMaxDataChunk is a protocol violation and cleans up
  CHECK(receiver.Begin("t00000024", "bigchunk.bin", 8192, std::string(), recvDir, &error));
  CHECK(!receiver.WriteChunk(0, std::string(kChunkBytes + 1, 'z'), &error));
  CHECK(error.find("CHUNK_TOO_LARGE") != std::string::npos);
  CHECK(!FileExists(receiver.path() + L".part"));

  // more bytes than declared
  CHECK(receiver.Begin("t00000025", "overflow.bin", 100, std::string(), recvDir, &error));
  CHECK(!receiver.WriteChunk(0, std::string(200, 'q'), &error));
  CHECK(error.find("SIZE_EXCEEDED") != std::string::npos);
  CHECK(!FileExists(receiver.path() + L".part"));

  // Abort is idempotent on an inactive receiver
  receiver.Abort();
  CHECK(!receiver.active());
}

TEST(FileSenderBasics) {
  rdp::ext::FileSender sender;
  std::string error;
  CHECK(!sender.Open(RootPath(L"src\\does-not-exist.bin"), &error));
  CHECK(error.find("OPEN_FAILED") != std::string::npos);
  CHECK(!sender.Open(RootPath(L"recv"), &error));  // a directory
  CHECK(error.find("IS_DIRECTORY") != std::string::npos);

  CHECK(sender.Open(RootPath(L"src\\payload.bin"), &error));
  CHECK_EQ_INT(sender.size(), kPayloadBytes);
  sender.Close();
  CHECK_EQ_INT(sender.size(), 0u);
  CHECK(sender.sha256_hex().empty());
}

TEST(BatRunTimeout) {
  char enabled[8] = {};
  if (::GetEnvironmentVariableA("RDP_EXT_TEST_TIMEOUT", enabled, sizeof(enabled)) == 0 ||
      std::strcmp(enabled, "1") != 0) {
    std::printf("(skipped: set RDP_EXT_TEST_TIMEOUT=1 to run the 30 s timeout case)\n");
    return;
  }
  const ULONGLONG start = ::GetTickCount64();
  const rdp::ext::ExecResult result = Run("bat.run", {"slow.bat"});
  const ULONGLONG elapsed = ::GetTickCount64() - start;
  CHECK(result.result == rdp::sc::Result::kTimeout);
  CHECK(result.message.find("timeout") != std::string::npos);
  CHECK(elapsed >= 29000);
  CHECK(elapsed <= 38000);
  std::printf("[timeout] elapsed_ms=%llu\n", static_cast<unsigned long long>(elapsed));
}

// ---------------------------------------------------------------- fixtures / main

void CreateFixtures() {
  rdp::path::EnsureDirectory(RootPath(L"scripts"));
  rdp::path::EnsureDirectory(RootPath(L"scripts\\sub"));
  rdp::path::EnsureDirectory(RootPath(L"dl"));
  rdp::path::EnsureDirectory(RootPath(L"recv"));
  rdp::path::EnsureDirectory(RootPath(L"src"));

  const std::string probe =
      "@echo off\r\n"
      "echo stdout=hello\r\n"
      "echo stderr=oops 1>&2\r\n"
      "echo arg1=[%~1]\r\n"
      "echo arg2=[%~2]\r\n"
      "exit /b 7\r\n";
  WriteText(RootPath(L"scripts\\probe.bat"), probe);
  WriteText(RootPath(L"scripts\\probe.txt"), "not a batch file");

  std::string big = "@echo off\r\nfor /l %%i in (1,1,200) do @echo 0123456789012345678901234567890123456789\r\nexit /b 0\r\n";
  WriteText(RootPath(L"scripts\\big.bat"), big);
  WriteText(RootPath(L"scripts\\slow.bat"),
            "@echo off\r\nping -n 40 127.0.0.1 >nul\r\nexit /b 0\r\n");
  // A nested copy must still be refused: only scripts directly inside scripts_dir run.
  WriteText(RootPath(L"scripts\\sub\\probe.bat"), "@echo off\r\nexit /b 0\r\n");
}

}  // namespace

int main() {
  rdp::Logger::Instance().SetConsole(false);
  rdp::Logger::Instance().SetLevel(rdp::LogLevel::kError);

  wchar_t tempPath[MAX_PATH] = {};
  const DWORD tempLen = ::GetTempPathW(MAX_PATH, tempPath);
  if (tempLen == 0 || tempLen >= MAX_PATH) {
    std::printf("cannot resolve the temp directory\n");
    return 2;
  }
  g_root.assign(tempPath, tempLen);
  while (!g_root.empty() && (g_root.back() == L'\\' || g_root.back() == L'/')) g_root.pop_back();
  g_root += L"\\rdp_ext_tests_" + std::to_wstring(::GetCurrentProcessId());
  if (!rdp::path::EnsureDirectory(g_root)) {
    std::printf("cannot create the temp root\n");
    return 2;
  }
  std::printf("ext_tests root: %s\n", rdp::ToUtf8(g_root).c_str());
  CreateFixtures();

  RunTest("AllowedCommands", test_AllowedCommands);
  RunTest("CommandDenied", test_CommandDenied);
  RunTest("BatRunExecutes", test_BatRunExecutes);
  RunTest("BatRunTruncates", test_BatRunTruncates);
  RunTest("SysInfo", test_SysInfo);
  RunTest("ProcKillRejects", test_ProcKillRejects);
  RunTest("PathJoins", test_PathJoins);
  RunTest("DownloadRejects", test_DownloadRejects);
  RunTest("DownloadReal", test_DownloadReal);
  RunTest("DownloadWildcardHost", test_DownloadWildcardHost);
  RunTest("DownloadTooLarge", test_DownloadTooLarge);
  RunTest("DownloadHashMismatch", test_DownloadHashMismatch);
  RunTest("FileTransferRoundTrip", test_FileTransferRoundTrip);
  RunTest("FileTransferTamper", test_FileTransferTamper);
  RunTest("FileOffsetGap", test_FileOffsetGap);
  RunTest("FileReceiverRejects", test_FileReceiverRejects);
  RunTest("FileSenderBasics", test_FileSenderBasics);
  RunTest("BatRunTimeout", test_BatRunTimeout);

  std::printf("\n%u checks, %d failures\n", static_cast<unsigned>(g_checks), g_failures);
  DeleteTree(g_root);
  if (g_failures == 0) {
    std::printf("ALL TESTS PASSED\n");
    return 0;
  }
  std::printf("TESTS FAILED\n");
  return 1;
}
