#include "rdp_client/relay_link.h"

#include <atomic>
#include <vector>

#include "rdp/log.h"
#include "rdp/utf.h"
#include "rdp_client/util.h"

namespace rdpc {
namespace {

// 1s / 2s / 4s / 5s, then 5s for every further attempt (PROTOCOL §4.3 + task spec).
int BackoffMs(int retryIndex) {
  static const int kDelays[] = {1000, 2000, 4000, 5000};
  if (retryIndex < 0) retryIndex = 0;
  const int n = static_cast<int>(sizeof(kDelays) / sizeof(kDelays[0]));
  return kDelays[retryIndex < n ? retryIndex : n - 1];
}

bool SleepCancellable(int ms, const std::atomic<bool>* cancel) {
  const int kSlice = 50;
  int left = ms;
  while (left > 0) {
    if (cancel && cancel->load()) return false;
    const int step = left < kSlice ? left : kSlice;
    ::Sleep(static_cast<DWORD>(step));
    left -= step;
  }
  return !(cancel && cancel->load());
}

bool IsRetryable(int code) {
  switch (code) {
    case kRelayErrConnectFailed:
    case kRelayErrTimeout:
    case 1005:  // NO_SERVER
    case 1008:  // TIMEOUT
    case 1010:  // LIMIT
    case 1011:  // SHUTTING_DOWN
      return true;
    default:
      return false;
  }
}

}  // namespace

const char* RelayStateName(RelayState s) {
  switch (s) {
    case RelayState::kIdle: return "idle";
    case RelayState::kConnecting: return "connecting";
    case RelayState::kWaiting: return "waiting_match";
    case RelayState::kMatched: return "matched";
    case RelayState::kFailed: return "failed";
    case RelayState::kClosed: return "closed";
    default: return "unknown";
  }
}

std::wstring RelayErrorText(int code) {
  switch (code) {
    case 0:
      return L"正常";
    case 1001:
      return L"协议版本不匹配（1001 BAD_VERSION），请升级主控端/中继";
    case 1002:
      return L"中继返回协议格式错误（1002 BAD_MESSAGE）——常见原因是 TLS 开关与中继不一致："
             L"中继启用 TLS 时必须勾选“启用 TLS 加密”";
    case 1003:
      return L"配对密钥非法（1003 INVALID_KEY），请检查 KEY 输入";
    case 1004:
      return L"数据槽令牌无效（1004 BAD_SLOT）";
    case 1005:
      return L"被控端不在线（1005 NO_SERVER），请确认被控端已启动并连接到同一中继";
    case 1006:
      return L"配对请求已过期（1006 STALE_JOIN），请重试";
    case 1007:
      return L"中继鉴权失败（1007 UNAUTHORIZED），鉴权 Token 与服务端不一致";
    case 1008:
      return L"等待配对超时（1008 TIMEOUT），请重试";
    case 1010:
      return L"中继连接数超限（1010 LIMIT），请稍后重试";
    case 1011:
      return L"中继正在关闭（1011 SHUTTING_DOWN），请稍后重试";
    case 1012:
      return L"连接角色不被允许（1012 BAD_ROLE）";
    case 1013:
      return L"会话已被其他连接接管（1013 SUPERSEDED）";
    case kRelayErrConnectFailed:
      return L"无法连接中继（网络不可达或中继未启动）";
    case kRelayErrTimeout:
      return L"等待中继响应超时";
    case kRelayErrProtocol:
      return L"中继响应格式异常";
    case kRelayErrCancelled:
      return L"操作已取消";
    case kRelayErrClosed:
      return L"中继连接已被关闭";
    default:
      return L"中继错误";
  }
}

std::string RelayErrorName(int code) {
  switch (code) {
    case 0: return "NONE";
    case 1001: return "BAD_VERSION";
    case 1002: return "BAD_MESSAGE";
    case 1003: return "INVALID_KEY";
    case 1004: return "BAD_SLOT";
    case 1005: return "NO_SERVER";
    case 1006: return "STALE_JOIN";
    case 1007: return "UNAUTHORIZED";
    case 1008: return "TIMEOUT";
    case 1010: return "LIMIT";
    case 1011: return "SHUTTING_DOWN";
    case 1012: return "BAD_ROLE";
    case 1013: return "SUPERSEDED";
    case kRelayErrConnectFailed: return "CONNECT_FAILED";
    case kRelayErrTimeout: return "LOCAL_TIMEOUT";
    case kRelayErrProtocol: return "LOCAL_PROTOCOL";
    case kRelayErrCancelled: return "CANCELLED";
    case kRelayErrClosed: return "CLOSED";
    default: return "UNKNOWN";
  }
}

RelayLink::~RelayLink() { Close(); }

void RelayLink::SetState(RelayState s) {
  std::lock_guard<std::mutex> lock(mu_);
  state_ = s;
}

void RelayLink::SetError(int code) {
  std::lock_guard<std::mutex> lock(mu_);
  lastErrCode_ = code;
}

RelayState RelayLink::state() const {
  std::lock_guard<std::mutex> lock(mu_);
  return state_;
}

int RelayLink::lastErrCode() const {
  std::lock_guard<std::mutex> lock(mu_);
  return lastErrCode_;
}

std::string RelayLink::lastErrName() const { return RelayErrorName(lastErrCode()); }

std::string RelayLink::joinId() const {
  std::lock_guard<std::mutex> lock(mu_);
  return joinId_;
}

std::string RelayLink::peer() const {
  std::lock_guard<std::mutex> lock(mu_);
  return peer_;
}

int RelayLink::attemptsUsed() const {
  std::lock_guard<std::mutex> lock(mu_);
  return attemptsUsed_;
}

bool RelayLink::hasData() const {
  std::lock_guard<std::mutex> lock(mu_);
  return sock_.valid();
}

rdp::Socket RelayLink::TakeData() {
  std::lock_guard<std::mutex> lock(mu_);
  return std::move(sock_);
}

rdp::Socket* RelayLink::data() {
  std::lock_guard<std::mutex> lock(mu_);
  return sock_.valid() ? &sock_ : nullptr;
}

void RelayLink::EmitProgress(RelayState state, int errorCode, int retryInMs, const std::string& detail) {
  if (!progress_) return;
  RelayProgress p;
  p.state = state;
  p.attempt = attemptsUsed_;
  p.maxAttempts = maxAttempts_;
  p.errorCode = errorCode;
  p.retryInMs = retryInMs;
  p.detail = detail;
  progress_(p);
}

void RelayLink::Close() {
  std::lock_guard<std::mutex> lock(mu_);
  sock_.Close();
  if (state_ == RelayState::kMatched) state_ = RelayState::kClosed;
}

void RelayLink::Cancel() {
  cancelled_.store(true);
  std::lock_guard<std::mutex> lock(mu_);
  if (sock_.valid()) {
    // shutdown() (not closesocket) so the owning thread stays in control.
    ::shutdown(sock_.get(), SD_BOTH);
  }
}

bool RelayLink::Connect(const std::string& host, uint16_t port, const std::string& key,
                        const std::string& clientName, int connectTimeoutMs, int matchTimeoutMs,
                        const std::atomic<bool>* cancel, std::string* err, int* errCode, const std::string& connToken) {
  if (err) err->clear();
  if (errCode) *errCode = 0;
  cancelled_.store(false);
  {
    std::lock_guard<std::mutex> lock(mu_);
    sock_.Close();
    joinId_.clear();
    lastErrCode_ = 0;
    attemptsUsed_ = 0;
    peer_ = host + ":" + std::to_string(port);
    state_ = RelayState::kConnecting;
  }

  if (cancel && cancel->load()) {
    SetError(kRelayErrCancelled);
    if (err) *err = "已取消";
    if (errCode) *errCode = kRelayErrCancelled;
    SetState(RelayState::kFailed);
    return false;
  }

  const ULONGLONG started = ::GetTickCount64();
  rdp::Logger::Instance().Info("relay.connecting",
                               rdp::Fields().Add("peer", host + ":" + std::to_string(port)).str());

  rdp::RelayTransport transport;
  {
    std::lock_guard<std::mutex> lock(mu_);
    transport = transport_;
  }
  rdp::NetError ne;
  rdp::Socket s;
  if (!rdp::ConnectRelaySocket(host, port, transport, connectTimeoutMs, &s, &ne)) {
    SetError(kRelayErrConnectFailed);
    SetState(RelayState::kFailed);
    rdp::Logger::Instance().Error(
        "relay.error", rdp::Fields().Add("code", Num(kRelayErrConnectFailed))
                           .Add("name", "CONNECT_FAILED")
                           .Add("wsa", Num(ne.code))
                           .Add("detail", ne.text)
                           .str());
    if (err) *err = ne.text;
    if (errCode) *errCode = kRelayErrConnectFailed;
    return false;
  }

  const std::string conn = connToken.empty() ? rdp::proto::BuildConn(key, clientName)
                                              : rdp::proto::BuildConnWithToken(key, clientName, connToken);
  {
    std::lock_guard<std::mutex> lock(mu_);
    sock_ = std::move(s);
  }
  if (!rdp::SendAll(sock_, conn.data(), conn.size(), connectTimeoutMs, &ne)) {
    SetError(kRelayErrConnectFailed);
    SetState(RelayState::kFailed);
    rdp::Logger::Instance().Error("relay.error", rdp::Fields().Add("code", Num(kRelayErrConnectFailed))
                                                    .Add("name", "SEND_CONN")
                                                    .Add("wsa", Num(ne.code))
                                                    .Add("detail", ne.text)
                                                    .str());
    if (err) *err = "发送 CONN 失败: " + ne.text;
    if (errCode) *errCode = kRelayErrConnectFailed;
    Close();
    return false;
  }
  rdp::Logger::Instance().Info("relay.sent_conn",
                               rdp::Fields().Add("peer", peer()).Add("client", clientName).str());

  if (!ReadUntilMatched(matchTimeoutMs, cancel, err, errCode)) {
    Close();
    return false;
  }

  rdp::Logger::Instance().Info(
      "relay.connected",
      rdp::Fields().Add("peer", peer()).Add("join", joinId()).Add("dur_ms", ::GetTickCount64() - started).str());
  return true;
}

bool RelayLink::ReadUntilMatched(int matchTimeoutMs, const std::atomic<bool>* cancel, std::string* err,
                                 int* errCode) {
  const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(matchTimeoutMs > 0 ? matchTimeoutMs : 0);
  std::string expectedJoin;
  SetState(RelayState::kConnecting);

  for (;;) {
    if (cancel && cancel->load()) {
      SetError(kRelayErrCancelled);
      SetState(RelayState::kFailed);
      if (err) *err = "已取消";
      if (errCode) *errCode = kRelayErrCancelled;
      return false;
    }
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      SetError(kRelayErrTimeout);
      SetState(RelayState::kFailed);
      rdp::Logger::Instance().Error("relay.error",
                                    rdp::Fields().Add("code", Num(kRelayErrTimeout)).Add("name", "LOCAL_TIMEOUT").str());
      if (err) *err = "等待 MATCH 超时";
      if (errCode) *errCode = kRelayErrTimeout;
      return false;
    }
    int slice = static_cast<int>(deadline - now);
    if (slice > 1000) slice = 1000;  // bounded so cancellation is responsive

    std::string line;
    rdp::NetError ne;
    const rdp::IoResult r = rdp::ReadLine(sock_, &line, rdp::proto::kMaxLineBytes, slice, &ne);
    if (r == rdp::IoResult::kTimeout) continue;
    if (r == rdp::IoResult::kEof) {
      SetError(kRelayErrClosed);
      SetState(RelayState::kFailed);
      rdp::Logger::Instance().Warn("relay.error",
                                   rdp::Fields().Add("code", Num(kRelayErrClosed)).Add("name", "EOF").str());
      if (err) *err = "中继在配对完成前关闭了连接";
      if (errCode) *errCode = kRelayErrClosed;
      return false;
    }
    if (r != rdp::IoResult::kOk) {
      SetError(kRelayErrProtocol);
      SetState(RelayState::kFailed);
      rdp::Logger::Instance().Error("relay.error", rdp::Fields().Add("code", Num(kRelayErrProtocol))
                                                      .Add("name", "READ")
                                                      .Add("wsa", Num(ne.code))
                                                      .Add("detail", ne.text)
                                                      .str());
      if (err) *err = "读取中继响应失败: " + ne.text;
      if (errCode) *errCode = kRelayErrProtocol;
      return false;
    }

    rdp::proto::Message msg;
    rdp::proto::Err perr = rdp::proto::Err::kNone;
    std::string detail;
    if (!rdp::proto::ParseMessage(line, &msg, &perr, &detail)) {
      const int code = (perr == rdp::proto::Err::kBadVersion) ? 1001 : kRelayErrProtocol;
      SetError(code);
      SetState(RelayState::kFailed);
      rdp::Logger::Instance().Error("relay.error", rdp::Fields().Add("code", Num(code))
                                                      .Add("name", rdp::proto::ErrName(perr))
                                                      .Add("detail", detail)
                                                      .str());
      if (err) *err = std::string("中继响应非法（") + rdp::proto::ErrName(perr) + "）: " + detail;
      if (errCode) *errCode = code;
      return false;
    }

    if (msg.type == "WAIT") {
      if (msg.ArgCount() != 2 || !rdp::proto::ValidHexId(msg.Arg(0), 16)) {
        SetError(kRelayErrProtocol);
        SetState(RelayState::kFailed);
        if (err) *err = "WAIT 行字段非法";
        if (errCode) *errCode = kRelayErrProtocol;
        return false;
      }
      uint64_t waitSec = 0;
      if (!rdp::proto::ValidDecimal(msg.Arg(1), 5, &waitSec)) {
        SetError(kRelayErrProtocol);
        SetState(RelayState::kFailed);
        if (err) *err = "WAIT 超时字段非法";
        if (errCode) *errCode = kRelayErrProtocol;
        return false;
      }
      {
        std::lock_guard<std::mutex> lock(mu_);
        joinId_ = msg.Arg(0);
        state_ = RelayState::kWaiting;
      }
      expectedJoin = msg.Arg(0);
      rdp::Logger::Instance().Info("relay.waiting", rdp::Fields().Add("join", expectedJoin)
                                                        .Add("peer", peer())
                                                        .Add("wait_s", waitSec)
                                                        .str());
      EmitProgress(RelayState::kWaiting, 0, 0, expectedJoin);
      continue;
    }

    if (msg.type == "MATCH") {
      if (msg.ArgCount() != 1 || !rdp::proto::ValidHexId(msg.Arg(0), 16)) {
        SetError(kRelayErrProtocol);
        SetState(RelayState::kFailed);
        if (err) *err = "MATCH 行字段非法";
        if (errCode) *errCode = kRelayErrProtocol;
        return false;
      }
      if (!expectedJoin.empty() && msg.Arg(0) != expectedJoin) {
        SetError(kRelayErrProtocol);
        SetState(RelayState::kFailed);
        rdp::Logger::Instance().Error("relay.error", rdp::Fields().Add("code", Num(kRelayErrProtocol))
                                                        .Add("name", "JOIN_MISMATCH")
                                                        .Add("expected", expectedJoin)
                                                        .Add("got", msg.Arg(0))
                                                        .str());
        if (err) *err = "MATCH joinID 与 WAIT 不一致";
        if (errCode) *errCode = kRelayErrProtocol;
        return false;
      }
      {
        std::lock_guard<std::mutex> lock(mu_);
        joinId_ = msg.Arg(0);
        state_ = RelayState::kMatched;
      }
      return true;
    }

    if (msg.type == "ERR") {
      int code = kRelayErrProtocol;
      uint64_t parsed = 0;
      if (msg.ArgCount() >= 1 && rdp::proto::ValidDecimal(msg.Arg(0), 5, &parsed)) {
        code = static_cast<int>(parsed);
      }
      const std::string text = (msg.ArgCount() >= 2) ? msg.Arg(1) : std::string();
      SetError(code);
      SetState(RelayState::kFailed);
      rdp::Logger::Instance().Error("relay.error", rdp::Fields().Add("code", Num(code))
                                                      .Add("name", RelayErrorName(code))
                                                      .Add("detail", text)
                                                      .str());
      if (err) *err = std::string(RelayErrorName(code)) + ": " + text;
      if (errCode) *errCode = code;
      return false;
    }

    // Unknown message types are ignored on purpose (PROTOCOL §5 / §13).
    rdp::Logger::Instance().Debug("relay.ignore", rdp::Fields().Add("type", msg.type).str());
  }
}

