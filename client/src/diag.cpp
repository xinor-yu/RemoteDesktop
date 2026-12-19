// client/src/diag.cpp - --diag selfcheck / relay / viewer (API_CONTRACTS.md section 4.2).
#include "rdp_client/diag.h"

#include <ole2.h>

#include <string>
#include <vector>

#include "rdp/invitation.h"
#include "rdp/log.h"
#include "rdp/net.h"
#include "rdp/paths.h"
#include "rdp/protocol.h"
#include "rdp/sha256.h"
#include "rdp/sidechannel.h"
#include "rdp/utf.h"
#include "rdp/xml.h"
#include "rdp_client/invite_reader.h"
#include "rdp_client/relay_link.h"
#include "rdp_client/side_channel.h"
#include "rdp_client/util.h"
#include "rdp_client/viewer_host.h"

namespace rdpc {
namespace {

DiagConsole* g_console = nullptr;

void Say(const std::string& text) {
  if (g_console) g_console->Line(text);
}

constexpr wchar_t kDiagHostClass[] = L"RdpClientDiagHost";

LRESULT CALLBACK DiagHostProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_ERASEBKGND: {
      RECT rc = {};
      ::GetClientRect(hwnd, &rc);
      ::FillRect(reinterpret_cast<HDC>(wp), &rc, reinterpret_cast<HBRUSH>(::GetStockObject(BLACK_BRUSH)));
      return 1;
    }
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = ::BeginPaint(hwnd, &ps);
      RECT rc;
      ::GetClientRect(hwnd, &rc);
      ::FillRect(dc, &rc, reinterpret_cast<HBRUSH>(::GetStockObject(BLACK_BRUSH)));
      ::EndPaint(hwnd, &ps);
      return 0;
    }
    default:
      break;
  }
  return ::DefWindowProcW(hwnd, msg, wp, lp);
}

// Pumps the message queue for `ms` so OLE controls can create/paint their window.
void PumpMessages(int ms) {
  const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(ms > 0 ? ms : 0);
  for (;;) {
    MSG msg;
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      ::TranslateMessage(&msg);
      ::DispatchMessageW(&msg);
    }
    if (::GetTickCount64() >= deadline) break;
    ::Sleep(10);
  }
}

const std::string& MinimalInvitation() {
  // Same structure as the real P0-02 sample, with an obviously fake ticket.
  static const std::string kFixture =
      "<E><A KH=\"x\" KH2=\"sha256:00\" CE=\"AA==\" ID=\"g\"/>"
      "<C><T ID=\"1\" SID=\"0\"><L P=\"50593\" N=\"192.168.5.3\"/></T></C></E>";
  return kFixture;
}

std::wstring PathFor(const ClientConfig& cfg, const wchar_t* name) {
  return JoinPath(cfg.outDir, name);
}

}  // namespace

int RunDiag(const ClientConfig& cfg) {
  DiagConsole console;
  console.Attach();
  g_console = &console;

  Say("== RdpClient --diag " + cfg.diagMode + " ==");
  Say("pid=" + std::to_string(::GetCurrentProcessId()) + " arch=" + ArchString() + " os=Windows " +
      OsVersionString());
  Say("relay=" + cfg.relayHost + ":" + std::to_string(cfg.relayPort) + " key=" + rdp::RedactKey(cfg.key) +
      " client=" + cfg.clientName);
  Say("log=" + rdp::ToUtf8(cfg.logFile.empty() ? std::wstring(L"(disabled)") : cfg.logFile));
  rdp::Logger::Instance().Info("diag.start", rdp::Fields().Add("mode", cfg.diagMode)
                                                  .Add("arch", ArchString())
                                                  .Add("os", OsVersionString())
                                                  .Add("pid", Num(::GetCurrentProcessId()))
                                                  .str());

  int code = 2;
  if (cfg.diagMode == "selfcheck") {
    code = diag::SelfCheck(cfg);
  } else if (cfg.diagMode == "relay") {
    code = diag::RelayCheck(cfg);
  } else if (cfg.diagMode == "viewer") {
    code = diag::ViewerCheck(cfg);
  } else {
    Say("FAIL unknown diag mode: " + cfg.diagMode);
    code = 2;
  }

  Say("EXIT=" + std::to_string(code));
  rdp::Logger::Instance().Info("diag.exit",
                               rdp::Fields().Add("mode", cfg.diagMode).Add("code", Num(code)).str());
  g_console = nullptr;
  return code;
}

