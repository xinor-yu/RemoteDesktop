#include "rdp_client/relay_link.h"
#include "unified_window.h"

#include <deque>
#include <map>
#include <set>
#include <mutex>
#include <memory>
#include <algorithm>
#include <commctrl.h>
#include <thread>
#include <shellapi.h>

#include <cstdio>

#include "rdp/ask_grant.h"
#include "rdp/log.h"
#include "rdp/protocol.h"
#include "rdp/utf.h"
#include "rdp_client/config.h"

namespace rdpu {
namespace {

constexpr int kIdConnect = 1001;
constexpr int kIdDisconnect = 1002;
constexpr int kIdRequestControl = 1003;
constexpr int kIdApplyRelay = 1004;
constexpr int kIdCopyId = 1005;
constexpr int kIdFullscreen = 1008;
constexpr int kIdRevokeControl = 1009;
constexpr int kIdAutoLan = 1010;
constexpr int kIdRefreshDevices = 1011;
constexpr int kIdClearLog = 1013;
constexpr int kIdKickAttendees = 1014;
constexpr int kIdDiagHit = 1012;
static HFONT g_uiFont = nullptr;

// --- dev diagnostics (S1c-1c): AskChannel probe, not part of normal flow ---
static std::unique_ptr<rdpc::AskChannel> g_askChannel;
static std::string g_lastAskId;
static std::mutex g_askMu;
static std::deque<std::string> g_askPending;
static HWND g_askTargetWnd = nullptr;
constexpr UINT WM_APP_ASK_LINE = WM_APP + 18;
constexpr int kIdTargetLabel = 1030;
constexpr int kIdAdvanced = 1007;
constexpr int kIdAskTarget = 1031;
constexpr int kIdAskSend = 1032;
constexpr int kIdAskStatus = 1033;

// Application-request UI state (S1c-2 step 2).
enum class AskUiState { kIdle, kSending, kWaiting, kAccepted, kDenied, kExpired, kFailed };
static AskUiState g_askUi = AskUiState::kIdle;
static std::string g_askCurrentId;   // ask id of the outstanding request
static std::string g_askToken;       // conn token bound to g_askCurrentId
static std::string g_askTargetDevice;   // device we asked to control
static std::string g_pendingConnToken;   // token handed to the next CONN (cleared after use)
static bool g_askWantControl = false;
static int g_askControlAttempts = 0;   // deferred control-request retries
constexpr UINT WM_APP_ASK_CONNECT = WM_APP + 19;
static HWND g_askStatusLabel = nullptr;
static bool g_askRetryPending = false;
static std::string g_askRetryTarget;
constexpr UINT_PTR kAskRetryTimer = 5;
constexpr UINT_PTR kAskControlTimer = 6;
constexpr int kAskRetryDelayMs = 300;
// A fresh viewer can still reject RequestControl with E_UNEXPECTED until the
// attendee actually attaches, which may take longer than the first 2s on a slow
// link. Retry briefly instead of failing the automatic control acquisition.
constexpr int kAskControlInitialDelayMs = 2000;
constexpr int kAskControlRetryMs = 500;
constexpr int kAskControlMaxAttempts = 24;  // 2s + 24*0.5s ~= 14s budget

constexpr UINT WM_APP_TASKS = WM_APP + 10;
constexpr UINT WM_APP_SINK = WM_APP + 11;
constexpr UINT WM_APP_SESSION_REQ = WM_APP + 12;
constexpr UINT WM_APP_CONTROL_REQ = WM_APP + 13;
constexpr UINT WM_APP_DISCOVERY = WM_APP + 14;
constexpr UINT WM_APP_RELAY_READY = WM_APP + 15;
constexpr UINT WM_APP_TOGGLE_FULLSCREEN = WM_APP + 16;
constexpr UINT WM_APP_EXIT_FS = WM_APP + 17;
WNDPROC g_exitBtnProc = nullptr;
volatile LONG g_kbCalls = 0;
HHOOK g_kbHook = nullptr;
HWND g_kbTarget = nullptr;
LRESULT CALLBACK KbHookProc(int code, WPARAM wp, LPARAM lp) {
  if (code == HC_ACTION && (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)) {
    // calls = number of key-DOWN events observed by this hook.
    ::InterlockedIncrement(&g_kbCalls);
    auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
    if (k->vkCode == VK_ESCAPE) { ::PostMessageW(g_kbTarget, WM_APP_EXIT_FS, 0, 0); return 1; }
    if (k->vkCode == VK_F11) { ::PostMessageW(g_kbTarget, WM_APP_TOGGLE_FULLSCREEN, 0, 0); return 1; }
  }
  return ::CallNextHookEx(g_kbHook, code, wp, lp);
}
LRESULT CALLBACK ExitBtnProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_LBUTTONUP) {
    if (HWND owner = ::GetWindow(h, GW_OWNER)) ::PostMessageW(owner, WM_APP_EXIT_FS, 0, 0);
    return 0;
  }
  return ::CallWindowProcW(g_exitBtnProc, h, m, w, l);
}
constexpr uint16_t kDiscoveryPort = 47830;
constexpr int kIdDeviceList = 1006;

const wchar_t kWindowClass[] = L"RdpUnifiedMainWindow";
const wchar_t kPaneClass[] = L"RdpUnifiedViewerPane";

constexpr int kMargin = 12;
constexpr int kRowH = 28;
constexpr int kLabelW = 96;
constexpr int kLogH = 160;

std::wstring W(const std::string& s) { return rdp::ToWide(s); }

LRESULT CALLBACK PaneProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_ERASEBKGND: {
      HDC dc = reinterpret_cast<HDC>(wp);
      RECT rc;
      ::GetClientRect(hwnd, &rc);
      HBRUSH b = ::CreateSolidBrush(RGB(16, 16, 20));
      ::FillRect(dc, &rc, b);
      ::DeleteObject(b);
      return 1;
    }
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = ::BeginPaint(hwnd, &ps);
      RECT rc;
      ::GetClientRect(hwnd, &rc);
      HBRUSH b = ::CreateSolidBrush(RGB(16, 16, 20));
      ::FillRect(dc, &rc, b);
      ::DeleteObject(b);
      ::EndPaint(hwnd, &ps);
      return 0;
    }
    default:
      break;
  }
  return ::DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

UnifiedWindow::UnifiedWindow() = default;
UnifiedWindow::~UnifiedWindow() = default;


bool UnifiedWindow::Create(HINSTANCE instance, const AppConfig& cfg, std::string* err) {
  instance_ = instance;
  cfg_ = cfg;

  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = &UnifiedWindow::WndProcThunk;
  wc.hInstance = instance;
  wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
  wc.lpszClassName = kWindowClass;
  if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    if (err) *err = "注册窗口类失败";
    return false;
  }

  WNDCLASSEXW pc = {};
  pc.cbSize = sizeof(pc);
  pc.style = CS_HREDRAW | CS_VREDRAW;
  pc.lpfnWndProc = PaneProc;
  pc.hInstance = instance;
  pc.hbrBackground = nullptr;
  pc.lpszClassName = kPaneClass;
  ::RegisterClassExW(&pc);

  HDC screenDc = ::GetDC(nullptr);
  dpi_ = screenDc ? ::GetDeviceCaps(screenDc, LOGPIXELSY) : 96;
  if (screenDc) ::ReleaseDC(nullptr, screenDc);
  if (dpi_ < 96) dpi_ = 96;

  RECT work = {};
  ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  const int maxW = (work.right > work.left) ? (work.right - work.left) * 92 / 100 : 1280;
  const int maxH = (work.bottom > work.top) ? (work.bottom - work.top) * 92 / 100 : 840;
  const int initW = (S(1040) < maxW) ? S(1040) : maxW;
  const int initH = (S(740) < maxH) ? S(740) : maxH;

  hwnd_ = ::CreateWindowExW(0, kWindowClass, L"远程桌面 — 统一客户端", WS_OVERLAPPEDWINDOW,
                            CW_USEDEFAULT, CW_USEDEFAULT, initW, initH, nullptr, nullptr, instance, this);
  if (!hwnd_) {
    if (err) *err = "创建主窗口失败";
    return false;
  }
  ::ShowWindow(hwnd_, SW_SHOW);
  if (!::RegisterHotKey(hwnd_, 1, 0, VK_F11)) {
    rdp::Logger::Instance().Error("fullscreen.hotkey", rdp::Fields().Add("key", "F11_startup").str());
  }
  ::UpdateWindow(hwnd_);
  return true;
}

int UnifiedWindow::RunMessageLoop() {
  MSG msg;
  while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
    ::TranslateMessage(&msg);
    ::DispatchMessageW(&msg);
  }
  return static_cast<int>(msg.wParam);
}

namespace {
const wchar_t* AskStateText(AskUiState s) {
  switch (s) {
    case AskUiState::kIdle: return L"";
    case AskUiState::kSending: return L"正在发送申请…";
    case AskUiState::kWaiting: return L"申请已送达，等待对方审批…";
    case AskUiState::kAccepted: return L"对方已接受，准备建立连接";
    case AskUiState::kDenied: return L"对方拒绝了这个申请";
    case AskUiState::kExpired: return L"申请已过期（对方未在 30 秒内处理）";
    case AskUiState::kFailed: return L"申请发送失败，请检查 Relay 连接";
  }
  return L"";
}

void SetAskUi(AskUiState s) {
  g_askUi = s;
  if (g_askStatusLabel) ::SetWindowTextW(g_askStatusLabel, AskStateText(s));
  rdp::Logger::Instance().Info("ask_ui.state",
      rdp::Fields().Add("state", static_cast<long long>(s))
          .Add("has_token", g_askToken.empty() ? "0" : "1").str());
}

void SetAskStatusText(const wchar_t* text) {
  if (g_askStatusLabel) ::SetWindowTextW(g_askStatusLabel, text);
}

// --- target-side approval dialog (modeless; never blocks the read loop) ---
constexpr int kAskDlgAccept = 1;
constexpr int kAskDlgReject = 2;
static std::map<std::string, HWND> g_askDialogs;
// askId -> handled timestamp (ms). Kept bounded by a TTL sweep so a long-running
// session never accumulates a record for every request it has ever seen.
static std::map<std::string, uint64_t> g_askHandled;
constexpr uint64_t kAskHandledTtlMs = 5 * 60 * 1000;  // 5 minutes

void SweepAskHandled() {
  const uint64_t now = ::GetTickCount64();
  for (auto it = g_askHandled.begin(); it != g_askHandled.end();) {
    if (now - it->second > kAskHandledTtlMs) it = g_askHandled.erase(it);
    else ++it;
  }
}

// Locally accepted ASK ids. The approver below consumes one exactly once when a
// JOIN carrying askgrant=<id> arrives; record/clear run on the UI thread while
// Consume runs on the relay control read thread (thread-safe by construction).
static rdp::AskGrantStore g_acceptedAsks;

void FinishAskDialog(HWND dlg, const std::string& askId, const char* decision) {
  if (g_askHandled.count(askId)) { ::DestroyWindow(dlg); return; }
  SweepAskHandled();
  g_askHandled[askId] = ::GetTickCount64();
  if (decision) {
    // The accepted id becomes the single-use askgrant credential; deny/close
    // must not leave a stale credential behind.
    if (std::string(decision) == "accept") {
      g_acceptedAsks.Record(askId);
    } else {
      g_acceptedAsks.Clear(askId);
    }
    if (g_askChannel) {
      std::string err;
      const bool ok = g_askChannel->SendRsp(askId, decision, &err);
      rdp::Logger::Instance().Info("ask_approval.decision",
          rdp::Fields().Add("ask", askId).Add("decision", decision).Add("ok", ok ? "1" : "0").str());
    }
  }
  ::DestroyWindow(dlg);
}

// Closes a still-open approval dialog without sending a response (used when the
// relay reports the request expired).
void CloseApprovalDialog(const std::string& askId) {
  const auto it = g_askDialogs.find(askId);
  if (it == g_askDialogs.end()) return;
  FinishAskDialog(it->second, askId, nullptr);
}

LRESULT CALLBACK AskDialogProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
  auto* id = reinterpret_cast<std::string*>(::GetWindowLongPtrW(dlg, GWLP_USERDATA));
  switch (msg) {
    case WM_COMMAND:
      if (!id) return 0;
      if (LOWORD(wp) == kAskDlgAccept) FinishAskDialog(dlg, *id, "accept");
      else if (LOWORD(wp) == kAskDlgReject) FinishAskDialog(dlg, *id, "deny");
      return 0;
    case WM_CLOSE:
      if (id) FinishAskDialog(dlg, *id, "deny");  // closing counts as deny
      return 0;
    case WM_DESTROY:
      if (id) {
        g_askDialogs.erase(*id);
        delete id;
        ::SetWindowLongPtrW(dlg, GWLP_USERDATA, 0);
      }
      return 0;
    case WM_NCCREATE:
      break;
  }
  return ::DefWindowProcW(dlg, msg, wp, lp);
}

