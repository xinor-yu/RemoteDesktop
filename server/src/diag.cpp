#include "diag.h"

#include <windows.h>

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "app.h"
#include "local_endpoint.h"
#include "rdp/invitation.h"
#include "rdp/log.h"
#include "rdp/net.h"
#include "rdp/paths.h"
#include "rdp/protocol.h"
#include "rdp/sha256.h"
#include "rdp/sidechannel.h"
#include "rdp/utf.h"

namespace rdp {
namespace server {
namespace {

HANDLE g_out = INVALID_HANDLE_VALUE;

HANDLE ResolveStdout() {
  HANDLE h = ::GetStdHandle(STD_OUTPUT_HANDLE);
  if (h && h != INVALID_HANDLE_VALUE) return h;
  if (::AttachConsole(ATTACH_PARENT_PROCESS)) {
    ::SetConsoleOutputCP(CP_UTF8);
    HANDLE console = ::CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
    if (console != INVALID_HANDLE_VALUE) return console;
  }
  return INVALID_HANDLE_VALUE;
}

void WriteTo(HANDLE h, const std::string& text) {
  if (!h || h == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  ::WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}

bool WriteFileBytes(const std::wstring& path, const std::string& data) {
  HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  const BOOL ok = ::WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
  ::CloseHandle(h);
  return ok && written == data.size();
}

std::wstring AbsoluteUnderCwd(const wchar_t* name) {
  wchar_t cwd[MAX_PATH] = {};
  if (!::GetCurrentDirectoryW(MAX_PATH, cwd)) return name;
  return std::wstring(cwd) + L"\\" + name;
}

const char* ControlLevelName(int level) {
  switch (level) {
    case 1: return "none";
    case 2: return "view";
    case 3: return "interactive";
    case 4: return "request_view";
    case 5: return "request_interactive";
    default: return "unknown";
  }
}

std::string HrName(HRESULT hr) {
  char buf[64] = {};
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "0x%08lX(%s)", static_cast<unsigned long>(hr),
              HResultName(hr));
  return std::string(buf);
}

std::string RectText(const long* v) {
  return std::to_string(v[0]) + "," + std::to_string(v[1]) + "," + std::to_string(v[2]) + "," +
         std::to_string(v[3]);
}

// Applies the desktop sharing knobs and prints every HRESULT (never silent).
void ApplyAndPrintDesktop(SharingManager* sharing) {
  if (!sharing) return;
  DesktopConfigResult d;
  std::string err;
  const int w = ::GetSystemMetrics(SM_CXSCREEN);
  const int h = ::GetSystemMetrics(SM_CYSCREEN);
  if (!sharing->ApplyDesktopSharing(w, h, 32, &d, &err)) {
    DiagErr("ERROR desktop.settings " + err + "\n");
    return;
  }
  DiagOut("desktop.screen=" + std::to_string(d.screen_width) + "x" +
          std::to_string(d.screen_height) + "\n");
  DiagOut("desktop.colorDepth.before=" + std::to_string(d.color_depth_before) +
          " hr=" + HrName(d.color_depth_get_hr) + "\n");
  DiagOut("desktop.colorDepth.set=" + std::to_string(d.requested_color_depth) +
          " hr=" + HrName(d.color_depth_set_hr) + "\n");
  DiagOut("desktop.colorDepth.after=" + std::to_string(d.color_depth_after) +
          " hr=" + HrName(d.color_depth_after_hr) + "\n");
  DiagOut("desktop.rect.before=" + RectText(d.rect_before) +
          " hr=" + HrName(d.rect_before_hr) + "\n");
  DiagOut("desktop.rect.set=0,0," + std::to_string(d.screen_width) + "," +
          std::to_string(d.screen_height) + " hr=" + HrName(d.rect_set_hr) + "\n");
  DiagOut("desktop.rect.after=" + RectText(d.rect_after) +
          " hr=" + HrName(d.rect_after_hr) + "\n");
  DiagOut("desktop.appFilter=" +
          std::string(d.app_filter_available ? (d.app_filter_enabled ? "enabled" : "disabled")
                                             : "unavailable") +
          " hr=" + HrName(d.app_filter_hr) + "\n");
}

// Pumps the STA message queue so COM event callbacks are delivered.
bool PumpUntil(const std::function<bool()>& done, int timeout_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(timeout_ms);
  for (;;) {
    if (done()) return true;
    if (::GetTickCount64() >= deadline) return done();
    const DWORD wait = ::MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
    if (wait == WAIT_OBJECT_0) {
      MSG msg;
      while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
      }
    }
  }
}

// Creates sharing + invitation for --diag sharing/attendee. Returns 0 or an exit code.
int CreateInvitationForDiag(const ServerConfig& cfg, SharingManager* sharing, std::string* invitation,
                            std::string* why) {
  if (!sharing->Create(why)) return 3;
  if (!sharing->Open(why)) return 4;
  ::Sleep(300);  // let the RDP listener come up before asking for an invitation
  if (!sharing->CreateInvitation(cfg.attendee_limit, cfg.auth_group, invitation, why)) return 5;
  return 0;
}

}  // namespace

void DiagSetupConsole() {
  if (g_out == INVALID_HANDLE_VALUE) g_out = ResolveStdout();
  if (g_out == INVALID_HANDLE_VALUE) g_out = ::GetStdHandle(STD_ERROR_HANDLE);
}

void DiagOut(const std::string& text) {
  if (g_out == INVALID_HANDLE_VALUE) DiagSetupConsole();
  WriteTo(g_out, text);
  // Deliberately not logged: --diag sharing prints the raw invitation, which must
  // never reach the log file (API_CONTRACTS §5).
}

void DiagErr(const std::string& text) {
  if (g_out == INVALID_HANDLE_VALUE) DiagSetupConsole();
  WriteTo(g_out, text);
  ::OutputDebugStringW(ToWide(text).c_str());
}

int RunDiagSharing(const ServerConfig& cfg) {
  DiagOut("mode=sharing\n");
  DiagOut("pid=" + std::to_string(::GetCurrentProcessId()) + "\n");
  SharingManager sharing;
  std::string invitation;
  std::string why;
  int code = CreateInvitationForDiag(cfg, &sharing, &invitation, &why);
  if (code != 0) {
    DiagErr("ERROR " + why + "\n");
    sharing.Reset();
    return code;
  }
  ApplyAndPrintDesktop(&sharing);
  DiagOut("invitation.len=" + std::to_string(invitation.size()) + "\n");
  DiagOut("invitation.sha8=" + Sha8(invitation) + "\n");
  DiagOut("INVITATION_BEGIN\n");
  DiagOut(invitation);
  DiagOut("\nINVITATION_END\n");

  const std::wstring path =
      cfg.invite_out_w.empty() ? AbsoluteUnderCwd(L"invitation.txt") : cfg.invite_out_w;
  if (WriteFileBytes(path, invitation)) {
    DiagOut("invitation.file=" + ToUtf8(path) + "\n");
  } else {
    DiagErr("ERROR failed to write invitation.txt\n");
  }
  sharing.Close();
  sharing.Reset();  // every COM pointer released before CoUninitialize()
  DiagOut("mode=sharing result=ok\n");
  return 0;
}

namespace {

// Pumps the STA message queue for `ms` so COM event callbacks keep flowing.
void PumpMessagesFor(int ms) {
  const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(ms);
  for (;;) {
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) return;
    const DWORD wait = static_cast<DWORD>(deadline - now);
    const DWORD r = ::MsgWaitForMultipleObjects(0, nullptr, FALSE, wait, QS_ALLINPUT);
    if (r != WAIT_OBJECT_0) return;
    MSG msg;
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      ::TranslateMessage(&msg);
      ::DispatchMessageW(&msg);
    }
  }
}

}  // namespace

