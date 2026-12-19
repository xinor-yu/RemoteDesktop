#include "main_window.h"

#include <commctrl.h>
#include <shellapi.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <string>
#include <utility>

#include "../resources/resource_ids.h"
#include "rdp/log.h"
#include "rdp/paths.h"
#include "rdp/utf.h"

namespace rdp {
namespace server {
namespace {

constexpr UINT kMsgLog = WM_APP + 1;
constexpr UINT kMsgStatus = WM_APP + 2;
constexpr UINT kMsgAttendees = WM_APP + 3;
constexpr UINT kMsgControlRequest = WM_APP + 4;
constexpr UINT kMsgRunTasks = WM_APP + 5;
constexpr UINT kMsgScResponse = WM_APP + 6;
constexpr UINT kMsgAutoStart = WM_APP + 7;
constexpr UINT kMsgInvite = WM_APP + 8;
constexpr UINT kMsgVirtualChannel = WM_APP + 9;
constexpr UINT kMsgSlotEvent = WM_APP + 10;
constexpr UINT kMsgStartFailed = WM_APP + 11;
constexpr UINT kMsgSessionRequest = WM_APP + 12;
constexpr UINT_PTR kSweepTimer = 1;
// Modeless approval prompt: the box cannot outlive the relay's slot deadline.
constexpr wchar_t kSessionPromptClass[] = L"RdpServerSessionPrompt";
constexpr UINT_PTR kSessionPromptTimer = 1;
constexpr int kSessionPromptW = 470;
constexpr int kSessionPromptH = 300;

std::wstring Wide(const std::string& utf8) { return rdp::ToWide(utf8); }

std::string ControlLevelText(int level, bool controller) {
  if (controller || level == 3) return "控制中";
  if (level == 2) return "观看";
  if (level == 1) return "无";
  return "未知(" + std::to_string(level) + ")";
}

}  // namespace

MainWindow::MainWindow() = default;

MainWindow::~MainWindow() {
  app_.Shutdown();
  if (font_) {
    ::DeleteObject(font_);
    font_ = nullptr;
  }
}

bool MainWindow::Create(HINSTANCE instance, const ServerConfig& cfg) {
  instance_ = instance;
  cfg_ = cfg;

  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = &MainWindow::WndProc;
  wc.hInstance = instance;
  wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
  wc.hIcon = ::LoadIconW(nullptr, IDI_APPLICATION);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  wc.lpszClassName = L"RdpServerMainWindow";
  wc.lpszMenuName = MAKEINTRESOURCEW(IDR_MAINMENU);
  if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    return false;
  }

  font_ = ::CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                        DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
  if (!font_) font_ = static_cast<HFONT>(::GetStockObject(DEFAULT_GUI_FONT));

  std::wstring title = L"RDP 被控端 — " + Wide(cfg_.server_name);
  hwnd_ = ::CreateWindowExW(0, wc.lpszClassName, title.c_str(), WS_OVERLAPPEDWINDOW,
                            CW_USEDEFAULT, CW_USEDEFAULT, 940, 700, nullptr, nullptr, instance,
                            this);
  if (!hwnd_) return false;
  ::ShowWindow(hwnd_, SW_SHOW);
  ::UpdateWindow(hwnd_);
  if (cfg_.auto_start) ::PostMessageW(hwnd_, kMsgAutoStart, 0, 0);
  return true;
}

void MainWindow::Show(int cmd_show) { ::ShowWindow(hwnd_, cmd_show); }

int MainWindow::RunMessageLoop() {
  MSG msg;
  while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
    ::TranslateMessage(&msg);
    ::DispatchMessageW(&msg);
  }
  return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK MainWindow::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  MainWindow* self = reinterpret_cast<MainWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    CREATESTRUCTW* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
    self = static_cast<MainWindow*>(cs->lpCreateParams);
    self->hwnd_ = hwnd;
    ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
  }
  if (!self) return ::DefWindowProcW(hwnd, msg, wp, lp);
  return self->HandleMessage(msg, wp, lp);
}

