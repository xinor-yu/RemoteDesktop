#include "rdp/net.h"
#include <mstcpip.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "rdp/utf.h"

namespace rdp {

// Implemented in tls_schannel.cpp
bool TlsHasBufferedRead(const TlsState* tls);
bool TlsSendAll(SOCKET s, TlsState* tls, const void* data, size_t len, int timeoutMs, NetError* err);
IoResult TlsRecvSome(SOCKET s, TlsState* tls, void* buf, size_t cap, size_t* got, int timeoutMs, NetError* err);
void TlsShutdownWrite(SOCKET s, TlsState* tls);

namespace {

std::once_flag g_wsaOnce;
bool g_wsaOk = false;

bool ConfigureSocket(SOCKET s) {
  // Disable buffering tricks that delay handshake bytes.
  BOOL nodelay = TRUE;
  ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
  int sockBuf = 256 * 1024;
  ::setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sockBuf), sizeof(sockBuf));
  ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&sockBuf), sizeof(sockBuf));
  // Keepalive helps detect dead peers on long idle RDP sessions.
  BOOL keepalive = TRUE;
  ::setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&keepalive), sizeof(keepalive));
  tcp_keepalive ka = {};
  ka.onoff = 1;
  ka.keepalivetime = 30000;
  ka.keepaliveinterval = 5000;
  DWORD bytes = 0;
  ::WSAIoctl(s, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), nullptr, 0, &bytes, nullptr, nullptr);
  return true;
}

// 1 = ready, 0 = timeout, -1 = error (WSAGetLastError)
int WaitFd(SOCKET s, bool forWrite, int timeoutMs) {
  fd_set set;
  FD_ZERO(&set);
  FD_SET(s, &set);
  timeval tv;
  timeval* ptv = nullptr;
  if (timeoutMs >= 0) {
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    ptv = &tv;
  }
  int rc;
  if (forWrite) {
    rc = ::select(0, nullptr, &set, nullptr, ptv);
  } else {
    rc = ::select(0, &set, nullptr, nullptr, ptv);
  }
  if (rc == SOCKET_ERROR) return -1;
  return rc > 0 ? 1 : 0;
}

std::string Fmt(const char* fmt, ...) {
  char buf[512];
  va_list args;
  va_start(args, fmt);
  _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, args);
  va_end(args);
  return std::string(buf);
}

}  // namespace

bool InitializeSockets() {
  std::call_once(g_wsaOnce, []() {
    WSADATA data;
    g_wsaOk = (::WSAStartup(MAKEWORD(2, 2), &data) == 0);
  });
  return g_wsaOk;
}

void ShutdownSockets() {
  if (g_wsaOk) {
    ::WSACleanup();
    g_wsaOk = false;
  }
}

void NetError::Set(int c, const char* what) {
  code = c;
  text.assign(what ? what : "");
  if (c != 0) {
    text.append(": ");
    text.append(::rdp::FormatMessageText(static_cast<DWORD>(c)));
    text.append(" (");
    text.append(std::to_string(c));
    text.append(")");
  }
}

// ---------------------------------------------------------------- Socket
Socket::~Socket() { Close(); }

Socket::Socket(Socket&& o) noexcept : s_(o.s_), tls_(std::move(o.tls_)) { o.s_ = INVALID_SOCKET; }

Socket& Socket::operator=(Socket&& o) noexcept {
  if (this != &o) {
    Close();
    s_ = o.s_;
    tls_ = std::move(o.tls_);
    o.s_ = INVALID_SOCKET;
  }
  return *this;
}

SOCKET Socket::Release() {
  tls_.reset();
  SOCKET s = s_;
  s_ = INVALID_SOCKET;
  return s;
}

bool Socket::HasBufferedRead() const { return tls_ && TlsHasBufferedRead(tls_.get()); }

void Socket::Close() {
  tls_.reset();
  if (s_ != INVALID_SOCKET) {
    ::closesocket(s_);
    s_ = INVALID_SOCKET;
  }
}

bool Socket::ShutdownWrite() {
  if (s_ == INVALID_SOCKET) return false;
  if (tls_) TlsShutdownWrite(s_, tls_.get());
  return ::shutdown(s_, SD_SEND) == 0;
}

