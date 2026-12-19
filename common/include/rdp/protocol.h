// rdp/protocol.h — PROTO-1 line protocol (frozen, docs/PROTOCOL.md v1.0.0).
//
// Every message is one ASCII line: "<TYPE> 1 [args...]\r\n", <= 512 bytes.
// Uniform versioning: the second token is ALWAYS the protocol version ("1").
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "rdp/net.h"

namespace rdp {
namespace proto {

constexpr int kVersion = 1;
constexpr size_t kMaxLineBytes = 512;   // including CRLF
constexpr size_t kMaxPayload = 65535;   // INVITE prelude payload

enum class Err : int {
  kNone = 0,
  kBadVersion = 1001,
  kBadMessage = 1002,
  kInvalidKey = 1003,
  kBadSlot = 1004,
  kNoServer = 1005,
  kStaleJoin = 1006,
  kTimeout = 1008,
  kLimit = 1010,
  kShuttingDown = 1011,
  kBadRole = 1012,
  kSuperseded = 1013,
};

const char* ErrName(Err e);
Err ErrFromCode(int code);

// Charset/length rules from PROTOCOL.md §3.
bool ValidKey(const std::string& key);        // [A-Za-z0-9_-]{8,64}
bool ValidName(const std::string& name);      // [A-Za-z0-9_.-]{1,32}
bool ValidHexId(const std::string& id, size_t n);  // n lowercase hex chars
bool ValidDecimal(const std::string& s, size_t maxDigits, uint64_t* out);

struct Message {
  std::string type;  // "REG", "CONN", "SLOT", "OK", "WAIT", "MATCH", "JOIN", "ERR", "PING", "PONG", "BYE"
  int version = 0;
  std::vector<std::string> args;

  size_t ArgCount() const { return args.size(); }
  const std::string& Arg(size_t i) const { return args[i]; }
};

// Parses a line WITHOUT terminator. On failure returns false and fills err/detail.
// Unknown message types are accepted (callers must ignore them) but must still be
// well formed. Control characters, empty tokens and >512 bytes are rejected.
bool ParseMessage(const std::string& line, Message* out, Err* err, std::string* detail);

// ---- builders (always end with CRLF) ----
std::string BuildReg(const std::string& key, const std::string& serverName);
std::string BuildConn(const std::string& key, const std::string& clientName);
std::string BuildConnWithToken(const std::string& key, const std::string& clientName, const std::string& token);
// Coerces a display name into the wire charset [A-Za-z0-9_.-]{1,32} (PROTOCOL.md §3).
// A Chinese/non-ASCII display name used verbatim made the relay reject the whole
// REG with ERR 1002 BAD_MESSAGE ("name syntax"), which used to look like a hang.
std::string WireName(const std::string& display_name);

// Parses the optional trailing "askgrant=<askId>" field of a JOIN line (written
// only by the relay, never by a client). Returns true and fills *ask_id when the
// field is well formed; otherwise returns false and clears *ask_id. An absent or
// malformed field is "no grant" (normal approval applies), never a connection error.
bool ParseAskGrant(const std::string& field, std::string* ask_id);
std::string BuildSlot(const std::string& slotToken, const std::string& joinId);
std::string BuildOkReg(const std::string& sessionId, const std::string& slotToken, uint32_t ttlSec);
std::string BuildOkAck();  // "OK 1" for a slot
std::string BuildWait(const std::string& joinId, uint32_t waitTimeoutSec);
std::string BuildMatch(const std::string& joinId);
std::string BuildJoin(const std::string& joinId, const std::string& clientName);
std::string BuildErr(Err code, const std::string& text);
std::string BuildPing();
std::string BuildPong();
std::string BuildBye();

// ---- INVITE prelude (PROTOCOL.md §6) ----
// "INVITE 1 <len>\r\n" + raw payload bytes
std::string BuildInvitePrelude(const std::string& payload);
bool SendInvitePrelude(Socket& s, const std::string& payload, int timeoutMs, NetError* err);

// Reads the prelude exactly (never over-reads into the following RDP bytes).
// maxPayload guards against absurd lengths.
IoResult ReadInvitePrelude(Socket& s, std::string* payload, size_t maxPayload, int timeoutMs, NetError* err);

// Hex helpers used for ids/tokens.
std::string RandomHex(size_t bytes);
bool RandomBytes(void* out, size_t len);

}  // namespace proto
}  // namespace rdp

