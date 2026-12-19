#include "rdp_client/client_session.h"

#include "rdp/log.h"
#include "rdp/utf.h"
#include "rdp_client/invite_reader.h"
#include "rdp_client/util.h"

namespace rdpc {

ClientSession::ClientSession(const SessionParams& params, EventQueue* queue, HWND notifyWnd)
    : params_(params), queue_(queue), wnd_(notifyWnd) {
  doneEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

ClientSession::~ClientSession() {
  RequestStop();
  if (thread_.joinable()) thread_.join();
  if (doneEvent_) {
    ::CloseHandle(doneEvent_);
    doneEvent_ = nullptr;
  }
}

bool ClientSession::Start() {
  if (running_.load() || thread_.joinable()) return false;
  stop_.store(false);
  running_.store(true);
  if (doneEvent_) ::ResetEvent(doneEvent_);
  thread_ = std::thread([this]() { Run(); });
  return true;
}

void ClientSession::RequestStop() {
  stop_.store(true);
  relay_.Cancel();
  proxy_.Interrupt();
}

bool ClientSession::WaitDone(int timeoutMs) {
  if (!doneEvent_) return !running_.load();
  return ::WaitForSingleObject(doneEvent_, timeoutMs < 0 ? 0 : static_cast<DWORD>(timeoutMs)) == WAIT_OBJECT_0;
}

void ClientSession::Join() {
  if (thread_.joinable()) thread_.join();
}

void ClientSession::Detach() {
  if (thread_.joinable()) thread_.detach();
}

void ClientSession::Post(const UiEvent& ev) {
  if (queue_) queue_->Push(ev);
  if (wnd_) ::PostMessageW(wnd_, WM_APP_EVENT, 0, 0);
}

void ClientSession::PostState(ClientState state, const std::string& detail) {
  Post(UiEvent::State(state, detail));
}

void ClientSession::PostLog(int level, const std::string& text) {
  Post(UiEvent::Log(level, text));
}

void ClientSession::Run() {
  struct FinishGuard {
    ClientSession* self;
    ~FinishGuard() {
      self->relay_.Close();
      self->proxy_.Stop();
      self->running_.store(false);
      if (self->doneEvent_) ::SetEvent(self->doneEvent_);
    }
  } guard{this};

  const std::string endpoint = params_.relayHost + ":" + std::to_string(params_.relayPort);
  PostState(ClientState::kConnecting, "正在连接中继 " + endpoint);
  PostLog(2, "开始连接中继 " + endpoint + "（被控端名称: " + params_.clientName + "）");

  auto onProgress = [this](const RelayProgress& p) {
    switch (p.state) {
      case RelayState::kConnecting:
        PostLog(2, "中继: 正在连接（第 " + std::to_string(p.attempt) + "/" + std::to_string(p.maxAttempts) +
                        " 次）");
        break;
      case RelayState::kWaiting:
        PostState(ClientState::kWaiting, "已受理，等待被控端开槽");
        PostLog(2, "中继: 已受理（join=" + p.detail + "），等待被控端…");
        break;
      case RelayState::kMatched:
        PostState(ClientState::kMatched, "已与被控端配对");
        PostLog(2, "中继: 与被控端配对成功");
        break;
      case RelayState::kFailed:
        if (p.retryInMs > 0) {
          PostLog(3, "中继: " + rdp::ToUtf8(RelayErrorText(p.errorCode)) + "；" +
                          std::to_string(p.retryInMs / 1000) + "s 后重试（第 " +
                          std::to_string(p.attempt + 1) + "/" + std::to_string(p.maxAttempts) + " 次）");
          PostState(ClientState::kWaiting, "等待重试");
        } else {
          PostLog(4, "中继: " + rdp::ToUtf8(RelayErrorText(p.errorCode)));
        }
        break;
      default:
        break;
    }
  };

  int errCode = 0;
  std::string err;
  relay_.SetTransport(params_.relayTransport);
  const bool connected =
      relay_.ConnectWithRetry(params_.relayHost, params_.relayPort, params_.key, params_.clientName,
                              params_.maxAttempts, params_.connectTimeoutMs, params_.matchTimeoutMs, &stop_,
                              onProgress, &err, &errCode, params_.connToken);
  if (!connected) {
    if (stop_.load()) {
      PostLog(2, "连接已取消");
      PostState(ClientState::kDisconnected, "已取消");
      return;
    }
    const std::string message = "连接中继失败: " + err + "（" + std::to_string(errCode) + " " +
                                RelayErrorName(errCode) + "）";
    PostLog(4, message);
    PostState(ClientState::kError, rdp::ToUtf8(RelayErrorText(errCode)));
    return;
  }

  PostLog(2, "中继配对完成，join=" + relay_.joinId());

  // INVITE prelude -> structured parse. The listener is created afterwards with
  // one of the ports declared by the invitation: the RDP sharing ticket is
  // expected to reference the advertised endpoint, so the loopback rewrite
  // reuses a declared port instead of an unrelated ephemeral one.
  rdp::Socket* data = relay_.data();
  if (!data) {
    PostLog(4, "中继数据通道无效");
    PostState(ClientState::kError, "中继数据通道无效");
    return;
  }
  InviteReader::Result parsed;
  if (!InviteReader::ReadAndParse(*data, params_.inviteTimeoutMs, &parsed, &err)) {
    if (stop_.load()) {
      PostLog(2, "读取 invitation 已取消");
      PostState(ClientState::kDisconnected, "已取消");
      return;
    }
    PostLog(4, "读取 invitation 失败: " + err);
    PostState(ClientState::kError, "invitation 读取失败: " + err);
    return;
  }

  // Fix (lead request): prefer the ports declared by the invitation, and bind a
  // real local IPv4 instead of loopback: RDPViewer does not dial 127.0.0.1 (the
  // reference RDP sharing proxy rewrites the invitation to the client's LAN IP,
  // and P0-06 e2e showed the viewer aborting a 127.0.0.1 session after ~1.5s).
  const std::string localIpv4 = PickLocalIPv4(params_.relayHost);
  rdp::Logger::Instance().Info("local.ipv4", rdp::Fields().Add("ip", localIpv4)
                                                  .Add("relay", params_.relayHost)
                                                  .str());
  // Selection rule shared with the Server (local_endpoint.cpp): the endpoint is
  // the FIRST <L> whose address is an IPv4 address, not loopback and not
  // link-local. Both sides must agree, because the Viewer ticket references the
  // advertised port: if the Server dials 192.168.254.1:54831 and we rewrite the
  // invitation to :54828, the RDP layer resets the session (~5s).
  auto isIpv4 = [](const std::string& s) {
    if (s.empty() || s.find(':') != std::string::npos) return false;
    int parts = 0;
    unsigned value = 0;
    int digits = 0;
    for (size_t i = 0; i <= s.size(); ++i) {
      const char c = (i == s.size()) ? '.' : s[i];
      if (c == '.') {
        if (digits == 0 || value > 255) return false;
        ++parts;
        value = 0;
        digits = 0;
      } else if (c >= '0' && c <= '9') {
        value = value * 10 + static_cast<unsigned>(c - '0');
        ++digits;
        if (digits > 3) return false;
      } else {
        return false;
      }
    }
    return parts == 4;
  };

  const std::vector<rdp::InviteEndpoint>& endpoints = parsed.invitation.Endpoints();
  int chosenPort = 0;
  int chosenIndex = -1;
  for (size_t i = 0; i < endpoints.size(); ++i) {
    const std::string& addr = endpoints[i].address;
    if (!isIpv4(addr)) continue;
    if (addr.rfind("127.", 0) == 0) continue;
    if (addr.rfind("169.254.", 0) == 0) continue;
    chosenPort = endpoints[i].port;
    chosenIndex = static_cast<int>(i);
    break;
  }
  if (chosenPort == 0) {
    // Degenerate invitation (IPv6 only): fall back to the first IPv4, then <L>[0].
    for (size_t i = 0; i < endpoints.size(); ++i) {
      if (isIpv4(endpoints[i].address)) {
        chosenPort = endpoints[i].port;
        chosenIndex = static_cast<int>(i);
        break;
      }
    }
    if (chosenPort == 0 && !endpoints.empty()) {
      chosenPort = endpoints[0].port;
      chosenIndex = 0;
    }
  }

  std::string proxyErr;
  bool fallbackEphemeral = false;
  if (chosenPort < 1 || chosenPort > 65535 ||
      !proxy_.ListenOn(localIpv4, static_cast<uint16_t>(chosenPort), &proxyErr)) {
    fallbackEphemeral = true;
    if (!proxy_.ListenOn(localIpv4, 0, &proxyErr)) {
      PostLog(4, "本地代理监听失败: " + proxyErr);
      PostState(ClientState::kError, "本地代理监听失败");
      relay_.Close();
      return;
    }
    chosenPort = proxy_.port();
  }
  proxyPort_.store(chosenPort);
  rdp::Logger::Instance().Info(
      "invite.rewrite.port",
      rdp::Fields().Add("port", Num(chosenPort))
          .Add("fallback_ephemeral", fallbackEphemeral ? "1" : "0")
          .Add("endpoint_index", Num(chosenIndex))
          .Add("declared_ports", Num(static_cast<long long>(endpoints.size())))
          .Add("endpoint", chosenIndex >= 0 ? endpoints[static_cast<size_t>(chosenIndex)].address : "-")
          .Add("bind", localIpv4 + ":" + Num(chosenPort))
          .str());
  PostState(ClientState::kInviteReady,
            "本地代理 " + proxy_.listenerName() + " 已就绪，等待 invitation");
  PostLog(2, "本地代理: " + proxy_.listenerName() +
                (fallbackEphemeral ? "（端口被占用，使用系统分配端口）"
                                   : "（沿用 invitation 第一个 IPv4 端点的端口）"));

  InviteReader::Result invite;
  if (!InviteReader::Rewrite(parsed, localIpv4, chosenPort, &invite, &err)) {
    if (stop_.load()) {
      PostLog(2, "改写 invitation 已取消");
      PostState(ClientState::kDisconnected, "已取消");
      return;
    }
    PostLog(4, "回环改写 invitation 失败: " + err);
    PostState(ClientState::kError, "invitation 改写失败: " + err);
    return;
  }
  PostLog(2, "invitation 解析成功（端点 " + std::to_string(invite.endpointCount) + " 个，已改写为回环）");

  // Hand the relay socket to the proxy and let the viewer connect.
  if (!proxy_.Start(relay_.TakeData(), params_.acceptTimeoutMs, &proxyErr)) {
    PostLog(4, "本地代理启动失败: " + proxyErr);
    PostState(ClientState::kError, "本地代理启动失败");
    return;
  }

  Post(UiEvent::ViewerConnect(invite.rewritten));
  PostLog(2, "正在启动查看器并连接本地回环代理…");
  PostState(ClientState::kStreaming, "隧道已建立，正在连接查看器");

  // Wait for the tunnel to end (or a stop request). WaitForEnd uses an event so
  // the loop costs nothing while the pump runs.
  while (!stop_.load() && !proxy_.WaitForEnd(200)) {
  }

  const ProxyStats st = proxy_.stats();
  std::string summary = "accepted=" + std::string(st.accepted ? "1" : "0") +
                        " up=" + NumU(st.up) + " down=" + NumU(st.down) +
                        " peer=" + (st.peer.empty() ? std::string("-") : st.peer);
  if (!st.accepted) summary += "（查看器未连接本地代理）";
  Post(UiEvent::ProxyEnd(summary));
  PostLog(st.accepted ? 2 : 3, "隧道结束: " + summary);

  if (!stop_.load()) {
    Post(UiEvent::ViewerDisconnect());
    PostState(ClientState::kDisconnected, "连接已断开（" + summary + "）");
  }
}

}  // namespace rdpc