LRESULT MainWindow::HandleMessage(UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE:
      CreateControls();
      {
        RECT rc = {};
        ::GetClientRect(hwnd_, &rc);
        Layout(rc.right, rc.bottom);
      }
      SetStatusText("未启动。检查 KEY 与 Relay 地址后点击“启动服务”。");
      AppendLog("程序已启动，等待操作。");
      return 0;

    case WM_SIZE:
      if (wp != SIZE_MINIMIZED) Layout(LOWORD(lp), HIWORD(lp));
      return 0;

    case WM_COMMAND: {
      const int id = LOWORD(wp);
      if (id == IDM_EXIT) {
        ::SendMessageW(hwnd_, WM_CLOSE, 0, 0);
      } else if (id == IDM_ABOUT) {
        ShowAbout();
      } else if (id == IDM_START) {
        StartServer();
      } else if (id == IDM_STOP) {
        StopServer();
      } else if (id == IDM_COPY_KEY) {
        CopyKey();
      } else if (id == IDC_BTN_START) {
        StartServer();
      } else if (id == IDC_BTN_STOP) {
        StopServer();
      } else if (id == IDC_BTN_TOGGLE_KEY) {
        ToggleKeyVisibility();
      } else if (id == IDC_BTN_ALLOW) {
        const long id_sel = SelectedAttendeeId();
        if (id_sel <= 0) {
          ::MessageBoxW(hwnd_, L"请先在列表中选中一个 attendee。", L"允许控制", MB_ICONINFORMATION);
        } else {
          app_.GrantControl(id_sel);
        }
      } else if (id == IDC_BTN_REVOKE) {
        app_.RevokeControl();
      } else if (id == IDC_BTN_ELEVATE) {
        ElevateAndRestart();
      }
      return 0;
    }

    case WM_TIMER:
      if (wp == kSweepTimer) {
        app_.SweepSideChannel();
        // Safety net: if the relay already dropped this join, close the prompt.
        const std::vector<std::string> expired = app_.SweepPendingJoins();
        if (prompt_.hwnd && !prompt_.join_id.empty()) {
          for (const std::string& id : expired) {
            if (id == prompt_.join_id) EndSessionPrompt(false, "expired: no answer in time");
          }
        }
        return 0;
      }
      break;

    case WM_CLOSE:
      StopServer();
      ::DestroyWindow(hwnd_);
      return 0;

    case WM_DESTROY:
      ::KillTimer(hwnd_, kSweepTimer);
      ::PostQuitMessage(0);
      return 0;

    case WM_NCDESTROY:
      hwnd_ = nullptr;
      break;

    case kMsgLog: {
      std::unique_ptr<std::string> text(reinterpret_cast<std::string*>(lp));
      if (text) AppendLog(*text);
      return 0;
    }
    case kMsgStatus: {
      std::unique_ptr<std::string> text(reinterpret_cast<std::string*>(lp));
      if (text) SetStatusText(*text);
      return 0;
    }
    case kMsgInvite: {
      std::unique_ptr<std::string> text(reinterpret_cast<std::string*>(lp));
      if (text && invite_text_) {
        ::SetWindowTextW(invite_text_, Wide(*text).c_str());
      }
      return 0;
    }
    case kMsgVirtualChannel: {
      std::unique_ptr<std::string> text(reinterpret_cast<std::string*>(lp));
      if (text && vc_text_) ::SetWindowTextW(vc_text_, Wide(*text).c_str());
      return 0;
    }
    case kMsgAttendees: {
      std::unique_ptr<std::vector<AttendeeRowView>> rows(
          reinterpret_cast<std::vector<AttendeeRowView>*>(lp));
      if (rows) SetAttendeeRows(*rows);
      return 0;
    }
    case kMsgControlRequest: {
      std::unique_ptr<std::string> name(reinterpret_cast<std::string*>(lp));
      ShowControlPrompt(static_cast<long>(wp), name ? *name : std::string());
      return 0;
    }
    case kMsgSlotEvent: {
      std::unique_ptr<std::string> text(reinterpret_cast<std::string*>(lp));
      if (text) AppendLog(*text);
      return 0;
    }
    case kMsgRunTasks:
      app_.RunPendingTasks();
      return 0;
    case kMsgScResponse:
      app_.DrainSideChannel();
      return 0;
    case kMsgStartFailed: {
      std::unique_ptr<std::string> why(reinterpret_cast<std::string*>(lp));
      const std::wstring text = why ? Wide(*why) : std::wstring(L"未知错误");
      started_ = false;
      ::KillTimer(hwnd_, kSweepTimer);
      UpdateButtons();
      ::MessageBoxW(hwnd_, text.c_str(), L"启动失败", MB_ICONERROR);
      return 0;
    }
    case kMsgSessionRequest: {
      std::unique_ptr<SessionRequestPayload> req(reinterpret_cast<SessionRequestPayload*>(lp));
      if (req) ShowSessionPrompt(req->join_id, req->client_name);
      return 0;
    }
    case kMsgAutoStart:
      if (!started_) StartServer();
      return 0;
    default:
      break;
  }
  return ::DefWindowProcW(hwnd_, msg, wp, lp);
}