void OpenApprovalDialog(HWND owner, const rdpc::AskEvent& ev) {
  SweepAskHandled();
  if (g_askHandled.count(ev.askId) || g_askDialogs.count(ev.askId)) return;  // duplicate
  static bool clsReady = false;
  if (!clsReady) {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &AskDialogProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"RdpAskApproval";
    ::RegisterClassExW(&wc);
    clsReady = true;
  }
  const int offset = static_cast<int>(g_askDialogs.size()) * 24;
  int dlgX = CW_USEDEFAULT;
  int dlgY = CW_USEDEFAULT;
  if (owner && ::IsWindow(owner)) {
    RECT orct = {};
    ::GetWindowRect(owner, &orct);
    dlgX = orct.left + (orct.right - orct.left - 420) / 2 + offset;
    dlgY = orct.top + (orct.bottom - orct.top - 180) / 2 + offset;
  }
  HWND dlg = ::CreateWindowExW(WS_EX_DLGMODALFRAME, L"RdpAskApproval", L"远程控制申请",
                              WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                              dlgX, dlgY, 420, 180, owner, nullptr,
                              ::GetModuleHandleW(nullptr), nullptr);
  if (!dlg) return;
  ::SetWindowLongPtrW(dlg, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(new std::string(ev.askId)));
  std::wstring who = L"申请方：";
  if (!ev.askerName.empty()) {
    who += W(ev.askerName) + L"  (" + W(ev.askerKey) + L")";
  } else {
    who += W(ev.askerKey);
  }
  who += L"\r\n对方申请连接并控制本机桌面，是否允许？";
  HWND st = ::CreateWindowExW(0, L"STATIC", who.c_str(), WS_CHILD | WS_VISIBLE | SS_LEFT,
                              18, 16, 380, 64, dlg, nullptr, ::GetModuleHandleW(nullptr), nullptr);
  HWND b1 = ::CreateWindowExW(0, L"BUTTON", L"允许控制", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                              180, 98, 102, 32, dlg, reinterpret_cast<HMENU>(kAskDlgAccept),
                              ::GetModuleHandleW(nullptr), nullptr);
  HWND b2 = ::CreateWindowExW(0, L"BUTTON", L"拒绝", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                              294, 98, 96, 32, dlg, reinterpret_cast<HMENU>(kAskDlgReject),
                              ::GetModuleHandleW(nullptr), nullptr);
  if (g_uiFont) {
    ::SendMessageW(st, WM_SETFONT, reinterpret_cast<WPARAM>(g_uiFont), TRUE);
    ::SendMessageW(b1, WM_SETFONT, reinterpret_cast<WPARAM>(g_uiFont), TRUE);
    ::SendMessageW(b2, WM_SETFONT, reinterpret_cast<WPARAM>(g_uiFont), TRUE);
  }
  g_askDialogs[ev.askId] = dlg;
  rdp::Logger::Instance().Info("ask_approval.open",
      rdp::Fields().Add("ask", ev.askId).Add("asker_len", static_cast<long long>(ev.askerKey.size())).str());
}


void OnAskEvent(const rdpc::AskEvent& ev) {
  switch (ev.kind) {
    case AskKind::kAsked:
      if (g_askUi == AskUiState::kSending) { g_askCurrentId = ev.askId; SetAskUi(AskUiState::kWaiting); }
      break;
    case AskKind::kAskRsp:
      if (!g_askCurrentId.empty() && ev.askId == g_askCurrentId) {
        // Response to our own outgoing ASK.
        if (ev.decision == "accept") {
          g_askToken = ev.connToken;
          SetAskUi(AskUiState::kAccepted);
          if (g_askTargetWnd) ::PostMessageW(g_askTargetWnd, WM_APP_ASK_CONNECT, 0, 0);
        } else if (ev.decision == "deny") {
          g_askToken.clear();
          SetAskUi(AskUiState::kDenied);
        } else {
          g_askToken.clear();
          SetAskUi(AskUiState::kExpired);
        }
      } else if (ev.decision == "expired") {
        // Target-side: the relay told us a pending ASKREQ we were showing has
        // expired. Close that dialog and drop any recorded acceptance so a stale
        // accept can no longer act.
        CloseApprovalDialog(ev.askId);
        g_acceptedAsks.Clear(ev.askId);
        rdp::Logger::Instance().Info("ask_approval.expired",
            rdp::Fields().Add("ask", ev.askId).str());
      }
      break;
    case AskKind::kAskReq:
      g_lastAskId = ev.askId;  // pending approval
      OpenApprovalDialog(g_askTargetWnd, ev);
      break;
    default:
      break;
  }
}
}  // namespace

LRESULT CALLBACK UnifiedWindow::WndProcThunk(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  UnifiedWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
    self = static_cast<UnifiedWindow*>(cs->lpCreateParams);
    ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    if (self) self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<UnifiedWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (msg == WM_APP + 18) {
    rdp::Logger::Instance().Info("dbg.wm_ask_line", rdp::Fields().Add("self", self ? "1" : "0").str());
  }
  if (self) return self->WndProc(msg, wp, lp);
  return ::DefWindowProcW(hwnd, msg, wp, lp);
}

void UnifiedWindow::BuildUi() {
  HDC hdc = ::GetDC(hwnd_);
  const int dpiY = hdc ? ::GetDeviceCaps(hdc, LOGPIXELSY) : dpi_;
  if (hdc) ::ReleaseDC(hwnd_, hdc);
  if (dpiY >= 96) dpi_ = dpiY;

  font_ = ::CreateFontW(-::MulDiv(9, dpi_, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                        DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
  if (!font_) font_ = static_cast<HFONT>(::GetStockObject(DEFAULT_GUI_FONT));
  g_uiFont = font_;

  boldFont_ = ::CreateFontW(-::MulDiv(9, dpi_, 72), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
  if (!boldFont_) boldFont_ = font_;

  monoFont_ = ::CreateFontW(-::MulDiv(10, dpi_, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            FIXED_PITCH | FF_MODERN, L"Consolas");
  if (!monoFont_) monoFont_ = static_cast<HFONT>(::GetStockObject(ANSI_FIXED_FONT));

  bannerControlledBrush_ = ::CreateSolidBrush(RGB(198, 40, 40));
  bannerViewedBrush_ = ::CreateSolidBrush(RGB(217, 119, 6));

  const std::wstring dev = L"本机设备: " + W(cfg_.displayName) + L"    设备 ID: " + W(cfg_.deviceId);
  deviceLabel_ = ::CreateWindowExW(0, L"STATIC", dev.c_str(), WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                 0, 0, 10, 10, hwnd_, nullptr, instance_, nullptr);

  relayLabel_ = ::CreateWindowExW(0, L"STATIC", L"Relay:", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                  0, 0, 10, 10, hwnd_, nullptr, instance_, nullptr);
  relayEdit_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", W(cfg_.relayHost).c_str(),
                                 WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 10, 10, hwnd_, nullptr,
                                 instance_, nullptr);
  relayPortEdit_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", std::to_wstring(cfg_.relayPort).c_str(),
                                     WS_CHILD | WS_VISIBLE | ES_NUMBER, 0, 0, 10, 10, hwnd_, nullptr,
                                     instance_, nullptr);
  ::CreateWindowExW(0, L"BUTTON", L"应用 Relay", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                   0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(kIdApplyRelay), instance_, nullptr);
  autoLanBtn_ = ::CreateWindowExW(0, L"BUTTON", L"自动局域网", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                  0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(kIdAutoLan), instance_, nullptr);
  clearLogBtn_ = ::CreateWindowExW(0, L"BUTTON", L"清空日志", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                   0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(kIdClearLog), instance_, nullptr);
  relayTlsCheck_ = ::CreateWindowExW(0, L"BUTTON", L"启用 TLS 加密", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                     0, 0, 10, 10, hwnd_, nullptr, instance_, nullptr);
  ::SendMessageW(relayTlsCheck_, BM_SETCHECK, cfg_.relayTls ? BST_CHECKED : BST_UNCHECKED, 0);
  relayTokenLabel_ = ::CreateWindowExW(0, L"STATIC", L"鉴权 Token:", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                       0, 0, 10, 10, hwnd_, nullptr, instance_, nullptr);
  relayTokenEdit_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", W(cfg_.relayToken).c_str(),
                                      WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_PASSWORD, 0, 0, 10, 10,
                                      hwnd_, nullptr, instance_, nullptr);
  relayPinLabel_ = ::CreateWindowExW(0, L"STATIC", L"证书指纹(可选):", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                     0, 0, 10, 10, hwnd_, nullptr, instance_, nullptr);
  relayPinEdit_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", W(cfg_.relayTlsPin).c_str(),
                                    WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 10, 10,
                                    hwnd_, nullptr, instance_, nullptr);

  ::CreateWindowExW(0, L"BUTTON", L"复制 ID", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                    hwnd_, reinterpret_cast<HMENU>(kIdCopyId), instance_, nullptr);
  ::CreateWindowExW(0, L"BUTTON", L"高级设置", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                    hwnd_, reinterpret_cast<HMENU>(kIdAdvanced), instance_, nullptr);

  ::CreateWindowExW(0, L"STATIC", L"目标设备 ID:", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE, 0, 0, 10, 10,
                    hwnd_, reinterpret_cast<HMENU>(kIdTargetLabel), instance_, nullptr);
  targetEdit_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                  WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 10, 10, hwnd_, nullptr,
                                  instance_, nullptr);
  ::CreateWindowExW(0, L"BUTTON", L"连接观看", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10, hwnd_,
                    reinterpret_cast<HMENU>(kIdConnect), instance_, nullptr);
  ::CreateWindowExW(0, L"BUTTON", L"请对方控制", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10, hwnd_,
                    reinterpret_cast<HMENU>(kIdAskSend), instance_, nullptr);
  ::CreateWindowExW(0, L"BUTTON", L"断开", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10, hwnd_,
                    reinterpret_cast<HMENU>(kIdDisconnect), instance_, nullptr);
  ::CreateWindowExW(0, L"BUTTON", L"全屏", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                    hwnd_, reinterpret_cast<HMENU>(kIdFullscreen), instance_, nullptr);
  ::CreateWindowExW(0, L"BUTTON", L"请求控制", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 10, 10,
                    hwnd_, reinterpret_cast<HMENU>(kIdRequestControl), instance_, nullptr);

  statusLabel_ = ::CreateWindowExW(0, L"STATIC", L"启动中…", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                   0, 0, 10, 10, hwnd_, nullptr, instance_, nullptr);
  g_askStatusLabel = ::CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_RIGHT | SS_CENTERIMAGE,
                                       0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(kIdAskStatus),
                                       instance_, nullptr);

  // Controlled-side status banner (hidden when no remote attendee is connected).
  controlledBanner_ = ::CreateWindowExW(0, L"STATIC", L"", WS_CHILD | SS_LEFT | SS_CENTERIMAGE,
                                        0, 0, 10, 10, hwnd_, nullptr, instance_, nullptr);
  revokeBtn_ = ::CreateWindowExW(0, L"BUTTON", L"撤销控制", WS_CHILD | BS_PUSHBUTTON,
                                 0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(kIdRevokeControl),
                                 instance_, nullptr);
  kickAttendeesBtn_ = ::CreateWindowExW(0, L"BUTTON", L"断开对方", WS_CHILD | BS_PUSHBUTTON,
                                        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(kIdKickAttendees),
                                        instance_, nullptr);

  viewerPane_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, kPaneClass, L"", WS_CHILD | WS_VISIBLE,
                                  0, 0, 10, 10, hwnd_, nullptr, instance_, nullptr);

  deviceHeader_ = ::CreateWindowExW(0, L"STATIC", L"局域网在线设备 (0)",
                                    WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                    0, 0, 10, 10, hwnd_, nullptr, instance_, nullptr);
  refreshDevicesBtn_ = ::CreateWindowExW(0, L"BUTTON", L"刷新", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                         0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(kIdRefreshDevices),
                                         instance_, nullptr);
  deviceList_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(kIdDeviceList), instance_, nullptr);
  logEdit_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                               WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY |
                                   ES_AUTOVSCROLL,
                               0, 0, 10, 10, hwnd_, nullptr, instance_, nullptr);

  // Ordinary users never need the relay address: keep it behind 高级设置.
  ::ShowWindow(logEdit_, SW_HIDE);
  ::ShowWindow(relayLabel_, SW_HIDE);
  ::ShowWindow(relayEdit_, SW_HIDE);
  ::ShowWindow(relayPortEdit_, SW_HIDE);
  ::ShowWindow(relayTlsCheck_, SW_HIDE);
  ::ShowWindow(relayTokenLabel_, SW_HIDE);
  ::ShowWindow(relayTokenEdit_, SW_HIDE);
  ::ShowWindow(relayPinLabel_, SW_HIDE);
  ::ShowWindow(relayPinEdit_, SW_HIDE);
  ::ShowWindow(::GetDlgItem(hwnd_, kIdApplyRelay), SW_HIDE);
  ::ShowWindow(autoLanBtn_, SW_HIDE);
  ::ShowWindow(clearLogBtn_, SW_HIDE);

  // Apply DPI-scaled fonts to all child controls.
  for (HWND child = ::GetWindow(hwnd_, GW_CHILD); child; child = ::GetWindow(child, GW_HWNDNEXT)) {
    if (child == logEdit_) {
      ::SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(monoFont_), TRUE);
    } else if (child == controlledBanner_ || child == deviceLabel_ || child == deviceHeader_) {
      ::SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(boldFont_), TRUE);
    } else {
      ::SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
    }
  }
}