bool Socket::SetNoDelay(bool on) {
  if (s_ == INVALID_SOCKET) return false;
  BOOL v = on ? TRUE : FALSE;
  return ::setsockopt(s_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&v), sizeof(v)) == 0;
}

bool Socket::SetKeepAlive(bool on) {
  if (s_ == INVALID_SOCKET) return false;
  BOOL v = on ? TRUE : FALSE;
  return ::setsockopt(s_, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&v), sizeof(v)) == 0;
}

bool Socket::SetRecvTimeout(int ms) {
  if (s_ == INVALID_SOCKET) return false;
  DWORD v = static_cast<DWORD>(ms);
  return ::setsockopt(s_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&v), sizeof(v)) == 0;
}

bool Socket::SetSendTimeout(int ms) {
  if (s_ == INVALID_SOCKET) return false;
  DWORD v = static_cast<DWORD>(ms);
  return ::setsockopt(s_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&v), sizeof(v)) == 0;
}

bool Socket::SetNonBlocking(bool on) {
  if (s_ == INVALID_SOCKET) return false;
  u_long mode = on ? 1 : 0;
  return ::ioctlsocket(s_, FIONBIO, &mode) == 0;
}

uint16_t Socket::LocalPort() const {
  if (s_ == INVALID_SOCKET) return 0;
  sockaddr_storage ss;
  int len = sizeof(ss);
  if (::getsockname(s_, reinterpret_cast<sockaddr*>(&ss), &len) != 0) return 0;
  if (ss.ss_family == AF_INET) return ::ntohs(reinterpret_cast<sockaddr_in*>(&ss)->sin_port);
  if (ss.ss_family == AF_INET6) return ::ntohs(reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port);
  return 0;
}

std::string Socket::PeerAddress() const {
  if (s_ == INVALID_SOCKET) return std::string();
  sockaddr_storage ss;
  int len = sizeof(ss);
  if (::getpeername(s_, reinterpret_cast<sockaddr*>(&ss), &len) != 0) return std::string();
  char host[NI_MAXHOST] = {};
  char serv[NI_MAXSERV] = {};
  if (::getnameinfo(reinterpret_cast<sockaddr*>(&ss), len, host, sizeof(host), serv, sizeof(serv),
                    NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
    return std::string();
  }
  return Fmt("%s:%s", host, serv);
}

std::string FormatSocketName(const Socket& s) {
  if (!s.valid()) return "<invalid>";
  return Fmt("port=%u peer=%s", static_cast<unsigned>(s.LocalPort()), s.PeerAddress().c_str());
}

// ---------------------------------------------------------------- connect / listen
bool ConnectTcp(const std::string& host, uint16_t port, int timeoutMs, Socket* out, NetError* err) {
  if (!out) return false;
  if (!InitializeSockets()) {
    if (err) err->Set(WSANOTINITIALISED, "WSAStartup");
    return false;
  }
  addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  char portStr[16];
  _snprintf_s(portStr, sizeof(portStr), _TRUNCATE, "%u", static_cast<unsigned>(port));

  addrinfo* res = nullptr;
  int gai = ::getaddrinfo(host.c_str(), portStr, &hints, &res);
  if (gai != 0) {
    if (err) err->Set(gai, Fmt("getaddrinfo(%s)", host.c_str()).c_str());
    return false;
  }

  const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(timeoutMs > 0 ? timeoutMs : 0);
  int lastErr = 0;
  for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
    SOCKET s = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (s == INVALID_SOCKET) {
      lastErr = ::WSAGetLastError();
      continue;
    }
    u_long mode = 1;
    ::ioctlsocket(s, FIONBIO, &mode);
    int rc = ::connect(s, p->ai_addr, static_cast<int>(p->ai_addrlen));
    bool ok = (rc == 0);
    if (!ok && ::WSAGetLastError() == WSAEWOULDBLOCK) {
      int remain = 0;
      if (timeoutMs > 0) {
        ULONGLONG now = ::GetTickCount64();
        remain = (now >= deadline) ? 0 : static_cast<int>(deadline - now);
      } else {
        remain = -1;
      }
      if (WaitFd(s, true, remain) == 1) {
        int soErr = 0;
        int soLen = sizeof(soErr);
        if (::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &soLen) == 0 && soErr == 0) {
          ok = true;
        } else {
          lastErr = soErr ? soErr : ::WSAGetLastError();
        }
      } else {
        lastErr = WSAETIMEDOUT;
      }
    } else if (!ok) {
      lastErr = ::WSAGetLastError();
    }
    if (ok) {
      mode = 0;
      ::ioctlsocket(s, FIONBIO, &mode);
      ConfigureSocket(s);
      out->Close();
      *out = Socket(s);
      ::freeaddrinfo(res);
      return true;
    }
    ::closesocket(s);
  }
  ::freeaddrinfo(res);
  if (err) err->Set(lastErr ? lastErr : WSAEHOSTUNREACH, Fmt("connect %s:%u", host.c_str(), port).c_str());
  return false;
}

