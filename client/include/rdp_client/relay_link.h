// client/include/rdp_client/relay_link.h — PROTO-1 CONN handshake (API_CONTRACTS §6).
//
// Implements the Client data-channel side of docs/PROTOCOL.md §4.2:
//   Client -> Relay : CONN 1 <key> <clientName>
//   Relay  -> Client: WAIT 1 <joinID> <waitTimeoutSec>
//   Relay  -> Client: MATCH 1 <joinID>        (then raw bytes)
//   Relay  -> Client: ERR 1 <code> <text>
//
// Retry/backoff (1/2/4/5s, cancellable) lives here too because only the data
// connection knows whether the failure was NO_SERVER (1005) and therefore
// retryable (SESSION_MODEL.md §4.1).
#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "rdp/net.h"
#include "rdp/protocol.h"

namespace rdpc {

enum class RelayState {
  kIdle = 0,
  kConnecting,
  kWaiting,
  kMatched,
  kFailed,
  kClosed,
};

const char* RelayStateName(RelayState s);

// Local (non-relay) error codes used in logs and the UI.
constexpr int kRelayErrConnectFailed = -1;
constexpr int kRelayErrTimeout = -2;
constexpr int kRelayErrProtocol = -3;
constexpr int kRelayErrCancelled = -4;
constexpr int kRelayErrClosed = -5;

// Chinese user-facing text for a relay/local error code (UI requirement).
std::wstring RelayErrorText(int code);
// Stable ASCII token for logs.
std::string RelayErrorName(int code);

struct RelayProgress {
  RelayState state = RelayState::kIdle;
  int attempt = 0;       // 1-based
  int maxAttempts = 0;
  int errorCode = 0;     // last relay/local error
  int retryInMs = 0;     // >0 when the caller is about to sleep
  std::string detail;    // never contains the KEY
};

class RelayLink {
 public:
  RelayLink() = default;
  ~RelayLink();
  RelayLink(const RelayLink&) = delete;
  RelayLink& operator=(const RelayLink&) = delete;

  // Configures optional TLS + pre-shared auth token for relay connections.
  void SetTransport(const rdp::RelayTransport& t) {
    std::lock_guard<std::mutex> lock(mu_);
    transport_ = t;
  }

  // One CONN attempt: TCP connect, CONN, then read until MATCH. A WAIT line only
  // means "accepted"; the call keeps reading. Returns true only on MATCH.
  bool Connect(const std::string& host, uint16_t port, const std::string& key, const std::string& clientName,
               int connectTimeoutMs, int matchTimeoutMs, const std::atomic<bool>* cancel, std::string* err,
               int* errCode, const std::string& connToken = std::string());

  // Connect with backoff. Attempts = total tries (>=1); delays 1s/2s/4s/5s.
  // Retries only failures that can plausibly succeed later: connect failure and
  // ERR 1005/1010/1008. The KEY is never logged.
  bool ConnectWithRetry(const std::string& host, uint16_t port, const std::string& key,
                        const std::string& clientName, int attempts, int connectTimeoutMs, int matchTimeoutMs,
                        const std::atomic<bool>* cancel, const std::function<void(const RelayProgress&)>& onProgress,
                         std::string* err, int* errCode, const std::string& connToken = std::string());

  // Shuts the socket down from another thread so a blocked recv returns.
  void Cancel();

  RelayState state() const;
  int lastErrCode() const;
  std::string lastErrName() const;
  std::string joinId() const;
  std::string peer() const;  // "127.0.0.1:7443" of the relay endpoint (no KEY)
  int attemptsUsed() const;

  // The data socket after a successful MATCH. Ownership moves to the caller.
  rdp::Socket TakeData();
  // Borrowed view of the matched socket, valid until TakeData()/Close().
  rdp::Socket* data();
  bool hasData() const;

  void Close();

 private:
  bool ReadUntilMatched(int matchTimeoutMs, const std::atomic<bool>* cancel, std::string* err, int* errCode);
  void SetState(RelayState s);
  void SetError(int code);
  void EmitProgress(RelayState state, int errorCode, int retryInMs, const std::string& detail);

  mutable std::mutex mu_;
  rdp::RelayTransport transport_;
  std::string askName_;  // device display name used in ASK lines
  rdp::Socket sock_;
  RelayState state_ = RelayState::kIdle;
  int lastErrCode_ = 0;
  int attemptsUsed_ = 0;
  int maxAttempts_ = 0;
  std::string joinId_;
  std::string peer_;
  std::atomic<bool> cancelled_{false};
  std::function<void(const RelayProgress&)> progress_;  // worker thread only
};

}  // namespace rdpc

// --- ASK control-request extension (PROTO-1, version stays 1) -------------
// Wire formats implemented by the relay:
//   ASK    1 <targetKey> <askerName>            client  -> relay
//   ASKED  1 <askId>                            relay   -> client
//   ASKREQ 1 <askId> <askerKey> <askerName>     relay   -> target
//   ASKRSP 1 <askId> accept conn=<token>        relay   -> asker (accept form)
//   ASKRSP 1 <askId> deny|expired               relay   -> asker
// The asker identity is never sent by the client: the relay binds it to the
// authenticated control connection.
enum class AskKind { kNone = 0, kAsked, kAskReq, kAskRsp };

struct AskLine {
  AskKind kind = AskKind::kNone;
  std::string askId;      // 16 lowercase hex
  std::string targetKey;  // ASK only
  std::string askerKey;   // ASKREQ only (assigned by the relay)
  std::string askerName;
  std::string decision;   // accept | deny | expired
  std::string connToken;  // 32 lowercase hex, accept only
};

// Encodes "ASK 1 <targetKey> <askerName>". Rejects malformed keys/names.
bool EncodeAsk(const std::string& targetKey, const std::string& askerName, std::string* out, std::string* err);

// Strictly parses one ASK/ASKED/ASKREQ/ASKRSP line (CRLF optional). Unknown
// kinds, wrong field counts, bad charset and bad decisions all fail: a parse
// failure must never be treated as an accept.
bool ParseAsk(const std::string& line, AskLine* out, std::string* err);

// True when the string is 32 lowercase hex characters (connection token).
bool ValidConnToken(const std::string& token);

namespace rdpc {

// --- D1: permanent ASK control channel ------------------------------------
// One long-lived REG connection per device. It only carries the request /
// approval messages; the CONN data path is untouched and never depends on it.
struct AskEvent {
  AskKind kind = AskKind::kNone;
  std::string askId;
  std::string askerKey;   // ASKREQ only: assigned by the relay
  std::string askerName;
  std::string decision;   // accept | deny | expired
  std::string connToken;  // accept only; never logged
};

class AskChannel {
 public:
  using Handler = std::function<void(const AskEvent&)>;
  using Sender = std::function<bool(const std::string& line)>;

  // ASK is a protocol module: it owns no socket and never sends REG. The
  // caller supplies the transport (RelayControl) and feeds received lines in.
  AskChannel() = default;
  ~AskChannel() = default;
  AskChannel(const AskChannel&) = delete;
  AskChannel& operator=(const AskChannel&) = delete;

  void SetSender(Sender sender);
  void SetHandler(Handler handler);

  // Drops the transport and callback. Call before the transport object dies so
  // no later SendAsk can reach a destroyed RelayControl.
  void Clear();
  void OnLine(const std::string& line);

  bool SendAsk(const std::string& targetKey, std::string* err);
  bool SendRsp(const std::string& askId, const std::string& decision, std::string* err);

 private:
  Sender sender_;
  Handler handler_;
  std::string askName_;
};

}  // namespace rdpc