int RunDiagAttendee(const ServerConfig& cfg) {
  DiagOut("mode=attendee\n");
  SharingManager sharing;
  int connected_count = 0;
  sharing.SetHandlers(SharingManager::Handlers{
      [&](long id, const std::string& name, int level) {
        ++connected_count;
        DiagOut("EVENT attendee.connect id=" + std::to_string(id) + " name=" + name +
                " controlLevel=" + std::to_string(level) + "(" + ControlLevelName(level) + ")\n");
      },
      [&](long id) { DiagOut("EVENT attendee.disconnect id=" + std::to_string(id) + "\n"); },
      [&](long id, int level) {
        DiagOut("EVENT attendee.update id=" + std::to_string(id) + " level=" +
                std::to_string(level) + "\n");
      },
      [&](long id, int requested) {
        DiagOut("EVENT attendee.control_request id=" + std::to_string(id) +
                " requested=" + std::to_string(requested) + "\n");
      },
      [&](const std::string&, const std::string& data, long attendee) {
        DiagOut("EVENT vc.data attendee=" + std::to_string(attendee) +
                " bytes=" + std::to_string(data.size()) + "\n");
      },
      [&](long attendee) { DiagOut("EVENT vc.bound attendee=" + std::to_string(attendee) + "\n"); },
      [&](long hr, const std::string& message) {
        DiagOut("EVENT sharing.error hr=" + std::to_string(hr) + " " + message + "\n");
      }});

  std::string invitation;
  std::string why;
  const int code = CreateInvitationForDiag(cfg, &sharing, &invitation, &why);
  if (code != 0) {
    DiagErr("ERROR " + why + "\n");
    sharing.Reset();
    return code;
  }
  ApplyAndPrintDesktop(&sharing);
  DiagOut("invitation.len=" + std::to_string(invitation.size()) + "\n");
  DiagOut("invitation.sha8=" + Sha8(invitation) + "\n");
  DiagOut("INVITATION_BEGIN\n");
  DiagOut(invitation);
  DiagOut("\nINVITATION_END\n");

  // Unmodified UTF-8 invitation for Agent A's direct-connection experiment.
  const std::wstring path =
      cfg.invite_out_w.empty() ? AbsoluteUnderCwd(L"invitation.txt") : cfg.invite_out_w;
  if (!WriteFileBytes(path, invitation)) {
    DiagErr("ERROR failed to write invitation file: " + ToUtf8(path) + "\n");
    sharing.Close();
    sharing.Reset();
    return 4;
  }
  DiagOut("invitation.file=" + ToUtf8(path) + "\n");

  // Endpoint probe is diagnostic only (does not affect the 0/7/4 exit codes).
  Invitation inv;
  InviteError ierr = InviteError::kNone;
  std::string detail;
  if (inv.Parse(invitation, &ierr, &detail)) {
    EndpointChoice choice;
    std::string epWhy;
    if (ChooseLocalEndpoint(inv.Endpoints(), 1500, &choice, &epWhy)) {
      DiagOut("endpoint=" + choice.address + ":" + std::to_string(choice.port) + "\n");
    } else {
      DiagOut("endpoint=none reason=" + epWhy + "\n");
    }
  } else {
    DiagOut("endpoint=none reason=invitation_parse:" + std::string(InviteErrorName(ierr)) + "\n");
  }

  int hold_ms = cfg.hold_sec * 1000;
  if (!cfg.hold_sec_set && cfg.diag_timeout_from_env) hold_ms = cfg.diag_timeout_ms;
  if (hold_ms < 100) hold_ms = 100;
  DiagOut("hold_sec=" + std::to_string(hold_ms / 1000) + "\n");
  DiagOut("waiting attendees\n");

  int max_seen = 0;
  int last_printed_n = -1;
  int last_control = -1;
  bool announced = false;
  const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(hold_ms);
  while (::GetTickCount64() < deadline) {
    PumpMessagesFor(1000);
    std::vector<AttendeeInfo> attendees;
    std::string enumErr;
    int n = 0;
    int control = 0;
    if (sharing.EnumerateAttendees(&attendees, &enumErr)) {
      n = static_cast<int>(attendees.size());
      for (const AttendeeInfo& a : attendees) {
        if (a.control_level > control) control = a.control_level;
      }
    } else {
      n = connected_count;
    }
    if (n > max_seen) max_seen = n;
    DiagOut("attendees=" + std::to_string(n) + "\n");
    if (n > 0 && (!announced || n != last_printed_n || control != last_control)) {
      DiagOut("ATTENDEE_SEEN n=" + std::to_string(n) + " control=" + std::to_string(control) +
              "(" + ControlLevelName(control) + ")\n");
      announced = true;
      last_printed_n = n;
      last_control = control;
    }
  }
  if (max_seen == 0 && connected_count > 0) max_seen = 1;  // enumeration fallback
  DiagOut("attendees.seen=" + std::to_string(max_seen) + "\n");
  const int exit_code = max_seen > 0 ? 0 : 7;
  sharing.Close();
  sharing.Reset();
  return exit_code;
}

