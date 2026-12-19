#include "rdp/protocol.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "rdp/win32.h"

// RtlGenRandom (advapi32) — available on Windows 7 and later without extra deps.
extern "C" BOOLEAN NTAPI SystemFunction036(PVOID buffer, ULONG length);

namespace rdp {
namespace proto {
namespace {

bool IsAlphaUpper(char c) { return c >= 'A' && c <= 'Z'; }
bool IsAlnum(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool IsHexLower(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

std::vector<std::string> SplitTokens(const std::string& line, bool* ok) {
  std::vector<std::string> out;
  *ok = true;
  if (line.empty() || line.front() == ' ' || line.back() == ' ') {
    *ok = false;
    return out;
  }
  size_t start = 0;
  while (start <= line.size()) {
    size_t sp = line.find(' ', start);
    std::string token = line.substr(start, sp == std::string::npos ? std::string::npos : sp - start);
    if (token.empty()) {
      *ok = false;
      return out;
    }
    out.push_back(token);
    if (sp == std::string::npos) break;
    start = sp + 1;
  }
  return out;
}

std::string JoinLine(const char* type, const std::string& args) {
  std::string s;
  s.reserve(64 + args.size());
  s.append(type).append(" 1");
  if (!args.empty()) {
    s.push_back(' ');
    s.append(args);
  }
  s.append("\r\n");
  return s;
}

const char* kHexDigits = "0123456789abcdef";

}  // namespace

const char* ErrName(Err e) {
  switch (e) {
    case Err::kNone: return "NONE";
    case Err::kBadVersion: return "BAD_VERSION";
    case Err::kBadMessage: return "BAD_MESSAGE";
    case Err::kInvalidKey: return "INVALID_KEY";
    case Err::kBadSlot: return "BAD_SLOT";
    case Err::kNoServer: return "NO_SERVER";
    case Err::kStaleJoin: return "STALE_JOIN";
    case Err::kTimeout: return "TIMEOUT";
    case Err::kLimit: return "LIMIT";
    case Err::kShuttingDown: return "SHUTTING_DOWN";
    case Err::kBadRole: return "BAD_ROLE";
    case Err::kSuperseded: return "SUPERSEDED";
    default: return "UNKNOWN";
  }
}

Err ErrFromCode(int code) {
  switch (code) {
    case 1001: return Err::kBadVersion;
    case 1002: return Err::kBadMessage;
    case 1003: return Err::kInvalidKey;
    case 1004: return Err::kBadSlot;
    case 1005: return Err::kNoServer;
    case 1006: return Err::kStaleJoin;
    case 1008: return Err::kTimeout;
    case 1010: return Err::kLimit;
    case 1011: return Err::kShuttingDown;
    case 1012: return Err::kBadRole;
    case 1013: return Err::kSuperseded;
    default: return Err::kBadMessage;
  }
}

bool ValidKey(const std::string& key) {
  if (key.size() < 8 || key.size() > 64) return false;
  for (char c : key) {
    if (!IsAlnum(c) && c != '_' && c != '-') return false;
  }
  return true;
}

bool ValidName(const std::string& name) {
  if (name.empty() || name.size() > 32) return false;
  for (char c : name) {
    if (!IsAlnum(c) && c != '_' && c != '-' && c != '.') return false;
  }
  return true;
}

bool ValidHexId(const std::string& id, size_t n) {
  if (id.size() != n) return false;
  for (char c : id) {
    if (!IsHexLower(c)) return false;
  }
  return true;
}

bool ValidDecimal(const std::string& s, size_t maxDigits, uint64_t* out) {
  if (s.empty() || s.size() > maxDigits) return false;
  uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + static_cast<uint64_t>(c - '0');
  }
  if (out) *out = v;
  return true;
}

bool ParseMessage(const std::string& line, Message* out, Err* err, std::string* detail) {
  auto fail = [&](Err e, const char* why) {
    if (err) *err = e;
    if (detail) *detail = why;
    return false;
  };
  if (!out) return fail(Err::kBadMessage, "null out");
  out->type.clear();
  out->version = 0;
  out->args.clear();

  if (line.size() + 2 > kMaxLineBytes) return fail(Err::kBadMessage, "line too long");
  for (unsigned char c : line) {
    if (c < 0x20 || c > 0x7E) return fail(Err::kBadMessage, "non printable ascii");
  }
  bool ok = false;
  std::vector<std::string> tokens = SplitTokens(line, &ok);
  if (!ok || tokens.size() < 2) return fail(Err::kBadMessage, "token count");

  const std::string& type = tokens[0];
  if (type.empty() || type.size() > 16) return fail(Err::kBadMessage, "bad type");
  for (char c : type) {
    if (!IsAlphaUpper(c)) return fail(Err::kBadMessage, "bad type char");
  }
  uint64_t version = 0;
  if (!ValidDecimal(tokens[1], 3, &version)) return fail(Err::kBadMessage, "bad version token");
  if (version != static_cast<uint64_t>(kVersion)) return fail(Err::kBadVersion, "unsupported version");

  out->type = type;
  out->version = static_cast<int>(version);
  out->args.assign(tokens.begin() + 2, tokens.end());
  if (err) *err = Err::kNone;
  if (detail) detail->clear();
  return true;
}

// ---------------------------------------------------------------- builders
std::string WireName(const std::string& display_name) {
  std::string out;
  bool pending_sep = false;
  for (unsigned char c : display_name) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    c == '_' || c == '-' || c == '.';
    if (ok) {
      if (pending_sep && !out.empty()) {
        if (out.size() >= 32) break;
        out.push_back('_');
      }
      pending_sep = false;
      if (out.size() >= 32) break;
      out.push_back(static_cast<char>(c));
    } else {
      pending_sep = true;
    }
  }
  if (out.empty()) out = "PC";
  return out;
}

std::string BuildReg(const std::string& key, const std::string& serverName) {
  return JoinLine("REG", key + " " + WireName(serverName));
}

std::string BuildConn(const std::string& key, const std::string& clientName) {
  return JoinLine("CONN", key + " " + WireName(clientName));
}

std::string BuildConnWithToken(const std::string& key, const std::string& clientName, const std::string& token) {
  return JoinLine("CONN", key + " " + WireName(clientName) + " conn=" + token);
}

bool ParseAskGrant(const std::string& field, std::string* ask_id) {
  if (ask_id) ask_id->clear();
  const char* kPrefix = "askgrant=";
  const size_t kPrefixLen = 9;  // strlen("askgrant=")
  if (field.size() <= kPrefixLen || field.compare(0, kPrefixLen, kPrefix) != 0) return false;
  const std::string value = field.substr(kPrefixLen);
  if (!ValidHexId(value, 16)) return false;
  if (ask_id) *ask_id = value;
  return true;
}

std::string BuildSlot(const std::string& slotToken, const std::string& joinId) {
  return JoinLine("SLOT", slotToken + " " + joinId);
}

std::string BuildOkReg(const std::string& sessionId, const std::string& slotToken, uint32_t ttlSec) {
  return JoinLine("OK", sessionId + " " + slotToken + " " + std::to_string(ttlSec));
}

std::string BuildOkAck() { return JoinLine("OK", std::string()); }

std::string BuildWait(const std::string& joinId, uint32_t waitTimeoutSec) {
  return JoinLine("WAIT", joinId + " " + std::to_string(waitTimeoutSec));
}

std::string BuildMatch(const std::string& joinId) { return JoinLine("MATCH", joinId); }

std::string BuildJoin(const std::string& joinId, const std::string& clientName) {
  return JoinLine("JOIN", joinId + " " + clientName);
}

std::string BuildErr(Err code, const std::string& text) {
  std::string t = text.empty() ? std::string(ErrName(code)) : text;
  return JoinLine("ERR", std::to_string(static_cast<int>(code)) + " " + t);
}

std::string BuildPing() { return JoinLine("PING", std::string()); }
std::string BuildPong() { return JoinLine("PONG", std::string()); }
std::string BuildBye() { return JoinLine("BYE", std::string()); }

// ---------------------------------------------------------------- invite prelude
std::string BuildInvitePrelude(const std::string& payload) {
  if (payload.empty() || payload.size() > kMaxPayload) return std::string();
  std::string s;
  s.reserve(payload.size() + 32);
  s.append("INVITE 1 ").append(std::to_string(payload.size())).append("\r\n");
  s.append(payload);
  return s;
}

bool SendInvitePrelude(Socket& s, const std::string& payload, int timeoutMs, NetError* err) {
  std::string frame = BuildInvitePrelude(payload);
  if (frame.empty()) {
    if (err) err->Set(WSAEMSGSIZE, "invitation payload size");
    return false;
  }
  return SendAll(s, frame.data(), frame.size(), timeoutMs, err);
}

IoResult ReadInvitePrelude(Socket& s, std::string* payload, size_t maxPayload, int timeoutMs, NetError* err) {
  if (payload) payload->clear();
  std::string header;
  IoResult r = ReadLine(s, &header, kMaxLineBytes, timeoutMs, err);
  if (r != IoResult::kOk) return r;

  bool ok = false;
  std::vector<std::string> tokens = SplitTokens(header, &ok);
  if (ok && !tokens.empty() && tokens[0] == "DENY") {
    // Optional negative prelude: the controlled device refused this session.
    std::string why = "denied";
    if (tokens.size() >= 3) why = tokens[2];
    if (err) err->Set(WSAECONNREFUSED, ("peer denied: " + why).c_str());
    return IoResult::kError;
  }
  if (!ok || tokens.size() != 3 || tokens[0] != "INVITE") {
    if (err) err->Set(WSAEINVAL, "bad INVITE prelude header");
    return IoResult::kError;
  }
  if (tokens[1] != "1") {
    if (err) err->Set(WSAEINVAL, "unsupported INVITE version");
    return IoResult::kError;
  }
  uint64_t len = 0;
  if (!ValidDecimal(tokens[2], 5, &len) || len == 0 || len > maxPayload) {
    if (err) err->Set(WSAEMSGSIZE, "bad INVITE length");
    return IoResult::kError;
  }
  std::string body(static_cast<size_t>(len), '\0');
  r = RecvExact(s, &body[0], static_cast<size_t>(len), timeoutMs, err);
  if (r != IoResult::kOk) return r;
  if (payload) *payload = std::move(body);
  return IoResult::kOk;
}

// ---------------------------------------------------------------- random
bool RandomBytes(void* out, size_t len) {
  if (!out || len == 0) return false;
  return SystemFunction036(out, static_cast<ULONG>(len)) != FALSE;
}

std::string RandomHex(size_t bytes) {
  if (bytes == 0) bytes = 8;
  std::string raw(bytes, '\0');
  if (!RandomBytes(&raw[0], bytes)) {
    return std::string();  // caller must treat empty as failure
  }
  std::string hex;
  hex.resize(bytes * 2);
  for (size_t i = 0; i < bytes; ++i) {
    unsigned char b = static_cast<unsigned char>(raw[i]);
    hex[i * 2] = kHexDigits[b >> 4];
    hex[i * 2 + 1] = kHexDigits[b & 0x0F];
  }
  return hex;
}

}  // namespace proto
}  // namespace rdp