bool RelayLink::ConnectWithRetry(const std::string& host, uint16_t port, const std::string& key,
                                 const std::string& clientName, int attempts, int connectTimeoutMs,
                                 int matchTimeoutMs, const std::atomic<bool>* cancel,
                                 const std::function<void(const RelayProgress&)>& onProgress, std::string* err,
                                  int* errCode, const std::string& connToken) {
  if (attempts < 1) attempts = 1;
  if (err) err->clear();
  if (errCode) *errCode = 0;
  cancelled_.store(false);
  progress_ = onProgress;
  maxAttempts_ = attempts;
  struct ProgressReset {
    std::function<void(const RelayProgress&)>* slot;
    ~ProgressReset() { *slot = nullptr; }
  } progressReset{&progress_};

  for (int attempt = 1; attempt <= attempts; ++attempt) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      attemptsUsed_ = attempt;
    }
    if (cancel && cancel->load()) {
      if (err) *err = "已取消";
      if (errCode) *errCode = kRelayErrCancelled;
      SetError(kRelayErrCancelled);
      return false;
    }

    RelayProgress progress;
    progress.state = RelayState::kConnecting;
    progress.attempt = attempt;
    progress.maxAttempts = attempts;
    if (onProgress) onProgress(progress);

    int code = 0;
    std::string local;
    if (Connect(host, port, key, clientName, connectTimeoutMs, matchTimeoutMs, cancel, &local, &code, connToken)) {
      RelayProgress done;
      done.state = RelayState::kMatched;
      done.attempt = attempt;
      done.maxAttempts = attempts;
      done.detail = joinId();
      if (onProgress) onProgress(done);
      return true;
    }
    if (cancel && cancel->load()) code = kRelayErrCancelled;

    if (err) *err = local;
    if (errCode) *errCode = code;

    const bool retry = (attempt < attempts) && IsRetryable(code) && !(cancel && cancel->load());
    if (!retry) return false;

    RelayProgress retryProgress;
    retryProgress.state = RelayState::kFailed;
    retryProgress.attempt = attempt;
    retryProgress.maxAttempts = attempts;
    retryProgress.errorCode = code;
    retryProgress.retryInMs = BackoffMs(attempt - 1);
    if (onProgress) onProgress(retryProgress);

    if (!SleepCancellable(retryProgress.retryInMs, cancel)) {
      if (err) *err = "已取消";
      if (errCode) *errCode = kRelayErrCancelled;
      SetError(kRelayErrCancelled);
      return false;
    }
  }
  return false;
}

}  // namespace rdpc

