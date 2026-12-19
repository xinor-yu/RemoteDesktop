#include "app.h"

#include <windows.h>

#include <cstdio>
#include <thread>
#include <utility>

#include "local_endpoint.h"
#include "rdp/invitation.h"
#include "rdp/log.h"
#include "rdp/net.h"
#include "rdp/utf.h"

namespace rdp {
namespace server {
namespace {

std::string EndpointText(const std::string& address, uint16_t port) {
  return address + ":" + std::to_string(port);
}

// Turns a connect/register failure into something actionable. P1: a SYN dropped
// by a firewall or a HIPS leaves the UI at "正在注册中继…" with no error at all,
// which looks like a hang instead of a blocked port.
std::string RelayConnectHint(int code, const std::string& detail) {
  if (detail.find("鉴权阶段") != std::string::npos) {
    // Exactly what a plaintext client sees against a TLS-only relay: the relay
    // kills the TLS handshake and the client observes a close while waiting for
    // AUTHOK. Name the most likely cause first, then the rest.
    return "（中继在鉴权阶段直接断开：最常见是本端没有启用 TLS 而中继只监听 TLS —— 勾选"
           "“启用 TLS 加密”后重试；其次是 Token 被拒或链路被中间设备重置。已自动自检中继，结果见日志）";
  }
  if (detail.find("untrusted") != std::string::npos || detail.find("self-signed") != std::string::npos) {
    return "（中继用的是自签证书，本机没有填证书指纹：把中继的 SHA-256 指纹填进“证书指纹”栏）";
  }
  if (detail.find("TLS") != std::string::npos || detail.find("tls") != std::string::npos) {
    return "（TLS 握手失败：确认中继是否启用 TLS，以及本端 tls= 配置是否一致）";
  }
  switch (code) {
    case WSAECONNREFUSED:
      return "（端口没有监听：中继未启动，或地址/端口写错）";
    case WSAETIMEDOUT:
      // This is the controlled side dialling *out* to the relay: nothing at all
      // came back. If a browser/PowerShell on the same machine can still reach
      // the relay, the block is per-process (security software), not the network.
      return "（到中继的出站 TCP 不通：SYN 无应答。若同一台机器上 Test-NetConnection/浏览器"
             "能连上 relay.example.com:7443，则几乎可以确定是本机安全软件按进程拦截了 "
             "remotedesktop.exe 的出站 —— 请把该 exe 加入白名单；否则是网络/代理异常，或云"
             "服务器安全组未放行本机公网 IP）";
    case WSAEHOSTUNREACH:
    case WSAENETUNREACH:
      return "（网络不可达：检查中继地址与路由）";
    case 1002:  // BAD_MESSAGE
      return "（中继以 1002 BAD_MESSAGE 拒绝：注册报文不符合协议字符集 —— 设备名/设备 ID "
             "只能含 ASCII 的 [A-Za-z0-9_-]；中文设备名会被整条拒掉）";
    case 1003:  // INVALID_KEY
      return "（配对密钥非法：设备 ID 需 8~64 位 [A-Za-z0-9_-]，且不能为空）";
    case 1007:  // UNAUTHORIZED
      return "（鉴权失败：鉴权 Token 与服务端 -auth-token 不一致）";
    default:
      break;
  }
  if (detail.find("handshake timeout") != std::string::npos) {
    return "（TCP 已连上但 10 秒内没有收到中继的 OK/ERR：对端可能不是 relayd，或应答被安全软件拦截）";
  }
  if (detail.find("handshake read") != std::string::npos ||
      detail.find("eof") != std::string::npos ||
      detail.find("closed") != std::string::npos) {
    return "（连上后立刻被对端关闭：最常见的原因是 TLS 开关不匹配——中继只监听 TLS 时，"
           "本端不勾选“启用 TLS 加密”就会在握手阶段被静默断开）";
  }
  return std::string();
}

}  // namespace

ServerApp::ServerApp(UiSink* ui) : ui_(ui) {}

ServerApp::~ServerApp() { Shutdown(); }

// Answers "what does this relay actually accept?" without registering anything.
// The plaintext leg deliberately sends a wrong token: a real PROTO-1 relay still
// answers ERR 1007, which proves the listener speaks PROTO-1 without TLS, and the
// user's real token is never written to an unencrypted wire.
std::string ServerApp::DiagnoseRelay(const ServerConfig& cfg) {
  const std::string target = cfg.relay_host + ":" + std::to_string(cfg.relay_port);
  const bool hasToken = !cfg.relay_transport.authToken.empty();
  std::string tlsErr;
  {
    // Probe 1 is always the TLS leg, whatever the local config says: that is the
    // only way to answer "is the relay TLS or plaintext?".
    RelayTransport t;
    t.tls = true;
    t.tlsPin = cfg.relay_transport.tlsPin;
    t.authToken = cfg.relay_transport.authToken;
    Socket s;
    NetError e;
    if (ConnectRelaySocket(cfg.relay_host, cfg.relay_port, t, 3000, &s, &e)) {
      // Transport + token are fine. Now prove the relay accepts a well-formed REG:
      // this is the step that used to fail (and go completely unreported) when the
      // display name was non-ASCII.
      std::string line;
      NetError we;
      const std::string reg = "REG 1 RDP-DIAG-9F3A DIAG\r\n";
      bool regOk = SendAll(s, reg.data(), reg.size(), 3000, &we);
      if (regOk) {
        const IoResult rr = ReadLine(s, &line, 512, 3000, &we);
        regOk = (rr == IoResult::kOk) && line.rfind("OK ", 0) == 0;
      }
      if (regOk) {
        return target + " 是 TLS 监听" +
               (hasToken ? "，Token 校验通过，且能正常注册"
                         : "（本端未配置 Token），且能正常注册");
      }
      return target + " 的 TLS 与 Token 都正常，但注册报文被拒绝（" +
             (line.empty() ? std::string("没有回应") : line) +
             "）：设备名/设备 ID 必须只含 ASCII 的 [A-Za-z0-9_.-]";
    }
    tlsErr = e.text.empty() ? std::string("TLS 连接失败（无详细信息）") : e.text;
    if (e.code == WSAEACCES) {
      return target + " 是 TLS 监听，但 Token 被拒绝（1007 UNAUTHORIZED）：核对本机 Token "
                      "与服务端 -auth-token 是否一致";
    }
    if (tlsErr.find("non-TLS data") != std::string::npos) {
      return target + " 是明文监听（不接受 TLS）：请取消勾选“启用 TLS 加密”";
    }
    if (cfg.relay_transport.tlsPin.empty() &&
        (tlsErr.find("certificate") != std::string::npos || tlsErr.find("证书") != std::string::npos ||
         tlsErr.find("untrusted") != std::string::npos || tlsErr.find("self-signed") != std::string::npos)) {
      return target + " 的 TLS 证书未被本机信任：中继是自签证书，请把证书指纹填进“证书指纹”栏";
    }
    if (tlsErr.find("指纹") != std::string::npos ||
        tlsErr.find("pin mismatch") != std::string::npos) {
      return target + " 的证书指纹与本机填的不一致：请重新从中继复制证书指纹";
    }
  }
  {
    RelayTransport t;  // plaintext, deliberately invalid token
    t.tls = false;
    t.authToken = "rdp-diag-invalid-token";
    Socket s;
    NetError e;
    if (ConnectRelaySocket(cfg.relay_host, cfg.relay_port, t, 3000, &s, &e)) {
      return target + " 是明文监听且未配置 Token：请取消勾选“启用 TLS 加密”";
    }
    if (e.code == WSAEACCES) {
      return target + " 是明文监听且要求 Token：请取消勾选“启用 TLS 加密”，并核对 Token";
    }
    const std::string plainErr = e.text.empty() ? std::string("无应答") : e.text;
    return target + " 两种方式都连不上（连 TCP 层都没建立）：TLS={" + tlsErr + "}；明文={" +
           plainErr + "}。若同一台机器上 Test-NetConnection 能通而本程序不通，基本可以确定是"
           "本机安全软件按进程拦截了 remotedesktop.exe 的出站，请加入白名单";
  }
}

void ServerApp::StartRelayDiagnosis() {
  if (diag_running_.exchange(true)) return;
  ServerConfig cfg = cfg_;
  auto queue = queue_;
  auto life = life_;
  ServerApp* self = this;
  std::thread([queue, life, cfg, self]() {
    const std::string verdict = DiagnoseRelay(cfg);
    std::function<void()> task = [self, life, verdict]() {
      std::lock_guard<std::mutex> lifeLock(life->mu);
      if (!life->alive) return;
      self->diag_running_.store(false);
      self->Note("中继自检: " + verdict);
      Logger::Instance().Warn("relay.diagnosis", Fields().Add("verdict", verdict).str());
      if (self->stopping_) return;
      self->SetStatus("中继自检: " + verdict);
    };
    {
      std::lock_guard<std::mutex> lock(queue->mu);
      queue->tasks.push_back(std::move(task));
    }
    if (queue->wakeup) queue->wakeup();
  }).detach();
}

void ServerApp::PostToMain(std::function<void()> fn) {
  if (!fn) return;
  std::function<void()> wakeup;
  {
    std::lock_guard<std::mutex> lock(queue_->mu);
    queue_->tasks.push_back(std::move(fn));
    wakeup = queue_->wakeup;
  }
  if (wakeup) wakeup();
}

void ServerApp::RunPendingTasks() {
  SweepPendingJoins();
  std::deque<std::function<void()>> tasks;
  {
    std::lock_guard<std::mutex> lock(queue_->mu);
    tasks.swap(queue_->tasks);
  }
  for (auto& fn : tasks) {
    if (fn) fn();
  }
}

void ServerApp::SetStatus(const std::string& text) {
  status_ = text;
  Logger::Instance().Debug("app.status", Fields().Add("detail", text).str());
  if (ui_) ui_->OnStatus(text);
}

void ServerApp::Note(const std::string& text) {
  if (ui_) ui_->OnLogLine(text);
  Logger::Instance().Debug("app.note", Fields().Add("detail", text).str());
}

void ServerApp::FailStart(const std::string& why) {
  Logger::Instance().Error("app.start_failed", Fields().Add("detail", why).str());
  stopping_ = true;
  side_channel_ready_ = false;
  side_channel_.Stop();
  sharing_.Close();
  sharing_.Reset();
  running_ = false;
  starting_ = false;
  SetStatus("启动失败：" + why);
  if (ui_) {
    ui_->OnLogLine("ERROR 启动失败: " + why);
    ui_->OnStartFailed(why);
    ui_->OnAttendees(std::vector<AttendeeRowView>());
  }
}

bool ServerApp::Start(const ServerConfig& cfg, std::function<void()> wakeup, std::string* err) {
  if (running_.load() || starting_.exchange(true)) {
    if (err) *err = "server is already running";
    return false;
  }
  cfg_ = cfg;
  stopping_ = false;
  side_channel_ready_ = false;
  invitation_.clear();
  endpoint_address_.clear();
  endpoint_port_ = 0;
  {
    std::lock_guard<std::mutex> lock(queue_->mu);
    queue_->wakeup = std::move(wakeup);
  }

  std::string keyWhy;
  if (!ValidateKey(cfg_.key, &keyWhy)) {
    FailStart(keyWhy);
    if (err) *err = keyWhy;
    return false;
  }

  sharing_.SetHandlers(SharingManager::Handlers{
      [this](long id, const std::string& name, int level) {
        policy_.OnConnected(id, name, level);
        RefreshAttendees();
      },
      [this](long id) {
        policy_.OnDisconnected(id);
        RefreshAttendees();
      },
      [this](long id, int level) {
        policy_.OnUpdated(id, level);
        RefreshAttendees();
      },
      [this](long id, int level) {
        const uint64_t now = ::GetTickCount64();
        uint64_t expected = ask_auto_control_until_ms_.load();
        if (expected != 0 && now <= expected &&
            ask_auto_control_until_ms_.compare_exchange_strong(expected, 0)) {
          std::string gerr;
          if (policy_.Grant(id, &gerr)) {
            Logger::Instance().Info("attendee.control_auto_grant",
                                    Fields().Add("id", static_cast<long long>(id)).str());
            RefreshAttendees();
            return;
          }
        }
        policy_.OnControlRequest(id, NameOf(id), level);
        RefreshAttendees();
      },
      [this](const std::string& /*channel*/, const std::string& data, long attendee_id) {
        if (!side_channel_ready_) {
          Logger::Instance().Warn(
              "sc.denied",
              Fields().Add("why", "vc_unavailable").Add("attendee", static_cast<long long>(attendee_id)).str());
          return;
        }
        // Never send on the virtual channel from inside the COM event dispatch:
        // queue the frame and answer after returning to the message loop.
        PostToMain([this, data, attendee_id]() {
          side_channel_.OnFrame(data, attendee_id);
          DrainSideChannel();
        });
      },
      [this](long attendee_id) {
        Logger::Instance().Info("vc.bound", Fields().Add("attendee", static_cast<long long>(attendee_id)).str());
        std::string vcErr;
        if (!sharing_.GrantChannelAccess(attendee_id, &vcErr)) {
          Logger::Instance().Warn("vc.access_failed",
                                  Fields().Add("attendee", static_cast<long long>(attendee_id))
                                      .Add("detail", vcErr)
                                      .str());
        }
        if (ui_) ui_->OnLogLine("虚拟通道已绑定 attendee " + std::to_string(attendee_id));
      },
      [this](long hr, const std::string& message) {
        Logger::Instance().Error("sharing.error",
                                 Fields().AddHr("hr", hr).Add("detail", message).str());
        if (ui_) ui_->OnLogLine("共享会话错误: " + message);
      }});

  policy_.Configure(cfg_.control_policy,
                    [this](long id, int level, std::string* e) {
                      return sharing_.SetControlLevel(id, level, e);
                    },
                    AttendeePolicy::Handlers{
                        [this]() { RefreshAttendees(); },
                        [this](long id, const std::string& name) {
                          if (ui_) ui_->OnControlRequest(id, name);
                        },
                        [this](const std::string& text) { Note(text); }});

  SetStatus("正在创建 RDP 共享会话…");
  std::string work;
  if (!sharing_.Create(&work)) {
    if (err) *err = work;
    FailStart("创建共享会话失败：" + work);
    return false;
  }
  // Create the virtual channel BEFORE Open(): measured on Windows 11 26200 that
  // CreateVirtualChannel after Open() returns E_UNEXPECTED (0x8000FFFF).
  std::string vcError;
  bool vcOk = sharing_.EnsureVirtualChannel(&vcError);
  SetStatus("正在打开共享会话…");
  if (!sharing_.Open(&work)) {
    if (err) *err = work;
    FailStart("打开共享会话失败：" + work);
    return false;
  }
  if (!vcOk) vcOk = sharing_.EnsureVirtualChannel(&vcError);  // some builds need it after Open
  if (vcOk) vcOk = sharing_.ActivateVirtualChannel(&vcError);

  if (vcOk) {
    SideChannelServer::Settings sc;
    sc.scripts_dir = cfg_.scripts_dir_w;
    sc.download_dir = cfg_.download_dir_w;
    sc.max_download_bytes = cfg_.download_max_mb * 1024ull * 1024ull;
    sc.allow_hosts = cfg_.download_allow_hosts;
    side_channel_.Configure(sc);
    side_channel_.SetNotifyUi([this]() {
      if (ui_) ui_->OnScResponseReady();
    });
    side_channel_.Start();
    side_channel_ready_ = true;
    if (ui_) {
      ui_->OnVirtualChannelInfo("虚拟通道 RDPCMD 已就绪（命令/下载可用）");
    }
  } else {
    side_channel_ready_ = false;
    if (ui_) {
      ui_->OnVirtualChannelInfo("虚拟通道不可用：" + vcError +
                                "（命令/下载已禁用；不会把命令塞进 RDP 字节流）");
    }
    Note("虚拟通道创建失败，侧信道降级为不可用: " + vcError);
  }

  SetStatus("正在生成邀请…");
  if (!sharing_.CreateInvitation(cfg_.attendee_limit, cfg_.auth_group, &invitation_, &work)) {
    if (err) *err = work;
    FailStart("生成邀请失败：" + work);
    return false;
  }
  if (ui_) {
    ui_->OnInviteInfo("邀请已生成：len=" + std::to_string(invitation_.size()) +
                      " sha8=" + Sha8(invitation_));
  }
  // Full-screen sharing + 16bpp for low-latency mouse/frame response (<100ms on LAN).
  DesktopConfigResult desktop;
  std::string deskErr;
  if (!sharing_.ApplyDesktopSharing(::GetSystemMetrics(SM_CXSCREEN),
                                    ::GetSystemMetrics(SM_CYSCREEN), 16, &desktop, &deskErr)) {
    Note("桌面共享设置失败: " + deskErr);
  } else if (ui_) {
    ui_->OnLogLine("桌面共享: colorDepth " + std::to_string(desktop.color_depth_before) + " -> " +
                   std::to_string(desktop.color_depth_after) + " (rect " +
                   std::to_string(desktop.rect_after[0]) + "," +
                   std::to_string(desktop.rect_after[1]) + "," +
                   std::to_string(desktop.rect_after[2]) + "," +
                   std::to_string(desktop.rect_after[3]) + ")");
  }
  SetStatus("已生成邀请，正在探测本机 RDP 端点…");
  running_ = true;
  starting_ = false;
  StartProbe(invitation_);
  return true;
}

void ServerApp::StartProbe(const std::string& invitation) {
  auto queue = queue_;
  auto life = life_;
  ServerApp* self = this;
  std::thread([queue, life, invitation, self]() {
    Invitation inv;
    InviteError inviteErr = InviteError::kNone;
    std::string detail;
    const bool parsed = inv.Parse(invitation, &inviteErr, &detail);
    bool ok = false;
    EndpointChoice choice;
    std::string why;
    if (parsed) {
      Logger::Instance().Info(
          "invite.parsed",
          Fields().Add("len", static_cast<unsigned long long>(invitation.size()))
              .Add("sha8", Sha8(invitation))
              .Add("endpoints", static_cast<long long>(inv.EndpointCount()))
              .str());
      ok = ChooseLocalEndpoint(inv.Endpoints(), 1500, &choice, &why);
    } else {
      why = std::string("invitation parse failed: ") + InviteErrorName(inviteErr) + " " + detail;
      Logger::Instance().Error("invite.parsed",
                               Fields().Add("len", static_cast<unsigned long long>(invitation.size()))
                                   .Add("sha8", Sha8(invitation))
                                   .Add("error", InviteErrorName(inviteErr))
                                   .Add("detail", detail)
                                   .str());
    }
    std::function<void()> task = [self, life, ok, choice, why]() {
      std::lock_guard<std::mutex> lifeLock(life->mu);
      if (!life->alive) return;
      self->OnProbeDone(ok, choice.address, choice.port, why);
    };
    {
      std::lock_guard<std::mutex> lock(queue->mu);
      queue->tasks.push_back(std::move(task));
    }
    if (queue->wakeup) queue->wakeup();
  }).detach();
}

void ServerApp::OnProbeDone(bool ok, const std::string& address, uint16_t port,
                            const std::string& why) {
  if (stopping_ || !running_) return;
  if (!ok) {
    FailStart("本机 RDP 端点不可达：" + why);
    return;
  }
  endpoint_address_ = address;
  endpoint_port_ = port;
  Logger::Instance().Info("app.endpoint",
                          Fields().Add("endpoint", EndpointText(address, port)).str());
  SetStatus("本机端点 " + EndpointText(address, port) + "，正在注册中继…");
  StartRelay();
}

void ServerApp::StartRelay() {
  const std::string invitation = invitation_;
  const std::string address = endpoint_address_;
  const uint16_t port = endpoint_port_;
  RelayControl::Handlers handlers;
  handlers.registered = [this](const std::string& session, const std::string& /*token*/,
                               uint32_t /*ttl*/) {
    PostToMain([this, session]() {
      if (stopping_) return;
      SetStatus("已注册中继 session=" + session + "，等待主控连接…");
      Note("中继注册成功 session=" + session);
    });
  };
  handlers.join = [this, invitation, address, port](const std::string& id,
                                                    const std::string& name,
                                                    const std::string& ask_grant) {
    OnJoin(id, name, invitation, address, port, ask_grant);
  };
  handlers.error = [this](int code, const std::string& text) {
    PostToMain([this, code, text]() {
      if (stopping_) return;
      Note("中继错误 code=" + std::to_string(code) + " " + text);
    });
  };
  handlers.disconnected = [this](const std::string& reason) {
    PostToMain([this, reason]() {
      if (stopping_) return;
      SetStatus("中继连接断开（" + reason + "），退避重连中…");
      // Also log it: a drop right after REG (e.g. a plaintext client on a TLS-only
      // relay, or a security group that resets the flow) used to be status-only,
      // so the log pane stayed empty and the failure was invisible.
      Note("中继连接断开（" + reason + "），退避重连中…");
      // The relay drops this session's ASK table when the control channel dies,
      // so pending approval dialogs / waiting asks are now stale.
      if (ui_) ui_->OnRelayLost();
    });
  };
  handlers.connect_failed = [this](int code, const std::string& detail, int attempt,
                                   uint64_t elapsed_ms) {
    PostToMain([this, code, detail, attempt, elapsed_ms]() {
      if (stopping_) return;
      const std::string hint = RelayConnectHint(code, detail);
      // Status bar: host + the actionable hint (short). The raw driver text is
      // long and gets clipped by the label, so it stays in the log line below.
      SetStatus("无法连接中继 " + EndpointText(cfg_.relay_host, cfg_.relay_port) + "：" +
                (hint.empty() ? detail : hint) + "（第 " + std::to_string(attempt) +
                " 次尝试，已 " + std::to_string(elapsed_ms / 1000) + " 秒，退避重试中）");
      if (attempt == 1 || attempt % 5 == 0) {
        // Warn level on purpose: at the default "info" level this must still
        // reach server.log, because a blocked port leaves no other trace.
        Logger::Instance().Warn("relay.unreachable",
                                Fields().Add("code", static_cast<long long>(code))
                                    .Add("detail", detail)
                                    .Add("hint", hint)
                                    .Add("attempt", static_cast<long long>(attempt))
                                    .Add("elapsed_ms", static_cast<long long>(elapsed_ms))
                                    .str());
        Note("中继连接失败 code=" + std::to_string(code) + " detail=" + detail + hint +
             " attempt=" + std::to_string(attempt));
      }
      // First failure: probe the relay out-of-band and say what it really accepts.
      if (attempt == 1) StartRelayDiagnosis();
    });
  };
  handlers.fatal = [this](int code, const std::string& detail) {
    PostToMain([this, code, detail]() {
      if (stopping_) return;
      const std::string hint = RelayConnectHint(code, detail);
      Note("中继拒绝注册（不再重试）code=" + std::to_string(code) + " " + detail + hint);
      SetStatus("中继拒绝本机注册：" + (hint.empty() ? detail : hint) +
                "（已停止重试，修正后点“应用 Relay”）");
      StartRelayDiagnosis();
    });
  };
  handlers.state = [this](bool connected) {
    if (connected) return;
    // RelayControl reports state(false) twice per attempt (before connecting and
    // after the attempt ends); collapse those into one log line per attempt.
    const uint64_t now = ::GetTickCount64();
    const uint64_t prev = last_conn_note_ms_.exchange(now);
    if (now - prev < 500) return;
    // Surface every (re)connect attempt in the UI log: without this the pane went
    // silent for the whole connect timeout and looked like a hang.
    PostToMain([this]() {
      if (stopping_) return;
      Note("中继: 正在连接 " + EndpointText(cfg_.relay_host, cfg_.relay_port) +
           (cfg_.relay_transport.tls ? "（TLS）…" : "（明文）…"));
    });
  };
  relay_.SetHandlers(std::move(handlers));
  relay_.Start(cfg_.relay_host, cfg_.relay_port, cfg_.key, cfg_.server_name, cfg_.relay_transport);
  SetStatus("正在注册中继 " + cfg_.relay_host + ":" + std::to_string(cfg_.relay_port) + "…");
}

void ServerApp::OnJoin(const std::string& join_id, const std::string& client_name,
                       const std::string& invitation, const std::string& address, uint16_t port,
                       const std::string& ask_grant) {
  if (stopping_.load() || !running_.load()) {
    Logger::Instance().Warn("slot.error",
                            Fields().Add("join", join_id).Add("why", "stopping").str());
    return;
  }
  // STEP 6: auto-approve only when a locally accepted ASK id is consumed exactly
  // once. An empty, unknown, expired or reused askgrant never reaches here and
  // always falls through to the normal approval flow.
  if (!ask_grant.empty()) {
    std::function<bool(const std::string&)> approver;
    {
      std::lock_guard<std::mutex> lock(approver_mu_);
      approver = ask_grant_approver_;
    }
    if (approver && approver(ask_grant)) {
      Logger::Instance().Info("session.auto_approve",
                              Fields().Add("join", join_id).Add("client", client_name).Add(
                                  "grant", "1").str());
      // The local user already accepted "connect and control" via ASK; allow the
      // incoming RequestControl within 25s without showing a duplicate prompt.
      ask_auto_control_until_ms_.store(::GetTickCount64() + 25000);
      StartSlotForJoin(join_id, client_name, invitation, address, port, std::string());
      return;
    }
    Logger::Instance().Info("session.auto_approve_denied",
                            Fields().Add("join", join_id).Add("client", client_name).Add(
                                "grant", "0").str());
  }
  if (cfg_.require_approval) {
    // Check if the local user actively sent a "please control me" request recently.
    const uint64_t now = ::GetTickCount64();
    uint64_t helpUntil = help_auto_join_until_ms_.load();
    if (helpUntil != 0 && now <= helpUntil &&
        help_auto_join_until_ms_.compare_exchange_strong(helpUntil, 0)) {
      Logger::Instance().Info("session.help_auto_approve",
                              Fields().Add("join", join_id).Add("client", client_name).str());
      ask_auto_control_until_ms_.store(now + 30000);
      StartSlotForJoin(join_id, client_name, invitation, address, port, std::string());
      return;
    }
    // Unified client: the local user must accept the remote view request before the
    // session information (INVITE) is exchanged.
    {
      std::lock_guard<std::mutex> lock(pending_mu_);
      pending_.push_back(
          PendingJoin{join_id, client_name, invitation, address, port, ::GetTickCount64()});
    }
    Logger::Instance().Info("session.request", Fields().Add("join", join_id).Add("client", client_name).str());
    if (ui_) ui_->OnSessionRequest(join_id, client_name);
    return;
  }
  StartSlotForJoin(join_id, client_name, invitation, address, port, std::string());
}

void ServerApp::ResolveSession(const std::string& join_id, bool allow, const std::string& reason) {
  PendingJoin found;
  bool have = false;
  {
    std::lock_guard<std::mutex> lock(pending_mu_);
    for (auto it = pending_.begin(); it != pending_.end(); ++it) {
      if (it->join_id == join_id) {
        found = *it;
        pending_.erase(it);
        have = true;
        break;
      }
    }
  }
  if (!have) {
    Logger::Instance().Warn("session.resolve_unknown", Fields().Add("join", join_id).str());
    if (ui_) ui_->OnSlotEvent("授权请求已失效（join=" + join_id + "）：可能已超时或中继连接已断开");
    return;
  }
  Logger::Instance().Info("session.resolve",
                          Fields().Add("join", join_id).Add("allow", allow ? "1" : "0").str());
  if (allow) {
    StartSlotForJoin(found.join_id, found.client_name, found.invitation, found.address, found.port,
                     std::string());
  } else {
    StartSlotForJoin(found.join_id, found.client_name, found.invitation, found.address, found.port,
                     reason.empty() ? "denied by user" : reason);
  }
}

void ServerApp::SetAskGrantApprover(std::function<bool(const std::string& ask_id)> fn) {
  std::lock_guard<std::mutex> lock(approver_mu_);
  ask_grant_approver_ = std::move(fn);
}

void ServerApp::StartSlotForJoin(const std::string& join_id, const std::string& client_name,
                                 const std::string& invitation, const std::string& address, uint16_t port,
                                 const std::string& deny_reason) {
  SlotParams params;
  params.relay_host = cfg_.relay_host;
  params.relay_port = cfg_.relay_port;
  params.relay_transport = cfg_.relay_transport;
  params.slot_token = relay_.slot_token();
  params.join_id = join_id;
  params.client_name = client_name;
  params.invitation = invitation;
  params.endpoint_address = address;
  params.endpoint_port = port;
  params.deny_reason = deny_reason;
  std::string err;
  if (!slots_.Start(params, &err)) {
    Logger::Instance().Error(
        "slot.error",
        Fields().Add("join", join_id).Add("step", "spawn").Add("detail", err).str());
    if (ui_) ui_->OnLogLine("SLOT 启动失败 join=" + join_id + ": " + err);
    return;
  }
  if (ui_) {
    if (deny_reason.empty()) {
      ui_->OnSlotEvent("已接受 " + client_name + " 的连接（join=" + join_id + "），正在建立桌面通道");
    } else {
      ui_->OnSlotEvent("已拒绝 " + client_name + " 的连接请求");
    }
  }
}

void ServerApp::RefreshAttendees() {
  if (!sharing_.ready()) {
    if (ui_) ui_->OnAttendees(std::vector<AttendeeRowView>());
    return;
  }
  std::vector<AttendeeInfo> list;
  std::string err;
  if (sharing_.EnumerateAttendees(&list, &err)) {
    policy_.SyncFromCom(list);
  } else {
    Logger::Instance().Debug("attendee.enumerate", Fields().Add("detail", err).str());
  }
  const std::vector<AttendeePolicy::Row> policyRows = policy_.Rows();
  std::vector<AttendeeRowView> rows;
  rows.reserve(policyRows.size());
  for (const AttendeePolicy::Row& r : policyRows) {
    AttendeeRowView v;
    v.id = r.id;
    v.name = r.name;
    v.level = r.level;
    v.controller = r.controller;
    rows.push_back(std::move(v));
  }
  if (ui_) ui_->OnAttendees(rows);
}

std::string ServerApp::NameOf(long id) const {
  const std::string name = policy_.NameOf(id);
  return name.empty() ? ("attendee-" + std::to_string(id)) : name;
}

void ServerApp::GrantControl(long id) {
  std::string err;
  if (!policy_.Grant(id, &err)) {
    Note("授予控制失败: " + err);
  }
  RefreshAttendees();
}

void ServerApp::RevokeControl() {
  policy_.Revoke();
  RefreshAttendees();
}

void ServerApp::DisconnectAllAttendees() {
  std::string err;
  const int kicked = sharing_.DisconnectAllAttendees(&err);
  slots_.StopAll();
  policy_.Revoke();
  RefreshAttendees();
  Logger::Instance().Info("attendee.disconnect_all",
                          Fields().Add("kicked", static_cast<long long>(kicked)).Add("err", err).str());
}

void ServerApp::GrantNextHelpSession(uint64_t ttl_ms) {
  help_auto_join_until_ms_.store(::GetTickCount64() + ttl_ms);
}

void ServerApp::ResolveControlRequest(long id, bool allow) {
  std::string err;
  if (!policy_.ResolvePrompt(id, allow, &err)) {
    Note("控制请求处理失败: " + err);
  }
  RefreshAttendees();
}

void ServerApp::DrainSideChannel() {
  std::vector<SideChannelServer::Outgoing> outgoing;
  side_channel_.Drain(&outgoing);
  for (const SideChannelServer::Outgoing& out : outgoing) {
    if (!sharing_.virtual_channel_ready()) {
      Logger::Instance().Warn("sc.tx", Fields().Add("kind", out.kind).Add("task", out.task_id)
                                             .Add("why", "vc_unavailable").str());
      continue;
    }
    std::string err;
    if (!sharing_.SendVirtualChannel(out.frame, out.attendee_id, &err)) {
      Logger::Instance().Error("sc.tx", Fields().Add("kind", out.kind).Add("task", out.task_id)
                                              .Add("detail", err).str());
      if (ui_) ui_->OnLogLine("侧信道响应发送失败: " + err);
    }
  }
}

void ServerApp::SweepSideChannel() {
  side_channel_.SweepTimeouts();
  DrainSideChannel();
}

std::vector<std::string> ServerApp::SweepPendingJoins() {
  std::vector<std::string> expired_ids;
  const uint64_t now = ::GetTickCount64();
  // Called on every RunPendingTasks wakeup and from the UI timer; do the work at
  // most once a second.
  if (last_pending_sweep_ms_ != 0 && now - last_pending_sweep_ms_ < 1000) return expired_ids;
  last_pending_sweep_ms_ = now;

  std::vector<PendingJoin> expired;
  {
    std::lock_guard<std::mutex> lock(pending_mu_);
    for (auto it = pending_.begin(); it != pending_.end();) {
      if (it->created_ms != 0 && now > it->created_ms &&
          now - it->created_ms > kPendingJoinTtlMs) {
        expired.push_back(*it);
        it = pending_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (const PendingJoin& p : expired) {
    expired_ids.push_back(p.join_id);
    // The relay already answered the client with ERR 1008, so this is a stale
    // request the local user can never successfully approve.
    Logger::Instance().Warn("session.request_expired",
                            Fields().Add("join", p.join_id)
                                .Add("client", p.client_name)
                                .Add("ttl_ms", static_cast<long long>(kPendingJoinTtlMs))
                                .str());
    if (ui_) {
      ui_->OnSlotEvent("远程查看请求已超时（join=" + p.join_id + "，client=" + p.client_name +
                       "）：" + std::to_string(kPendingJoinTtlMs / 1000) +
                       " 秒内未授权，已丢弃");
    }
  }
  return expired_ids;
}

void ServerApp::Stop() {
  if (!running_.exchange(false)) {
    sharing_.Reset();
    return;
  }
  stopping_ = true;
  SetStatus("正在停止…");
  {
    // A stopped app must not keep stale approvals that a later Start() would
    // inherit; the relay dropped them together with the control channel.
    std::lock_guard<std::mutex> lock(pending_mu_);
    if (!pending_.empty()) {
      Logger::Instance().Info(
          "session.pending_cleared",
          Fields().Add("count", static_cast<long long>(pending_.size())).str());
      pending_.clear();
    }
  }
  // SESSION_MODEL.md §6: slots first, then control channel, then the sharing session.
  slots_.StopAll();
  relay_.Stop();
  side_channel_ready_ = false;
  side_channel_.Stop();
  policy_.Revoke();
  sharing_.Close();
  sharing_.Reset();
  if (ui_) {
    ui_->OnAttendees(std::vector<AttendeeRowView>());
    ui_->OnStatus("已停止");
  }
  Logger::Instance().Info("app.stopped", Fields().Add("joins", static_cast<long long>(relay_.join_count()))
                                             .Add("slots", static_cast<long long>(slots_.total_connected()))
                                             .str());
}

void ServerApp::Shutdown() {
  Stop();
  {
    std::lock_guard<std::mutex> lock(life_->mu);
    life_->alive = false;
  }
  if (sharing_.ready()) sharing_.Reset();
}

}  // namespace server
}  // namespace rdp


