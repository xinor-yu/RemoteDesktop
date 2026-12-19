#include "relay_control.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>

#include "rdp/log.h"
#include "rdp/net.h"
#include "rdp/protocol.h"

namespace rdp {
namespace server {
namespace {

// TCP connect (+ TLS handshake + AUTH, each gets this budget). 3 s was too tight
// for a WLAN/WAN relay: a single lost SYN costs 1 s and the retransmit another
// 3 s, so a healthy relay produced WSAETIMEDOUT (10060) at random. The client
// side already defaults to 5 s; match it and leave head room.
constexpr int kConnectTimeoutMs = 8000;
constexpr int kHandshakeTimeoutMs = 10000;
constexpr int kBackoffSteps[] = {1000, 2000, 4000, 8000};

std::string Peer(const std::string& host, uint16_t port) {
  return host + ":" + std::to_string(port);
}


}  // namespace

RelayControl::RelayControl() = default;

RelayControl::~RelayControl() { Stop(); }

void RelayControl::SetHandlers(Handlers handlers) { handlers_ = std::move(handlers); }

void RelayControl::Start(const std::string& host, uint16_t port, const std::string& key,
                         const std::string& server_name, const RelayTransport& transport) {
  if (run_.load()) return;
  host_ = host;
  port_ = port;
  key_ = key;
  server_name_ = server_name;
  transport_ = transport;
  fatal_ = false;
  registered_ = false;
  join_count_ = 0;
  reconnect_count_ = 0;
  {
    std::lock_guard<std::mutex> lock(mu_);
    fatal_error_.clear();
    last_error_.clear();
    session_.clear();
    token_.clear();
  }
  run_ = true;
  start_ms_ = ::GetTickCount64();
  failed_attempts_ = 0;
  thread_ = std::thread(&RelayControl::ThreadMain, this);
}

void RelayControl::Stop() {
  if (!run_.exchange(false)) {
    if (thread_.joinable()) thread_.join();
    return;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (socket_) {
      ::shutdown(static_cast<SOCKET>(reinterpret_cast<uintptr_t>(socket_)), SD_BOTH);
    }
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
  registered_ = false;
  ClearSocket();
}

bool RelayControl::WaitRegistered(int timeout_ms) {
  std::unique_lock<std::mutex> lock(mu_);
  cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0), [&]() {
    return registered_.load() || fatal_.load() || !run_.load();
  });
  return registered_.load();
}

std::string RelayControl::fatal_error() const {
  std::lock_guard<std::mutex> lock(mu_);
  return fatal_error_;
}

std::string RelayControl::session_id() const {
  std::lock_guard<std::mutex> lock(mu_);
  return session_;
}

std::string RelayControl::slot_token() const {
  std::lock_guard<std::mutex> lock(mu_);
  return token_;
}

std::string RelayControl::last_error() const {
  std::lock_guard<std::mutex> lock(mu_);
  return last_error_;
}

int RelayControl::last_error_code() const {
  std::lock_guard<std::mutex> lock(mu_);
  return last_err_code_;
}

void RelayControl::SetLastError(int code, const std::string& text) {
  std::lock_guard<std::mutex> lock(mu_);
  last_err_code_ = code;
  last_error_ = text;
}

void RelayControl::SetFatal(const std::string& why) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    fatal_error_ = why;
  }
  fatal_ = true;
  registered_ = false;
  cv_.notify_all();
}

void RelayControl::SetSocket(void* socket) {
  std::lock_guard<std::mutex> lock(mu_);
  socket_ = socket;
}

void RelayControl::ClearSocket() {
  {
    std::lock_guard<std::mutex> wl(wmu_);
    active_socket_ = nullptr;
  }
  std::lock_guard<std::mutex> lock(mu_);
  socket_ = nullptr;
}

void RelayControl::SleepInterruptible(int ms) const {
  for (int waited = 0; waited < ms && run_.load(); waited += 100) {
    ::Sleep(100);
  }
}