int RunDiagRelay(const ServerConfig& cfg) {
  DiagOut("mode=relay\n");
  std::string keyWhy;
  if (!ValidateKey(cfg.key, &keyWhy)) {
    DiagErr("ERROR " + keyWhy + "\n");
    return 6;
  }
  RelayControl relay;
  int last_state = -1;
  relay.SetHandlers(RelayControl::Handlers{
      [&](const std::string& session, const std::string& token, uint32_t ttl) {
        DiagOut("EVENT relay.registered session=" + session + " ttl_s=" + std::to_string(ttl) +
                " tokenLen=" + std::to_string(token.size()) + "\n");
      },
      [&](const std::string& join_id, const std::string& client, const std::string& ask_grant) {
        DiagOut("EVENT relay.join join=" + join_id + " client=" + client +
                " askgrant=" + (ask_grant.empty() ? "0" : "1") + "\n");
      },
      [&](int code, const std::string& text) {
        DiagOut("EVENT relay.error code=" + std::to_string(code) + " " + text + "\n");
      },
      [&](const std::string& reason) { DiagOut("EVENT relay.disconnected reason=" + reason + "\n"); },
      [&](bool connected) {
        const int state = connected ? 1 : 0;
        if (state != last_state) {
          last_state = state;
          DiagOut(std::string("EVENT relay.state connected=") + (connected ? "1" : "0") + "\n");
        }
      }});
  relay.Start(cfg.relay_host, cfg.relay_port, cfg.key, cfg.server_name);
  DiagOut("relay.peer=" + cfg.relay_host + ":" + std::to_string(cfg.relay_port) + "\n");
  if (!relay.WaitRegistered(15000)) {
    const std::string err = relay.fatal() ? relay.fatal_error() : relay.last_error();
    DiagErr("ERROR relay registration failed: " + (err.empty() ? "timeout" : err) + "\n");
    relay.Stop();
    return 6;
  }
  DiagOut("waiting " + std::to_string(cfg.diag_timeout_ms) + "ms on control channel\n");
  const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(cfg.diag_timeout_ms);
  while (::GetTickCount64() < deadline) {
    ::Sleep(100);
  }
  DiagOut("joins=" + std::to_string(relay.join_count()) +
          " reconnects=" + std::to_string(relay.reconnect_count()) + "\n");
  relay.Stop();
  DiagOut("mode=relay result=ok\n");
  return 0;
}

