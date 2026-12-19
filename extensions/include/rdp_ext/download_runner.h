// rdp_ext/download_runner.h — "command triggers a URL pull" download task on the
// controlled side (WinHTTP). Interface frozen (docs/API_CONTRACTS.md §11.2).
#pragma once

#include <string>
#include <vector>

#include "rdp/sidechannel.h"

namespace rdp {
namespace ext {

struct DownloadRequest {
  std::string task_id;
  std::string url;            // https only
  std::string relative_path;  // resolved under download_dir
  std::string sha256_expect_hex;  // empty = no hash check
  uint64_t expect_size = 0;       // 0 = unknown
};

struct DownloadResult {
  sc::Result result = sc::Result::kBadRequest;
  std::string message;
  std::string sha256_hex;
  uint64_t size = 0;
  std::wstring saved_path;
};

// allow_hosts: exact host or "*.example.com" suffix; empty list denies everything.
DownloadResult DownloadToFile(const DownloadRequest& req, const std::wstring& download_dir, uint64_t max_bytes,
                             const std::vector<std::string>& allow_hosts);

}  // namespace ext
}  // namespace rdp
