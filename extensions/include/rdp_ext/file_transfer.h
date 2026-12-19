// rdp_ext/file_transfer.h — chunked file transfer over the side channel.
// Interface frozen (docs/API_CONTRACTS.md §11.3).
#pragma once

#include <string>

namespace rdp {
namespace ext {

// Receives into baseDir/<relative_path>.part, verifies SHA-256 on Finish and only
// then renames into place. Offsets must be contiguous.
class FileReceiver {
 public:
  FileReceiver();
  ~FileReceiver();

  bool Begin(const std::string& task_id, const std::string& relative_path, uint64_t size,
             const std::string& sha256_hex, const std::wstring& base_dir, std::string* err);
  bool WriteChunk(uint64_t offset, const std::string& data, std::string* err);
  bool Finish(std::string* err);
  void Abort();
  bool active() const;
  uint64_t received() const;
  uint64_t expected() const;
  const std::wstring& path() const;

 private:
  struct Impl;
  Impl* impl_ = nullptr;
};

// Reads a local file for upload.
class FileSender {
 public:
  FileSender();
  ~FileSender();

  bool Open(const std::wstring& full_path, std::string* err);
  uint64_t size() const;
  const std::string& sha256_hex() const;
  bool ReadChunk(uint64_t offset, size_t max_len, std::string* data, std::string* err) const;
  void Close();

 private:
  struct Impl;
  Impl* impl_ = nullptr;
};

}  // namespace ext
}  // namespace rdp
