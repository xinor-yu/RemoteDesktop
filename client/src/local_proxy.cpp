#include "rdp_client/local_proxy.h"

#include "rdp/log.h"
#include "rdp_client/util.h"

namespace rdpc {

LocalProxy::LocalProxy() { endEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr); }

LocalProxy::~LocalProxy() {
  Stop();
  if (endEvent_) {
    ::CloseHandle(endEvent_);
    endEvent_ = nullptr;
  }
}

bool LocalProxy::Listen(std::string* err) { return ListenOn("127.0.0.1", 0, err); }

bool LocalProxy::ListenOn(const std::string& bindAddr, uint16_t requestedPort, std::string* err) {
  if (listener_.valid()) {
    if (err) *err = "本地监听已启动";
    return true;
  }
  rdp::NetError ne;
  if (!rdp::ListenTcp(bindAddr, requestedPort, 4, &listener_, &ne)) {
    rdp::Logger::Instance().Warn("proxy.bind_error", rdp::Fields().Add("requested", Num(requestedPort))
                                                         .Add("bind", bindAddr)
                                                         .Add("wsa", Num(ne.code))
                                                         .Add("detail", ne.text)
                                                         .str());
    if (err) *err = "本地监听失败: " + ne.text;
    return false;
  }
  bindAddr_ = bindAddr;
  port_ = static_cast<int>(listener_.LocalPort());
  const bool fallback = (requestedPort == 0);
  rdp::Logger::Instance().Info("proxy.bind", rdp::Fields().Add("port", Num(port_))
                                                .Add("requested", Num(requestedPort))
                                                .Add("fallback", fallback ? "1" : "0")
                                                .Add("bind", listenerName())
                                                .str());
  // Contract event (API_CONTRACTS §5) kept as well, with the same information.
  rdp::Logger::Instance().Info("proxy.listen", rdp::Fields().Add("bind", listenerName()).str());
  if (port_ <= 0) {
    if (err) *err = "本地监听未分配端口";
    return false;
  }
  return true;
}

std::string LocalProxy::listenerName() const {
  return bindAddr_ + ":" + std::to_string(port_);
}

bool LocalProxy::Start(rdp::Socket relay, int acceptTimeoutMs, std::string* err) {
  if (started_.load()) {
    if (err) *err = "本地代理已在运行";
    return false;
  }
  if (!listener_.valid()) {
    if (err) *err = "本地代理尚未监听";
    return false;
  }
  if (!relay.valid()) {
    if (err) *err = "中继数据通道无效";
    return false;
  }
  relay_ = std::move(relay);
  {
    std::lock_guard<std::mutex> lock(mu_);
    relayRaw_ = relay_.get();
    stats_ = ProxyStats();
  }
  stop_.store(false);
  interrupted_.store(false);
  finished_.store(false);
  running_.store(true);
  started_.store(true);
  if (endEvent_) ::ResetEvent(endEvent_);
  thread_ = std::thread([this, acceptTimeoutMs]() { Run(acceptTimeoutMs); });
  return true;
}

void LocalProxy::Run(int acceptTimeoutMs) {
  rdp::NetError ne;
  const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(acceptTimeoutMs > 0 ? acceptTimeoutMs : 0);

  rdp::Socket accepted;
  bool got = false;
  while (!stop_.load() && !interrupted_.load()) {
    if (::GetTickCount64() >= deadline) {
      ne.Set(WSAETIMEDOUT, "accept viewer");
      break;
    }
    rdp::Socket tmp;
    if (rdp::AcceptSocket(listener_, 250, &tmp, &ne)) {
      accepted = std::move(tmp);
      got = true;
      break;
    }
    if (ne.code != WSAETIMEDOUT) break;  // listener error (closed / select failure)
  }

  if (!got) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      stats_.accepted = false;
      relayRaw_ = INVALID_SOCKET;
    }
    rdp::Logger::Instance().Warn("proxy.error",
                                 rdp::Fields().Add("stage", "accept")
                                     .Add("wsa", Num(ne.code))
                                     .Add("detail", ne.text)
                                     .Add("bind", listenerName())
                                     .str());
    Finish();
    return;
  }

  std::string peerName;
  {
    std::lock_guard<std::mutex> lock(mu_);
    peer_ = std::move(accepted);
    peerRaw_ = peer_.get();
    stats_.accepted = true;
    peerName = peer_.PeerAddress();
    stats_.peer = peerName;
  }
  rdp::Logger::Instance().Info("proxy.accept", rdp::Fields().Add("peer", peerName).str());

  rdp::PumpStats ps;
  rdp::NetError pumpErr;
  const bool ok = rdp::PumpSockets(peer_, relay_, 2000, &ps, &pumpErr);
  {
    std::lock_guard<std::mutex> lock(mu_);
    stats_.pumpOk = ok;
    stats_.up = ps.aToB;
    stats_.down = ps.bToA;
    stats_.endViewer = static_cast<int>(ps.endA);
    stats_.endRelay = static_cast<int>(ps.endB);
    peerRaw_ = INVALID_SOCKET;
    relayRaw_ = INVALID_SOCKET;
  }
  rdp::Logger::Instance().Info("proxy.pump_end",
                               rdp::Fields().Add("ok", ok ? "1" : "0")
                                   .Add("up", NumU(ps.aToB))
                                   .Add("down", NumU(ps.bToA))
                                   .Add("end_viewer", Num(static_cast<long long>(ps.endA)))
                                   .Add("end_relay", Num(static_cast<long long>(ps.endB)))
                                   .Add("detail", pumpErr.text)
                                   .str());
  Finish();
}

void LocalProxy::Finish() {
  running_.store(false);
  finished_.store(true);
  if (endEvent_) ::SetEvent(endEvent_);
}

void LocalProxy::Interrupt() {
  interrupted_.store(true);
  SOCKET relay = INVALID_SOCKET;
  SOCKET peer = INVALID_SOCKET;
  {
    std::lock_guard<std::mutex> lock(mu_);
    relay = relayRaw_;
    peer = peerRaw_;
  }
  if (relay != INVALID_SOCKET) ::shutdown(relay, SD_BOTH);
  if (peer != INVALID_SOCKET) ::shutdown(peer, SD_BOTH);
}

bool LocalProxy::WaitForEnd(int timeoutMs) {
  if (finished_.load()) return true;
  if (!endEvent_) return true;
  const DWORD r = ::WaitForSingleObject(endEvent_, timeoutMs < 0 ? 0 : static_cast<DWORD>(timeoutMs));
  return r == WAIT_OBJECT_0;
}

void LocalProxy::Stop() {
  stop_.store(true);
  Interrupt();
  if (thread_.joinable()) thread_.join();
  listener_.Close();
  relay_.Close();
  peer_.Close();
  {
    std::lock_guard<std::mutex> lock(mu_);
    relayRaw_ = INVALID_SOCKET;
    peerRaw_ = INVALID_SOCKET;
  }
  started_.store(false);
  running_.store(false);
  if (!finished_.load()) Finish();
}

ProxyStats LocalProxy::stats() const {
  std::lock_guard<std::mutex> lock(mu_);
  return stats_;
}

bool LocalProxy::accepted() const {
  std::lock_guard<std::mutex> lock(mu_);
  return stats_.accepted;
}

}  // namespace rdpc
