// extensions/src/file_transfer.cpp — chunked file transfer over the side channel.
//
// Interface: extensions/include/rdp_ext/file_transfer.h (frozen, API_CONTRACTS §11.3).
// Receiver: contiguous offsets only, writes "<name>.part" inside base_dir, computes the
// SHA-256 while streaming, verifies size + hash on Finish and only then renames into
// place with MoveFileExW. Any failure or Abort() deletes the temporary file.
// Sender: streams a local file, hashing it once on Open().
// Paths always go through rdp::path::JoinUnder. Existing targets are refused (v1 has
// no overwrite flag). Never throws; errors carry a stable "CODE: detail" prefix so the
// side-channel server can map them to sc::Result.
#include "rdp_ext/file_transfer.h"

#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include "rdp/log.h"
#include "rdp/paths.h"
#include "rdp/sha256.h"
#include "rdp/sidechannel.h"
#include "rdp/utf.h"
#include "rdp/win32.h"

namespace rdp {
namespace ext {
namespace {

constexpr size_t kMaxChunk = rdp::sc::kMaxDataChunk;  // 3800

void SetErr(std::string* err, const std::string& text) {
  if (err != nullptr) *err = text;
}

std::string LowerAscii(const std::string& value) {
  std::string out(value);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool IsHex64(const std::string& value) {
  if (value.size() != 64) return false;
  for (unsigned char c : value) {
    const bool digit = c >= '0' && c <= '9';
    const bool lower = c >= 'a' && c <= 'f';
    const bool upper = c >= 'A' && c <= 'F';
    if (!digit && !lower && !upper) return false;
  }
  return true;
}

std::string CodeText(DWORD code) { return std::to_string(static_cast<unsigned long>(code)); }

// Stable error prefix ("HASH_MISMATCH: ..." -> "HASH_MISMATCH") for logs; details stay
// in the returned err string so file names/hashes are not sprayed into the log.
std::string ErrCode(const std::string& err) {
  const size_t colon = err.find(':');
  return colon == std::string::npos ? err : err.substr(0, colon);
}

void LogFailure(const char* event, const std::string& task, const std::string& err) {
  rdp::Logger::Instance().Warn(event, rdp::Fields().Add("task", task).Add("code", ErrCode(err)).str());
}

}  // namespace

// ---------------------------------------------------------------- FileReceiver

struct FileReceiver::Impl {
  bool active = false;
  std::string task_id;
  uint64_t expected = 0;
  uint64_t received = 0;
  std::string expected_sha;
  std::wstring final_path;
  std::wstring part_path;
  HANDLE file = INVALID_HANDLE_VALUE;
  rdp::Sha256Ctx* hash = nullptr;
};

FileReceiver::FileReceiver() = default;

FileReceiver::~FileReceiver() {
  Abort();
  delete impl_;
  impl_ = nullptr;
}

bool FileReceiver::Begin(const std::string& task_id, const std::string& relative_path, uint64_t size,
                         const std::string& sha256_hex, const std::wstring& base_dir, std::string* err) {
  auto fail = [&](const std::string& text) {
    SetErr(err, text);
    LogFailure("file.recv.begin", task_id, text);
    return false;
  };
  if (impl_ == nullptr) impl_ = new (std::nothrow) Impl();
  if (impl_ == nullptr) return fail("OUT_OF_MEMORY");
  if (impl_->active) return fail("ALREADY_ACTIVE");
  if (!task_id.empty() && !rdp::sc::Message::ValidTaskId(task_id)) return fail("BAD_TASK_ID");
  if (!sha256_hex.empty() && !IsHex64(sha256_hex)) return fail("BAD_SHA256");

  std::wstring finalPath;
  rdp::path::PathError pathError = rdp::path::PathError::kNone;
  if (!rdp::path::JoinUnder(base_dir, relative_path, &finalPath, &pathError)) {
    return fail(std::string("PATH_NOT_ALLOWED: ") + rdp::path::PathErrorName(pathError));
  }
  if (::GetFileAttributesW(finalPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
    return fail("TARGET_EXISTS: overwrite is not supported");
  }
  const size_t slash = finalPath.find_last_of(L"\\/");
  if (slash != std::wstring::npos && !rdp::path::EnsureDirectory(finalPath.substr(0, slash))) {
    return fail("MKDIR_FAILED");
  }

  const std::wstring partPath = finalPath + L".part";
  HANDLE file = ::CreateFileW(partPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return fail("OPEN_FAILED: " + CodeText(::GetLastError()));

  rdp::Sha256Ctx* hash = new (std::nothrow) rdp::Sha256Ctx();
  if (hash == nullptr) {
    ::CloseHandle(file);
    ::DeleteFileW(partPath.c_str());
    return fail("OUT_OF_MEMORY");
  }

  delete impl_->hash;
  impl_->hash = hash;
  impl_->task_id = task_id;
  impl_->expected = size;
  impl_->received = 0;
  impl_->expected_sha = sha256_hex;
  impl_->final_path = finalPath;
  impl_->part_path = partPath;
  impl_->file = file;
  impl_->active = true;
  rdp::Logger::Instance().Info("file.recv.begin",
                               rdp::Fields()
                                   .Add("task", task_id)
                                   .Add("size", static_cast<unsigned long long>(size))
                                   .Add("pathLen", static_cast<unsigned long long>(finalPath.size()))
                                   .str());
  if (err != nullptr) err->clear();
  return true;
}

bool FileReceiver::WriteChunk(uint64_t offset, const std::string& data, std::string* err) {
  if (impl_ == nullptr || !impl_->active) {
    SetErr(err, "NOT_ACTIVE");
    LogFailure("file.recv.chunk", impl_ != nullptr ? impl_->task_id : std::string(), "NOT_ACTIVE");
    return false;
  }
  auto reject = [&](const std::string& text) {
    SetErr(err, text);
    LogFailure("file.recv.chunk", impl_->task_id, text);
    Abort();
    return false;
  };
  if (data.size() > kMaxChunk) {
    return reject("CHUNK_TOO_LARGE: limit is " + std::to_string(static_cast<unsigned long long>(kMaxChunk)));
  }
  if (offset != impl_->received) {
    return reject("OFFSET_GAP: expected " + std::to_string(static_cast<unsigned long long>(impl_->received)) +
                  " got " + std::to_string(static_cast<unsigned long long>(offset)));
  }
  if (data.size() > impl_->expected - impl_->received) {
    return reject("SIZE_EXCEEDED: declared " + std::to_string(static_cast<unsigned long long>(impl_->expected)) +
                  " received " + std::to_string(static_cast<unsigned long long>(impl_->received)) + " chunk " +
                  std::to_string(static_cast<unsigned long long>(data.size())));
  }

  if (!data.empty()) {
    DWORD written = 0;
    if (!::WriteFile(impl_->file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) ||
        written != data.size()) {
      return reject("WRITE_FAILED: " + CodeText(::GetLastError()));
    }
  }
  if (impl_->hash != nullptr) impl_->hash->Update(data.data(), data.size());
  impl_->received += data.size();
  if (err != nullptr) err->clear();
  return true;
}

bool FileReceiver::Finish(std::string* err) {
  if (impl_ == nullptr || !impl_->active) {
    SetErr(err, "NOT_ACTIVE");
    LogFailure("file.recv.finish", impl_ != nullptr ? impl_->task_id : std::string(), "NOT_ACTIVE");
    return false;
  }
  auto reject = [&](const std::string& text) {
    SetErr(err, text);
    LogFailure("file.recv.finish", impl_->task_id, text);
    Abort();
    return false;
  };
  if (impl_->received != impl_->expected) {
    return reject("SIZE_MISMATCH: expected " + std::to_string(static_cast<unsigned long long>(impl_->expected)) +
                  " got " + std::to_string(static_cast<unsigned long long>(impl_->received)));
  }

  const std::string actual = impl_->hash != nullptr ? impl_->hash->FinalHex() : std::string();
  if (!impl_->expected_sha.empty() && LowerAscii(impl_->expected_sha) != actual) {
    return reject("HASH_MISMATCH: expected " + LowerAscii(impl_->expected_sha) + " got " + actual);
  }

  if (impl_->file != INVALID_HANDLE_VALUE) {
    ::CloseHandle(impl_->file);
    impl_->file = INVALID_HANDLE_VALUE;
  }
  if (!::MoveFileExW(impl_->part_path.c_str(), impl_->final_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    return reject("RENAME_FAILED: " + CodeText(::GetLastError()));
  }
  impl_->part_path.clear();  // the temporary file no longer exists
  impl_->active = false;
  rdp::Logger::Instance().Info("file.recv.done",
                               rdp::Fields()
                                   .Add("task", impl_->task_id)
                                   .Add("bytes", static_cast<unsigned long long>(impl_->received))
                                   .Add("sha8", rdp::Sha8(actual))
                                   .str());
  if (err != nullptr) err->clear();
  return true;
}

void FileReceiver::Abort() {
  if (impl_ == nullptr) return;
  if (impl_->file != INVALID_HANDLE_VALUE) {
    ::CloseHandle(impl_->file);
    impl_->file = INVALID_HANDLE_VALUE;
  }
  if (!impl_->part_path.empty()) {
    ::DeleteFileW(impl_->part_path.c_str());
    impl_->part_path.clear();
  }
  impl_->active = false;
  impl_->received = 0;
  impl_->expected = 0;
  impl_->expected_sha.clear();
  impl_->task_id.clear();
  delete impl_->hash;
  impl_->hash = nullptr;
}

bool FileReceiver::active() const { return impl_ != nullptr && impl_->active; }

uint64_t FileReceiver::received() const { return impl_ != nullptr ? impl_->received : 0; }

uint64_t FileReceiver::expected() const { return impl_ != nullptr ? impl_->expected : 0; }

const std::wstring& FileReceiver::path() const {
  static const std::wstring kEmpty;
  return impl_ != nullptr ? impl_->final_path : kEmpty;
}

// ---------------------------------------------------------------- FileSender

struct FileSender::Impl {
  HANDLE file = INVALID_HANDLE_VALUE;
  uint64_t size = 0;
  std::string sha_hex;
  std::wstring path;
};

FileSender::FileSender() = default;

FileSender::~FileSender() {
  Close();
  delete impl_;
  impl_ = nullptr;
}

bool FileSender::Open(const std::wstring& full_path, std::string* err) {
  auto fail = [&](const std::string& text) {
    SetErr(err, text);
    LogFailure("file.send.open", std::string(), text);
    return false;
  };
  Close();
  if (impl_ == nullptr) impl_ = new (std::nothrow) Impl();
  if (impl_ == nullptr) return fail("OUT_OF_MEMORY");
  if (full_path.empty()) return fail("EMPTY_PATH");

  const DWORD attributes = ::GetFileAttributesW(full_path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) return fail("OPEN_FAILED: " + CodeText(::GetLastError()));
  if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return fail("IS_DIRECTORY");

  HANDLE file = ::CreateFileW(full_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (file == INVALID_HANDLE_VALUE) return fail("OPEN_FAILED: " + CodeText(::GetLastError()));

  LARGE_INTEGER fileSize = {};
  if (!::GetFileSizeEx(file, &fileSize) || fileSize.QuadPart < 0) {
    const DWORD code = ::GetLastError();
    ::CloseHandle(file);
    return fail("SIZE_FAILED: " + CodeText(code));
  }

  rdp::Sha256Ctx hash;
  std::vector<char> buffer(64 * 1024);
  uint64_t total = 0;
  for (;;) {
    DWORD got = 0;
    if (!::ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr)) {
      const DWORD code = ::GetLastError();
      ::CloseHandle(file);
      return fail("READ_FAILED: " + CodeText(code));
    }
    if (got == 0) break;
    hash.Update(buffer.data(), got);
    total += got;
  }
  if (total != static_cast<uint64_t>(fileSize.QuadPart)) {
    ::CloseHandle(file);
    return fail("SIZE_CHANGED: file changed while hashing");
  }

  impl_->file = file;
  impl_->size = total;
  impl_->sha_hex = hash.FinalHex();
  impl_->path = full_path;
  rdp::Logger::Instance().Info(
      "file.send.open",
      rdp::Fields().Add("bytes", static_cast<unsigned long long>(total)).Add("sha8", rdp::Sha8(impl_->sha_hex)).str());
  if (err != nullptr) err->clear();
  return true;
}

uint64_t FileSender::size() const { return impl_ != nullptr ? impl_->size : 0; }

const std::string& FileSender::sha256_hex() const {
  static const std::string kEmpty;
  return impl_ != nullptr ? impl_->sha_hex : kEmpty;
}

bool FileSender::ReadChunk(uint64_t offset, size_t max_len, std::string* data, std::string* err) const {
  if (data == nullptr) {
    SetErr(err, "NULL_OUTPUT");
    return false;
  }
  auto fail = [&](const std::string& text) {
    data->clear();
    SetErr(err, text);
    LogFailure("file.send.read", std::string(), text);
    return false;
  };
  data->clear();
  if (impl_ == nullptr || impl_->file == INVALID_HANDLE_VALUE) return fail("NOT_OPEN");
  if (max_len == 0) return fail("ZERO_LENGTH");
  if (offset >= impl_->size) return fail("OFFSET_OUT_OF_RANGE");

  const uint64_t remaining = impl_->size - offset;
  const size_t want = max_len < remaining ? max_len : static_cast<size_t>(remaining);

  LARGE_INTEGER position = {};
  position.QuadPart = static_cast<LONGLONG>(offset);
  if (!::SetFilePointerEx(impl_->file, position, nullptr, FILE_BEGIN)) {
    return fail("SEEK_FAILED: " + CodeText(::GetLastError()));
  }

  data->resize(want);
  DWORD got = 0;
  if (!::ReadFile(impl_->file, &(*data)[0], static_cast<DWORD>(want), &got, nullptr)) {
    return fail("READ_FAILED: " + CodeText(::GetLastError()));
  }
  if (got != want) return fail("SHORT_READ");
  if (err != nullptr) err->clear();
  return true;
}

void FileSender::Close() {
  if (impl_ == nullptr) return;
  if (impl_->file != INVALID_HANDLE_VALUE) {
    ::CloseHandle(impl_->file);
    impl_->file = INVALID_HANDLE_VALUE;
  }
  impl_->size = 0;
  impl_->sha_hex.clear();
  impl_->path.clear();
}

}  // namespace ext
}  // namespace rdp
