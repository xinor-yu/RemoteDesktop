#include "rdp/sidechannel.h"

#include <cstring>

namespace rdp {
namespace sc {
namespace {

void WriteU16(std::string* out, uint16_t v) {
  out->push_back(static_cast<char>(v & 0xFF));
  out->push_back(static_cast<char>((v >> 8) & 0xFF));
}

void WriteU32(std::string* out, uint32_t v) {
  for (int i = 0; i < 4; ++i) out->push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

void WriteU64(std::string* out, uint64_t v) {
  for (int i = 0; i < 8; ++i) out->push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

uint16_t ReadU16(const unsigned char* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

uint32_t ReadU32(const unsigned char* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t ReadU64(const unsigned char* p) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
  return v;
}

}  // namespace

const char* TypeName(Type t) {
  switch (t) {
    case Type::kPing: return "PING";
    case Type::kPong: return "PONG";
    case Type::kExecReq: return "EXEC_REQ";
    case Type::kExecResp: return "EXEC_RESP";
    case Type::kDownloadReq: return "DOWNLOAD_REQ";
    case Type::kDownloadResp: return "DOWNLOAD_RESP";
    case Type::kFileOpen: return "FILE_OPEN";
    case Type::kFileOpenResp: return "FILE_OPEN_RESP";
    case Type::kFileData: return "FILE_DATA";
    case Type::kFileAck: return "FILE_ACK";
    case Type::kFileEnd: return "FILE_END";
    case Type::kFileEndResp: return "FILE_END_RESP";
    default: return "UNKNOWN";
  }
}

bool IsKnownType(uint8_t raw) {
  switch (static_cast<Type>(raw)) {
    case Type::kPing:
    case Type::kPong:
    case Type::kExecReq:
    case Type::kExecResp:
    case Type::kDownloadReq:
    case Type::kDownloadResp:
    case Type::kFileOpen:
    case Type::kFileOpenResp:
    case Type::kFileData:
    case Type::kFileAck:
    case Type::kFileEnd:
    case Type::kFileEndResp:
      return true;
    default:
      return false;
  }
}

const char* ResultName(Result r) {
  switch (r) {
    case Result::kOk: return "OK";
    case Result::kDenied: return "DENIED";
    case Result::kBadRequest: return "BAD_REQUEST";
    case Result::kNotAllowed: return "NOT_ALLOWED";
    case Result::kFailed: return "FAILED";
    case Result::kTimeout: return "TIMEOUT";
    case Result::kCancelled: return "CANCELLED";
    case Result::kTooLarge: return "TOO_LARGE";
    case Result::kHashMismatch: return "HASH_MISMATCH";
    default: return "UNKNOWN";
  }
}

Message& Message::AddRaw(Tag tag, const std::string& data) {
  Field f;
  f.tag = static_cast<uint8_t>(tag);
  f.data = data;
  fields_.push_back(std::move(f));
  return *this;
}

Message& Message::AddString(Tag tag, const std::string& value) { return AddRaw(tag, value); }

Message& Message::AddU8(Tag tag, uint8_t value) {
  return AddRaw(tag, std::string(1, static_cast<char>(value)));
}

Message& Message::AddU32(Tag tag, uint32_t value) {
  std::string s;
  WriteU32(&s, value);
  return AddRaw(tag, s);
}

Message& Message::AddU64(Tag tag, uint64_t value) {
  std::string s;
  WriteU64(&s, value);
  return AddRaw(tag, s);
}

const Field* Message::Find(Tag tag) const {
  const uint8_t want = static_cast<uint8_t>(tag);
  for (const auto& f : fields_) {
    if (f.tag == want) return &f;
  }
  return nullptr;
}

bool Message::Has(Tag tag) const { return Find(tag) != nullptr; }

bool Message::GetString(Tag tag, std::string* out) const {
  const Field* f = Find(tag);
  if (!f) return false;
  if (out) *out = f->data;
  return true;
}

bool Message::GetU8(Tag tag, uint8_t* out) const {
  const Field* f = Find(tag);
  if (!f || f->data.size() != 1) return false;
  if (out) *out = static_cast<uint8_t>(f->data[0]);
  return true;
}

bool Message::GetU32(Tag tag, uint32_t* out) const {
  const Field* f = Find(tag);
  if (!f || f->data.size() != 4) return false;
  if (out) *out = ReadU32(reinterpret_cast<const unsigned char*>(f->data.data()));
  return true;
}

bool Message::GetU64(Tag tag, uint64_t* out) const {
  const Field* f = Find(tag);
  if (!f || f->data.size() != 8) return false;
  if (out) *out = ReadU64(reinterpret_cast<const unsigned char*>(f->data.data()));
  return true;
}

std::vector<std::string> Message::GetAllStrings(Tag tag) const {
  std::vector<std::string> out;
  const uint8_t want = static_cast<uint8_t>(tag);
  for (const auto& f : fields_) {
    if (f.tag == want) out.push_back(f.data);
  }
  return out;
}

bool Message::Encode(std::string* out, std::string* err) const {
  auto fail = [&](const char* why) {
    if (err) *err = why;
    if (out) out->clear();
    return false;
  };
  if (!out) return fail("null output");
  if (!IsKnownType(type_)) return fail("unknown message type");

  std::string payload;
  for (const auto& f : fields_) {
    if (f.data.size() > kMaxPayload) return fail("field too large");
    payload.push_back(static_cast<char>(f.tag));
    WriteU32(&payload, static_cast<uint32_t>(f.data.size()));
    payload.append(f.data);
    if (payload.size() > kMaxPayload) return fail("payload too large");
  }

  std::string frame;
  frame.reserve(kHeaderSize + payload.size());
  frame.push_back(static_cast<char>(kMagic0));
  frame.push_back(static_cast<char>(kMagic1));
  frame.push_back(static_cast<char>(kVersion));
  frame.push_back(static_cast<char>(type_));
  WriteU16(&frame, flags_);
  WriteU32(&frame, req_id_);
  WriteU16(&frame, static_cast<uint16_t>(payload.size()));
  frame.append(payload);
  if (frame.size() > kMaxFrame) return fail("frame too large");
  *out = std::move(frame);
  if (err) err->clear();
  return true;
}

bool Message::Decode(const std::string& frame, std::string* err) {
  auto fail = [&](const char* why) {
    if (err) *err = why;
    return false;
  };
  fields_.clear();
  type_ = 0;
  flags_ = 0;
  req_id_ = 0;

  if (frame.size() < kHeaderSize) return fail("frame shorter than header");
  if (frame.size() > kMaxFrame) return fail("frame larger than 4096 bytes");
  const unsigned char* p = reinterpret_cast<const unsigned char*>(frame.data());
  if (p[0] != kMagic0 || p[1] != kMagic1) return fail("bad magic");
  if (p[2] != kVersion) return fail("unsupported version");
  if (!IsKnownType(p[3])) return fail("unknown message type");
  type_ = p[3];
  flags_ = ReadU16(p + 4);
  req_id_ = ReadU32(p + 6);
  const uint16_t payloadLen = ReadU16(p + 10);
  if (payloadLen != frame.size() - kHeaderSize) return fail("payload length mismatch");

  size_t off = kHeaderSize;
  while (off < frame.size()) {
    if (off + 5 > frame.size()) return fail("truncated field header");
    const uint8_t tag = p[off];
    const uint32_t len = ReadU32(p + off + 1);
    off += 5;
    if (len > frame.size() - off) return fail("truncated field data");
    Field f;
    f.tag = tag;
    f.data.assign(reinterpret_cast<const char*>(p + off), len);
    fields_.push_back(std::move(f));
    off += len;
  }
  if (err) err->clear();
  return true;
}

std::string Message::TaskIdFrom(uint32_t reqId) {
  char buf[16];
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "t%08x", reqId);
  return buf;
}

bool Message::ValidTaskId(const std::string& id) {
  if (id.empty() || id.size() > 32) return false;
  for (char c : id) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
                    c == '-';
    if (!ok) return false;
  }
  return true;
}

Message MakePing(uint32_t reqId) {
  Message m(Type::kPing);
  m.set_req_id(reqId);
  return m;
}

Message MakeExecRequest(uint32_t reqId, const std::string& taskId, const std::string& command,
                        const std::vector<std::string>& args) {
  Message m(Type::kExecReq);
  m.set_req_id(reqId);
  m.AddString(Tag::kTaskId, taskId);
  m.AddString(Tag::kCommand, command);
  for (const auto& a : args) m.AddString(Tag::kArg, a);
  return m;
}

Message MakeExecResponse(uint32_t reqId, const std::string& taskId, Result result, const std::string& message,
                         const std::string& stdOut, const std::string& stdErr, uint32_t exitCode) {
  Message m(Type::kExecResp);
  m.set_req_id(reqId);
  m.AddString(Tag::kTaskId, taskId);
  m.AddU8(Tag::kResult, static_cast<uint8_t>(result));
  if (!message.empty()) m.AddString(Tag::kMessage, message.substr(0, kMaxStringField));
  if (!stdOut.empty()) m.AddRaw(Tag::kStdout, stdOut.substr(0, 3000));
  if (!stdErr.empty()) m.AddRaw(Tag::kStderr, stdErr.substr(0, 3000));
  m.AddU32(Tag::kExitCode, exitCode);
  return m;
}

Message MakeDownloadRequest(uint32_t reqId, const std::string& taskId, const std::string& url,
                            const std::string& relativePath) {
  Message m(Type::kDownloadReq);
  m.set_req_id(reqId);
  m.AddString(Tag::kTaskId, taskId);
  m.AddString(Tag::kUrl, url);
  m.AddString(Tag::kPath, relativePath);
  return m;
}

Message MakeDownloadResponse(uint32_t reqId, const std::string& taskId, Result result, const std::string& message,
                             uint64_t size, const std::string& sha256Hex) {
  Message m(Type::kDownloadResp);
  m.set_req_id(reqId);
  m.AddString(Tag::kTaskId, taskId);
  m.AddU8(Tag::kResult, static_cast<uint8_t>(result));
  if (!message.empty()) m.AddString(Tag::kMessage, message.substr(0, kMaxStringField));
  m.AddU64(Tag::kSize, size);
  if (!sha256Hex.empty()) m.AddString(Tag::kSha256, sha256Hex);
  return m;
}

}  // namespace sc
}  // namespace rdp


