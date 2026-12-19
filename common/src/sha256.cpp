#include "rdp/sha256.h"

#include <cstring>

namespace rdp {
namespace {

constexpr uint32_t kK[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

inline uint32_t Rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

inline void Store32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

inline uint32_t Load32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

}  // namespace

std::string Sha256Digest::Hex() const {
  static const char* kHex = "0123456789abcdef";
  std::string s(64, '0');
  for (size_t i = 0; i < 32; ++i) {
    s[i * 2] = kHex[bytes[i] >> 4];
    s[i * 2 + 1] = kHex[bytes[i] & 0x0F];
  }
  return s;
}

bool Sha256Digest::EqualsHex(const std::string& hex) const {
  if (hex.size() != 64) return false;
  std::string mine = Hex();
  for (size_t i = 0; i < 64; ++i) {
    char a = mine[i];
    char b = hex[i];
    if (b >= 'A' && b <= 'F') b = static_cast<char>(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

Sha256Ctx::Sha256Ctx() {
  h_[0] = 0x6a09e667u; h_[1] = 0xbb67ae85u; h_[2] = 0x3c6ef372u; h_[3] = 0xa54ff53au;
  h_[4] = 0x510e527fu; h_[5] = 0x9b05688cu; h_[6] = 0x1f83d9abu; h_[7] = 0x5be0cd19u;
  bufLen_ = 0;
  totalBits_ = 0;
  std::memset(buf_, 0, sizeof(buf_));
}

void Sha256Ctx::Transform(const uint8_t block[64]) {
  uint32_t w[64];
  for (int i = 0; i < 16; ++i) w[i] = Load32(block + i * 4);
  for (int i = 16; i < 64; ++i) {
    uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
  for (int i = 0; i < 64; ++i) {
    uint32_t S1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    uint32_t t1 = h + S1 + ch + kK[i] + w[i];
    uint32_t S0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d;
  h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
}

void Sha256Ctx::Update(const void* data, size_t len) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  totalBits_ += static_cast<uint64_t>(len) * 8u;
  while (len > 0) {
    size_t take = 64 - bufLen_;
    if (take > len) take = len;
    std::memcpy(buf_ + bufLen_, p, take);
    bufLen_ += take;
    p += take;
    len -= take;
    if (bufLen_ == 64) {
      Transform(buf_);
      bufLen_ = 0;
    }
  }
}

Sha256Digest Sha256Ctx::Final() {
  const uint64_t bits = totalBits_;
  uint8_t pad[72];
  // PadLen includes the 0x80 marker and the 8-byte bit length, and must make
  // (bufLen_ + padLen) a multiple of 64.
  size_t padLen = 64 - bufLen_;
  if (padLen < 9) padLen += 64;
  std::memset(pad, 0, sizeof(pad));
  pad[0] = 0x80;
  uint8_t lenBe[8];
  for (int i = 0; i < 8; ++i) lenBe[i] = static_cast<uint8_t>(bits >> (56 - i * 8));
  std::memcpy(pad + padLen - 8, lenBe, 8);
  Update(pad, padLen);
  Sha256Digest out;
  for (int i = 0; i < 8; ++i) Store32(out.bytes + i * 4, h_[i]);
  return out;
}

std::string Sha256Ctx::FinalHex() { return Final().Hex(); }

Sha256Digest Sha256(const void* data, size_t len) {
  Sha256Ctx ctx;
  ctx.Update(data, len);
  return ctx.Final();
}

Sha256Digest Sha256(const std::string& data) { return Sha256(data.data(), data.size()); }

}  // namespace rdp