namespace {

bool IsLowerHex(const std::string& s, size_t n) {
  if (s.size() != n) return false;
  for (char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

bool IsKeyCharset(const std::string& s) {
  if (s.size() < 8 || s.size() > 64) return false;
  for (char c : s) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

bool IsPlainName(const std::string& s) {
  if (s.empty() || s.size() > 64) return false;
  for (unsigned char c : s) {
    if (c < 0x20 || c == 0x7f) return false;
  }
  return true;
}

std::vector<std::string> SplitSpace(const std::string& line) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : line) {
    if (c == ' ' || c == '\t') {
      if (!cur.empty()) { out.push_back(cur); cur.clear(); }
    } else if (c != '\r' && c != '\n') {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

}  // namespace

bool ValidConnToken(const std::string& token) { return IsLowerHex(token, 32); }

bool EncodeAsk(const std::string& targetKey, const std::string& askerName, std::string* out, std::string* err) {
  if (!IsKeyCharset(targetKey)) {
    if (err) *err = "target key must be 8..64 chars of [A-Za-z0-9_-]";
    return false;
  }
  if (!IsPlainName(askerName)) {
    if (err) *err = "name must be 1..64 printable characters";
    return false;
  }
  if (out) *out = "ASK 1 " + targetKey + " " + askerName + "\r\n";
  if (err) err->clear();
  return true;
}

bool ParseAsk(const std::string& line, AskLine* out, std::string* err) {
  auto fail = [&](const char* why) {
    if (err) *err = why;
    return false;
  };
  const std::vector<std::string> f = SplitSpace(line);
  if (out) *out = AskLine{};
  if (f.size() < 2) return fail("missing version");
  if (f[1] != "1") return fail("bad version");
  if (f[0] == "ASKED") {
    if (f.size() != 3 || !IsLowerHex(f[2], 16)) return fail("ASKED fields");
    if (out) { out->kind = AskKind::kAsked; out->askId = f[2]; }
    if (err) err->clear();
    return true;
  }
  if (f[0] == "ASKREQ") {
    if (f.size() != 5 || !IsLowerHex(f[2], 16) || !IsKeyCharset(f[3]) || !IsPlainName(f[4]))
      return fail("ASKREQ fields");
    if (out) { out->kind = AskKind::kAskReq; out->askId = f[2]; out->askerKey = f[3]; out->askerName = f[4]; }
    if (err) err->clear();
    return true;
  }
  if (f[0] == "ASKRSP") {
    if (f.size() != 4 && f.size() != 5) return fail("ASKRSP fields");
    if (!IsLowerHex(f[2], 16)) return fail("ASKRSP ask id");
    const std::string& d = f[3];
    if (d != "accept" && d != "deny" && d != "expired") return fail("ASKRSP decision");
    std::string token;
    if (f.size() == 5) {
      const std::string prefix = "conn=";
      if (f[4].compare(0, prefix.size(), prefix) != 0) return fail("ASKRSP token field");
      token = f[4].substr(prefix.size());
      if (!ValidConnToken(token)) return fail("ASKRSP token syntax");
      if (d != "accept") return fail("token on non-accept response");
    }
    if (out) { out->kind = AskKind::kAskRsp; out->askId = f[2]; out->decision = d; out->connToken = token; }
    if (err) err->clear();
    return true;
  }
  return fail("unknown ask kind");
}


namespace rdpc {



void AskChannel::SetSender(Sender sender) { sender_ = std::move(sender); }

void AskChannel::SetHandler(Handler handler) { handler_ = std::move(handler); }

void AskChannel::Clear() {
  sender_ = nullptr;
  handler_ = nullptr;
}

void AskChannel::OnLine(const std::string& line) {
  AskLine parsed;
  std::string perr;
  if (!ParseAsk(line, &parsed, &perr)) return;
  if (!handler_) return;
  AskEvent ev;
  ev.kind = parsed.kind;
  ev.askId = parsed.askId;
  ev.askerKey = parsed.askerKey;
  ev.askerName = parsed.askerName;
  ev.decision = parsed.decision;
  ev.connToken = parsed.connToken;
  handler_(ev);
}

bool AskChannel::SendAsk(const std::string& targetKey, std::string* err) {
  if (!sender_) {
    if (err) *err = "ask: no control connection";
    return false;
  }
  std::string line;
  if (!EncodeAsk(targetKey, askName_.empty() ? std::string("device") : askName_, &line, err)) return false;
  if (!sender_(line)) {
    if (err) *err = "ask: send failed";
    return false;
  }
  rdp::Logger::Instance().Info("ask_channel.ask_sent",
      rdp::Fields().Add("target_len", static_cast<long long>(targetKey.size())
      ).str());
  if (err) err->clear();
  return true;
}

bool AskChannel::SendRsp(const std::string& askId, const std::string& decision, std::string* err) {
  if (!sender_) {
    if (err) *err = "ask: no control connection";
    return false;
  }
  if (decision != "accept" && decision != "deny") {
    if (err) *err = "ask: bad decision";
    return false;
  }
  const std::string line = "ASKRSP 1 " + askId + " " + decision + "\r\n";
  if (!sender_(line)) {
    if (err) *err = "ask: rsp send failed";
    return false;
  }
  if (err) err->clear();
  return true;
}

}  // namespace rdpc