void MainWindow::CreateControls() {
  const DWORD btn = WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON;
  const DWORD stat = WS_CHILD | WS_VISIBLE | SS_LEFT;

  relay_label_ = ::CreateWindowExW(0, L"STATIC", L"Relay 地址：", stat, 0, 0, 0, 0, hwnd_,
                                   reinterpret_cast<HMENU>(IDC_STATIC_RELAY), instance_, nullptr);
  relay_value_ = ::CreateWindowExW(0, L"STATIC", L"", stat | SS_ENDELLIPSIS, 0, 0, 0, 0, hwnd_,
                                   nullptr, instance_, nullptr);
  key_label_ = ::CreateWindowExW(0, L"STATIC", L"配对 KEY：", stat, 0, 0, 0, 0, hwnd_, nullptr,
                                 instance_, nullptr);
  key_edit_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT",
                                Wide(cfg_.key).c_str(),
                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD,
                                0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_EDIT_KEY), instance_,
                                nullptr);
  ::SendMessageW(key_edit_, EM_SETPASSWORDCHAR, 0x25CF, 0);
  key_toggle_ = ::CreateWindowExW(0, L"BUTTON", L"显示", btn | WS_TABSTOP, 0, 0, 0, 0, hwnd_,
                                  reinterpret_cast<HMENU>(IDC_BTN_TOGGLE_KEY), instance_, nullptr);
  status_text_ = ::CreateWindowExW(0, L"STATIC", L"", stat, 0, 0, 0, 0, hwnd_,
                                   reinterpret_cast<HMENU>(IDC_STATIC_STATUS), instance_, nullptr);
  invite_text_ = ::CreateWindowExW(0, L"STATIC", L"邀请：未生成", stat | SS_ENDELLIPSIS, 0, 0, 0,
                                   0, hwnd_, reinterpret_cast<HMENU>(IDC_STATIC_INVITE), instance_,
                                   nullptr);
  vc_text_ = ::CreateWindowExW(0, L"STATIC", L"虚拟通道：未知", stat | SS_ENDELLIPSIS, 0, 0, 0, 0,
                               hwnd_, reinterpret_cast<HMENU>(IDC_STATIC_VC), instance_, nullptr);

  start_btn_ = ::CreateWindowExW(0, L"BUTTON", L"启动服务", btn | WS_TABSTOP, 0, 0, 0, 0, hwnd_,
                                 reinterpret_cast<HMENU>(IDC_BTN_START), instance_, nullptr);
  stop_btn_ = ::CreateWindowExW(0, L"BUTTON", L"停止", btn | WS_TABSTOP, 0, 0, 0, 0, hwnd_,
                                reinterpret_cast<HMENU>(IDC_BTN_STOP), instance_, nullptr);
  allow_btn_ = ::CreateWindowExW(0, L"BUTTON", L"允许控制", btn | WS_TABSTOP, 0, 0, 0, 0, hwnd_,
                                 reinterpret_cast<HMENU>(IDC_BTN_ALLOW), instance_, nullptr);
  revoke_btn_ = ::CreateWindowExW(0, L"BUTTON", L"撤销控制", btn | WS_TABSTOP, 0, 0, 0, 0, hwnd_,
                                  reinterpret_cast<HMENU>(IDC_BTN_REVOKE), instance_, nullptr);
  elevate_btn_ = ::CreateWindowExW(0, L"BUTTON", L"以管理员身份重启", btn | WS_TABSTOP, 0, 0, 0, 0,
                                   hwnd_, reinterpret_cast<HMENU>(IDC_BTN_ELEVATE), instance_,
                                   nullptr);

  attendees_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                                 WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL | WS_TABSTOP, 0,
                                 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_LIST_ATTENDEES),
                                 instance_, nullptr);
  ::SendMessageW(attendees_, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
  LVCOLUMNW col = {};
  col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
  col.cx = 70;
  col.pszText = const_cast<LPWSTR>(L"ID");
  ::SendMessageW(attendees_, LVM_INSERTCOLUMNW, 0, reinterpret_cast<LPARAM>(&col));
  col.cx = 300;
  col.pszText = const_cast<LPWSTR>(L"名称");
  ::SendMessageW(attendees_, LVM_INSERTCOLUMNW, 1, reinterpret_cast<LPARAM>(&col));
  col.cx = 160;
  col.pszText = const_cast<LPWSTR>(L"控制级别");
  ::SendMessageW(attendees_, LVM_INSERTCOLUMNW, 2, reinterpret_cast<LPARAM>(&col));

  log_label_ = ::CreateWindowExW(0, L"STATIC", L"日志", stat, 0, 0, 0, 0, hwnd_,
                                 reinterpret_cast<HMENU>(IDC_STATIC_LOG), instance_, nullptr);
  log_edit_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY |
                                    ES_AUTOVSCROLL | ES_LEFT,
                                0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_EDIT_LOG), instance_,
                                nullptr);
  ::SendMessageW(log_edit_, EM_SETLIMITTEXT, 300000, 0);

  ApplyFont();
  UpdateButtons();
  std::wstring relay = Wide(cfg_.relay_host + ":" + std::to_string(cfg_.relay_port));
  ::SetWindowTextW(relay_value_, relay.c_str());
}

void MainWindow::ApplyFont() {
  HWND controls[] = {relay_label_, relay_value_, key_label_, key_edit_, key_toggle_, status_text_,
                     invite_text_, vc_text_,    start_btn_, stop_btn_,  allow_btn_,
                     revoke_btn_,  elevate_btn_, attendees_, log_label_,  log_edit_};
  for (HWND h : controls) {
    if (h) ::SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
  }
}