int RunDiagSelfcheck(const ServerConfig& cfg) {
  DiagOut("mode=selfcheck\n");
  int failures = 0;
  auto check = [&](bool ok, const char* name) {
    DiagOut(std::string(ok ? "PASS " : "FAIL ") + name + "\n");
    if (!ok) ++failures;
  };
  check(true, "config.load");
  DiagOut("config.relay=" + cfg.relay_host + ":" + std::to_string(cfg.relay_port) + "\n");
  DiagOut("config.ini=" + cfg.ini_path + " loaded=" + (cfg.ini_loaded ? "1" : "0") + "\n");
  DiagOut("config.logLevel=" + std::string(LogLevelName(cfg.log_level)) + "\n");
  DiagOut("config.controlPolicy=" + std::string(ControlPolicyName(cfg.control_policy)) + "\n");
  std::string keyWhy;
  const bool keyOk = ValidateKey(cfg.key, &keyWhy);
  DiagOut("config.key.valid=" + std::string(keyOk ? "1" : "0") +
          (keyOk ? (" keyHash=" + Sha8(cfg.key)) : (" (" + keyWhy + ")")) + "\n");

  check(proto::ValidKey("ABCDEFGH") && !proto::ValidKey("short"), "proto.ValidKey");
  const std::string reg = proto::BuildReg("ABCDEFGH", "srv");
  proto::Message msg;
  proto::Err perr = proto::Err::kNone;
  std::string detail;
  check(proto::ParseMessage(reg.substr(0, reg.size() - 2), &msg, &perr, &detail) &&
            msg.type == "REG" && msg.version == 1 && msg.args.size() == 2,
        "proto.BuildReg/ParseMessage");
  check(proto::ParseMessage("JOIN 1 0123456789abcdef client", &msg, &perr, &detail) &&
            msg.type == "JOIN" && msg.args.size() == 2,
        "proto.ParseMessage.join");
  check(!proto::ParseMessage("JOIN 0123456789abcdef client", &msg, &perr, &detail) &&
            perr == proto::Err::kBadMessage,
        "proto.ParseMessage.missingVersion");
  check(proto::BuildPing() == "PING 1\r\n" && proto::BuildPong() == "PONG 1\r\n" &&
            proto::BuildBye() == "BYE 1\r\n",
        "proto.versionedControlMessages");

  const std::string prelude = proto::BuildInvitePrelude("<E></E>");
  check(prelude == "INVITE 1 7\r\n<E></E>", "proto.invitePrelude");

  check(Sha8("") == "e3b0c442" && Sha8("abc") == "ba7816bf", "sha256");

  std::string norm;
  path::PathError perrPath = path::PathError::kNone;
  check(path::NormalizeRelative("a/b/c", &norm, &perrPath) && norm == "a\\b\\c",
        "path.normalize");
  check(!path::NormalizeRelative("../evil", &norm, &perrPath), "path.rejectTraversal");

  std::wstring full;
  check(path::JoinUnder(L"C:\\base", "sub\\file.txt", &full, &perrPath), "path.joinUnder");
  check(!path::JoinUnder(L"C:\\base", "..\\escape", &full, &perrPath), "path.rejectEscape");

  sc::Message ping = sc::MakePing(7);
  std::string frame;
  std::string encodeErr;
  check(ping.Encode(&frame, &encodeErr), "sc.encode");
  sc::Message decoded;
  check(decoded.Decode(frame, &encodeErr) && decoded.type() == sc::Type::kPing &&
            decoded.req_id() == 7,
        "sc.decode");

  check(LooksLikeInvitation("<E><A/></E>") && !LooksLikeInvitation("hello"),
        "invitation.looksLike");

  Invitation inv;
  InviteError ierr = InviteError::kNone;
  const std::string sample =
      "<E><A KH=\"x\" ID=\"g\"/><C><T ID=\"1\"><L P=\"50593\" N=\"192.168.1.2\"/></T></C></E>";
  check(inv.Parse(sample, &ierr, &detail) && inv.EndpointCount() == 1, "invitation.parse");
  std::string rewritten;
  check(inv.RewriteToLoopback("127.0.0.1", 12345, &rewritten, &ierr, &detail) &&
            rewritten.find("P=\"12345\"") != std::string::npos &&
            rewritten.find("KH=\"x\"") != std::string::npos,
        "invitation.rewrite");

  const int64_t maxPay = static_cast<int64_t>(sc::kMaxFrame);
  check(maxPay == 4096, "sidechannel.maxFrame");

  DiagOut(std::string("mode=selfcheck result=") + (failures == 0 ? "ok" : "failed") +
          " failures=" + std::to_string(failures) + "\n");
  return failures == 0 ? 0 : 1;
}