namespace diag {
namespace {

struct Checker {
  int pass = 0;
  int fail = 0;
  bool operator()(bool ok, const std::string& name, const std::string& detail = std::string()) {
    if (ok) {
      ++pass;
      Say("PASS " + name + (detail.empty() ? "" : ("  [" + detail + "]")));
    } else {
      ++fail;
      Say("FAIL " + name + (detail.empty() ? "" : ("  [" + detail + "]")));
    }
    return ok;
  }
};

}  // namespace

int SelfCheck(const ClientConfig& cfg) {
  Checker check;
  Say("-- configuration --");
  check(!cfg.relayHost.empty() && cfg.relayPort >= 1, "config.relay",
        cfg.relayHost + ":" + std::to_string(cfg.relayPort));
  check(rdp::proto::ValidKey(cfg.key), "config.key", "len=" + std::to_string(cfg.key.size()) +
                                                          " hash8=" + rdp::Sha8(cfg.key));
  check(cfg.logLevel != rdp::LogLevel::kOff, "config.log_level", cfg.logLevelName);
  check(!cfg.logFile.empty(), "config.log_file", rdp::ToUtf8(cfg.logFile));
  check(!cfg.clientName.empty() && rdp::proto::ValidName(cfg.clientName), "config.client_name", cfg.clientName);

  Say("-- logging --");
  rdp::Logger::Instance().Info("selfcheck.log",
                               rdp::Fields().Add("marker", "selfcheck").Add("arch", ArchString()).str());
  const uint64_t logSize = FileSize(cfg.logFile);
  check(logSize > 0, "log.file_written", rdp::ToUtf8(cfg.logFile) + " size=" + NumU(logSize));

  Say("-- common library --");
  const rdp::Sha256Digest digest = rdp::Sha256(std::string("abc"));
  check(digest.Hex() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "common.sha256",
        digest.Hex().substr(0, 16) + "...");

  const std::string kChinese = "\xE8\xBF\x9C\xE7\xA8\x8B\xE6\xA1\x8C\xE9\x9D\xA2 RDP";
  check(rdp::ToUtf8(rdp::ToWide(kChinese)) == kChinese, "common.utf8_roundtrip");

  check(rdp::RedactKey("abcdefgh").find("abcdefgh") == std::string::npos, "common.redact_key",
        rdp::RedactKey("abcdefgh"));
  check(rdp::RedactInvite(MinimalInvitation()).find("<E>") == std::string::npos, "common.redact_invite",
        rdp::RedactInvite(MinimalInvitation()));

  rdp::proto::Message msg;
  rdp::proto::Err perr = rdp::proto::Err::kNone;
  std::string detail;
  check(rdp::proto::ParseMessage("WAIT 1 0123456789abcdef 30", &msg, &perr, &detail) && msg.type == "WAIT" &&
            msg.ArgCount() == 2,
        "common.proto_wait_v1");
  check(rdp::proto::ParseMessage("MATCH 1 0123456789abcdef", &msg, &perr, &detail) && msg.type == "MATCH" &&
            msg.ArgCount() == 1,
        "common.proto_match_v1");
  check(rdp::proto::ParseMessage("ERR 1 1005 NO_SERVER", &msg, &perr, &detail) && msg.type == "ERR" &&
            msg.ArgCount() == 2,
        "common.proto_err_v1");
  // PROTOCOL v1.0.3: every message carries version 1; anything else is 1001.
  const bool badVersionRejected = !rdp::proto::ParseMessage("WAIT 2 0123456789abcdef 30", &msg, &perr, &detail) &&
                                  perr == rdp::proto::Err::kBadVersion;
  check(badVersionRejected, "common.proto_version_rule", rdp::proto::ErrName(perr));
  check(!rdp::proto::ValidKey("short"), "common.proto_key_rule");
  const std::string conn = rdp::proto::BuildConn(cfg.key, cfg.clientName);
  check(conn.rfind("CONN 1 ", 0) == 0 && conn.size() > 1 && conn[conn.size() - 1] == '\n', "common.proto_build_conn");

  rdp::Invitation invitation;
  rdp::InviteError ierr = rdp::InviteError::kNone;
  std::string idetail;
  check(invitation.Parse(MinimalInvitation(), &ierr, &idetail) && invitation.EndpointCount() == 1,
        "common.invite_parse", rdp::InviteErrorName(ierr));
  std::string rewritten;
  check(invitation.RewriteToLoopback("127.0.0.1", 43210, &rewritten, &ierr, &idetail), "common.invite_rewrite",
        idetail);
  rdp::Invitation roundTrip;
  const bool roundTripOk = roundTrip.Parse(rewritten, &ierr, &idetail) && roundTrip.Endpoints().size() == 1 &&
                           roundTrip.Endpoints()[0].port == 43210 &&
                           roundTrip.Endpoints()[0].address == "127.0.0.1" && roundTrip.GroupId() == "g";
  check(roundTripOk, "common.invite_roundtrip");
  check(rewritten.find("KH=\"x\"") != std::string::npos, "common.invite_ticket_preserved");
  rdp::Invitation notInvite;
  check(!notInvite.Parse("<html><body/></html>", &ierr, &idetail), "common.invite_reject_non_invitation",
        rdp::InviteErrorName(ierr));

  rdp::sc::Message exec = rdp::sc::MakeExecRequest(7, "task1", "sys.info", {"a", "b"});
  std::string frame;
  std::string encErr;
  check(exec.Encode(&frame, &encErr) && frame.size() >= rdp::sc::kHeaderSize, "common.sc_encode", encErr);
  rdp::sc::Message decoded;
  std::string decErr;
  check(decoded.Decode(frame, &decErr) && decoded.req_id() == 7 &&
            decoded.type() == rdp::sc::Type::kExecReq,
        "common.sc_decode", decErr);
  std::string command;
  check(decoded.GetString(rdp::sc::Tag::kCommand, &command) && command == "sys.info", "common.sc_fields",
        command);
  rdp::sc::Message bogus;
  check(!bogus.Decode("SC-not-a-frame", &decErr), "common.sc_reject_bad_frame");

  std::string normalized;
  rdp::path::PathError perrPath = rdp::path::PathError::kNone;
  check(!rdp::path::NormalizeRelative("../escape.txt", &normalized, &perrPath), "common.path_traversal",
        rdp::path::PathErrorName(perrPath));
  std::wstring full;
  check(rdp::path::JoinUnder(L"C:\\base", "a\\b.txt", &full, &perrPath) &&
            rdp::path::IsWithin(L"C:\\base", full),
        "common.path_join", rdp::ToUtf8(full));

  check(rdp::InitializeSockets(), "common.winsock_init");
  rdp::Socket listener;
  rdp::NetError ne;
  const bool listened = rdp::ListenTcp("127.0.0.1", 0, 1, &listener, &ne) && listener.LocalPort() != 0;
  check(listened, "common.listen_loopback", listened ? Num(listener.LocalPort()) : ne.text);
  listener.Close();

  HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  const bool comInitialized = SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE;
  CLSID clsid = {};
  const HRESULT clsHr = ::CLSIDFromProgID(L"Rdpvcomapi.RDPViewer", &clsid);
  check(comInitialized && SUCCEEDED(clsHr), "common.com_viewer_class", FormatHr(clsHr));
  if (SUCCEEDED(hr)) ::CoUninitialize();

  Say(std::string("SELFCHECK pass=") + std::to_string(check.pass) + " fail=" + std::to_string(check.fail));
  Say(check.fail == 0 ? "RESULT=PASS" : "RESULT=FAIL");
  return check.fail == 0 ? 0 : 2;
}

int RelayCheck(const ClientConfig& cfg) {
  Say("-- relay CONN --");
  RelayLink link;
  auto onProgress = [](const RelayProgress& p) {
    switch (p.state) {
      case RelayState::kConnecting:
        Say("relay.CONN attempt=" + std::to_string(p.attempt) + "/" + std::to_string(p.maxAttempts));
        break;
      case RelayState::kWaiting:
        Say("relay.WAIT join=" + p.detail);
        break;
      case RelayState::kMatched:
        Say("relay.MATCH join=" + p.detail);
        break;
      case RelayState::kFailed:
        Say("relay.ERR code=" + std::to_string(p.errorCode) + " name=" + RelayErrorName(p.errorCode));
        Say("relay.ERR 中文提示: " + rdp::ToUtf8(RelayErrorText(p.errorCode)));
        break;
      default:
        break;
    }
  };

  std::string err;
  int errCode = 0;
  const int attempts = 1;  // diag: a single CONN, no backoff
  const int matchTimeout = cfg.diagTimeoutMs > 1000 ? cfg.diagTimeoutMs : 20000;
  const bool ok = link.ConnectWithRetry(cfg.relayHost, cfg.relayPort, cfg.key, cfg.clientName, attempts,
                                        cfg.connectTimeoutMs, matchTimeout, nullptr, onProgress, &err, &errCode);
  if (!ok) {
    Say("FAIL relay: code=" + std::to_string(errCode) + " name=" + RelayErrorName(errCode) + " detail=" + err);
    Say("relay.ERR 中文提示: " + rdp::ToUtf8(RelayErrorText(errCode)));
    Say("RESULT=FAIL relay_error");
    return 6;
  }
  Say("relay.connected join=" + link.joinId() + " peer=" + link.peer());
  Say("RESULT=PASS");
  return 0;
}
int ViewerCheck(const ClientConfig& cfg) {
  Checker check;
  Say("-- invitation --");
  std::string text;
  std::string err;
  if (!ReadFileBytes(cfg.invitePath, 64 * 1024, &text, &err)) {
    Say("FAIL invite.read: " + err);
    Say("RESULT=FAIL invite_read");
    return 6;
  }
  rdp::Invitation invitation;
  rdp::InviteError ierr = rdp::InviteError::kNone;
  std::string idetail;
  if (!invitation.Parse(text, &ierr, &idetail)) {
    Say(std::string("FAIL invite.parse: ") + rdp::InviteErrorName(ierr) + " " + idetail);
    Say("RESULT=FAIL invite_parse");
    return 6;
  }
  Say("invite.parsed endpoints=" + std::to_string(invitation.EndpointCount()) + " group=" + invitation.GroupId() +
      " len=" + std::to_string(text.size()) + " sha8=" + rdp::Sha8(text));

  std::string connectionString;
  if (cfg.directConnect) {
    // --direct: no proxy and no rewrite. If this also fails, the RDP sharing
    // listener itself rejects a loopback/same-machine viewer (environment limit),
    // not our invitation rewrite.
    connectionString = text;
    Say("invite.direct=1 (跳过回环改写与代理，直接连接 invitation 声明的端点)");
  } else {
    const int listenPort = invitation.Endpoints().empty() ? 0 : invitation.Endpoints()[0].port;
    std::string rewritten;
    if (!invitation.RewriteToLoopback("127.0.0.1", listenPort, &rewritten, &ierr, &idetail)) {
      Say(std::string("FAIL invite.rewrite: ") + rdp::InviteErrorName(ierr) + " " + idetail);
      Say("RESULT=FAIL invite_rewrite");
      return 6;
    }
    connectionString = rewritten;
    Say("invite.rewritten -> 127.0.0.1:" + std::to_string(listenPort) + " (" + idetail + ") len=" +
        std::to_string(rewritten.size()));
  }

  Say("-- host window --");
  const HINSTANCE instance = ::GetModuleHandleW(nullptr);
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = DiagHostProc;
  wc.hInstance = instance;
  wc.hIcon = ::LoadIconW(nullptr, IDI_APPLICATION);
  wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(::GetStockObject(BLACK_BRUSH));
  wc.lpszClassName = kDiagHostClass;
  if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    Say("FAIL window.register: " + Num(::GetLastError()));
    Say("RESULT=FAIL window");
    return 6;
  }
  HWND host = ::CreateWindowExW(WS_EX_APPWINDOW, kDiagHostClass, L"RdpClient --diag viewer",
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE, 60, 60, 1000, 700, nullptr, nullptr, instance,
                                nullptr);
  if (!host) {
    Say("FAIL window.create: " + Num(::GetLastError()));
    Say("RESULT=FAIL window");
    return 6;
  }
  ::ShowWindow(host, SW_SHOWNORMAL);
  ::UpdateWindow(host);
  PumpMessages(300);