bool ListenTcp(const std::string& bindAddr, uint16_t port, int backlog, Socket* out, NetError* err) {
  if (!out) return false;
  if (!InitializeSockets()) {
    if (err) err->Set(WSANOTINITIALISED, "WSAStartup");
    return false;
  }
  addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  hints.ai_flags = AI_PASSIVE;
  const char* node = (bindAddr.empty() || bindAddr == "0.0.0.0") ? nullptr : bindAddr.c_str();
  char portStr[16];
  _snprintf_s(portStr, sizeof(portStr), _TRUNCATE, "%u", static_cast<unsigned>(port));

  addrinfo* res = nullptr;
  int gai = ::getaddrinfo(node, portStr, &hints, &res);
  if (gai != 0) {
    if (err) err->Set(gai, Fmt("getaddrinfo(%s)", bindAddr.c_str()).c_str());
    return false;
  }
  SOCKET s = INVALID_SOCKET;
  int lastErr = 0;
  for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
    s = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (s == INVALID_SOCKET) {
      lastErr = ::WSAGetLastError();
      continue;
    }
    BOOL exclusive = TRUE;
    ::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    if (::bind(s, p->ai_addr, static_cast<int>(p->ai_addrlen)) == 0 && ::listen(s, backlog) == 0) {
      break;
    }
    lastErr = ::WSAGetLastError();
    ::closesocket(s);
    s = INVALID_SOCKET;
  }
  ::freeaddrinfo(res);
  if (s == INVALID_SOCKET) {
    if (err) err->Set(lastErr, Fmt("bind/listen %s:%u", bindAddr.c_str(), port).c_str());
    return false;
  }
  out->Close();
  *out = Socket(s);
  return true;
}

bool AcceptSocket(const Socket& listener, int timeoutMs, Socket* out, NetError* err) {
  if (!listener.valid() || !out) return false;
  int ready = WaitFd(listener.get(), false, timeoutMs);
  if (ready != 1) {
    if (err) err->Set(ready == 0 ? WSAETIMEDOUT : ::WSAGetLastError(), "accept wait");
    return false;
  }
  SOCKET s = ::accept(listener.get(), nullptr, nullptr);
  if (s == INVALID_SOCKET) {
    if (err) err->Set(::WSAGetLastError(), "accept");
    return false;
  }
  ConfigureSocket(s);
  out->Close();
  *out = Socket(s);
  return true;
}

// ---------------------------------------------------------------- io
bool SendAll(Socket& s, const void* data, size_t len, int timeoutMs, NetError* err) {
  if (!s.valid()) {
    if (err) err->Set(WSAENOTSOCK, "SendAll");
    return false;
  }
  if (s.is_tls()) {
    return TlsSendAll(s.get(), s.tls_state(), data, len, timeoutMs, err);
  }
  const char* p = static_cast<const char*>(data);
  size_t left = len;
  const ULONGLONG deadline = timeoutMs > 0 ? ::GetTickCount64() + static_cast<ULONGLONG>(timeoutMs) : 0;
  while (left > 0) {
    int remain = -1;
    if (timeoutMs > 0) {
      const ULONGLONG now = ::GetTickCount64();
      if (now >= deadline) {
        if (err) err->Set(WSAETIMEDOUT, "send");
        return false;
      }
      remain = static_cast<int>(deadline - now);
    }
    int ready = WaitFd(s.get(), true, remain);
    if (ready != 1) {
      if (err) err->Set(ready == 0 ? WSAETIMEDOUT : ::WSAGetLastError(), "send wait");
      return false;
    }
    const size_t kCap = 1u << 20;
    int chunk = static_cast<int>(left > kCap ? kCap : left);
    int sent = ::send(s.get(), p, chunk, 0);
    if (sent == SOCKET_ERROR) {
      int code = ::WSAGetLastError();
      if (code == WSAEWOULDBLOCK) continue;
      if (err) err->Set(code, "send");
      return false;
    }
    p += sent;
    left -= static_cast<size_t>(sent);
  }
  return true;
}

