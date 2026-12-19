// rdp/sha256.h — self contained SHA-256 (no CNG/CryptoAPI, no third party deps).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace rdp {

struct Sha256Digest {
  uint8_t bytes[32] = {};
  std::string Hex() const;  // lowercase hex, 64 chars
  bool EqualsHex(const std::string& hex) const;  // case insensitive
};

// One-shot
Sha256Digest Sha256(const void* data, size_t len);
Sha256Digest Sha256(const std::string& data);

// Streaming
class Sha256Ctx {
 public:
  Sha256Ctx();
  void Update(const void* data, size_t len);
  Sha256Digest Final();
  std::string FinalHex();

 private:
  void Transform(const uint8_t block[64]);
  uint32_t h_[8];
  uint8_t buf_[64];
  uint64_t totalBits_;
  size_t bufLen_;
};

}  // namespace rdp