void UnifiedWindow::Layout() {
  if (!hwnd_ || relayouting_) return;
  relayouting_ = true;
  RECT rc = {};
  ::GetClientRect(hwnd_, &rc);
  const int w = rc.right - rc.left;
  const int h = rc.bottom - rc.top;
  auto move = [](HWND c, int x, int y, int cw, int ch) {
    if (c) ::MoveWindow(c, x, y, cw > 0 ? cw : 1, ch > 0 ? ch : 1, TRUE);
  };

  if (fullscreen_) {
    // Fullscreen owns the whole client area; only the exit entry floats on top.
    move(viewerPane_, 0, 0, w, h);
    if (viewer_) UpdateViewerLayout();
    relayouting_ = false;
    return;
  }

  // ---- region A: device bar ------------------------------------------------
  const int pad = S(12);
  const int gap = S(6);
  const int barY = S(8);
  const int barH = S(30);
  const int advW = S(90);
  const int copyW = S(82);
  move(deviceLabel_, pad, barY, w - pad * 2 - copyW - advW - gap * 2, barH);
  move(::GetDlgItem(hwnd_, kIdCopyId), w - pad - advW - gap - copyW, barY, copyW, barH);
  move(::GetDlgItem(hwnd_, kIdAdvanced), w - pad - advW, barY, advW, barH);

  // ---- region B: unified target ID + action toolbar ------------------------
  const int tbY = barY + barH + gap;
  const int tbH = S(30);
  const int lblW = S(104);
  move(::GetDlgItem(hwnd_, kIdTargetLabel), pad, tbY, lblW, tbH);
  int x = pad + lblW + gap;
  const int btnW[5] = {S(86), S(86), S(62), S(86), S(62)};
  const int btnIds[5] = {kIdConnect, kIdAskSend, kIdDisconnect, kIdRequestControl, kIdFullscreen};
  const int fixed = btnW[0] + btnW[1] + btnW[2] + btnW[3] + btnW[4] + 5 * gap;
  int editW = w - x - fixed - pad;
  if (editW < S(120)) editW = S(120);
  move(targetEdit_, x, tbY, editW, tbH);
  x += editW + gap;
  for (int i = 0; i < 5; ++i) {
    move(::GetDlgItem(hwnd_, btnIds[i]), x, tbY, btnW[i], tbH);
    x += btnW[i] + gap;
  }

  // ---- region C: status line + ASK status ---------------------------------
  const int stY = tbY + tbH + gap;
  const int stH = S(22);
  const int askStatusW = (w > S(680)) ? S(300) : S(180);
  move(statusLabel_, pad, stY, w - pad * 2 - askStatusW - gap, stH);
  if (g_askStatusLabel) move(g_askStatusLabel, w - pad - askStatusW, stY, askStatusW, stH);

  int paneTop = stY + stH + gap;

  // ---- region D: controlled-side alert banner (visible when viewed/controlled)
  if (beingControlled_ || beingViewed_) {
    const int banH = S(34);
    const int kickW = S(96);
    const int revW = beingControlled_ ? S(96) : 0;
    const int rightReserve = kickW + gap + (revW ? revW + gap : 0);
    move(controlledBanner_, pad, paneTop, w - pad * 2 - rightReserve, banH);
    ::ShowWindow(controlledBanner_, SW_SHOW);
    if (beingControlled_) {
      move(revokeBtn_, w - pad - kickW - gap - revW, paneTop + 1, revW, banH - 2);
      ::ShowWindow(revokeBtn_, SW_SHOW);
    } else {
      ::ShowWindow(revokeBtn_, SW_HIDE);
    }
    move(kickAttendeesBtn_, w - pad - kickW, paneTop + 1, kickW, banH - 2);
    ::ShowWindow(kickAttendeesBtn_, SW_SHOW);
    paneTop += banH + gap;
  } else {
    if (controlledBanner_) ::ShowWindow(controlledBanner_, SW_HIDE);
    if (revokeBtn_) ::ShowWindow(revokeBtn_, SW_HIDE);
    if (kickAttendeesBtn_) ::ShowWindow(kickAttendeesBtn_, SW_HIDE);
  }

  // ---- region E: advanced relay settings ----------------------------------
  if (advancedShown_) {
    const int rowH = S(30);
    int rx = pad;
    const int rLblW = S(56);
    const int rHostW = S(190);
    const int rPortW = S(72);
    const int rTlsW = S(132);
    const int rApplyW = S(96);
    const int rAutoW = S(96);
    const int rClrW = S(84);
    move(relayLabel_, rx, paneTop, rLblW, rowH); rx += rLblW + gap;
    move(relayEdit_, rx, paneTop, rHostW, rowH); rx += rHostW + gap;
    move(relayPortEdit_, rx, paneTop, rPortW, rowH); rx += rPortW + gap;
    move(relayTlsCheck_, rx, paneTop, rTlsW, rowH); rx += rTlsW + gap;
    move(::GetDlgItem(hwnd_, kIdApplyRelay), rx, paneTop, rApplyW, rowH); rx += rApplyW + gap;
    move(autoLanBtn_, rx, paneTop, rAutoW, rowH); rx += rAutoW + gap;
    move(clearLogBtn_, rx, paneTop, rClrW, rowH);
    paneTop += rowH + gap;

    int tx = pad;
    const int tLblW = S(96);
    const int tEditW = S(190);
    const int pLblW = S(128);
    move(relayTokenLabel_, tx, paneTop, tLblW, rowH); tx += tLblW + gap;
    move(relayTokenEdit_, tx, paneTop, tEditW, rowH); tx += tEditW + gap * 2;
    move(relayPinLabel_, tx, paneTop, pLblW, rowH); tx += pLblW + gap;
    const int pinW = w - pad - tx;
    move(relayPinEdit_, tx, paneTop, pinW > S(120) ? pinW : S(120), rowH);
    paneTop += rowH + gap;
  }
  const int logH = advancedShown_ ? S(180) : 0;
  const int paneBottom = h - pad - (logH ? logH + gap : 0);
  // Always display the left LAN Online Devices sidebar so peers appear immediately
  // without shifting the layout unexpectedly.
  const int listW = S(268);
  const int hdrH = S(26);
  const int refBtnW = S(58);
  move(deviceHeader_, pad, paneTop, listW - refBtnW - gap, hdrH);
  move(refreshDevicesBtn_, pad + listW - refBtnW, paneTop, refBtnW, hdrH);
  move(deviceList_, pad, paneTop + hdrH + S(4), listW, paneBottom - paneTop - hdrH - S(4));
  ::ShowWindow(deviceHeader_, SW_SHOW);
  ::ShowWindow(refreshDevicesBtn_, SW_SHOW);
  ::ShowWindow(deviceList_, SW_SHOW);
  move(viewerPane_, pad + listW + gap, paneTop,
       w - pad * 2 - listW - gap, paneBottom - paneTop);
  if (logH) move(logEdit_, pad, paneBottom + gap, w - pad * 2, logH);

  // ---- geometry self-check (RDP_UI_DEBUG=1) --------------------------------
  wchar_t dbg[16] = {};
  if (::GetEnvironmentVariableW(L"RDP_UI_DEBUG", dbg, 15) > 0 && dbg[0] == L'1') {
    auto logRect = [](const char* name, HWND c) {
      if (!c) return;
      RECT r = {};
      ::GetWindowRect(c, &r);
      rdp::Logger::Instance().Info(
          "ui.rect", rdp::Fields().Add("name", name)
                         .Add("x", static_cast<long long>(r.left)).Add("y", static_cast<long long>(r.top))
                         .Add("w", static_cast<long long>(r.right - r.left))
                         .Add("h", static_cast<long long>(r.bottom - r.top)).str());
    };
    logRect("toolbar.connect", ::GetDlgItem(hwnd_, kIdConnect));
    logRect("toolbar.fullscreen", ::GetDlgItem(hwnd_, kIdFullscreen));
    logRect("viewerPane", viewerPane_);
    RECT pr = {}, fr = {};
    if (::GetWindowRect(viewerPane_, &pr) && ::GetWindowRect(::GetDlgItem(hwnd_, kIdFullscreen), &fr)) {
      const bool overlap = !(fr.right <= pr.left || fr.left >= pr.right || fr.bottom <= pr.top || fr.top >= pr.bottom);
      rdp::Logger::Instance().Info("ui.check",
                                   rdp::Fields().Add("viewer_overlaps_toolbar", overlap ? "1" : "0").str());
    }
  }

  relayouting_ = false;
  if (viewer_) UpdateViewerLayout();
}