void MainWindow::Layout(int cx, int cy) {
  if (!hwnd_ || !relay_label_) return;
  const int m = 12;
  int y = 10;

  ::MoveWindow(relay_label_, m, y + 4, 90, 20, TRUE);
  ::MoveWindow(relay_value_, m + 92, y + 4, 250, 20, TRUE);
  ::MoveWindow(key_label_, m + 352, y + 4, 80, 20, TRUE);
  int keyW = cx - (m + 434) - 100;
  if (keyW < 120) keyW = 120;
  ::MoveWindow(key_edit_, m + 434, y, keyW, 24, TRUE);
  ::MoveWindow(key_toggle_, m + 440 + keyW, y, 80, 24, TRUE);
  y += 32;

  ::MoveWindow(status_text_, m, y, cx - 2 * m, 22, TRUE);
  y += 26;

  const int bw = 150;
  const int bh = 30;
  ::MoveWindow(start_btn_, m, y, bw, bh, TRUE);
  ::MoveWindow(stop_btn_, m + bw + 8, y, 90, bh, TRUE);
  ::MoveWindow(allow_btn_, m + bw + 106, y, 110, bh, TRUE);
  ::MoveWindow(revoke_btn_, m + bw + 224, y, 110, bh, TRUE);
  ::MoveWindow(elevate_btn_, cx - m - 180, y, 180, bh, TRUE);
  y += bh + 8;

  ::MoveWindow(invite_text_, m, y, cx - 2 * m, 20, TRUE);
  y += 22;
  ::MoveWindow(vc_text_, m, y, cx - 2 * m, 20, TRUE);
  y += 26;

  const int listH = 130;
  ::MoveWindow(attendees_, m, y, cx - 2 * m, listH, TRUE);
  y += listH + 8;

  ::MoveWindow(log_label_, m, y, 200, 18, TRUE);
  y += 20;
  int logH = cy - y - m;
  if (logH < 80) logH = 80;
  ::MoveWindow(log_edit_, m, y, cx - 2 * m, logH, TRUE);
}

void MainWindow::AppendLog(const std::string& utf8) {
  if (!log_edit_) return;
  const int len = ::GetWindowTextLengthW(log_edit_);
  if (len > 260000) {
    ::SetWindowTextW(log_edit_, L"");
  }
  const std::wstring text = Wide(utf8) + L"\r\n";
  const int newLen = ::GetWindowTextLengthW(log_edit_);
  ::SendMessageW(log_edit_, EM_SETSEL, newLen, newLen);
  ::SendMessageW(log_edit_, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(text.c_str()));
  ::SendMessageW(log_edit_, EM_SETSEL, ::GetWindowTextLengthW(log_edit_),
                 ::GetWindowTextLengthW(log_edit_));
  ::SendMessageW(log_edit_, EM_SCROLLCARET, 0, 0);
}

void MainWindow::SetStatusText(const std::string& utf8) {
  if (status_text_) ::SetWindowTextW(status_text_, Wide(utf8).c_str());
}

void MainWindow::SetAttendeeRows(const std::vector<AttendeeRowView>& rows) {
  if (!attendees_) return;
  ::SendMessageW(attendees_, LVM_DELETEALLITEMS, 0, 0);
  int index = 0;
  for (const AttendeeRowView& r : rows) {
    LVITEMW item = {};
    item.mask = LVIF_TEXT | LVIF_PARAM;
    item.iItem = index;
    item.lParam = static_cast<LPARAM>(r.id);
    const std::wstring idText = std::to_wstring(r.id);
    item.pszText = const_cast<LPWSTR>(idText.c_str());
    const int inserted = static_cast<int>(
        ::SendMessageW(attendees_, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item)));
    if (inserted < 0) continue;
    const std::wstring name = Wide(r.name);
    ::SendMessageW(attendees_, LVM_SETITEMTEXTW, inserted,
                   reinterpret_cast<LPARAM>(&LVITEMW{LVIF_TEXT, inserted, 1, 0, 0,
                                                     const_cast<LPWSTR>(name.c_str()), 0, 0, 0}));
    const std::string level = ControlLevelText(r.level, r.controller);
    const std::wstring levelW = Wide(level);
    ::SendMessageW(attendees_, LVM_SETITEMTEXTW, inserted,
                   reinterpret_cast<LPARAM>(&LVITEMW{LVIF_TEXT, inserted, 2, 0, 0,
                                                     const_cast<LPWSTR>(levelW.c_str()), 0, 0, 0}));
    ++index;
  }
  UpdateButtons();
}

void MainWindow::UpdateButtons() {
  if (!start_btn_) return;
  ::EnableWindow(start_btn_, started_ ? FALSE : TRUE);
  ::EnableWindow(stop_btn_, started_ ? TRUE : FALSE);
  ::EnableWindow(key_edit_, started_ ? FALSE : TRUE);
  ::EnableWindow(key_toggle_, started_ ? FALSE : TRUE);

  const bool hasOwner = app_.policy().control_owner() != 0;
  const bool hasSelection = SelectedAttendeeId() > 0;
  ::EnableWindow(allow_btn_, (started_ && hasSelection) ? TRUE : FALSE);
  ::EnableWindow(revoke_btn_, (started_ && hasOwner) ? TRUE : FALSE);
}

