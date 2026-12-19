// rdp/net.h — Winsock RAII, TCP connect/listen, bounded reads, bidirectional pump.
//
// All functions are blocking-with-timeout and never throw. Socket owns an
// INVALID_SOCKET-safe handle; every failure path closes what it opened.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "rdp/win32.h"

namespace rdp {

struct TlsState;
struct TlsStateDeleter {
  void operator()(TlsState* p) const;
};

// Process wide WSAStartup/WSACleanup. Idempotent, thread safe.
bool InitializeSockets();
void ShutdownSockets();

struct NetError {
  int code = 0;          // WSA error code or 0
  std::string text;      // human readable, includes context
  bool empty() const { return code == 0 && text.empty(); }
  void Set(int c, const char* what);
};

class Socket {
 public:
  Socket() = default;
  explicit Socket(SOCKET s) : s_(s) {}
  ~Socket();

  Socket(Socket&& o) noexcept;
  Socket& operator=(Socket&& o) noexcept;
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;

  bool valid() const { return s_ != INVALID_SOCKET; }
  SOCKET get() const { return s_; }
  SOCKET Release();
  void Close();
  bool ShutdownWrite();
  bool SetNoDelay(bool on);
  bool SetKeepAlive(bool on);
  bool SetRecvTimeout(int ms);
  bool SetSendTimeout(int ms);
  bool SetNonBlocking(bool on);
  uint16_t LocalPort() const;
  std::string PeerAddress() const;  // "ip:port" or "" when unknown

  // Upgrades this connected TCP socket to TLS via Windows Schannel.
  // - expectedSha256Hex non-empty: manual validation + strict SHA-256 pin check
  //   of the server's leaf certificate (works for self-signed certs).
  // - Otherwise Windows performs chain + hostname validation unless
  //   insecureSkipVerify is true. insecureSkipVerify is only honored for a
  //   loopback serverName; a non-loopback peer without a pin is rejected.
  bool UpgradeToTls(const std::string& serverName, bool insecureSkipVerify,
                    const std::string& expectedSha256Hex, int timeoutMs, NetError* err);
  bool is_tls() const { return tls_ != nullptr; }
  bool HasBufferedRead() const;
  TlsState* tls_state() const { return tls_.get(); }

 private:
  SOCKET s_ = INVALID_SOCKET;
  std::unique_ptr<TlsState, TlsStateDeleter> tls_;
};

// Sends "AUTH 1 <token>\r\n" and waits for "AUTHOK 1\r\n" when token is non-empty.
// No-op returning true when token is empty.
bool AuthenticateRelayToken(Socket& s, const std::string& token, int timeoutMs, NetError* err);

struct RelayTransport {
  bool tls = false;
  std::string tlsPin;     // optional leaf cert SHA-256 hex (enforces pinning when non-empty)
  std::string authToken;  // optional pre-shared access token for AUTH 1 <token>
};

// True only for "localhost", 127.0.0.0/8 and ::1.
bool IsLoopbackHost(const std::string& host);

// Certificate policy for a relay peer. Returns true when an unverified
// (self-signed) peer certificate may be accepted: a SHA-256 pin is enforced, or
// the peer is loopback (local relay). A remote peer without a pin must go
// through Windows chain + hostname validation instead.
bool TlsAllowUnverifiedPeer(const std::string& host, const std::string& pin);

// Connects to a relay endpoint, optionally upgrades to Schannel TLS, and
// optionally authenticates with AUTH 1 <token>.
// TLS policy: pin -> manual validation + strict fingerprint match; remote peer
// without a pin -> Windows chain + hostname validation (fail closed); loopback
// without a pin -> manual validation (local relay only).
bool ConnectRelaySocket(const std::string& host, uint16_t port, const RelayTransport& transport,
                        int timeoutMs, Socket* out, NetError* err);

// Resolve host (IPv4/IPv6 literal or name) + connect, bounded by timeoutMs.
bool ConnectTcp(const std::string& host, uint16_t port, int timeoutMs, Socket* out, NetError* err);

// Bind/listen. bindAddr "" or "0.0.0.0" => all interfaces; "127.0.0.1" => loopback.
// port 0 => ephemeral (read it back with out->LocalPort()).
bool ListenTcp(const std::string& bindAddr, uint16_t port, int backlog, Socket* out, NetError* err);

// Accept one connection, bounded by timeoutMs.
bool AcceptSocket(const Socket& listener, int timeoutMs, Socket* out, NetError* err);

bool SendAll(Socket& s, const void* data, size_t len, int timeoutMs, NetError* err);

enum class IoResult { kOk = 0, kEof, kTimeout, kError };

// Reads 1..cap bytes. kOk only when at least one byte was read.
IoResult RecvSome(Socket& s, void* buf, size_t cap, size_t* got, int timeoutMs, NetError* err);

// Reads exactly len bytes.
IoResult RecvExact(Socket& s, void* buf, size_t len, int timeoutMs, NetError* err);

// Reads one CRLF (or LF) terminated line, strips the terminator, enforces maxLen
// BEFORE the terminator is seen. kError with err->code=WSAEMSGSIZE on overflow.
IoResult ReadLine(Socket& s, std::string* line, size_t maxLen, int timeoutMs, NetError* err);

bool WaitReadable(Socket& s, int timeoutMs);  // true if readable, false on timeout/error

struct PumpStats {
  uint64_t aToB = 0;
  uint64_t bToA = 0;
  IoResult endA = IoResult::kOk;  // why a->b stopped
  IoResult endB = IoResult::kOk;
};

// Bidirectional byte pump. Half-close aware: when one side reaches EOF its peer
// gets shutdown(SD_SEND); pumping continues until both directions finished or
// drainTimeoutMs elapses. Returns false only on a socket error (stats still filled).
bool PumpSockets(Socket& a, Socket& b, int drainTimeoutMs, PumpStats* stats, NetError* err);

// Convenience: select() based dump of a socket pair for tests/DIAG.
std::string FormatSocketName(const Socket& s);

}  // namespace rdp