void RelayControl::ThreadMain() {
  int backoff_index = 0;
  while (run_.load()) {
    bool registered_ok = false;
    const bool retry = AttemptConnection(&registered_ok);
    registered_ = false;
    if (handlers_.state) handlers_.state(false);
    if (!run_.load()) break;
    if (!retry || fatal_.load()) {
      // Non-retryable rejection: report it before leaving the loop, otherwise the
      // caller sees "正在连接…" followed by eternal silence.
      int code = 0;
      std::string detail;
      {
        std::lock_guard<std::mutex> lock(mu_);
        code = last_err_code_;
        detail = last_error_;
      }
      Logger::Instance().Error(
          "relay.fatal",
          Fields().Add("code", static_cast<long long>(code)).Add("detail", detail).str());
      if (handlers_.fatal) handlers_.fatal(code, detail);
      break;
    }
    if (!registered_ok) {
      // One failed cycle: surface it before sleeping so a silently dropped SYN
      // (firewall / HIPS) is reported instead of an eternal "正在注册中继…".
      const int attempt = failed_attempts_.fetch_add(1) + 1;
      int code = 0;
      std::string detail;
      {
        std::lock_guard<std::mutex> lock(mu_);
        code = last_err_code_;
        detail = last_error_;
      }
      if (handlers_.connect_failed) {
        handlers_.connect_failed(code, detail, attempt, ::GetTickCount64() - start_ms_);
      }
    }
    ++reconnect_count_;
    const int delay = kBackoffSteps[backoff_index];
    backoff_index = std::min(backoff_index + 1, 3);
    Logger::Instance().Warn(
        "relay.reconnect",
        Fields().Add("delay_ms", static_cast<long long>(delay)).Add("attempt", static_cast<long long>(reconnect_count_.load())).str());
    SleepInterruptible(delay);
  }
  registered_ = false;
}