long MainWindow::SelectedAttendeeId() const {
  if (!attendees_) return 0;
  const int item = static_cast<int>(
      ::SendMessageW(attendees_, LVM_GETNEXTITEM, static_cast<WPARAM>(-1), LVNI_SELECTED));
  if (item < 0) return 0;
  LVITEMW query = {};
  query.mask = LVIF_PARAM;
  query.iItem = item;
  if (!::SendMessageW(attendees_, LVM_GETITEMW, 0, reinterpret_cast<LPARAM>(&query))) return 0;
  return static_cast<long>(query.lParam);
}

void MainWindow::StartServer() {
  if (started_) return;
  wchar_t keyBuf[256] = {};
  ::GetWindowTextW(key_edit_, keyBuf, static_cast<int>(_countof(keyBuf)));
  cfg_.key = ToUtf8(std::wstring(keyBuf));
  std::string err;
  if (!app_.Start(cfg_,
                  [this]() { ::PostMessageW(hwnd_, kMsgRunTasks, 0, 0); }, &err)) {
    if (!err.empty()) {
      ::MessageBoxW(hwnd_, Wide("启动失败：" + err).c_str(), L"启动失败", MB_ICONERROR);
    }
    UpdateButtons();
    return;
  }
  started_ = true;
  ::SetTimer(hwnd_, kSweepTimer, 1000, nullptr);
  UpdateButtons();
}

void MainWindow::StopServer() {
  if (!started_ && !app_.running()) return;
  ::KillTimer(hwnd_, kSweepTimer);
  DiscardSessionPrompt();  // Stop() drops every pending join
  app_.Stop();
  started_ = false;
  UpdateButtons();
}

void MainWindow::ToggleKeyVisibility() {
  key_visible_ = !key_visible_;
  ::SendMessageW(key_edit_, EM_SETPASSWORDCHAR, key_visible_ ? 0 : 0x25CF, 0);
  ::InvalidateRect(key_edit_, nullptr, TRUE);
  ::SetWindowTextW(key_toggle_, key_visible_ ? L"隐藏" : L"显示");
}

void MainWindow::CopyKey() {
  wchar_t buf[256] = {};
  ::GetWindowTextW(key_edit_, buf, static_cast<int>(_countof(buf)));
  if (buf[0] == 0) return;
  if (!::OpenClipboard(hwnd_)) return;
  ::EmptyClipboard();
  const size_t bytes = (wcslen(buf) + 1) * sizeof(wchar_t);
  HGLOBAL mem = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (mem) {
    void* dst = ::GlobalLock(mem);
    if (dst) {
      memcpy(dst, buf, bytes);
      ::GlobalUnlock(mem);
      ::SetClipboardData(CF_UNICODETEXT, mem);
    } else {
      ::GlobalFree(mem);
    }
  }
  ::CloseClipboard();
}