  const HRESULT oleHr = ::OleInitialize(nullptr);
  Say("ole.init hr=" + FormatHr(oleHr));
  if (FAILED(oleHr)) {
    Say("RESULT=FAIL ole_init");
    ::DestroyWindow(host);
    return 6;
  }

  bool embedOk = false;
  int captureW = 0;
  int captureH = 0;
  std::wstring bmpPath;
  {
    ViewerHost viewer;
    SideChannel sideChannel;
    std::string verr;

        // KI-11 experiment 2: RDP_KI11_NOSMART=1 disables SmartSizing before Connect.
        const bool ki11NoSmart = ::GetEnvironmentVariableW(L"RDP_KI11_NOSMART", nullptr, 0) > 0;
        Say(std::string("ki11.nosmart=") + (ki11NoSmart ? "1" : "0"));
        if (!viewer.Init(host, !ki11NoSmart, &verr)) {
      Say("FAIL viewer.init: " + verr);
    } else {
      PumpMessages(800);
      viewer.Resize();
      PumpMessages(500);

      const ViewerEmbedInfo info = viewer.info();
      Say("viewer.created=1 clientSite=" + std::string(info.clientSite ? "1" : "0") +
          " doverb=" + FormatHr(info.doVerbHr) + " verb=" + Num(static_cast<long long>(info.usedVerb)) +
          " inplace=" + std::string(info.inPlace ? "1" : "0"));
      int cw = 0;
      int ch = 0;
      const bool sized = HasUsableWindowSize(viewer.control_window(), &cw, &ch) && cw > 0 && ch > 0;
      Say("viewer.control=" + NumU(reinterpret_cast<uintptr_t>(viewer.control_window())) + " size=" +
          std::to_string(cw) + "x" + std::to_string(ch));

      // Virtual channel availability evidence (independent of a live RDP session).
      // Skipped in --direct mode: joining a channel before Connect is what broke
      // the P0-06 session, and direct mode must not be perturbed.
      std::string why;
      if (cfg.directConnect) {
        // KI-11: subscribe viewer events even in direct mode (connection/auth/error codes).
        const bool scOk = sideChannel.SubscribeEvents(viewer.viewer(), &why);
        Say("sidechannel.direct_events=" + std::string(sideChannel.events_ok() ? "1" : "0") +
            " channel=" + std::string(scOk ? "1" : "0") + (why.empty() ? "" : (" reason=" + why)));
      } else {
        const bool scOk = sideChannel.Init(viewer.viewer(), &why);
        Say("sidechannel.available=" + std::string(scOk ? "1" : "0") +
            " events=" + std::string(sideChannel.events_ok() ? "1" : "0") +
            (why.empty() ? "" : (" reason=" + why)));
      }

      // Connect attempt. In --direct mode the control talks to the real sharing
      // listener, so give it long enough to prove (or disprove) a live session.
      if (viewer.Connect(connectionString, cfg.clientName, &verr)) {
        Say("viewer.connect=ok" +
            std::string(cfg.directConnect ? " (direct)" : " (RDP 会话未建立属预期：对端不是真实 RDP 服务)"));
        // KI-11 experiments 1 and 3 (one variable at a time, driven by env).
        if (::GetEnvironmentVariableW(L"RDP_KI11_COLOR32", nullptr, 0) > 0 && viewer.viewer()) {
          const HRESULT cdHr = viewer.viewer()->RequestColorDepthChange(32);
          Say("ki11.color32 hr=" + FormatHr(cdHr));
        }
        if (::GetEnvironmentVariableW(L"RDP_KI11_REQCTRL", nullptr, 0) > 0) {
          std::string ctlErr;
          const bool ctlOk = viewer.RequestControl(&ctlErr);
          Say(std::string("ki11.request_control ok=") + (ctlOk ? "1" : "0") +
              (ctlErr.empty() ? "" : (" err=" + ctlErr)));
        }
      } else {
        Say("viewer.connect=failed: " + verr + "（不影响内嵌判定）");
      }
      PumpMessages(cfg.directConnect ? 12000 : 1500);

      EnsureDirectory(cfg.outDir);
      bmpPath = PathFor(cfg, L"viewer-embed.bmp");
      if (SaveWindowToBmp(viewer.control_window(), bmpPath, true, &captureW, &captureH, &err)) {
        Say("viewer.bmp=" + rdp::ToUtf8(bmpPath) + " " + std::to_string(captureW) + "x" +
            std::to_string(captureH));
      } else {
        Say("FAIL viewer.bmp: " + err);
      }
      const std::wstring hostBmp = PathFor(cfg, L"viewer-host.bmp");
      int hw = 0;
      int hh = 0;
      if (SaveWindowToBmp(host, hostBmp, false, &hw, &hh, &err)) {
        Say("viewer.host_bmp=" + rdp::ToUtf8(hostBmp) + " " + std::to_string(hw) + "x" + std::to_string(hh));
      } else {
        Say("viewer.host_bmp FAILED: " + err);
      }

      embedOk = info.created && info.clientSite && SUCCEEDED(info.doVerbHr) && info.windowValid && sized;
      check(info.created, "viewer.ole_created");
      check(info.clientSite, "viewer.client_site");
      check(SUCCEEDED(info.doVerbHr), "viewer.ole_activated", FormatHr(info.doVerbHr));
      Say("viewer.inplace_activated=" + std::string(info.inPlace ? "1" : "0"));
      check(info.windowValid && sized, "viewer.control_window", std::to_string(cw) + "x" + std::to_string(ch));
      check(captureW > 0 && captureH > 0, "viewer.bmp_captured", rdp::ToUtf8(bmpPath));
      Say(std::string("VIEWER checks pass=") + std::to_string(check.pass) + " fail=" + std::to_string(check.fail));

      sideChannel.Shutdown();
      viewer.Disconnect();
    }
    viewer.Shutdown();
  }  // all COM interfaces released here, before OleUninitialize()

  PumpMessages(100);
  ::DestroyWindow(host);
  PumpMessages(100);
  ::OleUninitialize();

  Say(std::string("VIEWER embed=") + (embedOk ? "1" : "0"));
  Say(embedOk ? "RESULT=PASS" : "RESULT=FAIL");
  Say("NOTE: 本次自检只验证 OLE 内嵌/激活/窗口/截图；对端为普通 TCP 监听，RDP 会话未建立。");
  return embedOk ? 0 : 6;
}

}  // namespace diag
}  // namespace rdpc