void UnifiedWindow::AppendLog(int level, const std::string& line) {
  // Filter noisy internal COM/debug lines from the user-facing log box
  // (full technical details remain in remotedesktop.log).
  if (level <= 2) {
    if (line.find("no controller to revoke") != std::string::npos ||
        line.find("colorDepth") != std::string::npos ||
        line.find("sha8=") != std::string::npos ||
        line.find("虚拟通道") != std::string::npos) {
      return;
    }
  }
  const wchar_t* tag = L"信息";
  if (level <= 1) tag = L"调试";
  else if (level == 3) tag = L"警告";
  else if (level >= 4) tag = L"错误";
  SYSTEMTIME st;
  ::GetLocalTime(&st);
  wchar_t prefix[64] = {};
  _snwprintf_s(prefix, 64, _TRUNCATE, L"[%02u:%02u:%02u %s] ", st.wHour, st.wMinute, st.wSecond, tag);
  std::wstring text = prefix + W(line) + L"\r\n";
  const int len = ::GetWindowTextLengthW(logEdit_);
  ::SendMessageW(logEdit_, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
  ::SendMessageW(logEdit_, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(text.c_str()));
  ::SendMessageW(logEdit_, EM_SCROLLCARET, 0, 0);
}

void UnifiedWindow::SetNetworkState(NetworkState s, const std::string& detail) {
  net_state_ = s;
  const char* name = "NOT_READY";
  if (s == NetworkState::kStarting) name = "STARTING";
  else if (s == NetworkState::kOnline) name = "ONLINE";
  else if (s == NetworkState::kFailed) name = "FAILED";
  rdp::Logger::Instance().Info("net.state",
                               rdp::Fields().Add("state", name).Add("detail", detail).str());
  UpdateStatusBar();
}

void UnifiedWindow::UpdateStatusBar() {
  // Single writer for the status bar. The server's own status wins over the
  // network-state default: before this, every SetStatus() text was thrown away
  // and the bar showed a canned string, so a blocked or rejected relay looked
  // like a plain "正在连接网络服务…" that never changed.
  std::wstring text = server_state_text_;
  if (text.empty()) {
    text = L"网络尚未就绪";
    switch (net_state_) {
      case NetworkState::kStarting: text = L"正在连接网络服务…"; break;
      case NetworkState::kOnline: text = L"已上线，等待其他电脑连接"; break;
      case NetworkState::kFailed: text = L"网络服务启动失败，请检查程序文件是否完整或网络设置"; break;
      case NetworkState::kNotReady: default: text = L"网络尚未就绪"; break;
    }
  }
  text += L"   |   在线设备 " + std::to_wstring(devices_.size());
  if (!relay_label_text_.empty()) text += L"   |   Relay " + W(relay_label_text_);
  text += L"   |   按 ESC 或 F11 退出全屏";
  ::SetWindowTextW(statusLabel_, text.c_str());
}

void UnifiedWindow::SetStatus(const std::string& text) {
  // Keep the newest server/relay state. A long line is clipped for the bar only;
  // the log pane and remotedesktop.log always get the full text.
  server_state_text_ = W(text);
  if (server_state_text_.size() > 160) server_state_text_ = server_state_text_.substr(0, 160) + L"…";
  UpdateStatusBar();
}

void UnifiedWindow::OnLogLine(const std::string& line) {
  PostSink([this, line]() {
    AppendLog(2, line);
    if ((g_askUi == AskUiState::kSending || g_askUi == AskUiState::kWaiting) &&
        line.find("中继错误") != std::string::npos) {
      g_askCurrentId.clear();
      g_askToken.clear();
      if (line.find("1015") != std::string::npos) {
        g_askUi = AskUiState::kFailed;
        SetAskStatusText(L"目标设备未在线（请确认双方连接同一 Relay）");
      } else if (line.find("1014") != std::string::npos) {
        g_askUi = AskUiState::kFailed;
        SetAskStatusText(L"不能向本机发起申请");
      } else if (line.find("1009") != std::string::npos) {
        g_askUi = AskUiState::kFailed;
        SetAskStatusText(L"已有待处理的申请，请稍候");
      } else {
        SetAskUi(AskUiState::kFailed);
      }
    }
  });
}

void UnifiedWindow::OnStatus(const std::string& text) {
  // The server's status text is the only place the real relay state surfaces
  // ("正在注册中继…", "无法连接中继 …（第 1 次尝试，已 3 秒，退避重试中）").
  // It used to be mapped to a generic string that was then dropped on the floor,
  // leaving the bar frozen on "正在连接网络服务…" no matter what happened.
  if (netFailed_) return;
  PostSink([this, text]() {
    server_state_text_ = W(text);
    if (server_state_text_.size() > 160) server_state_text_ = server_state_text_.substr(0, 160) + L"…";
    UpdateStatusBar();
  });
}

void UnifiedWindow::OnInviteInfo(const std::string& text) {
  PostSink([this, text]() { AppendLog(2, "邀请: " + text); });
}

void UnifiedWindow::OnVirtualChannelInfo(const std::string& text) {
  PostSink([this, text]() { AppendLog(2, "虚拟通道: " + text); });
}

void UnifiedWindow::OnAttendees(const std::vector<rdp::server::AttendeeRowView>& rows) {
  std::string summary;
  for (const auto& r : rows) {
    if (!summary.empty()) summary += "; ";
    summary += "id=" + std::to_string(r.id) + " " + r.name +
               (r.controller ? " (可控制)" : " (仅观看)");
  }
  PostSink([this, rows, summary]() {
    attendees_ = rows;
    if (!summary.empty()) AppendLog(2, "观看者: " + summary);
    UpdateControlledBanner();
  });
}

void UnifiedWindow::UpdateControlledBanner() {
  std::string controllerName;
  std::string viewerNames;
  for (const auto& r : attendees_) {
    if (r.controller) {
      controllerName = r.name.empty() ? ("id=" + std::to_string(r.id)) : r.name;
    } else {
      if (!viewerNames.empty()) viewerNames += ", ";
      viewerNames += r.name.empty() ? ("id=" + std::to_string(r.id)) : r.name;
    }
  }
  const bool wasShown = (beingControlled_ || beingViewed_);
  beingControlled_ = !controllerName.empty();
  beingViewed_ = !beingControlled_ && !viewerNames.empty();
  const bool nowShown = (beingControlled_ || beingViewed_);

  if (beingControlled_) {
    std::wstring msg = L"  ⚠ 本机正在被远程控制：" + W(controllerName) + L"（拥有键鼠权限）";
    if (!viewerNames.empty()) msg += L"  |  同时观看：" + W(viewerNames);
    if (controlledBanner_) ::SetWindowTextW(controlledBanner_, msg.c_str());
    ::SetWindowTextW(hwnd_, L"[正在被控制] 远程桌面 — 统一客户端");
  } else if (beingViewed_) {
    std::wstring msg = L"  正在被远程观看：" + W(viewerNames) + L"（仅观看，无键鼠权限）";
    if (controlledBanner_) ::SetWindowTextW(controlledBanner_, msg.c_str());
    ::SetWindowTextW(hwnd_, L"[正在被观看] 远程桌面 — 统一客户端");
  } else {
    if (controlledBanner_) ::SetWindowTextW(controlledBanner_, L"");
    ::SetWindowTextW(hwnd_, L"远程桌面 — 统一客户端");
  }
  if (wasShown != nowShown || nowShown) {
    Layout();
    if (controlledBanner_) ::InvalidateRect(controlledBanner_, nullptr, TRUE);
  }
}

void UnifiedWindow::OnRevokeControlClicked() {
  if (!server_) return;
  server_->RevokeControl();
  AppendLog(2, "已手动撤销远程控制权（对方降级为仅观看）");
}

void UnifiedWindow::OnKickAttendeesClicked() {
  if (!server_) return;
  server_->DisconnectAllAttendees();
  AppendLog(2, "已主动断开所有远程观看/控制连接");
}

void UnifiedWindow::OnControlRequest(long id, const std::string& name) {
  PostControlRequest(id, name);
}

void UnifiedWindow::OnSlotEvent(const std::string& text) {
  PostSink([this, text]() { AppendLog(2, text); });
}

void UnifiedWindow::OnStartFailed(const std::string& why) {
  PostSink([this, why]() {
    AppendLog(4, "被控端启动失败: " + why);
    SetStatus("被控端不可用: " + why);
  });
}

void UnifiedWindow::OnSessionRequest(const std::string& join_id, const std::string& client_name) {
  PostSessionRequest(join_id, client_name);
}

void UnifiedWindow::OnRelayLost() {
  // The relay discards a session's ASK table when its control channel drops, so
  // every pending approval dialog is now stale. Close them without sending a
  // response (the relay no longer knows the ask) and reset the asker's state.
  std::vector<std::string> stale;
  stale.reserve(g_askDialogs.size());
  for (const auto& kv : g_askDialogs) stale.push_back(kv.first);
  for (const auto& id : stale) {
    g_acceptedAsks.Clear(id);
    CloseApprovalDialog(id);
  }
  if (!stale.empty()) {
    rdp::Logger::Instance().Info("ask_approval.relay_lost",
        rdp::Fields().Add("closed", static_cast<long long>(stale.size())).str());
  }
  if (g_askUi == AskUiState::kSending || g_askUi == AskUiState::kWaiting) {
    g_askCurrentId.clear();
    g_askToken.clear();
    SetAskUi(AskUiState::kFailed);
  }
}

void UnifiedWindow::PostSink(std::function<void()> fn) {
  {
    std::lock_guard<std::mutex> lock(sinkMu_);
    sinkQ_.push_back(std::move(fn));
  }
  if (hwnd_) ::PostMessageW(hwnd_, WM_APP_SINK, 0, 0);
}

void UnifiedWindow::PostSessionRequest(const std::string& join, const std::string& name) {
  {
    std::lock_guard<std::mutex> lock(requestMu_);
    reqJoin_ = join;
    reqClient_ = name;
  }
  if (hwnd_) ::PostMessageW(hwnd_, WM_APP_SESSION_REQ, 0, 0);
}

void UnifiedWindow::PostControlRequest(long id, const std::string& name) {
  {
    std::lock_guard<std::mutex> lock(requestMu_);
    reqAttendee_ = id;
    reqAttendeeName_ = name;
  }
  if (hwnd_) ::PostMessageW(hwnd_, WM_APP_CONTROL_REQ, 0, 0);
}

void UnifiedWindow::DrainSinkQueue() {
  std::deque<std::function<void()>> tasks;
  {
    std::lock_guard<std::mutex> lock(sinkMu_);
    tasks.swap(sinkQ_);
  }
  for (auto& t : tasks) t();
}

void UnifiedWindow::UpdateViewerLayout() {
  if (!viewer_ || !viewerPane_ || !::IsWindow(viewerPane_)) return;
  RECT pane = {};
  ::GetClientRect(viewerPane_, &pane);
  const int pw = pane.right - pane.left;
  const int ph = pane.bottom - pane.top;
  if (pw <= 0 || ph <= 0) return;
  RECT target = {0, 0, pw, ph};
  const int rw = viewer_->DesktopWidth();
  const int rh = viewer_->DesktopHeight();
  if (rw > 0 && rh > 0) {
    const double sx = static_cast<double>(pw) / rw;
    const double sy = static_cast<double>(ph) / rh;
    const double s = sx < sy ? sx : sy;
    const int w = static_cast<int>(rw * s);
    const int h = static_cast<int>(rh * s);
    target.left = (pw - w) / 2;
    target.top = (ph - h) / 2;
    target.right = target.left + w;
    target.bottom = target.top + h;
  }
  viewer_->ResizeTo(target);
}

void UnifiedWindow::ApplyAdvancedVisibility(bool show) {
  const int cmd = show ? SW_SHOW : SW_HIDE;
  ::ShowWindow(logEdit_, cmd);
  if (relayLabel_) ::ShowWindow(relayLabel_, cmd);
  ::ShowWindow(relayEdit_, cmd);
  ::ShowWindow(relayPortEdit_, cmd);
  if (relayTlsCheck_) ::ShowWindow(relayTlsCheck_, cmd);
  if (relayTokenLabel_) ::ShowWindow(relayTokenLabel_, cmd);
  if (relayTokenEdit_) ::ShowWindow(relayTokenEdit_, cmd);
  if (relayPinLabel_) ::ShowWindow(relayPinLabel_, cmd);
  if (relayPinEdit_) ::ShowWindow(relayPinEdit_, cmd);
  ::ShowWindow(::GetDlgItem(hwnd_, kIdApplyRelay), cmd);
  if (autoLanBtn_) ::ShowWindow(autoLanBtn_, cmd);
  if (clearLogBtn_) ::ShowWindow(clearLogBtn_, cmd);
  advancedShown_ = show;
}

void UnifiedWindow::ToggleFullscreen(bool on) {
  if (!hwnd_ || on == fullscreen_) {
    rdp::Logger::Instance().Info("fs.toggle_ignored", rdp::Fields().Add("on", on ? "1" : "0").str());
    return;
  }
  rdp::Logger::Instance().Info("fs.toggle", rdp::Fields().Add("on", on ? "1" : "0").str());
  if (on) {
    fsPrev_.length = sizeof(fsPrev_);
    ::GetWindowPlacement(hwnd_, &fsPrev_);
    fsStyle_ = ::GetWindowLongPtrW(hwnd_, GWL_STYLE);
    ::SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    HMONITOR mon = ::MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    ::GetMonitorInfoW(mon, &mi);
    ::SetWindowPos(hwnd_, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                   mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    // Hide every child except the remote pane: the picture uses the whole screen.
    for (HWND c = ::GetWindow(hwnd_, GW_CHILD); c; c = ::GetWindow(c, GW_HWNDNEXT)) {
      if (c != viewerPane_) ::ShowWindow(c, SW_HIDE);
    }
    ::SetWindowPos(viewerPane_, nullptr, 0, 0, mi.rcMonitor.right - mi.rcMonitor.left,
                   mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOZORDER | SWP_SHOWWINDOW);
    fullscreen_ = true;
    ::SetFocus(viewerPane_);
    g_kbTarget = hwnd_;
    if (!g_kbHook) {
      ::SetLastError(0);
      g_kbHook = ::SetWindowsHookExW(WH_KEYBOARD_LL, &KbHookProc, ::GetModuleHandleW(nullptr), 0);
      rdp::Logger::Instance().Info(
          "kbhook.install",
          rdp::Fields().Add("hook", static_cast<long long>(reinterpret_cast<uintptr_t>(g_kbHook)))
              .Add("err", static_cast<long long>(g_kbHook ? 0 : ::GetLastError()))
              .Add("tid", static_cast<long long>(::GetCurrentThreadId())).str());
    }
    ::SetTimer(hwnd_, 2, 1000, nullptr);
    ::SetTimer(hwnd_, 4, 2000, nullptr);
    ::SetTimer(hwnd_, 3, 2500, nullptr);
  } else {
    ::SetWindowLongPtrW(hwnd_, GWL_STYLE, fsStyle_);
    ::SetWindowPlacement(hwnd_, &fsPrev_);
    ::SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    for (HWND c = ::GetWindow(hwnd_, GW_CHILD); c; c = ::GetWindow(c, GW_HWNDNEXT)) {
      if (c != viewerPane_) ::ShowWindow(c, SW_SHOW);
    }
    ApplyAdvancedVisibility(advancedShown_);
    if (g_kbHook) {
      const BOOL ok = ::UnhookWindowsHookEx(g_kbHook);
      rdp::Logger::Instance().Info("kbhook.uninstall",
                                   rdp::Fields().Add("ok", ok ? "1" : "0")
                                       .Add("calls", static_cast<long long>(g_kbCalls)).str());
      g_kbHook = nullptr;
    }
    ::UnregisterHotKey(hwnd_, 2);
    ::UnregisterHotKey(hwnd_, 3);
    ::KillTimer(hwnd_, 4);
    fullscreen_ = false;
  }
  Layout();
  UpdateViewerLayout();
}

void UnifiedWindow::CopyDeviceId() {
  const std::wstring text = W(cfg_.deviceId);
  if (!::OpenClipboard(hwnd_)) return;
  ::EmptyClipboard();
  const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
  HGLOBAL mem = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (mem) {
    void* dst = ::GlobalLock(mem);
    if (dst) {
      ::memcpy(dst, text.c_str(), bytes);
      ::GlobalUnlock(mem);
      ::SetClipboardData(CF_UNICODETEXT, mem);
    } else {
      ::GlobalFree(mem);
    }
  }
  ::CloseClipboard();
  AppendLog(2, "设备 ID 已复制到剪贴板: " + cfg_.deviceId);
  SetNetworkState(net_state_, "device_id_copied");
}

void UnifiedWindow::StartNetworking() {
  SetNetworkState(NetworkState::kStarting, "start_networking");
  relayManual_ = !cfg_.relayHost.empty();
  // Relay: honour a manual address, otherwise start (and own) a local relayd.
  if (cfg_.relayHost.empty()) {
    relayMgr_ = std::make_unique<RelayManager>();
    std::string err;
    if (relayMgr_->Start(&err)) {
      autoRelay_ = true;
      cfg_.relayHost = "127.0.0.1";
      cfg_.relayPort = relayMgr_->port();
      if (relayEdit_) ::SetWindowTextW(relayEdit_, L"127.0.0.1");
      if (relayPortEdit_) ::SetWindowTextW(relayPortEdit_, std::to_wstring(cfg_.relayPort).c_str());
      relay_label_text_ = "自动（本机）";
      SetNetworkState(NetworkState::kOnline, "relay_ready");
      netFailed_ = false;
      relayPortInUse_ = cfg_.relayPort;
      relayMgr_->SetOnReady([this](uint16_t port) {
        if (hwnd_) ::PostMessageW(hwnd_, WM_APP_RELAY_READY, 0, static_cast<LPARAM>(port));
      });
      AppendLog(2, "已自动启动 Relay（本机 127.0.0.1:" + std::to_string(cfg_.relayPort) +
                       "），局域网内其他电脑将通过本机 IP 访问同一实例");
    } else {
      AppendLog(4, "网络组件启动失败：" + err + "。请检查安全软件是否拦截，或点击“高级设置”手动配置。");
      rdp::Logger::Instance().Error("relay.auto_failed", rdp::Fields().Add("detail", err).str());
      relay_label_text_ = "未就绪（点击“高级设置”可手动配置）";
      SetNetworkState(NetworkState::kFailed, "relay_start_failed");
      netFailed_ = true;
      SetStatus("未就绪：网络组件启动失败，请点击“高级设置”查看原因");
    }
  } else {
    relay_label_text_ = "手动 " + cfg_.relayHost + ":" + std::to_string(cfg_.relayPort);
    // A configured relay means networking is set up; whether this machine actually
    // registered on it is reported by the server status (see OnStatus). Without
    // this the state stayed kStarting forever and the bar never left
    // "正在连接网络服务…".
    SetNetworkState(NetworkState::kOnline, "manual_relay_configured");
  }

  if (!discovery_) {
    discovery_ = std::make_unique<Discovery>();
    std::string derr;
    const bool ok = discovery_->Start(
        kDiscoveryPort, cfg_.deviceId, cfg_.displayName, "0.1.3",
        [this]() {
          if (hwnd_) ::PostMessageW(hwnd_, WM_APP_DISCOVERY, 0, 0);
        },
        &derr);
    if (!ok) {
      AppendLog(3, "局域网发现启动失败: " + derr + "（仍可用目标设备 ID 手动连接）");
      rdp::Logger::Instance().Error("disc.start_failed", rdp::Fields().Add("detail", derr).str());
    } else {
      discovery_->SetHelpHandler([this](const std::string& fromId, const std::string& fromName,
                                        const std::string& /*fromIp*/, uint16_t /*fromRelayPort*/) {
        PostSink([this, fromId, fromName]() {
          RefreshDevices();
          HandleIncomingHelpRequest(fromId, fromName);
        });
      });
      AppendLog(2, "局域网发现已启动（UDP " + std::to_string(kDiscoveryPort) + "）");
    }
  }
  if (discovery_) {
    discovery_->SetAdvertisement(autoRelay_ ? cfg_.relayPort : 0, 0);
  }
  RefreshStatusText();
}

void UnifiedWindow::OnRelayReady(uint16_t port) {
  if (!autoRelay_) return;
  if (discovery_) discovery_->SetAdvertisement(port, 0);
  SetNetworkState(NetworkState::kOnline, "relay_ready_port_" + std::to_string(port));
  if (port == relayPortInUse_ && passiveStarted_) {
    AppendLog(2, "Relay 已就绪（端口 " + std::to_string(port) + "），注册保持有效");
    return;
  }
  AppendLog(3, "Relay 端口变化: " + std::to_string(relayPortInUse_) + " -> " + std::to_string(port) +
                   "，正在重新注册本机设备");
  cfg_.relayPort = port;
  relayPortInUse_ = port;
  relay_label_text_ = "自动（本机）";
  if (session_) OnDisconnectClicked();  // old tunnel is dead; reconnect explicitly
  StopPassive();
  StartPassive();
  RefreshStatusText();
}

void UnifiedWindow::RefreshStatusText() {
  UpdateStatusBar();
}

void UnifiedWindow::RefreshDevices() {
  if (!discovery_) return;
  const std::vector<DiscoveredDevice> prev = devices_;
  devices_ = discovery_->Snapshot();
  static size_t lastCount = 0;
  if (devices_.size() != lastCount) {
    lastCount = devices_.size();
    rdp::Logger::Instance().Info("disc.devices", rdp::Fields().Add("count", static_cast<long long>(devices_.size())).str());
    for (const auto& d : devices_) {
      rdp::Logger::Instance().Info("disc.device",
                                   rdp::Fields().Add("id", d.id).Add("ip", d.ip)
                                       .Add("relayPort", static_cast<long long>(d.relayPort)).str());
    }
  }
  std::sort(devices_.begin(), devices_.end(),
            [](const DiscoveredDevice& a, const DiscoveredDevice& b) { return a.name < b.name; });

  // Log newly appeared devices cleanly.
  for (const auto& d : devices_) {
    bool existed = false;
    for (const auto& p : prev) { if (p.id == d.id) { existed = true; break; } }
    if (!existed) {
      AppendLog(2, "发现局域网设备: " + d.name + " (" + d.ip + ", ID: " + d.id + ")");
    }
  }
  for (const auto& p : prev) {
    bool stillHere = false;
    for (const auto& d : devices_) { if (d.id == p.id) { stillHere = true; break; } }
    if (!stillHere) {
      AppendLog(2, "局域网设备离线: " + p.name + " (" + p.id + ")");
    }
  }

  if (deviceHeader_) {
    std::wstring hdr = L"局域网在线设备 (" + std::to_wstring(devices_.size()) + L")";
    ::SetWindowTextW(deviceHeader_, hdr.c_str());
  }
  if (deviceList_) {
    const int sel = static_cast<int>(::SendMessageW(deviceList_, LB_GETCURSEL, 0, 0));
    ::SendMessageW(deviceList_, LB_RESETCONTENT, 0, 0);
    if (devices_.empty()) {
      ::SendMessageW(deviceList_, LB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(L"（暂未发现局域网设备，点“刷新”重试）"));
    } else {
      for (const auto& d : devices_) {
        std::wstring modeTag = d.relayPort ? L"[可直连]" : L"[走中转]";
        std::wstring item = L"● " + W(d.name) + L" " + modeTag + L"  " + W(d.ip) + L"  (" + W(d.id) + L")";
        ::SendMessageW(deviceList_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
      }
      if (sel >= 0 && sel < static_cast<int>(devices_.size())) {
        ::SendMessageW(deviceList_, LB_SETCURSEL, sel, 0);
      }
    }
  }
  RefreshStatusText();
}

void UnifiedWindow::OnDeviceSelected() {
  if (!deviceList_ || devices_.empty()) return;
  const int sel = static_cast<int>(::SendMessageW(deviceList_, LB_GETCURSEL, 0, 0));
  if (sel < 0 || sel >= static_cast<int>(devices_.size())) return;
  const DiscoveredDevice& d = devices_[sel];
  ::SetWindowTextW(targetEdit_, W(d.id).c_str());
  SetStatus("已选中 " + d.name + " (" + d.ip + ")，点击「连接观看」或「申请控制」即可连接");
}

void UnifiedWindow::OnDeviceActivated() {
  if (!deviceList_ || devices_.empty()) return;
  const int sel = static_cast<int>(::SendMessageW(deviceList_, LB_GETCURSEL, 0, 0));
  if (sel < 0 || sel >= static_cast<int>(devices_.size())) return;
  const DiscoveredDevice d = devices_[sel];
  ::SetWindowTextW(targetEdit_, W(d.id).c_str());
  AppendLog(2, "双击快捷连接: " + d.name + " (" + d.ip + ")");
  OnConnectClicked();
}

void UnifiedWindow::OnRefreshDevicesClicked() {
  if (discovery_) discovery_->ProbeNow();
  RefreshDevices();
  AppendLog(2, "已发送局域网设备搜索广播");
}

void UnifiedWindow::OnClearLogClicked() {
  if (logEdit_) ::SetWindowTextW(logEdit_, L"");
}

void UnifiedWindow::OnAutoLanClicked() {
  if (session_ || beingControlled_ || beingViewed_) {
    const int r = ::MessageBoxW(
        hwnd_,
        L"当前正在进行远程连接，切换到「自动局域网模式」将断开现有画面。\n\n确定继续吗？",
        L"切换模式确认", MB_YESNO | MB_ICONQUESTION);
    if (r != IDYES) return;
  }
  rdpu::AppConfig candidate = cfg_;
  candidate.relayHost.clear();
  candidate.relayPort = 7443;
  candidate.relayTls = false;
  candidate.relayToken.clear();
  candidate.relayTlsPin.clear();
  std::string err;
  if (!rdpu::SaveAppConfig(candidate, &err)) {
    const std::wstring msg = L"保存配置失败（" + W(err) + L"），未修改当前模式。";
    ::MessageBoxW(hwnd_, msg.c_str(), L"自动局域网", MB_OK | MB_ICONERROR);
    return;
  }
  if (session_) OnDisconnectClicked();
  StopPassive();
  if (relayMgr_) { relayMgr_->Stop(); relayMgr_.reset(); }
  cfg_.relayHost.clear();
  cfg_.relayPort = 7443;
  cfg_.relayTls = false;
  cfg_.relayToken.clear();
  cfg_.relayTlsPin.clear();
  autoRelay_ = false;
  relayManual_ = false;
  if (relayEdit_) ::SetWindowTextW(relayEdit_, L"");
  if (relayPortEdit_) ::SetWindowTextW(relayPortEdit_, L"7443");
  if (relayTlsCheck_) ::SendMessageW(relayTlsCheck_, BM_SETCHECK, BST_UNCHECKED, 0);
  if (relayTokenEdit_) ::SetWindowTextW(relayTokenEdit_, L"");
  if (relayPinEdit_) ::SetWindowTextW(relayPinEdit_, L"");
  StartNetworking();
  StartPassive();
  AppendLog(2, "已切换到「自动局域网模式」（同局域网设备可直接双击连接，无需手动填 Relay）");
}

std::string UnifiedWindow::ResolveRelayForTarget(const std::string& target, std::string* why) {
  // The target must be reachable on the relay it registered with: prefer the relay
  // it advertises, then a manually configured one.
  for (const auto& d : devices_) {
    if (d.id == target && d.relayPort != 0) {
      if (why) *why = "对方 Relay " + d.ip + ":" + std::to_string(d.relayPort) + "（局域网）";
      return d.ip + ":" + std::to_string(d.relayPort);
    }
  }
  if (relayManual_ && !cfg_.relayHost.empty()) {
    if (why) *why = std::string(autoRelay_ ? "本机自动 Relay " : "手动 Relay ") + cfg_.relayHost + ":" +
                    std::to_string(cfg_.relayPort);
    return cfg_.relayHost + ":" + std::to_string(cfg_.relayPort);
  }
  if (why) *why = "无可用的 Relay";
  return std::string();
}

void UnifiedWindow::StartPassive() {
  if (passiveStarted_) return;
  if (!cfg_.enableSharing) {
    AppendLog(3, "本实例以 --no-sharing 启动：不创建共享会话，只能主动连接其他设备");
    SetStatus("仅主控模式（未开启被控）");
    return;
  }
  if (cfg_.relayHost.empty()) {
    AppendLog(3, "未配置 Relay 地址，暂不能接受远程连接。请填写 Relay 后点“应用 Relay”。");
    SetNetworkState(NetworkState::kFailed, "no_relay_configured");
    return;
  }
  rdp::server::ServerConfig sc;
  sc.relay_host = cfg_.relayHost;
  sc.relay_port = cfg_.relayPort;
  if (relayManual_) {
    sc.relay_transport.tls = cfg_.relayTls;
    sc.relay_transport.tlsPin = cfg_.relayTlsPin;
    sc.relay_transport.authToken = cfg_.relayToken;
  }
  sc.key = cfg_.deviceId;
  sc.server_name = cfg_.displayName;
  // The relay only accepts [A-Za-z0-9_.-]{1,32} for the display name. A Chinese
  // name made the relay reject the whole REG with ERR 1002 and the client used to
  // die silently; BuildReg() now coerces it, and we say so here.
  const std::string wireName = rdp::proto::WireName(cfg_.displayName);
  if (wireName != cfg_.displayName) {
    AppendLog(3, "设备名“" + cfg_.displayName + "”含协议不支持的字符，注册中继时使用 " + wireName);
  }
  sc.control_policy = rdp::server::ControlPolicy::kPrompt;
  sc.require_approval = cfg_.requireApproval;

  server_ = std::make_unique<rdp::server::ServerApp>(this);
  auto wake = [this]() {
    if (hwnd_) ::PostMessageW(hwnd_, WM_APP_TASKS, 0, 0);
  };
  std::string err;
  if (!server_->Start(sc, wake, &err)) {
    AppendLog(4, "被控端启动失败: " + err);
    SetStatus("被控端不可用: " + err);
    server_.reset();
    return;
  }

  // STEP 6: the askgrant approver consumes a locally accepted ASK id exactly
  // once. A plain JOIN never carries askgrant, so normal approval is untouched.
  server_->SetAskGrantApprover([](const std::string& askId) {
    return g_acceptedAsks.Consume(askId);
  });

  // Bind the ASK module to the single control connection (E1).
  if (!g_askChannel) g_askChannel.reset(new rdpc::AskChannel());
  g_askTargetWnd = hwnd_;
  g_askChannel->SetSender([this](const std::string& line) {
    return server_ ? server_->relay().SendLine(line) : false;
  });
  g_askChannel->SetHandler([](const rdpc::AskEvent& ev) { OnAskEvent(ev); });
  server_->relay().SetAskHandler([](const std::string& line) {
    {
      std::lock_guard<std::mutex> lk(g_askMu);
      g_askPending.push_back(line);
    }
    ::SetLastError(0);
    const BOOL posted = g_askTargetWnd ? ::PostMessageW(g_askTargetWnd, WM_APP_ASK_LINE, 0, 0) : 0;
    rdp::Logger::Instance().Info("ask_ui.line_queued",
        rdp::Fields().Add("target", g_askTargetWnd ? "1" : "0").Add("posted", posted ? "1" : "0")
            .Add("err", static_cast<long long>(::GetLastError()))
            .Add("hwnd_val", static_cast<long long>(reinterpret_cast<uintptr_t>(g_askTargetWnd))).str());
  });

  passiveStarted_ = true;
  AppendLog(2, "本机已上线（设备 ID: " + cfg_.deviceId + "），等待其他电脑发起连接");
  SetStatus("在线：等待远程连接");
}

void UnifiedWindow::StopPassive() {
  // Close any pending approval dialog and answer deny so no request hangs.
  for (auto& kv : g_askDialogs) {
    if (!g_askHandled.count(kv.first) && g_askChannel) {
      std::string err;
      g_askChannel->SendRsp(kv.first, "deny", &err);
    }
    ::DestroyWindow(kv.second);
  }
  g_askDialogs.clear();
  g_askHandled.clear();
  g_acceptedAsks.ClearAll();
  // Order matters: detach the ASK sink (waiting for any in-flight callback),
  // drop the channel transport, and only then tear the server down.
  if (server_) server_->relay().ClearAskHandler();
  g_askTargetWnd = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_askMu);
    g_askPending.clear();
  }
  if (g_askChannel) {
    g_askChannel->Clear();
    g_askChannel.reset();
  }
  if (!server_) return;
  server_->Stop();
  server_->Shutdown();
  server_.reset();
  passiveStarted_ = false;
}

void UnifiedWindow::OnApplyRelayClicked() {
  wchar_t host[256] = {};
  wchar_t port[32] = {};
  ::GetWindowTextW(relayEdit_, host, 255);
  ::GetWindowTextW(relayPortEdit_, port, 31);
  std::string h = rdp::ToUtf8(host);
  while (!h.empty() && (h.front() == ' ' || h.front() == '\t')) h.erase(h.begin());
  while (!h.empty() && (h.back() == ' ' || h.back() == '\t')) h.pop_back();
  if (h.empty() || h.size() > 255) {
    rdp::Logger::Instance().Info("config.reject", rdp::Fields().Add("key", "relay_host").Add("why", "empty_or_long").str());
    ::MessageBoxW(hwnd_, L"Relay 地址不能为空，且长度不能超过 255 个字符。", L"Relay 配置", MB_OK | MB_ICONWARNING);
    return;
  }
  for (unsigned char ch : h) {
    if (ch <= 0x20 || ch == 0x7F) {
      rdp::Logger::Instance().Info("config.reject", rdp::Fields().Add("key", "relay_host").Add("why", "whitespace").str());
      ::MessageBoxW(hwnd_, L"Relay 地址不能包含空格或控制字符。", L"Relay 配置", MB_OK | MB_ICONWARNING);
      return;
    }
  }
  std::wstring pw(port);
  bool digitsOnly = !pw.empty();
  for (wchar_t ch : pw) { if (ch < L'0' || ch > L'9') { digitsOnly = false; break; } }
  const long p = digitsOnly ? _wtol(pw.c_str()) : -1;
  if (!digitsOnly || p < 1 || p > 65535) {
    rdp::Logger::Instance().Info("config.reject", rdp::Fields().Add("key", "relay_port").Add("why", digitsOnly ? "range" : "not_integer").str());
    ::MessageBoxW(hwnd_, L"端口必须是 1 到 65535 之间的整数（不能是字母、小数或负数）。", L"Relay 配置", MB_OK | MB_ICONWARNING);
    return;
  }
  wchar_t tokenBuf[256] = {};
  wchar_t pinBuf[256] = {};
  if (relayTokenEdit_) ::GetWindowTextW(relayTokenEdit_, tokenBuf, 255);
  if (relayPinEdit_) ::GetWindowTextW(relayPinEdit_, pinBuf, 255);
  std::string newToken = rdp::ToUtf8(tokenBuf);
  std::string newPin = rdp::ToUtf8(pinBuf);
  while (!newToken.empty() && (newToken.front() == ' ' || newToken.front() == '\t')) newToken.erase(newToken.begin());
  while (!newToken.empty() && (newToken.back() == ' ' || newToken.back() == '\t')) newToken.pop_back();
  while (!newPin.empty() && (newPin.front() == ' ' || newPin.front() == '\t')) newPin.erase(newPin.begin());
  while (!newPin.empty() && (newPin.back() == ' ' || newPin.back() == '\t')) newPin.pop_back();
  const bool newTls = relayTlsCheck_ && (::SendMessageW(relayTlsCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED);

  const uint16_t newPort = static_cast<uint16_t>(p);
  if (relayManual_ && cfg_.relayHost == h && cfg_.relayPort == newPort &&
      cfg_.relayTls == newTls && cfg_.relayToken == newToken && cfg_.relayTlsPin == newPin &&
      passiveStarted_) {
    const bool registered = server_ && server_->relay().registered();
    if (registered) {
      AppendLog(2, "Relay 配置未变化（" + h + ":" + std::to_string(newPort) + "）");
      return;
    }
    // Same config but we are NOT on the relay: "nothing changed" must not mean
    // "do nothing" — that left the user clicking 应用 Relay with zero effect.
    AppendLog(3, "Relay 配置未变化，但本机尚未在中继上注册，正在重新注册…");
    StopPassive();
    StartPassive();
    return;
  }
  if (session_ || beingControlled_ || beingViewed_) {
    const int r = ::MessageBoxW(
        hwnd_,
        L"当前正在进行远程连接，切换 Relay 将断开现有画面。\n\n确定要切换 Relay 吗？",
        L"切换 Relay 确认", MB_YESNO | MB_ICONQUESTION);
    if (r != IDYES) return;
  }

  // Save configuration BEFORE tearing down any live session so a save failure
  // never interrupts an active remote control screen.
  rdpu::AppConfig candidate = cfg_;
  candidate.relayHost = h;
  candidate.relayPort = newPort;
  candidate.relayTls = newTls;
  candidate.relayToken = newToken;
  candidate.relayTlsPin = newPin;
  std::string err;
  if (!rdpu::SaveAppConfig(candidate, &err)) {
    rdp::Logger::Instance().Error("config.save", rdp::Fields().Add("ok", "0").Add("err", err).str());
    const std::wstring msg = L"配置保存失败（" + W(err) + L"），原有配置和当前连接未被修改。";
    ::MessageBoxW(hwnd_, msg.c_str(), L"Relay 配置", MB_OK | MB_ICONERROR);
    return;
  }

  if (session_) OnDisconnectClicked();
  StopPassive();
  if (relayMgr_) {
    relayMgr_->Stop();
    relayMgr_.reset();
  }
  autoRelay_ = false;
  relayManual_ = true;
  netFailed_ = false;
  cfg_.relayHost = candidate.relayHost;
  cfg_.relayPort = candidate.relayPort;
  cfg_.relayTls = candidate.relayTls;
  cfg_.relayToken = candidate.relayToken;
  cfg_.relayTlsPin = candidate.relayTlsPin;
  relay_label_text_ = std::string("手动 ") + (cfg_.relayTls ? "TLS " : "") + cfg_.relayHost + ":" +
                      std::to_string(cfg_.relayPort) + (cfg_.relayToken.empty() ? "" : " [Token]");
  if (discovery_) discovery_->SetAdvertisement(0, 0);
  rdp::Logger::Instance().Info("config.save", rdp::Fields().Add("ok", "1")
      .Add("host_len", static_cast<long long>(cfg_.relayHost.size()))
      .Add("port", static_cast<long long>(cfg_.relayPort)).str());
  AppendLog(2, "已切换 Relay 到 " + cfg_.relayHost + ":" + std::to_string(cfg_.relayPort));
  SetNetworkState(NetworkState::kOnline, "manual_relay_applied");
  StartPassive();
  RefreshStatusText();
}

std::string UnifiedWindow::NewAttemptId() {
  char buf[24] = {};
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%04X%04X",
              static_cast<unsigned>(::GetTickCount() & 0xFFFF),
              static_cast<unsigned>(::GetCurrentProcessId() & 0xFFFF));
  return buf;
}

void UnifiedWindow::LogConn(const char* event, const std::string& detail) {
  rdp::Logger::Instance().Info(event, rdp::Fields().Add("attempt", attempt_id_).Add("detail", detail).str());
}

void UnifiedWindow::OnConnectClicked() {
  wchar_t buf[128] = {};
  ::GetWindowTextW(targetEdit_, buf, 127);
  const std::string target = rdp::ToUtf8(buf);
  attempt_id_ = NewAttemptId();
  connect_start_ms_ = ::GetTickCount64();
  waiting_discovery_ = false;
  LogConn("connect.begin", "target=" + target + " mode=" + std::string(relayManual_ ? "manual" : "auto"));

  std::string why;
  if (!ValidDeviceId(target, &why)) {
    LogConn("connect.failed", "stage=validate detail=" + why);
    ::MessageBoxW(hwnd_, W("目标设备 ID 无效：" + why).c_str(), L"无法连接", MB_OK | MB_ICONWARNING);
    return;
  }
  if (target == cfg_.deviceId) {
    LogConn("connect.failed", "stage=validate detail=self_id");
    ::MessageBoxW(hwnd_, L"不能连接到本机自己的设备 ID。", L"无法连接", MB_OK | MB_ICONWARNING);
    return;
  }

  bool discovered = false;
  std::string discIp;
  uint16_t discRelay = 0;
  for (const auto& d : devices_) {
    if (d.id == target) {
      discovered = true;
      discIp = d.ip;
      discRelay = d.relayPort;
      break;
    }
  }
  LogConn("connect.target_discovered",
          std::string(discovered ? "yes" : "no") + " ip=" + discIp + " relayPort=" + std::to_string(discRelay));

  std::string pathWhy;
  const std::string relay = ResolveRelayForTarget(target, &pathWhy);
  if (relay.empty()) {
    waiting_discovery_ = true;
    LogConn("connect.wait_discovery", "reason=no_relay_no_target");
    LogConn("connect.failed", "stage=relay_resolve detail=no usable relay");
    ::MessageBoxW(hwnd_, L"没有可用的 Relay，且未在局域网中发现该设备。", L"无法连接", MB_OK | MB_ICONWARNING);
    return;
  }
  LogConn("connect.relay_resolved", relay + " reason=" + pathWhy);

  if (session_) OnDisconnectClicked();
  TearDownViewer();

  std::string relayHost = relay;
  uint16_t relayPort = 7443;
  const size_t colon = relay.rfind(':');
  if (colon != std::string::npos) {
    relayHost = relay.substr(0, colon);
    relayPort = static_cast<uint16_t>(std::atoi(relay.substr(colon + 1).c_str()));
  }
  AppendLog(2, "连接路径: " + pathWhy);

  rdpc::SessionParams params;
  params.relayHost = relayHost;
  params.relayPort = relayPort;
  if (relayManual_ && relayHost == cfg_.relayHost && relayPort == cfg_.relayPort) {
    params.relayTransport.tls = cfg_.relayTls;
    params.relayTransport.tlsPin = cfg_.relayTlsPin;
    params.relayTransport.authToken = cfg_.relayToken;
  }
  params.key = target;
  params.clientName = cfg_.displayName;
  params.connToken = g_pendingConnToken;
  LogConn("conn.token", g_pendingConnToken.empty() ? "none" : "present");
  g_pendingConnToken.clear();
  params.requestControl = false;

  session_ = std::make_unique<rdpc::ClientSession>(params, &events_, hwnd_);
  if (!session_->Start()) {
    session_.reset();
    LogConn("connect.failed", "stage=session_thread");
    AppendLog(4, "发起连接失败（无法创建会话线程）");
    activeText_ = "连接失败";
    RefreshStatusText();
    return;
  }
  LogConn("connect.session_started", "relay=" + relayHost + ":" + std::to_string(relayPort));
  AppendLog(2, "正在连接 " + target + " …");
  activeText_ = "正在连接";
  RefreshStatusText();
}
void UnifiedWindow::OnDisconnectClicked() {
  if (session_) {
    session_->RequestStop();
    if (session_->WaitDone(3000)) session_->Join(); else session_->Detach();
    session_.reset();
  }
  TearDownViewer();
  AppendLog(2, "已断开当前会话");
  SetStatus("已断开");
}

void UnifiedWindow::OnRequestControlClicked() {
  if (!viewer_) {
    ::MessageBoxW(hwnd_, L"当前没有远程画面，无法申请控制。", L"请求控制", MB_OK | MB_ICONINFORMATION);
    return;
  }
  std::string err;
  if (viewer_->RequestControl(&err)) {
    AppendLog(2, "已发送控制请求，等待对方批准");
  } else {
    AppendLog(4, "控制请求失败: " + err);
  }
}

void UnifiedWindow::TearDownViewer() {
  if (viewer_) {
    viewer_->Shutdown();
    viewer_.reset();
  }
}

void UnifiedWindow::DrainClientEvents() {
  std::vector<rdpc::UiEvent> evs;
  events_.Drain(&evs);
  for (const auto& ev : evs) {
    switch (ev.kind) {
      case rdpc::UiEventKind::kLog:
        AppendLog(ev.level, ev.text);
        break;
      case rdpc::UiEventKind::kState:
        SetStatus(ev.text.empty() ? rdpc::ClientStateName(ev.state) : ev.text);
        break;
      case rdpc::UiEventKind::kViewerConnect: {
        pendingInvitation_ = ev.text;
        RECT prc = {};
        ::GetClientRect(viewerPane_, &prc);
        const int paneW = prc.right - prc.left;
        const int paneH = prc.bottom - prc.top;
        const int proxyPort = session_ ? session_->proxy_port() : 0;
        rdp::Logger::Instance().Info(
            "viewer.ui_begin",
            rdp::Fields().Add("attempt", attempt_id_)
                .Add("inviteBytes", static_cast<long long>(ev.text.size()))
                .Add("paneW", static_cast<long long>(paneW))
                .Add("paneH", static_cast<long long>(paneH))
                .Add("proxyPort", static_cast<long long>(proxyPort))
                .str());
        if (!viewer_) {
          viewer_ = std::make_unique<rdpc::ViewerHost>();
          viewer_->SetOnDesktopSizeChanged([this](int, int) { UpdateViewerLayout(); });
          viewer_->SetOnControlStateChanged([this](bool interactive) {
            activeText_ = interactive ? "控制中" : "观看中";
            AppendLog(2, interactive ? "已获得远程控制权（已隐藏本地鼠标，避免双光标）"
                                     : "当前为仅观看模式（本地鼠标已恢复）");
            RefreshStatusText();
          });
          std::string err;
          const bool initOk = viewer_->Init(viewerPane_, cfg_.smartSizing, &err);
          rdp::Logger::Instance().Info(
              "viewer.ui_init",
              rdp::Fields().Add("attempt", attempt_id_).Add("ok", initOk ? "1" : "0").Add("detail", err)
                  .Add("controlWindow", static_cast<long long>(reinterpret_cast<uintptr_t>(viewer_->control_window())))
                  .str());
          if (!initOk) {
            AppendLog(4, "查看器初始化失败: " + err);
            viewer_.reset();
            if (session_) session_->RequestStop();
            activeText_ = "查看器初始化失败";
            RefreshStatusText();
            break;
          }
          const bool connOk = viewer_->Connect(pendingInvitation_, cfg_.displayName, &err);
          rdp::Logger::Instance().Info(
              "viewer.ui_connect",
              rdp::Fields().Add("attempt", attempt_id_).Add("ok", connOk ? "1" : "0").Add("detail", err)
                  .Add("proxyPort", static_cast<long long>(proxyPort)).str());
          if (!connOk) {
            AppendLog(4, "查看器连接失败: " + err);
            viewer_->Shutdown();
            viewer_.reset();
            if (session_) session_->RequestStop();
            activeText_ = "查看器连接失败";
            RefreshStatusText();
            break;
          }
          AppendLog(2, "远程画面已建立（" + std::to_string(ev.text.size()) + " 字节邀请）");
          LogConn("connect.session_established", "invite_bytes=" + std::to_string(ev.text.size()));
          UpdateViewerLayout();
          activeText_ = "观看中";
          if (g_askWantControl) {
            g_askWantControl = false;
            g_askControlAttempts = 0;
            ::SetTimer(hwnd_, kAskControlTimer, kAskControlInitialDelayMs, nullptr);
          }
          RefreshStatusText();
        }
        break;
      }
      case rdpc::UiEventKind::kViewerDisconnect:
        TearDownViewer();
        activeText_ = "已断开";
        RefreshStatusText();
        break;
      case rdpc::UiEventKind::kProxyEnd:
        AppendLog(2, "通道结束: " + ev.text);
        break;
      case rdpc::UiEventKind::kViewerEvent:
        AppendLog(ev.level >= 3 ? 4 : 2, "查看器事件: " + ev.text);
        break;
    }
  }
}

void UnifiedWindow::HandleSessionRequest() {
  std::string join;
  std::string client;
  {
    std::lock_guard<std::mutex> lock(requestMu_);
    join = reqJoin_;
    client = reqClient_;
  }
  if (join.empty() || !server_) return;
  const std::wstring text = L"设备 \"" + W(client) + L"\" 请求查看本机桌面。\n\n允许本次连接吗？";
  const int r = ::MessageBoxW(hwnd_, text.c_str(), L"远程连接请求", MB_YESNO | MB_ICONQUESTION);
  const bool allow = (r == IDYES);
  AppendLog(2, "连接请求 " + client + " -> " + (allow ? "已允许" : "已拒绝"));
  server_->ResolveSession(join, allow, allow ? "" : "denied by local user");
}

void UnifiedWindow::HandleControlRequest() {
  long id = 0;
  std::string name;
  {
    std::lock_guard<std::mutex> lock(requestMu_);
    id = reqAttendee_;
    name = reqAttendeeName_;
  }
  if (!server_ || id == 0) return;
  const std::wstring text = L"观看者 \"" + W(name) + L"\" 请求获得键盘鼠标控制权。\n\n允许吗？";
  const int r = ::MessageBoxW(hwnd_, text.c_str(), L"控制权请求", MB_YESNO | MB_ICONQUESTION);
  const bool allow = (r == IDYES);
  AppendLog(2, "控制请求 " + name + " -> " + (allow ? "已允许" : "已拒绝"));
  server_->ResolveControlRequest(id, allow);
}

void UnifiedWindow::HandleIncomingHelpRequest(const std::string& fromId, const std::string& fromName) {
  if (fromId.empty() || fromId == cfg_.deviceId) return;
  const std::string display = fromName.empty() ? fromId : fromName;
  AppendLog(2, "收到对方控制邀请：" + display + " (" + fromId + ") 主动申请您控制他的电脑");
  const std::wstring text = L"对方主动申请您的控制：\n\n设备 \"" + W(display) + L"\" (" + W(fromId) +
                            L") 请求您远程控制他的电脑。\n\n是否立即接受并开始控制？";
  const int r = ::MessageBoxW(hwnd_, text.c_str(), L"对方主动申请您的控制",
                              MB_YESNO | MB_ICONQUESTION | MB_TOPMOST);
  if (r == IDYES) {
    AppendLog(2, "已接受 " + display + " 的邀请，正在建立连接并获取控制权…");
    ::SetWindowTextW(targetEdit_, W(fromId).c_str());
    g_askWantControl = true;
    OnConnectClicked();
  } else {
    AppendLog(2, "已拒绝 " + display + " 的远程控制邀请");
  }
}

void UnifiedWindow::ShutdownAll() {
  if (shuttingDown_) return;
  shuttingDown_ = true;
  const auto t0 = ::GetTickCount64();
  auto step = [&](const char* name, long long ms) {
    rdp::Logger::Instance().Info(
        "shutdown.step",
        rdp::Fields().Add("step", name).Add("ms", ms).Add("total_ms", static_cast<long long>(::GetTickCount64() - t0))
            .Add("thread", static_cast<long long>(::GetCurrentThreadId())).str());
  };

  if (relayMgr_) { const auto a = ::GetTickCount64(); relayMgr_->Stop(); relayMgr_.reset(); step("relay.stop", static_cast<long long>(::GetTickCount64() - a)); }
  if (session_) {
    const auto a = ::GetTickCount64();
    session_->RequestStop();
    const bool done = session_->WaitDone(2000);
    if (done) session_->Join(); else session_->Detach();
    session_.reset();
    step(done ? "session.stop" : "session.stop.detach", static_cast<long long>(::GetTickCount64() - a));
  }
  {
    const auto a = ::GetTickCount64();
    TearDownViewer();
    step("viewer.teardown", static_cast<long long>(::GetTickCount64() - a));
  }
  {
    const auto a = ::GetTickCount64();
    StopPassive();
    step("server.stop", static_cast<long long>(::GetTickCount64() - a));
  }
  if (discovery_) {
    const auto a = ::GetTickCount64();
    discovery_->Stop();
    discovery_.reset();
    step("discovery.stop", static_cast<long long>(::GetTickCount64() - a));
  }
  step("done", static_cast<long long>(::GetTickCount64() - t0));
}

LRESULT UnifiedWindow::WndProc(UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE:
      BuildUi();
      Layout();
      StartNetworking();
      StartPassive();
      RefreshDevices();
      if (!cfg_.autoConnectId.empty()) {
        ::SetWindowTextW(targetEdit_, W(cfg_.autoConnectId).c_str());
        AppendLog(2, "自动连接目标: " + cfg_.autoConnectId + "（等待局域网发现）");
        ::SetTimer(hwnd_, 1, 800, nullptr);
      }
      return 0;
    case WM_SIZE:
      Layout();
      return 0;
    case WM_GETMINMAXINFO: {
      auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
      mmi->ptMinTrackSize.x = S(780);
      mmi->ptMinTrackSize.y = S(560);
      return 0;
    }
    case WM_COMMAND:
      switch (LOWORD(wp)) {
        case kIdConnect: OnConnectClicked(); return 0;
        case kIdDisconnect: OnDisconnectClicked(); return 0;
        case kIdRequestControl: OnRequestControlClicked(); return 0;
        case kIdApplyRelay: OnApplyRelayClicked(); return 0;
        case kIdAskSend: {
          wchar_t buf[128] = {};
          ::GetWindowTextW(targetEdit_, buf, 127);
          std::string id = rdp::ToUtf8(buf);
          while (!id.empty() && (id.front() == ' ' || id.front() == '\t')) id.erase(id.begin());
          while (!id.empty() && (id.back() == ' ' || id.back() == '\t')) id.pop_back();
          if (id.size() < 8 || id.size() > 64) {
            SetAskStatusText(L"请先选中或输入 8-64 位目标设备 ID");
            AppendLog(3, "请先在左侧列表选中对方设备，或输入对方设备 ID");
            return 0;
          }
          if (id == cfg_.deviceId) {
            SetAskStatusText(L"不能向本机设备 ID 发送申请");
            return 0;
          }
          if (!server_) {
            SetAskStatusText(L"本机被控服务未就绪，无法邀请对方控制");
            return 0;
          }
          // Authorize the next incoming connection & control request from the helper
          // for 60s so when the helper clicks "接受并控制", no duplicate popup interrupts.
          server_->GrantNextHelpSession(60000);

          // 1) Try LAN unicast help request first when the peer is discovered on LAN.
          std::string targetIp;
          for (const auto& d : devices_) {
            if (d.id == id) { targetIp = d.ip; break; }
          }
          if (!relayManual_ && !targetIp.empty() && discovery_) {
            if (discovery_->SendHelpRequest(targetIp)) {
              SetAskStatusText(L"已邀请对方控制本机，等待对方接受…");
              AppendLog(2, "已向 " + id + " (" + targetIp + ") 发送控制邀请，等待对方点击接受");
            } else {
              SetAskStatusText(L"发送局域网控制邀请失败");
              AppendLog(4, "向 " + id + " 发送局域网控制邀请失败");
            }
            return 0;
          }

          // 2) Shared Relay path: send "HELP 1 <targetId> <myId> <myName>\r\n"
          if (!server_->relay().registered()) {
            SetAskStatusText(L"Relay 尚未就绪，请稍后重试");
            return 0;
          }
          std::string safeName;
          for (char c : cfg_.displayName) {
            safeName.push_back((c == ' ' || c == '\t' || c == '\r' || c == '\n') ? '_' : c);
          }
          if (safeName.empty()) safeName = cfg_.deviceId;
          const std::string helpLine = "HELP 1 " + id + " " + cfg_.deviceId + " " + safeName + "\r\n";
          if (server_->relay().SendLine(helpLine)) {
            g_askUi = AskUiState::kWaiting;
            SetAskStatusText(L"已通过中转邀请对方控制本机，等待接受…");
            AppendLog(2, "已通过中转服务器向 " + id + " 发送控制邀请，等待对方点击接受");
          } else {
            SetAskUi(AskUiState::kFailed);
            AppendLog(4, "通过中转发送控制邀请失败");
          }
          return 0;
        }
        case kIdCopyId: CopyDeviceId(); return 0;
        case kIdFullscreen: ToggleFullscreen(!fullscreen_); return 0;
        case kIdRevokeControl: OnRevokeControlClicked(); return 0;
        case kIdKickAttendees: OnKickAttendeesClicked(); return 0;
        case kIdAutoLan: OnAutoLanClicked(); return 0;
        case kIdRefreshDevices: OnRefreshDevicesClicked(); return 0;
        case kIdClearLog: OnClearLogClicked(); return 0;
        case kIdDiagHit: {
          const char* eid = "EXPMT";
          auto rectOf = [](HWND w, long long* v) {
            RECT r = {};
            if (w) ::GetWindowRect(w, &r);
            v[0] = r.left; v[1] = r.top; v[2] = r.right - r.left; v[3] = r.bottom - r.top;
          };
          auto hit = [](int x, int y) {
            POINT p = {x, y};
            return static_cast<long long>(reinterpret_cast<uintptr_t>(::WindowFromPoint(p)));
          };
          long long m[4], pn[4];
          rectOf(hwnd_, m);
          rectOf(viewerPane_, pn);
          rdp::Logger::Instance().Info(
              "diag.hit",
              rdp::Fields().Add("exp", eid)
                  .Add("fs", fullscreen_ ? "1" : "0")
                  .Add("main", std::to_string(m[0]) + "," + std::to_string(m[1]) + "," + std::to_string(m[2]) + "x" + std::to_string(m[3]))
                  .Add("pane", std::to_string(pn[0]) + "," + std::to_string(pn[1]) + "," + std::to_string(pn[2]) + "x" + std::to_string(pn[3]))
                  .Add("fg", static_cast<long long>(reinterpret_cast<uintptr_t>(::GetForegroundWindow())))
                  .Add("hit2476_44", static_cast<long long>(hit(2476, 44)))
                  .Add("hit2500_30", static_cast<long long>(hit(2500, 30)))
                  .Add("mainVis", ::IsWindowVisible(hwnd_) ? "1" : "0").str());
          return 0;
        }
        case kIdAdvanced: {
          ApplyAdvancedVisibility(!advancedShown_);
          Layout();
          ::InvalidateRect(hwnd_, nullptr, TRUE);
          rdp::Logger::Instance().Info(
              "advanced.toggle",
              rdp::Fields().Add("shown", advancedShown_ ? "1" : "0")
                  .Add("relay_vis", ::IsWindowVisible(relayEdit_) ? "1" : "0")
                  .Add("port_vis", ::IsWindowVisible(relayPortEdit_) ? "1" : "0").str());
          return 0;
        }
        // --- dev diagnostics: AskChannel (S1c-1c); not part of normal flow ---
        // --- dev diagnostics (S1c-E1): ASK module, transport supplied by RelayControl ---
        case 1017: {  // bind the ASK module to the (single) control connection
          if (!g_askChannel) g_askChannel.reset(new rdpc::AskChannel());
          rdp::server::RelayControl* rc = server_ ? &server_->relay() : nullptr;
          if (!rc) {
            rdp::Logger::Instance().Info("ask_channel.bind", rdp::Fields().Add("ok", "0").str());
            return 0;
          }
          g_askChannel->SetSender([rc](const std::string& line) { return rc->SendLine(line); });
          g_askChannel->SetHandler([](const rdpc::AskEvent& ev) {
            if (!ev.askId.empty()) g_lastAskId = ev.askId;
            const char* name = ev.kind == AskKind::kAsked     ? "ask_channel.asked"
                               : ev.kind == AskKind::kAskReq  ? "ask_channel.askreq"
                                                              : "ask_channel.askrsp";
            rdp::Logger::Instance().Info(name,
                rdp::Fields().Add("ask", ev.askId)
                    .Add("asker_len", static_cast<long long>(ev.askerKey.size()))
                    .Add("decision", ev.decision)
                    .Add("has_token", ev.connToken.empty() ? "0" : "1").str());
          });
          rdp::Logger::Instance().Info("ask_channel.bind", rdp::Fields().Add("ok", "1").str());
          return 0;
        }
        case 1018: {  // dev: send ASK to %RDP_ASK_TARGET%
          const char* tgt = std::getenv("RDP_ASK_TARGET");
          if (!tgt || !g_askChannel) return 0;
          std::string err;
          const bool ok = g_askChannel->SendAsk(tgt, &err);
          rdp::Logger::Instance().Info("ask_channel.send_result",
              rdp::Fields().Add("ok", ok ? "1" : "0").Add("err_len", static_cast<long long>(err.size())).str());
          return 0;
        }
        case 1019: {  // dev: ASKRSP for the last ASKREQ, decision in %RDP_ASK_RSP%
          const char* d = std::getenv("RDP_ASK_RSP");
          if (!d || !g_askChannel || g_lastAskId.empty()) {
            rdp::Logger::Instance().Info("ask_ui.rsp_skip", rdp::Fields().Add("chan", g_askChannel ? "1" : "0")
                .Add("ask_len", static_cast<long long>(g_lastAskId.size())).str());
            return 0;
          }
          std::string err;
          const bool ok = g_askChannel->SendRsp(g_lastAskId, d, &err);
          rdp::Logger::Instance().Info("ask_channel.rsp_result",
              rdp::Fields().Add("ok", ok ? "1" : "0").Add("decision", d).str());
          return 0;
        }

        case kIdDeviceList:
          if (HIWORD(wp) == LBN_SELCHANGE) { OnDeviceSelected(); return 0; }
          if (HIWORD(wp) == LBN_DBLCLK) { OnDeviceActivated(); return 0; }
          break;
        default: break;
      }
      break;
    case WM_APP_EXIT_FS:
      rdp::Logger::Instance().Info("fs.msg", rdp::Fields().Add("msg", "exit_fs").str());
      ToggleFullscreen(false);
      return 0;
    case WM_APP_TOGGLE_FULLSCREEN:
      rdp::Logger::Instance().Info("fs.msg", rdp::Fields().Add("msg", "toggle_fs").str());
      ToggleFullscreen(!fullscreen_);
      return 0;
    case WM_HOTKEY:
      if (wp == 1) {
        rdp::Logger::Instance().Info("fs.msg", rdp::Fields().Add("msg", "hotkey_f11").str());
        ToggleFullscreen(!fullscreen_);
        return 0;
      }
      break;
    case WM_APP_ASK_CONNECT: {
      if (!g_askToken.empty() && !g_askTargetDevice.empty()) {
        g_askWantControl = true;
        g_pendingConnToken = g_askToken;
        g_askToken.clear();
        ::SetWindowTextW(targetEdit_, W(g_askTargetDevice).c_str());
        OnConnectClicked();
      }
      return 0;
    }
    case WM_APP_ASK_LINE: {
      std::deque<std::string> askLines;
      {
        std::lock_guard<std::mutex> lk(g_askMu);
        askLines.swap(g_askPending);
      }
      for (const auto& one : askLines) {
        if (one.rfind("HELPREQ 1 ", 0) == 0) {
          std::string rest = one.substr(10);
          const size_t sp = rest.find(' ');
          std::string fromId = (sp == std::string::npos) ? rest : rest.substr(0, sp);
          std::string fromName = (sp == std::string::npos) ? fromId : rest.substr(sp + 1);
          HandleIncomingHelpRequest(fromId, fromName);
        } else if (one.rfind("HELPED 1", 0) == 0) {
          SetAskStatusText(L"控制邀请已送达对方，等待接受…");
        } else if (g_askChannel) {
          g_askChannel->OnLine(one);
        }
      }
      return 0;
    }
    case WM_APP_TASKS:
      if (server_) server_->RunPendingTasks();
      return 0;
    case WM_APP_SINK:
      DrainSinkQueue();
      return 0;
    case WM_APP_SESSION_REQ:
      HandleSessionRequest();
      return 0;
    case WM_APP_CONTROL_REQ:
      HandleControlRequest();
      return 0;
    case WM_APP_DISCOVERY:
      RefreshDevices();
      return 0;
    case rdpc::WM_APP_EVENT:
      DrainClientEvents();
      return 0;
    case WM_TIMER:
      if (wp == kAskControlTimer) {
        ::KillTimer(hwnd_, kAskControlTimer);
        if (!viewer_) { g_askControlAttempts = 0; return 0; }
        std::string cerr;
        if (viewer_->RequestControl(&cerr)) {
          g_askControlAttempts = 0;
          activeText_ = "控制中";
          rdp::Logger::Instance().Info("ask_ui.control_ok", rdp::Fields().str());
        } else {
          ++g_askControlAttempts;
          rdp::Logger::Instance().Info(
              "ask_ui.control_retry",
              rdp::Fields().Add("attempt", static_cast<long long>(g_askControlAttempts))
                  .Add("err_len", static_cast<long long>(cerr.size()))
                  .str());
          if (g_askControlAttempts < kAskControlMaxAttempts) {
            // A failed RequestControl does not reach the sharer, so retrying
            // cannot raise duplicate approval prompts on the controlled side.
            ::SetTimer(hwnd_, kAskControlTimer, kAskControlRetryMs, nullptr);
          } else {
            g_askControlAttempts = 0;
            rdp::Logger::Instance().Info(
                "ask_ui.control_fail",
                rdp::Fields().Add("err_len", static_cast<long long>(cerr.size())).str());
          }
        }
        return 0;
      }
      if (wp == kAskRetryTimer) {
        ::KillTimer(hwnd_, kAskRetryTimer);
        const bool wasPending = g_askRetryPending;
        const std::string target = g_askRetryTarget;
        g_askRetryPending = false;
        g_askRetryTarget.clear();
        if (!wasPending) return 0;
        if (!g_askChannel || !server_ || !server_->relay().registered()) {
          SetAskStatusText(L"Relay 尚未就绪，请稍后重试");
          return 0;
        }
        SetAskUi(AskUiState::kSending);
        std::string err;
        g_askTargetDevice = target;
        if (!g_askChannel->SendAsk(target, &err)) {
          rdp::Logger::Instance().Info("ask_ui.retry_failed", rdp::Fields().Add("err_len", static_cast<long long>(err.size())).str());
          SetAskUi(AskUiState::kFailed);
        } else {
          rdp::Logger::Instance().Info("ask_ui.retry_sent", rdp::Fields().str());
        }
        return 0;
      }
      if (wp == 4) {
        rdp::Logger::Instance().Info(
            "kbhook.state",
            rdp::Fields().Add("hook", static_cast<long long>(reinterpret_cast<uintptr_t>(g_kbHook)))
                .Add("calls", static_cast<long long>(g_kbCalls)).Add("fs", fullscreen_ ? "1" : "0").str());
        return 0;
      }
      if (wp == 2 || wp == 3) {
        ::KillTimer(hwnd_, wp);
        auto dump = [](const char* name, HWND win) {
          if (!win) return;
          RECT r = {}, c = {};
          ::GetWindowRect(win, &r);
          ::GetClientRect(win, &c);
          rdp::Logger::Instance().Info(
              "geom.snapshot",
              rdp::Fields().Add("name", name)
                  .Add("win", std::to_string(r.left) + "," + std::to_string(r.top) + "," +
                                  std::to_string(r.right - r.left) + "x" + std::to_string(r.bottom - r.top))
                  .Add("client", std::to_string(c.right) + "x" + std::to_string(c.bottom))
                  .Add("vis", ::IsWindowVisible(win) ? "1" : "0").str());
        };
        dump("main", hwnd_);
        dump("pane", viewerPane_);
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        ::GetMonitorInfoW(::MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
        rdp::Logger::Instance().Info(
            "geom.monitor",
            rdp::Fields().Add("mon", std::to_string(mi.rcMonitor.left) + "," + std::to_string(mi.rcMonitor.top) + "," +
                                         std::to_string(mi.rcMonitor.right - mi.rcMonitor.left) + "x" +
                                         std::to_string(mi.rcMonitor.bottom - mi.rcMonitor.top))
                .Add("work", std::to_string(mi.rcWork.right - mi.rcWork.left) + "x" +
                                 std::to_string(mi.rcWork.bottom - mi.rcWork.top)).str());
        return 0;
      }
      if (wp == 1) {
        static int attempts = 0;
        ++attempts;
        bool known = false;
        for (const auto& d : devices_) {
          if (d.id == cfg_.autoConnectId) known = true;
        }
        if (known || attempts >= 25) {
          ::KillTimer(hwnd_, 1);
          attempts = 0;
          if (!known && std::string(rdp::ToUtf8(L"")).empty()) {}
          if (!known) {
            LogConn("connect.wait_timeout", "elapsed_ms=" + std::to_string(::GetTickCount64() - connect_start_ms_));
            AppendLog(4, "20 秒内未在局域网发现目标设备，已取消自动连接（可在高级设置里手动指定 Relay）");
            activeText_ = "未发现设备";
            RefreshStatusText();
          } else {
            OnConnectClicked();
          }
        }
      }
      return 0;
    case WM_CLOSE:
      if (shuttingDown_) {
        ::TerminateProcess(::GetCurrentProcess(), 0);
        return 0;
      }
      // IRDPSRAPIViewer::Disconnect() can block for a long time while the RDP
      // session is live. Hide the window, run the COM-correct teardown on this STA
      // thread, and keep a 5s watchdog so the process never stays behind.
      ::ShowWindow(hwnd_, SW_HIDE);
      {
        HANDLE self = ::GetCurrentProcess();
        std::thread([self]() {
          ::Sleep(5000);
          ::TerminateProcess(self, 0);
        }).detach();
      }
      ShutdownAll();
      ::DestroyWindow(hwnd_);
      return 0;
    case WM_CTLCOLORSTATIC: {
      HWND ctl = reinterpret_cast<HWND>(lp);
      if (ctl == controlledBanner_ && (beingControlled_ || beingViewed_)) {
        HDC dc = reinterpret_cast<HDC>(wp);
        ::SetTextColor(dc, RGB(255, 255, 255));
        ::SetBkMode(dc, TRANSPARENT);
        return reinterpret_cast<LRESULT>(beingControlled_ ? bannerControlledBrush_ : bannerViewedBrush_);
      }
      break;
    }
    case WM_SETCURSOR: {
      if (viewer_ && viewer_->interactive() && LOWORD(lp) == HTCLIENT) {
        HWND hit = reinterpret_cast<HWND>(wp);
        if (hit == viewer_->control_window() ||
            (viewer_->control_window() && ::IsChild(viewer_->control_window(), hit))) {
          ::SetCursor(nullptr);
          return TRUE;
        }
      }
      break;
    }
    case WM_DESTROY:
      if (g_askRetryPending) {
        g_askRetryPending = false;
        ::KillTimer(hwnd_, kAskRetryTimer);
      }
      g_uiFont = nullptr;
      if (boldFont_ && boldFont_ != font_) { ::DeleteObject(boldFont_); boldFont_ = nullptr; }
      if (font_) { ::DeleteObject(font_); font_ = nullptr; }
      if (monoFont_) { ::DeleteObject(monoFont_); monoFont_ = nullptr; }
      if (bannerControlledBrush_) { ::DeleteObject(bannerControlledBrush_); bannerControlledBrush_ = nullptr; }
      if (bannerViewedBrush_) { ::DeleteObject(bannerViewedBrush_); bannerViewedBrush_ = nullptr; }
      ::PostQuitMessage(0);
      return 0;
    default:
      break;
  }
  return ::DefWindowProcW(hwnd_, msg, wp, lp);
}

}  // namespace rdpu



































