void MainWindow::ShowControlPrompt(long id, const std::string& name) {
  std::wstring text = L"主控端请求控制本机桌面。\n\nattendee id: " + std::to_wstring(id);
  if (!name.empty()) text += L"\n名称: " + Wide(name);
  text += L"\n\n允许远程控制？（同一时刻只允许一个控制者，当前控制者会被撤销）";
  const int rc = ::MessageBoxW(hwnd_, text.c_str(), L"远程控制请求",
                               MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
  app_.ResolveControlRequest(id, rc == IDYES);
}

std::wstring MainWindow::SessionPromptText() const {  const unsigned timeout_s = static_cast<unsigned>(ServerApp::kPendingJoinTtlMs / 1000);
  std::wstring text = L"远程设备请求查看本机桌面。\n\n";
  text += L"名称：" + (prompt_.client_name.empty() ? std::wstring(L"（未提供）") : Wide(prompt_.client_name)) + L"\n";
  text += L"join：" + Wide(prompt_.join_id) + L"\n\n";
  text += L"允许后对方可以看到你的桌面（默认仅观看，控制需要你另行授权）。\n";
  text += L"超过 " + std::to_wstring(timeout_s) + L" 秒未作答将自动拒绝。";
  return text;
}

void MainWindow::ShowSessionPrompt(const std::string& join_id, const std::string& client_name) {
  if (prompt_.hwnd) {
    // One prompt at a time: stacking dialogs on an unattended desktop is worse
    // than refusing the newcomer (the client can retry).
    Logger::Instance().Info("session.request_busy",
                            Fields().Add("join", join_id).Add("open", prompt_.join_id).str());
    AppendLog("已有授权请求正在等待作答，已拒绝新的请求（join=" + join_id + "）");
    app_.ResolveSession(join_id, false, "another approval prompt is already open");
    return;
  }

  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = &MainWindow::SessionPromptProc;
  wc.hInstance = instance_;
  wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
  wc.lpszClassName = kSessionPromptClass;
  if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    AppendLog("无法创建授权窗口类，已拒绝请求：join=" + join_id);
    app_.ResolveSession(join_id, false, "approval prompt unavailable");
    return;
  }

  prompt_.join_id = join_id;
  prompt_.client_name = client_name;
  prompt_.deadline_ms = ::GetTickCount64() + ServerApp::kPendingJoinTtlMs;
  prompt_.epoch = relay_epoch_.load();

  RECT owner = {};
  if (hwnd_ && ::GetWindowRect(hwnd_, &owner)) {
    const int x = owner.left + ((owner.right - owner.left) - kSessionPromptW) / 2;
    const int y = owner.top + ((owner.bottom - owner.top) - kSessionPromptH) / 2;
    prompt_.hwnd = ::CreateWindowExW(WS_EX_TOPMOST, kSessionPromptClass, L"远程查看请求",
                                     WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, kSessionPromptW,
                                     kSessionPromptH, hwnd_, nullptr, instance_, this);
  }
  if (!prompt_.hwnd) {
    const DWORD err = ::GetLastError();
    Logger::Instance().Error("session.prompt_create",
                             Fields().Add("err", static_cast<long long>(err)).str());
    prompt_.join_id.clear();
    prompt_.client_name.clear();
    AppendLog("无法显示授权窗口（错误 " + std::to_string(err) + "），已拒绝请求");
    app_.ResolveSession(join_id, false, "approval prompt could not be created");
    return;
  }
  ::ShowWindow(prompt_.hwnd, SW_SHOW);
  ::UpdateWindow(prompt_.hwnd);
  // Ask for the foreground so the local user can answer immediately (Tab/Enter).
  // No AttachThreadInput (attaching to an unresponsive foreground queue can
  // deadlock the approval thread) and no synthetic Alt tap (it would inject input
  // into whatever the user is doing): if Windows' foreground lock refuses this,
  // keep the prompt topmost and flash the taskbar so it is still noticed.
  ::SetForegroundWindow(prompt_.hwnd);
  if (::GetForegroundWindow() != prompt_.hwnd) {
    ::SetWindowPos(prompt_.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    FLASHWINFO fi = {};
    fi.cbSize = sizeof(fi);
    fi.hwnd = prompt_.hwnd;
    fi.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
    fi.uCount = 3;
    ::FlashWindowEx(&fi);
  }
}

void MainWindow::LayoutSessionPrompt(HWND prompt, int cx, int cy) {
  if (!prompt || !prompt_.text) return;
  const int m = 14;
  const int btnW = 110;
  const int btnH = 30;
  const int countdownH = 22;
  const int footerY = cy - m - btnH;
  const int textH = footerY - m - countdownH - 12;
  ::MoveWindow(prompt_.text, m, m, cx - 2 * m, textH > 0 ? textH : 1, TRUE);
  ::MoveWindow(prompt_.countdown, m, m + textH + 4, cx - 2 * m - 2 * btnW - 20, countdownH, TRUE);
  ::MoveWindow(::GetDlgItem(prompt, IDOK), cx - m - 2 * btnW - 8, footerY, btnW, btnH, TRUE);
  ::MoveWindow(::GetDlgItem(prompt, IDCANCEL), cx - m - btnW, footerY, btnW, btnH, TRUE);
}

void MainWindow::DiscardSessionPrompt() {
  const HWND prompt = prompt_.hwnd;
  if (!prompt) return;
  // Clear the state before DestroyWindow so a re-entrant WM_TIMER/WM_COMMAND
  // cannot resolve the same join twice.
  prompt_.hwnd = nullptr;
  prompt_.text = nullptr;
  prompt_.countdown = nullptr;
  prompt_.join_id.clear();
  prompt_.client_name.clear();
  prompt_.deadline_ms = 0;
  prompt_.epoch = 0;
  ::KillTimer(prompt, kSessionPromptTimer);
  ::DestroyWindow(prompt);
}

void MainWindow::EndSessionPrompt(bool allow, const char* reason) {
  if (!prompt_.hwnd) return;
  const std::string join_id = prompt_.join_id;
  const std::string client_name = prompt_.client_name;
  const unsigned epoch = prompt_.epoch;
  DiscardSessionPrompt();

  const std::string why = reason ? reason : "";
  if (relay_epoch_.load() != epoch) {
    // The relay dropped the join together with the control channel: answering
    // now would open a slot for a request that no longer exists.
    AppendLog("远程查看请求已失效（中继连接已断开），未发送应答：join=" + join_id);
    return;
  }
  if (!app_.running()) {
    AppendLog("远程查看请求已失效（被控端已停止），未发送应答：join=" + join_id);
    return;
  }
  Logger::Instance().Info("session.resolve_ui", Fields().Add("join", join_id)
                                                  .Add("client", client_name)
                                                  .Add("allow", allow ? "1" : "0")
                                                  .Add("why", why)
                                                  .str());
  if (allow) {
    AppendLog("已允许 " + (client_name.empty() ? std::string("远程设备") : client_name) +
              " 的远程查看请求（join=" + join_id + "）");
  } else {
    AppendLog("已拒绝 " + (client_name.empty() ? std::string("远程设备") : client_name) +
              " 的远程查看请求（join=" + join_id + (why.empty() ? "" : "，" + why) + "）");
  }
  app_.ResolveSession(join_id, allow,
                      allow ? std::string() : (why.empty() ? std::string("denied by local user") : why));
}

LRESULT CALLBACK MainWindow::SessionPromptProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  MainWindow* self = reinterpret_cast<MainWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    CREATESTRUCTW* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
    self = static_cast<MainWindow*>(cs->lpCreateParams);
    ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
  }
  if (!self) return ::DefWindowProcW(hwnd, msg, wp, lp);
  return self->HandleSessionPromptMessage(hwnd, msg, wp, lp);
}