IoResult RecvSome(Socket& s, void* buf, size_t cap, size_t* got, int timeoutMs, NetError* err) {
  if (got) *got = 0;
  if (!s.valid()) {
    if (err) err->Set(WSAENOTSOCK, "RecvSome");
    return IoResult::kError;
  }
  if (s.is_tls()) {
    return TlsRecvSome(s.get(), s.tls_state(), buf, cap, got, timeoutMs, err);
  }
  int ready = WaitFd(s.get(), false, timeoutMs);
  if (ready == 0) return IoResult::kTimeout;
  if (ready < 0) {
    if (err) err->Set(::WSAGetLastError(), "recv wait");
    return IoResult::kError;
  }
  int n = ::recv(s.get(), static_cast<char*>(buf), static_cast<int>(cap), 0);
  if (n == 0) return IoResult::kEof;
  if (n == SOCKET_ERROR) {
    int code = ::WSAGetLastError();
    if (code == WSAEWOULDBLOCK) return IoResult::kTimeout;
    if (err) err->Set(code, "recv");
    return IoResult::kError;
  }
  if (got) *got = static_cast<size_t>(n);
  return IoResult::kOk;
}

IoResult RecvExact(Socket& s, void* buf, size_t len, int timeoutMs, NetError* err) {
  char* p = static_cast<char*>(buf);
  size_t left = len;
  const ULONGLONG deadline = timeoutMs > 0 ? ::GetTickCount64() + static_cast<ULONGLONG>(timeoutMs) : 0;
  while (left > 0) {
    int remain = -1;
    if (timeoutMs > 0) {
      ULONGLONG now = ::GetTickCount64();
      if (now >= deadline) return IoResult::kTimeout;
      remain = static_cast<int>(deadline - now);
    }
    size_t got = 0;
    IoResult r = RecvSome(s, p, left, &got, remain, err);
    if (r != IoResult::kOk) return r;
    p += got;
    left -= got;
  }
  return IoResult::kOk;
}

IoResult ReadLine(Socket& s, std::string* line, size_t maxLen, int timeoutMs, NetError* err) {
  if (line) line->clear();
  std::string out;
  const ULONGLONG deadline = timeoutMs > 0 ? ::GetTickCount64() + static_cast<ULONGLONG>(timeoutMs) : 0;
  for (;;) {
    int remain = -1;
    if (timeoutMs > 0) {
      ULONGLONG now = ::GetTickCount64();
      if (now >= deadline) return IoResult::kTimeout;
      remain = static_cast<int>(deadline - now);
    }
    char c = 0;
    size_t got = 0;
    IoResult r = RecvSome(s, &c, 1, &got, remain, err);
    if (r != IoResult::kOk) return r;
    if (c == '\n') {
      if (!out.empty() && out.back() == '\r') out.pop_back();
      if (line) *line = out;
      return IoResult::kOk;
    }
    if (out.size() >= maxLen) {
      if (err) err->Set(WSAEMSGSIZE, "line too long");
      return IoResult::kError;
    }
    out.push_back(c);
  }
}

bool WaitReadable(Socket& s, int timeoutMs) {
  if (!s.valid()) return false;
  if (s.HasBufferedRead()) return true;
  return WaitFd(s.get(), false, timeoutMs) == 1;
}