namespace {

class HeadlessUi : public UiSink {
 public:
  ServerApp* app = nullptr;

  void OnLogLine(const std::string& line) override { DiagOut("LOG " + line + "\n"); }
  void OnStatus(const std::string& text) override { DiagOut("STATUS " + text + "\n"); }
  void OnInviteInfo(const std::string& text) override { DiagOut("INVITE_INFO " + text + "\n"); }
  void OnVirtualChannelInfo(const std::string& text) override {
    DiagOut("VC_INFO " + text + "\n");
  }
  void OnAttendees(const std::vector<AttendeeRowView>& rows) override {
    for (const AttendeeRowView& r : rows) {
      DiagOut("ATTENDEE id=" + std::to_string(r.id) + " name=" + r.name +
              " level=" + std::to_string(r.level) + " controller=" + (r.controller ? "1" : "0") +
              "\n");
    }
  }
  void OnControlRequest(long id, const std::string& name) override {
    DiagOut("CONTROL_REQUEST id=" + std::to_string(id) + " name=" + name + " (headless: deny)\n");
    if (app) {
      app->PostToMain([this, id]() {
        if (app) app->ResolveControlRequest(id, false);
      });
    }
  }
  void OnSlotEvent(const std::string& text) override { DiagOut("SLOT_EVENT " + text + "\n"); }
  // No local user exists in headless mode: deny explicitly (same policy as
  // OnControlRequest) instead of inheriting the no-op that left the join in
  // ServerApp::pending_ until the client timed out.
  void OnSessionRequest(const std::string& join_id, const std::string& client_name) override {
    DiagOut("SESSION_REQUEST join=" + join_id + " client=" + client_name + " (headless: deny)\n");
    if (app) {
      app->PostToMain([this, join_id]() {
        if (app) app->ResolveSession(join_id, false, "denied by headless diag");
      });
    }
  }
  void OnRelayLost() override { DiagOut("RELAY_LOST\n"); }
  void OnScResponseReady() override {}
  void OnStartFailed(const std::string& why) override { DiagErr("START_FAILED " + why + "\n"); }
};

}  // namespace