LRESULT MainWindow::HandleSessionPromptMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE: {
      prompt_.text = ::CreateWindowExW(0, L"STATIC", SessionPromptText().c_str(),
                                       WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 0, 0, hwnd, nullptr,
                                       instance_, nullptr);
      prompt_.countdown = ::CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT,
                                            0, 0, 0, 0, hwnd, nullptr, instance_, nullptr);
      ::CreateWindowExW(0, L"BUTTON", L"允许查看", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
                        0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(IDOK), instance_, nullptr);
      // Safe default: Enter must never grant screen sharing.
      ::CreateWindowExW(0, L"BUTTON", L"拒绝", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON | WS_TABSTOP,
                        0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(IDCANCEL), instance_, nullptr);
      HWND kids[] = {prompt_.text, prompt_.countdown, ::GetDlgItem(hwnd, IDOK),
                     ::GetDlgItem(hwnd, IDCANCEL)};
      for (HWND k : kids) {
        if (k && font_) ::SendMessageW(k, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
      }
      RECT rc = {};
      ::GetClientRect(hwnd, &rc);
      LayoutSessionPrompt(hwnd, rc.right, rc.bottom);
      ::SetTimer(hwnd, kSessionPromptTimer, 250, nullptr);
      ::SetFocus(::GetDlgItem(hwnd, IDCANCEL));
      return 0;
    }
    case WM_SIZE:
      LayoutSessionPrompt(hwnd, LOWORD(lp), HIWORD(lp));
      return 0;
    case WM_TIMER: {
      if (wp != kSessionPromptTimer) break;
      const uint64_t now = ::GetTickCount64();
      if (prompt_.deadline_ms != 0 && now >= prompt_.deadline_ms) {
        EndSessionPrompt(false, "expired: no answer in time");
        return 0;
      }
      const uint64_t leftMs = prompt_.deadline_ms > now ? prompt_.deadline_ms - now : 0;
      const std::wstring left = L"剩余 " + std::to_wstring(leftMs / 1000 + 1) + L" 秒后自动拒绝";
      if (prompt_.countdown) ::SetWindowTextW(prompt_.countdown, left.c_str());
      return 0;
    }
    case WM_COMMAND:
      switch (LOWORD(wp)) {
        case IDOK:
          EndSessionPrompt(true, "allowed by local user");
          return 0;
        case IDCANCEL:
          EndSessionPrompt(false, "denied by local user");
          return 0;
        default:
          break;
      }
      break;
    case WM_CLOSE:
      EndSessionPrompt(false, "prompt closed without an answer");
      return 0;
    case WM_KEYDOWN:
      if (wp == VK_ESCAPE) {
        EndSessionPrompt(false, "prompt dismissed with Escape");
        return 0;
      }
      break;
    case WM_NCDESTROY:
      ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
      break;
    default:
      break;
  }
  return ::DefWindowProcW(hwnd, msg, wp, lp);
}

