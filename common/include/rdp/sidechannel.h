// rdp/sidechannel.h — RDP virtual channel message codec (PROTOCOL.md §8).
//
// Frame: "SC" | ver(1) | type(1) | flags(2) | reqID(4) | payloadLen(2) | TLV fields
// All integers little-endian. Maximum frame: 4096 bytes.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rdp {
namespace sc {

constexpr uint8_t kMagic0 = 'S';
constexpr uint8_t kMagic1 = 'C';
constexpr uint8_t kVersion = 1;
constexpr size_t kHeaderSize = 12;
constexpr size_t kMaxFrame = 4096;
constexpr size_t kMaxPayload = kMaxFrame - kHeaderSize;
constexpr size_t kMaxStringField = 512;
constexpr size_t kMaxDataChunk = 3800;

enum class Type : uint8_t {
  kPing = 0x01,
  kPong = 0x81,
  kExecReq = 0x10,
  kExecResp = 0x90,
  kDownloadReq = 0x11,
  kDownloadResp = 0x91,
  kFileOpen = 0x12,
  kFileOpenResp = 0x92,
  kFileData = 0x13,
  kFileAck = 0x93,
  kFileEnd = 0x14,
  kFileEndResp = 0x94,
};

const char* TypeName(Type t);
bool IsKnownType(uint8_t raw);

enum class Tag : uint8_t {
  kTaskId = 0x01,
  kCommand = 0x02,
  kArg = 0x03,
  kResult = 0x04,
  kMessage = 0x05,
  kStdout = 0x06,
  kStderr = 0x07,
  kExitCode = 0x08,
  kUrl = 0x09,
  kPath = 0x0A,
  kSize = 0x0B,
  kSha256 = 0x0C,
  kOffset = 0x0D,
  kData = 0x0E,
};

enum class Result : uint8_t {
  kOk = 0,
  kDenied = 1,
  kBadRequest = 2,
  kNotAllowed = 3,
  kFailed = 4,
  kTimeout = 5,
  kCancelled = 6,
  kTooLarge = 7,
  kHashMismatch = 8,
};

const char* ResultName(Result r);

struct Field {
  uint8_t tag = 0;
  std::string data;
};

class Message {
 public:
  Message() = default;
  explicit Message(Type t) : type_(static_cast<uint8_t>(t)) {}

  uint8_t raw_type() const { return type_; }
  Type type() const { return static_cast<Type>(type_); }
  void set_type(Type t) { type_ = static_cast<uint8_t>(t); }
  uint32_t req_id() const { return req_id_; }
  void set_req_id(uint32_t v) { req_id_ = v; }

  // Field access. Add* never validates string lengths (Encode does).
  Message& AddRaw(Tag tag, const std::string& data);
  Message& AddString(Tag tag, const std::string& value);
  Message& AddU8(Tag tag, uint8_t value);
  Message& AddU32(Tag tag, uint32_t value);
  Message& AddU64(Tag tag, uint64_t value);

  bool GetString(Tag tag, std::string* out) const;  // first occurrence
  bool GetU8(Tag tag, uint8_t* out) const;
  bool GetU32(Tag tag, uint32_t* out) const;
  bool GetU64(Tag tag, uint64_t* out) const;
  std::vector<std::string> GetAllStrings(Tag tag) const;
  bool Has(Tag tag) const;
  size_t FieldCount() const { return fields_.size(); }

  // Serialises. Returns false with `err` when the frame would exceed kMaxFrame
  // or when a string field is too long.
  bool Encode(std::string* out, std::string* err) const;

  // Parses a complete frame. Rejects short/long frames, bad magic/version,
  // unknown types, duplicate/oversized fields and trailing bytes.
  bool Decode(const std::string& frame, std::string* err);

  static std::string TaskIdFrom(uint32_t reqId);
  static bool ValidTaskId(const std::string& id);

 private:
  const Field* Find(Tag tag) const;

  uint8_t type_ = 0;
  uint16_t flags_ = 0;
  uint32_t req_id_ = 0;
  std::vector<Field> fields_;
};

// Convenience constructors used by both sides (keeps encodings identical).
Message MakePing(uint32_t reqId);
Message MakeExecRequest(uint32_t reqId, const std::string& taskId, const std::string& command,
                        const std::vector<std::string>& args);
Message MakeExecResponse(uint32_t reqId, const std::string& taskId, Result result, const std::string& message,
                         const std::string& stdOut, const std::string& stdErr, uint32_t exitCode);
Message MakeDownloadRequest(uint32_t reqId, const std::string& taskId, const std::string& url,
                            const std::string& relativePath);
Message MakeDownloadResponse(uint32_t reqId, const std::string& taskId, Result result, const std::string& message,
                             uint64_t size, const std::string& sha256Hex);

}  // namespace sc
}  // namespace rdp