int RunDiagServing(const ServerConfig& cfg) {
  DiagOut("mode=serving\n");
  HeadlessUi ui;
  ServerApp app(&ui);
  ui.app = &app;
  std::string err;
  if (!app.Start(cfg, []() {}, &err)) {
    DiagErr("ERROR start failed: " + err + "\n");
    app.Shutdown();
    return 5;
  }
  DiagOut("invitation.len=" + std::to_string(app.invitation().size()) + "\n");
  DiagOut("endpoint.pending\n");

  bool ever_registered = false;
  ULONGLONG last_sweep = ::GetTickCount64();
  const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(cfg.diag_timeout_ms);
  for (;;) {
    app.RunPendingTasks();
    if (app.relay().registered()) ever_registered = true;
    const ULONGLONG now = ::GetTickCount64();
    if (now - last_sweep > 1000) {
      app.SweepSideChannel();
      last_sweep = now;
    }
    if (now >= deadline) break;
    const DWORD wait = ::MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
    if (wait == WAIT_OBJECT_0) {
      MSG msg;
      while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
      }
    }
  }

  DiagOut("endpoint=" + (app.endpoint_address().empty()
                             ? std::string("none")
                             : app.endpoint_address() + ":" + std::to_string(app.endpoint_port())) +
          "\n");
  DiagOut("joins=" + std::to_string(app.relay().join_count()) +
          " slots_connected=" + std::to_string(app.slots().total_connected()) +
          " slots_started=" + std::to_string(app.slots().total_started()) + "\n");
  app.Stop();
  app.Shutdown();
  if (!ever_registered) {
    DiagErr("ERROR relay never registered\n");
    return 6;
  }
  DiagOut("mode=serving result=ok\n");
  return 0;
}

}  // namespace server
}  // namespace rdp