bool RelayControl::AttemptConnection(bool* registered_ok) {
  if (registered_ok) *registered_ok = false;
  Logger::Instance().Info("relay.connecting", Fields().Add("peer", Peer(host_, port_)).str());
  if (handlers_.state) handlers_.state(false);

  Socket socket;
  NetError err;
  const ULONGLONG t0 = ::GetTickCount64();
  if (!ConnectRelaySocket(host_, port_, transport_, kConnectTimeoutMs, &socket, &err)) {
    SetLastError(err.code, err.text);
    Logger::Instance().Error(
        "relay.error",
        Fields().Add("code", static_cast<long long>(err.code)).Add("name", "connect").Add("peer", Peer(host_, port_))
            .Add("detail", err.text).str());
    return true;  // transient, retry with backoff
  }
  SetSocket(reinterpret_cast<void*>(static_cast<uintptr_t>(socket.get())));
  {
    std::lock_guard<std::mutex> wl(wmu_);
    active_socket_ = &socket;
  }
  Logger::Instance().Info("relay.ctrl_socket", Fields().Add("s", static_cast<long long>(socket.get())).str());

  const std::string reg = proto::BuildReg(key_, server_name_);
  if (!SendAll(socket, reg.data(), reg.size(), 5000, &err)) {
    Logger::Instance().Error("relay.error",
                             Fields().Add("code", static_cast<long long>(err.code)).Add("name", "reg_send").str());
    SetLastError(err.code, "REG send failed: " + err.text);
    ClearSocket();
    socket.Close();
    return true;
  }

  std::string line;
  const IoResult rr = ReadLine(socket, &line, proto::kMaxLineBytes, kHandshakeTimeoutMs, &err);
  if (rr != IoResult::kOk) {
    if (rr == IoResult::kTimeout) {
      SetLastError(0, "handshake timeout: no OK/ERR within 10s");
    } else {
      SetLastError(err.code, err.text.empty() ? std::string("handshake read failed") : err.text);
    }
    Logger::Instance().Error(
        "relay.error",
        Fields().Add("code", rr == IoResult::kTimeout ? 0LL : static_cast<long long>(err.code))
            .Add("name", rr == IoResult::kTimeout ? "handshake_timeout" : "handshake_read")
            .Add("detail", rr == IoResult::kTimeout ? std::string("no OK/ERR within 10s") : err.text)
            .str());
    ClearSocket();
    socket.Close();
    return true;
  }

  proto::Message msg;
  proto::Err perr = proto::Err::kNone;
  std::string detail;
  if (!proto::ParseMessage(line, &msg, &perr, &detail)) {
    SetLastError(static_cast<int>(perr), detail.empty() ? proto::ErrName(perr) : detail);
    Logger::Instance().Error("relay.error",
                             Fields().Add("code", static_cast<long long>(perr))
                                 .Add("name", proto::ErrName(perr))
                                 .Add("detail", detail)
                                 .str());
    ClearSocket();
    socket.Close();
    return perr != proto::Err::kBadVersion;  // version mismatch: reconnect after upgrade
  }
  if (msg.type == "ERR") {
    int code = 0;
    std::string text;
    if (msg.args.size() >= 1) {
      uint64_t v = 0;
      if (proto::ValidDecimal(msg.args[0], 6, &v)) code = static_cast<int>(v);
    }
    if (msg.args.size() >= 2) text = msg.args[1];
    SetLastError(code, "ERR " + std::to_string(code) + " " + text);
    Logger::Instance().Error("relay.error",
                             Fields().Add("code", static_cast<long long>(code))
                                 .Add("name", proto::ErrName(proto::ErrFromCode(code)))
                                 .Add("detail", text)
                                 .Add("peer", Peer(host_, port_))
                                 .str());
    ClearSocket();
    socket.Close();
    if (code == static_cast<int>(proto::Err::kInvalidKey) ||
        code == static_cast<int>(proto::Err::kBadVersion) ||
        code == static_cast<int>(proto::Err::kBadMessage) ||
        code == static_cast<int>(proto::Err::kBadRole)) {
      SetFatal("relay rejected REG: ERR " + std::to_string(code) + " " + text);
      return false;
    }
    if (code == static_cast<int>(proto::Err::kSuperseded)) {
      Logger::Instance().Warn("relay.superseded",
                              Fields().Add("code", static_cast<long long>(code)).Add("action", "reconnect").str());
    }
    return true;  // 1004/1010/1011/1013: backoff and reconnect
  }
  if (msg.type != "OK" || msg.args.size() < 3) {
    SetLastError(static_cast<int>(proto::Err::kBadMessage), "unexpected handshake: " + msg.type);
    Logger::Instance().Error("relay.error",
                             Fields().Add("code", static_cast<long long>(proto::Err::kBadMessage))
                                 .Add("name", "unexpected_handshake")
                                 .Add("type", msg.type)
                                 .str());
    ClearSocket();
    socket.Close();
    return true;
  }

  const std::string session = msg.args[0];
  const std::string token = msg.args[1];
  uint64_t ttl = 0;
  if (!proto::ValidHexId(session, 16) || !proto::ValidHexId(token, 32) ||
      !proto::ValidDecimal(msg.args[2], 6, &ttl)) {
    SetLastError(static_cast<int>(proto::Err::kBadMessage), "malformed OK fields");
    Logger::Instance().Error("relay.error",
                             Fields().Add("code", static_cast<long long>(proto::Err::kBadMessage))
                                 .Add("name", "bad_ok_fields")
                                 .str());
    ClearSocket();
    socket.Close();
    return true;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    session_ = session;
    token_ = token;
    last_error_.clear();
  }
  registered_ = true;
  cv_.notify_all();
  const ULONGLONG dur = ::GetTickCount64() - t0;
  Logger::Instance().Info("relay.registered",
                          Fields().Add("session", session)
                              .Add("ttl_s", static_cast<unsigned long long>(ttl))
                              .Add("dur_ms", static_cast<unsigned long long>(dur))
                              .Add("peer", Peer(host_, port_))
                              .str());
  if (registered_ok) *registered_ok = true;
  if (handlers_.registered) handlers_.registered(session, token, static_cast<uint32_t>(ttl));
  if (handlers_.state) handlers_.state(true);

  // Keepalive: PROTOCOL 搂4.1 says at least ttl/3; the contract asks for a 30s PING.
  const ULONGLONG ping_interval =
      ttl > 0 ? std::min<ULONGLONG>(30000, std::max<ULONGLONG>(5000, ttl * 1000 / 3)) : 30000;
  ULONGLONG next_ping = ::GetTickCount64() + ping_interval;
  std::string reason = "eof";

  for (;;) {
    if (!run_.load()) {
      reason = "stopped";
      break;
    }
    const ULONGLONG now = ::GetTickCount64();
    const int wait_ms = next_ping > now ? static_cast<int>(std::min<ULONGLONG>(1000, next_ping - now)) : 0;
    if (!WaitReadable(socket, wait_ms)) {
      // Never time out in the middle of a line: only read once the socket is readable.
      if (::GetTickCount64() >= next_ping) {
        const std::string ping = proto::BuildPing();
        bool ping_ok = false;
        {           std::lock_guard<std::mutex> wl(wmu_);           ping_ok = SendAll(socket, ping.data(), ping.size(), 5000, &err);         }         if (!ping_ok) {
          reason = "ping_write_failed";
          break;
        }
        next_ping = ::GetTickCount64() + ping_interval;
        Logger::Instance().Debug("relay.ping", Fields().Add("session", session).str());
      }
      continue;
    }
    std::string in;
    const IoResult r = ReadLine(socket, &in, proto::kMaxLineBytes, 5000, &err);
    if (r == IoResult::kEof) {
      reason = "control_eof";
      break;
    }
    if (r == IoResult::kError) {
      if (!run_.load()) {
        reason = "stopped";
        break;
      }
      reason = "control_read_error";
      Logger::Instance().Error("relay.error",
                               Fields().Add("code", static_cast<long long>(err.code))
                                   .Add("name", "control_read")
                                   .Add("detail", err.text)
                                   .str());
      break;
    }

    proto::Message m;
    proto::Err e = proto::Err::kNone;
    std::string d;
    if (!proto::ParseMessage(in, &m, &e, &d)) {
      Logger::Instance().Error("relay.error",
                               Fields().Add("code", static_cast<long long>(e))
                                   .Add("name", proto::ErrName(e))
                                   .Add("detail", d)
                                   .str());
      reason = "bad_control_message";
      break;
    }
    if (m.type == "JOIN") {
      if (m.args.size() < 2 || !proto::ValidHexId(m.args[0], 16) ||
          !proto::ValidName(m.args[1])) {
        Logger::Instance().Error("relay.error",
                                 Fields().Add("code", static_cast<long long>(proto::Err::kBadMessage))
                                     .Add("name", "bad_join")
                                     .Add("detail", m.args.empty() ? std::string("missing joinID")
                                                                   : m.args[0])
                                     .str());
        continue;
      }
      ++join_count_;
      // STEP 6: a token-carrying CONN produces "JOIN 1 <id> <name> askgrant=<askId>".
      // Parse the optional trailing field; an absent or malformed field is "no
      // grant" and must never error or bypass approval.
      std::string askGrant;
      if (m.args.size() >= 3) {
        proto::ParseAskGrant(m.args[2], &askGrant);
        if (askGrant.empty()) {
          Logger::Instance().Debug("relay.join_grant_invalid",
                                   Fields().Add("join", m.args[0]).str());
        }
      }
      Logger::Instance().Info("relay.join",
                              Fields().Add("join", m.args[0]).Add("client", m.args[1])
                                  .Add("askgrant", askGrant.empty() ? "0" : "1")
                                  .Add("session", session).str());
      if (handlers_.join) handlers_.join(m.args[0], m.args[1], askGrant);
    } else if (m.type == "PING") {
      const std::string pong = proto::BuildPong();
      bool pong_ok = false;
      {         std::lock_guard<std::mutex> wl(wmu_);         pong_ok = SendAll(socket, pong.data(), pong.size(), 5000, &err);       }       if (!pong_ok) {
        reason = "pong_write_failed";
        break;
      }
      Logger::Instance().Debug("relay.pong", Fields().Add("why", "relay_ping").str());
    } else if (m.type == "PONG") {
      Logger::Instance().Trace("relay.pong", Fields().Add("why", "own_ping").str());
    } else if (m.type == "ERR") {
      int code = 0;
      std::string text;
      if (!m.args.empty()) {
        uint64_t v = 0;
        if (proto::ValidDecimal(m.args[0], 6, &v)) code = static_cast<int>(v);
      }
      if (m.args.size() >= 2) text = m.args[1];
      Logger::Instance().Error("relay.error",
                               Fields().Add("code", static_cast<long long>(code))
                                   .Add("name", proto::ErrName(proto::ErrFromCode(code)))
                                   .Add("detail", text)
                                   .str());
      if (handlers_.error) handlers_.error(code, text);
      // ASK extension errors are per-request, not connection failures: keep the
      // control channel alive and let the caller surface them.
      if (code == 1009 || code == 1014 || code == 1015 || code == 1016) {
        Logger::Instance().Info("relay.ask_error", Fields().Add("code", static_cast<long long>(code)).str());
        continue;
      }
      if (code == static_cast<int>(proto::Err::kSuperseded)) {
        Logger::Instance().Warn("relay.superseded", Fields().Add("code", static_cast<long long>(code)).str());
        reason = "superseded_1013";
        break;
      }
      reason = "relay_err_" + std::to_string(code);
      break;
    } else if (m.type == "ASKED" || m.type == "ASKREQ" || m.type == "ASKRSP" ||
               m.type == "HELPED" || m.type == "HELPREQ") {
      // ASK extension rides this single control connection; the handler is
      // deliberately non-blocking and must not read from the socket.
      Logger::Instance().Info("relay.ctrl_rx_ask", Fields().Add("type", m.type).Add("bytes", static_cast<long long>(in.size())).str());
      std::function<void(const std::string&)> askCb;
      {
        std::lock_guard<std::mutex> lk(mu_);
        askCb = ask_handler_;
      }
      if (askCb) {
        {
          std::lock_guard<std::mutex> lk(ask_cv_mu_);
          ++ask_inflight_;
        }
        askCb(in);
        {
          std::lock_guard<std::mutex> lk(ask_cv_mu_);
          --ask_inflight_;
        }
        ask_cv_.notify_all();
      }
      else if (handlers_.ask) handlers_.ask(in);
      else Logger::Instance().Debug("relay.ask_unhandled", Fields().Add("type", m.type).str());
    } else if (m.type == "BYE") {
      reason = "relay_bye";
      break;
    } else {
      Logger::Instance().Debug("relay.unknown", Fields().Add("type", m.type).str());
    }
  }

  if (!run_.load()) reason = "stopped";
  Logger::Instance().Warn("relay.disconnected",
                          Fields().Add("reason", reason).Add("session", session).str());
  ClearSocket();
  socket.Close();
  if (handlers_.disconnected) handlers_.disconnected(reason);
  return true;
}

void RelayControl::SetAskHandler(std::function<void(const std::string& line)> handler) {
  std::lock_guard<std::mutex> lk(mu_);
  ask_handler_ = std::move(handler);
}

void RelayControl::ClearAskHandler() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    ask_handler_ = nullptr;
  }
  // A callback that already started holds its own copy of the std::function,
  // so wait for it before the captured object may be destroyed.
  std::unique_lock<std::mutex> lk(ask_cv_mu_);
  ask_cv_.wait(lk, [this] { return ask_inflight_ == 0; });
}

bool RelayControl::SendLine(const std::string& line) {
  if (line.empty()) return false;
  std::lock_guard<std::mutex> wl(wmu_);  // never interleave frames with PING/PONG
  if (!active_socket_ || !active_socket_->valid()) return false;
  NetError err;
  if (!SendAll(*active_socket_, line.data(), line.size(), 5000, &err)) return false;
  Logger::Instance().Info("relay.ctrl_tx", Fields().Add("bytes", static_cast<long long>(line.size()))
                                               .Add("s", static_cast<long long>(active_socket_->get())).str());
  return true;
}


}  // namespace server
}  // namespace rdp