void MainWindow::ElevateAndRestart() {
  if (elevating_) return;
  // Write a per-user temp INI so the KEY is not exposed on the command line.
  wchar_t tempPath[MAX_PATH] = {};
  if (!::GetTempPathW(MAX_PATH, tempPath)) {
    ::MessageBoxW(hwnd_, L"无法获取临时目录，提权重启失败。", L"提权重启", MB_ICONERROR);
    return;
  }
  const std::wstring iniPath = std::wstring(tempPath) + L"rdp-server-elevated.ini";
  ::WritePrivateProfileStringW(L"relay", L"host", Wide(cfg_.relay_host).c_str(), iniPath.c_str());
  ::WritePrivateProfileStringW(L"relay", L"port", std::to_wstring(cfg_.relay_port).c_str(),
                               iniPath.c_str());
  ::WritePrivateProfileStringW(L"key", L"value", Wide(cfg_.key).c_str(), iniPath.c_str());
  ::WritePrivateProfileStringW(L"server", L"name", Wide(cfg_.server_name).c_str(), iniPath.c_str());
  ::WritePrivateProfileStringW(L"sharing", L"attendee_limit",
                               std::to_wstring(cfg_.attendee_limit).c_str(), iniPath.c_str());
  ::WritePrivateProfileStringW(L"sharing", L"allow_control", Wide(ControlPolicyName(cfg_.control_policy)).c_str(),
                               iniPath.c_str());
  ::WritePrivateProfileStringW(L"log", L"level", Wide(LogLevelName(cfg_.log_level)).c_str(),
                               iniPath.c_str());

  wchar_t modulePath[MAX_PATH] = {};
  if (!::GetModuleFileNameW(nullptr, modulePath, MAX_PATH)) {
    ::MessageBoxW(hwnd_, L"无法获取可执行文件路径，提权重启失败。", L"提权重启", MB_ICONERROR);
    return;
  }
  const std::wstring exePath = modulePath;
  const size_t slash = exePath.find_last_of(L"\\/");
  const std::wstring exeDir =
      slash == std::wstring::npos ? std::wstring() : exePath.substr(0, slash);
  const std::wstring params = L"--ini \"" + iniPath + L"\" --auto-start";

  SHELLEXECUTEINFOW sei = {};
  sei.cbSize = sizeof(sei);
  sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
  sei.lpVerb = L"runas";
  sei.lpFile = exePath.c_str();
  sei.lpParameters = params.c_str();
  sei.lpDirectory = exeDir.c_str();
  sei.nShow = SW_SHOWNORMAL;
  elevating_ = true;
  const BOOL ok = ::ShellExecuteExW(&sei);
  elevating_ = false;
  if (!ok) {
    const DWORD err = ::GetLastError();
    if (err == ERROR_CANCELLED) {
      ::MessageBoxW(hwnd_, L"用户取消了 UAC 提权，未重启。", L"提权重启", MB_ICONINFORMATION);
    } else {
      const std::wstring msg = L"提权重启失败（错误 " + std::to_wstring(err) +
                               L"）。请以管理员身份手动运行 RdpServer.exe。";
      ::MessageBoxW(hwnd_, msg.c_str(), L"提权重启", MB_ICONERROR);
      Logger::Instance().Error("app.elevate", Fields().Add("err", static_cast<long long>(err)).str());
    }
    return;
  }
  if (sei.hProcess) ::CloseHandle(sei.hProcess);
  AppendLog("已启动管理员实例（临时配置：" + ToUtf8(iniPath) + "），本实例即将退出。");
  ::MessageBoxW(hwnd_,
                L"已启动管理员实例。本实例将退出以避免两个实例争抢同一 KEY。\n"
                L"（临时配置文件包含 KEY，位于当前用户临时目录，用户名下可读。）",
                L"提权重启", MB_ICONINFORMATION);
  StopServer();
  ::DestroyWindow(hwnd_);
}

void MainWindow::ShowAbout() {
  ::MessageBoxW(hwnd_,
                L"RdpServer.exe — RDP 被控端（原生 Win32）\n"
                L"协议：PROTO-1 v1.0.3\n"
                L"架构：Win32 + Winsock + RDPCOMAPI\n\n"
                L"安全提示：观看与控制分离；同一时刻仅允许一个控制者；"
                L"远程命令经虚拟通道且受白名单限制。",
                L"关于", MB_ICONINFORMATION);
}

// ---------------------------------------------------------------- UiSink
void MainWindow::OnLogLine(const std::string& line) {
  PostPtr(kMsgLog, 0, new std::string(line));
}

void MainWindow::OnStatus(const std::string& text) {
  PostPtr(kMsgStatus, 0, new std::string(text));
}

void MainWindow::OnInviteInfo(const std::string& text) {
  PostPtr(kMsgInvite, 0, new std::string(text));
}

void MainWindow::OnVirtualChannelInfo(const std::string& text) {
  PostPtr(kMsgVirtualChannel, 0, new std::string(text));
}

void MainWindow::OnAttendees(const std::vector<AttendeeRowView>& rows) {
  PostPtr(kMsgAttendees, 0, new std::vector<AttendeeRowView>(rows));
}

void MainWindow::OnControlRequest(long id, const std::string& name) {
  PostPtr(kMsgControlRequest, static_cast<WPARAM>(id), new std::string(name));
}

void MainWindow::OnSlotEvent(const std::string& text) {
  PostPtr(kMsgSlotEvent, 0, new std::string(text));
}

void MainWindow::OnScResponseReady() {
  if (hwnd_) ::PostMessageW(hwnd_, kMsgScResponse, 0, 0);
}

void MainWindow::OnStartFailed(const std::string& why) {
  PostPtr(kMsgStartFailed, 0, new std::string(why));
}

void MainWindow::OnSessionRequest(const std::string& join_id, const std::string& client_name) {
  PostPtr(kMsgSessionRequest, 0, new SessionRequestPayload{join_id, client_name});
}

void MainWindow::OnRelayLost() {
  ++relay_epoch_;
  // Every approval prompt is stale once the control channel is gone: the relay
  // dropped the ASK/join state and closed the waiting client.
  DiscardSessionPrompt();
}

}  // namespace server
}  // namespace rdp