bool IsLoopbackHost(const std::string& host) {
  if (host == "localhost") return true;
  in_addr a4{};
  if (::inet_pton(AF_INET, host.c_str(), &a4) == 1) {
    return (::ntohl(a4.s_addr) >> 24) == 127;  // 127.0.0.0/8
  }
  in6_addr a6{};
  if (::inet_pton(AF_INET6, host.c_str(), &a6) == 1) {
    static const unsigned char kLoop6[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    return std::memcmp(&a6, kLoop6, sizeof(kLoop6)) == 0;  // ::1
  }
  return false;
}

bool TlsAllowUnverifiedPeer(const std::string& host, const std::string& pin) {
  if (!pin.empty()) return true;   // manual validation + strict pin comparison
  return IsLoopbackHost(host);     // local relay only
}

bool ConnectRelaySocket(const std::string& host, uint16_t port, const RelayTransport& transport,
                        int timeoutMs, Socket* out, NetError* err) {
  if (!ConnectTcp(host, port, timeoutMs, out, err)) return false;
  if (transport.tls) {
    // Certificate policy (fail closed for remote peers):
    //   * pin present          -> manual validation + strict SHA-256 pin check
    //   * loopback, no pin     -> manual validation (local relay / dev only)
    //   * remote peer, no pin  -> Windows chain + hostname validation
    const bool allowUnverified = TlsAllowUnverifiedPeer(host, transport.tlsPin);
    if (!out->UpgradeToTls(host, allowUnverified, transport.tlsPin, timeoutMs, err)) {
      out->Close();
      return false;
    }
  }
  if (!transport.authToken.empty()) {
    if (!AuthenticateRelayToken(*out, transport.authToken, timeoutMs, err)) {
      out->Close();
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------- pump
bool PumpSockets(Socket& a, Socket& b, int drainTimeoutMs, PumpStats* stats, NetError* err) {
  PumpStats local;
  if (stats) *stats = local;
  if (!a.valid() || !b.valid()) {
    if (err) err->Set(WSAENOTSOCK, "PumpSockets: invalid socket");
    return false;
  }
  char buf[65536];
  bool eofA = false;
  bool eofB = false;
  ULONGLONG firstEof = 0;
  bool ok = true;

  while (!(eofA && eofB)) {
    if ((eofA || eofB) && firstEof == 0) firstEof = ::GetTickCount64();
    if (firstEof != 0 && drainTimeoutMs >= 0 && ::GetTickCount64() - firstEof > static_cast<ULONGLONG>(drainTimeoutMs)) {
      break;  // drain window elapsed: stop waiting for the other direction
    }

    bool readyA = (!eofA && a.HasBufferedRead());
    bool readyB = (!eofB && b.HasBufferedRead());

    if (!readyA && !readyB) {
      fd_set rd;
      FD_ZERO(&rd);
      if (!eofA) FD_SET(a.get(), &rd);
      if (!eofB) FD_SET(b.get(), &rd);
      timeval tv;
      tv.tv_sec = 1;
      tv.tv_usec = 0;
      int rc = ::select(0, &rd, nullptr, nullptr, &tv);
      if (rc == SOCKET_ERROR) {
        if (err) err->Set(::WSAGetLastError(), "pump select");
        ok = false;
        break;
      }
      if (rc == 0) continue;
      readyA = (!eofA && FD_ISSET(a.get(), &rd));
      readyB = (!eofB && FD_ISSET(b.get(), &rd));
    }

    if (readyA) {
      size_t got = 0;
      IoResult r = RecvSome(a, buf, sizeof(buf), &got, 0, err);
      if (r == IoResult::kEof) {
        eofA = true;
        local.endA = IoResult::kEof;
        b.ShutdownWrite();
      } else if (r == IoResult::kError) {
        local.endA = IoResult::kError;
        ok = false;
        break;
      } else if (r == IoResult::kOk && got > 0) {
        if (!SendAll(b, buf, got, 30000, err)) {
          local.endA = IoResult::kError;
          ok = false;
          break;
        }
        local.aToB += static_cast<uint64_t>(got);
      }
    }

    if (readyB) {
      size_t got = 0;
      IoResult r = RecvSome(b, buf, sizeof(buf), &got, 0, err);
      if (r == IoResult::kEof) {
        eofB = true;
        local.endB = IoResult::kEof;
        a.ShutdownWrite();
      } else if (r == IoResult::kError) {
        local.endB = IoResult::kError;
        ok = false;
        break;
      } else if (r == IoResult::kOk && got > 0) {
        if (!SendAll(a, buf, got, 30000, err)) {
          local.endB = IoResult::kError;
          ok = false;
          break;
        }
        local.bToA += static_cast<uint64_t>(got);
      }
    }
  }

  if (stats) *stats = local;
  return ok;
}

}  // namespace rdp

