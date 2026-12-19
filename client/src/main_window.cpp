#include "rdp_client/main_window.h"

#include <cstdio>
#include <cwchar>
#include <vector>

#include "rdp/log.h"
#include "rdp/utf.h"
#include "rdp_client/resource.h"
#include "rdp_client/util.h"

namespace rdpc {
namespace {

constexpr wchar_t kMainClass[] = L"RdpClientMainWindow";
constexpr wchar_t kViewerPaneClass[] = L"RdpClientViewerPane";
constexpr UINT_PTR kPollTimerId = 1;
constexpr size_t kMaxLogLines = 2000;

}  // namespace

// ---------------------------------------------------------------- viewer pane
LRESULT CALLBACK ViewerPaneProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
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

bool RegisterViewerPaneClass(HINSTANCE instance) {
  static bool registered = false;
  if (registered) return true;
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = ViewerPaneProc;
  wc.hInstance = instance;
  wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(::GetStockObject(BLACK_BRUSH));
  wc.lpszClassName = kViewerPaneClass;
  if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
  registered = true;
  return true;
}

// ---------------------------------------------------------------- lifetime
MainWindow::MainWindow(HINSTANCE instance) : instance_(instance) {}

MainWindow::~MainWindow() {
  StopSession(true);
  HandleViewerDisconnect();
  DestroyFont();
}

bool MainWindow::Create(const ClientConfig& cfg) {
  cfg_ = cfg;
  if (!RegisterViewerPaneClass(instance_)) {
    ::MessageBoxW(nullptr, L"注册窗口类失败", L"RDP 主控端", MB_ICONERROR | MB_OK);
    return false;
  }

  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = MainWindow::WndProcStatic;
  wc.hInstance = instance_;
  wc.hIcon = ::LoadIconW(nullptr, IDI_APPLICATION);
  wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  wc.lpszClassName = kMainClass;
  wc.lpszMenuName = MAKEINTRESOURCEW(IDR_MAINMENU);
  wc.hIconSm = wc.hIcon;
  if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    ::MessageBoxW(nullptr, L"注册主窗口类失败", L"RDP 主控端", MB_ICONERROR | MB_OK);
    return false;
  }

  const std::wstring title = Str(IDS_APP_TITLE);
  hwnd_ = ::CreateWindowExW(0, kMainClass, title.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 980,
                            720, nullptr, nullptr, instance_, this);
  if (!hwnd_) {
    ::MessageBoxW(nullptr, L"创建主窗口失败", L"RDP 主控端", MB_ICONERROR | MB_OK);
    return false;
  }

  ::ShowWindow(hwnd_, SW_SHOW);
  ::UpdateWindow(hwnd_);
  // WM_CREATE may run before the window has its final client size, and no WM_SIZE
  // follows when the size never changes. Lay out once more with the real size.
  Layout();

  if (cfg_.autoConnect) {
    ::PostMessageW(hwnd_, WM_COMMAND, MAKEWPARAM(IDC_BTN_CONNECT, BN_CLICKED), 0);
  }
  return true;
}

int MainWindow::Run() {
  MSG msg;
  while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
    ::TranslateMessage(&msg);
    ::DispatchMessageW(&msg);
  }
  return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK MainWindow::WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  MainWindow* self = reinterpret_cast<MainWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    CREATESTRUCTW* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
    self = reinterpret_cast<MainWindow*>(cs->lpCreateParams);
    if (self) {
      self->hwnd_ = hwnd;
      ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
  }
  if (self) return self->WndProc(msg, wp, lp);
  return ::DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT MainWindow::WndProc(UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE:
      if (!CreateControls()) return -1;
      return 0;
    case WM_SIZE:
      Layout();
      return 0;
    case WM_GETMINMAXINFO: {
      MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lp);
      if (mmi) {
        mmi->ptMinTrackSize.x = 760;
        mmi->ptMinTrackSize.y = 560;
      }
      return 0;
    }
    case WM_COMMAND:
      OnCommand(LOWORD(wp));
      return 0;
    case WM_TIMER:
      OnTimer(static_cast<UINT_PTR>(wp));
      return 0;
    case WM_APP_EVENT: {
      std::vector<UiEvent> events;
      events_.Drain(&events);
      for (const UiEvent& ev : events) HandleEvent(ev);
      return 0;
    }
    case WM_CLOSE:
      OnClose();
      return 0;
    case WM_DESTROY:
      OnDestroy();
      return 0;
    default:
      break;
  }
  return ::DefWindowProcW(hwnd_, msg, wp, lp);
}

// ---------------------------------------------------------------- controls
std::wstring MainWindow::Str(int id) const {
  wchar_t buf[512] = {};
  const int n = ::LoadStringW(instance_, id, buf, static_cast<int>(sizeof(buf) / sizeof(buf[0])));
  if (n <= 0) return std::wstring(L"#") + std::to_wstring(id);
  return std::wstring(buf, static_cast<size_t>(n));
}

void MainWindow::InitFont() {
  HDC dc = ::GetDC(hwnd_);
  const int dpi = dc ? ::GetDeviceCaps(dc, LOGPIXELSY) : 96;
  if (dc) ::ReleaseDC(hwnd_, dc);

  LOGFONTW lf = {};
  lf.lfHeight = -::MulDiv(9, dpi > 0 ? dpi : 96, 72);
  lf.lfWeight = FW_NORMAL;
  lf.lfCharSet = DEFAULT_CHARSET;
  lf.lfQuality = CLEARTYPE_QUALITY;
  wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
  font_ = ::CreateFontIndirectW(&lf);
  if (!font_) font_ = static_cast<HFONT>(::GetStockObject(DEFAULT_GUI_FONT));
}

void MainWindow::DestroyFont() {
  if (font_ && font_ != ::GetStockObject(DEFAULT_GUI_FONT)) {
    ::DeleteObject(font_);
  }
  font_ = nullptr;
}

static HWND CreateChild(HWND parent, const wchar_t* cls, const std::wstring& text, DWORD style, DWORD exStyle,
                        int id) {
  return ::CreateWindowExW(exStyle, cls, text.c_str(), WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, parent,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), ::GetModuleHandleW(nullptr), nullptr);
}

bool MainWindow::CreateControls() {
  InitFont();

  hEditRelay_ = CreateChild(hwnd_, L"EDIT", rdp::ToWide(cfg_.relayHost),
                            WS_BORDER | ES_AUTOHSCROLL | ES_LEFT, WS_EX_CLIENTEDGE, IDC_EDIT_RELAY_HOST);
  hEditPort_ = CreateChild(hwnd_, L"EDIT", std::to_wstring(cfg_.relayPort),
                           WS_BORDER | ES_NUMBER | ES_LEFT, WS_EX_CLIENTEDGE, IDC_EDIT_RELAY_PORT);
  hEditKey_ = CreateChild(hwnd_, L"EDIT", rdp::ToWide(cfg_.key), WS_BORDER | ES_AUTOHSCROLL | ES_PASSWORD,
                          WS_EX_CLIENTEDGE, IDC_EDIT_KEY);
  hBtnConnect_ = CreateChild(hwnd_, L"BUTTON", Str(IDS_BTN_CONNECT), BS_PUSHBUTTON, 0, IDC_BTN_CONNECT);
  hBtnDisconnect_ =
      CreateChild(hwnd_, L"BUTTON", Str(IDS_BTN_DISCONNECT), BS_PUSHBUTTON, 0, IDC_BTN_DISCONNECT);
  hBtnControl_ = CreateChild(hwnd_, L"BUTTON", Str(IDS_BTN_CONTROL), BS_PUSHBUTTON, 0, IDC_BTN_CONTROL);
  hStaticStatus_ = CreateChild(hwnd_, L"STATIC", Str(IDS_STATE_IDLE), SS_LEFT | SS_CENTERIMAGE, 0,
                               IDC_STATIC_STATUS);
  hEditCmd_ = CreateChild(hwnd_, L"EDIT", L"sys.info", WS_BORDER | ES_AUTOHSCROLL | ES_LEFT, WS_EX_CLIENTEDGE,
                          IDC_EDIT_CMD);
  hBtnExec_ = CreateChild(hwnd_, L"BUTTON", Str(IDS_BTN_EXEC), BS_PUSHBUTTON, 0, IDC_BTN_EXEC);
  hEditUrl_ = CreateChild(hwnd_, L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | ES_LEFT, WS_EX_CLIENTEDGE,
                          IDC_EDIT_URL);
  hBtnDownload_ = CreateChild(hwnd_, L"BUTTON", Str(IDS_BTN_DOWNLOAD), BS_PUSHBUTTON, 0, IDC_BTN_DOWNLOAD);

  hListLog_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_BORDER | LBS_NOINTEGRALHEIGHT |
                                    LBS_DISABLENOSCROLL | LBS_HASSTRINGS,
                                0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_LOG)),
                                instance_, nullptr);

  hwndViewerPane_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, kViewerPaneClass, L"",
                                      WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, 10, 10, hwnd_,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_VIEWER_PANE)), instance_,
                                      nullptr);

  if (!hEditRelay_ || !hEditPort_ || !hEditKey_ || !hBtnConnect_ || !hBtnDisconnect_ || !hBtnControl_ ||
      !hStaticStatus_ || !hListLog_ || !hwndViewerPane_ || !hEditCmd_ || !hBtnExec_ || !hEditUrl_ ||
      !hBtnDownload_) {
    ::MessageBoxW(hwnd_, L"创建控件失败", L"RDP 主控端", MB_ICONERROR | MB_OK);
    return false;
  }

  HWND all[] = {hEditRelay_, hEditPort_, hEditKey_, hBtnConnect_, hBtnDisconnect_, hBtnControl_,
                hStaticStatus_, hListLog_, hEditCmd_, hBtnExec_, hEditUrl_, hBtnDownload_};
  for (HWND h : all) {
    if (font_) ::SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
  }
  ::SendMessageW(hListLog_, LB_SETTABSTOPS, 0, 0);

  // Static labels are created after the font exists so they match the edits.
  struct LabelSpec {
    int id;
    int stringId;
  };
  const LabelSpec labels[] = {{IDC_STATIC_RELAY_LABEL, IDS_LBL_RELAY},
                              {IDC_STATIC_PORT_LABEL, IDS_LBL_PORT},
                              {IDC_STATIC_KEY_LABEL, IDS_LBL_KEY},
                              {IDC_STATIC_STATUS_LABEL, IDS_LBL_STATUS},
                              {IDC_STATIC_CMD_LABEL, IDS_LBL_CMD},
                              {IDC_STATIC_URL_LABEL, IDS_LBL_URL},
                              {IDC_STATIC_LOG_LABEL, IDS_LBL_LOG}};
  for (const LabelSpec& spec : labels) {
    HWND label = CreateChild(hwnd_, L"STATIC", Str(spec.stringId), SS_LEFT | SS_CENTERIMAGE, 0, spec.id);
    if (label && font_) ::SendMessageW(label, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
  }

  UpdateState(ClientState::kIdle, std::string());
  AddLog(2, "RDP 主控端已启动（" + std::string(ArchString()) + "）");
  AddLog(2, "配置: 中继 " + cfg_.relayHost + ":" + std::to_string(cfg_.relayPort) + "，INI " +
                (cfg_.iniFound ? rdp::ToUtf8(cfg_.iniPath) : std::string("(未找到，使用默认值)")));
  if (cfg_.keyFromDefault) {
    AddLog(3, "正在使用内置默认 KEY，请在 client.ini 或界面中改为自己的配对密钥");
  }
  for (const std::string& note : cfg_.notes) AddLog(3, note);

  UpdateControlAvailability();
  Layout();
  return true;
}

void MainWindow::Layout() {
  if (!hwnd_) return;
  RECT rc = {};
  ::GetClientRect(hwnd_, &rc);
  const int width = rc.right - rc.left;
  const int height = rc.bottom - rc.top;
  const int margin = 8;
  const int rowH = 24;
  const int gap = 6;
  if (width <= 2 * margin + 40 || height <= 4 * rowH) {
    // Not laid out yet (WM_CREATE runs before the final size is known).
    return;
  }

  // Row 1: relay host / port / KEY / connect / disconnect
  int x = margin;
  int y = margin;
  auto place = [&](HWND h, int w, int hh) {
    if (!h) return;
    ::MoveWindow(h, x, y, w, hh, TRUE);
    x += w + gap;
  };
  place(::GetDlgItem(hwnd_, IDC_STATIC_RELAY_LABEL), 62, rowH);
  place(hEditRelay_, 190, rowH);
  place(::GetDlgItem(hwnd_, IDC_STATIC_PORT_LABEL), 36, rowH);
  place(hEditPort_, 64, rowH);
  place(::GetDlgItem(hwnd_, IDC_STATIC_KEY_LABEL), 62, rowH);
  place(hEditKey_, 170, rowH);
  place(hBtnConnect_, 78, rowH);
  place(hBtnDisconnect_, 78, rowH);
  place(hBtnControl_, 90, rowH);

  // Row 2: status
  y += rowH + gap;
  x = margin;
  HWND statusLabel = ::GetDlgItem(hwnd_, IDC_STATIC_STATUS_LABEL);
  if (statusLabel) ::MoveWindow(statusLabel, x, y, 62, rowH, TRUE);
  x += 62 + gap;
  if (hStaticStatus_) ::MoveWindow(hStaticStatus_, x, y, width - x - margin, rowH, TRUE);

  // Bottom: command row + log
  const int cmdY = height - margin - rowH;
  x = margin;
  y = cmdY;
  place(::GetDlgItem(hwnd_, IDC_STATIC_CMD_LABEL), 44, rowH);
  const int downloadBtnW = 78;
  const int execBtnW = 88;
  const int cmdEditW = 200;
  const int urlLabelW = 66;
  place(hEditCmd_, cmdEditW, rowH);
  place(hBtnExec_, execBtnW, rowH);
  place(::GetDlgItem(hwnd_, IDC_STATIC_URL_LABEL), urlLabelW, rowH);
  const int urlW = width - x - margin - downloadBtnW - gap;
  place(hEditUrl_, urlW > 80 ? urlW : 80, rowH);
  place(hBtnDownload_, downloadBtnW, rowH);

  const int logLabelH = 18;
  const int logLabelY = cmdY - gap - logLabelH;
  HWND logLabel = ::GetDlgItem(hwnd_, IDC_STATIC_LOG_LABEL);
  if (logLabel) ::MoveWindow(logLabel, margin, logLabelY, 80, logLabelH, TRUE);

  const int logH = 150;
  const int logY = logLabelY - gap - logH;
  const int viewerTop = margin + rowH + gap + rowH + gap;
  if (hListLog_) ::MoveWindow(hListLog_, margin, logY, width - 2 * margin, logH, TRUE);
  const int paneW = width - 2 * margin;
  int paneH = logY - gap - viewerTop;
  if (paneH < 60) paneH = 60;
  if (hwndViewerPane_) {
    ::MoveWindow(hwndViewerPane_, margin, viewerTop, paneW, paneH, TRUE);
  }
  rdp::Logger::Instance().Debug("ui.layout", rdp::Fields().Add("client", std::to_string(width) + "x" +
                                                                     std::to_string(height))
                                                 .Add("pane", std::to_string(paneW) + "x" + std::to_string(paneH))
                                                 .str());
  if (viewer_) viewer_->Resize();
}

// ---------------------------------------------------------------- commands
void MainWindow::OnCommand(int id) {
  switch (id) {
    case IDC_BTN_CONNECT:
    case IDM_FILE_CONNECT:
      OnConnect();
      break;
    case IDC_BTN_DISCONNECT:
    case IDM_FILE_DISCONNECT:
      OnDisconnect();
      break;
    case IDC_BTN_CONTROL:
    case IDM_VIEW_REQUEST_CONTROL:
      OnRequestControl();
      break;
    case IDC_BTN_EXEC:
    case IDM_TOOLS_EXEC:
      OnExecCommand();
      break;
    case IDC_BTN_DOWNLOAD:
    case IDM_TOOLS_DOWNLOAD:
      OnDownload();
      break;
    case IDM_FILE_EXIT:
      ::PostMessageW(hwnd_, WM_CLOSE, 0, 0);
      break;
    case IDM_HELP_ABOUT:
      OnAbout();
      break;
    default:
      break;
  }
}

void MainWindow::OnConnect() {
  if (session_ && session_->running()) {
    AddLog(2, "已有会话正在进行，请先断开");
    return;
  }
  const std::wstring hostW = ReadEditText(hEditRelay_);
  const std::wstring portW = ReadEditText(hEditPort_);
  const std::wstring keyW = ReadEditText(hEditKey_);

  std::string host = TrimAscii(rdp::ToUtf8(hostW));
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    host = host.substr(1, host.size() - 2);
  }
  if (host.empty()) {
    AddLog(4, "中继地址为空");
    ::MessageBoxW(hwnd_, L"请填写中继地址", L"RDP 主控端", MB_ICONWARNING | MB_OK);
    ::SetFocus(hEditRelay_);
    return;
  }

  const std::string portText = TrimAscii(rdp::ToUtf8(portW));
  int portValue = 0;
  bool portOk = !portText.empty() && portText.size() <= 5;
  for (char c : portText) {
    if (c < '0' || c > '9') {
      portOk = false;
      break;
    }
    portValue = portValue * 10 + (c - '0');
  }
  if (!portOk || portValue < 1 || portValue > 65535) {
    AddLog(4, "端口非法（1..65535）");
    ::MessageBoxW(hwnd_, L"端口必须是 1..65535 的数字", L"RDP 主控端", MB_ICONWARNING | MB_OK);
    ::SetFocus(hEditPort_);
    return;
  }
  const uint16_t parsedPort = static_cast<uint16_t>(portValue);

  const std::string key = TrimAscii(rdp::ToUtf8(keyW));
  std::string why;
  if (!ValidateKey(key, &why)) {
    AddLog(4, "KEY 非法: " + why);
    ::MessageBoxW(hwnd_, L"配对密钥必须为 8..64 个字符，且只允许 A-Z a-z 0-9 _ -", L"RDP 主控端",
                  MB_ICONWARNING | MB_OK);
    ::SetFocus(hEditKey_);
    return;
  }

  cfg_.relayHost = host;
  cfg_.relayPort = parsedPort;
  cfg_.key = key;

  sessionStopRequested_ = false;
  if (session_) {
    session_->RequestStop();
    session_->Join();
    session_.reset();
  }
  HandleViewerDisconnect();

  StartSession();
}

void MainWindow::StartSession() {
  SessionParams params;
  params.relayHost = cfg_.relayHost;
  params.relayPort = cfg_.relayPort;
  params.key = cfg_.key;
  params.clientName = cfg_.clientName;
  params.requestControl = cfg_.requestControl;
  params.connectTimeoutMs = cfg_.connectTimeoutMs;
  params.matchTimeoutMs = cfg_.matchTimeoutMs;
  params.inviteTimeoutMs = cfg_.inviteTimeoutMs;
  params.acceptTimeoutMs = cfg_.acceptTimeoutMs;

  session_ = std::make_unique<ClientSession>(params, &events_, hwnd_);
  if (!session_->Start()) {
    session_.reset();
    AddLog(4, "无法启动会话线程");
    UpdateState(ClientState::kError, "无法启动会话线程");
    return;
  }
  busy_ = true;
  UpdateControlAvailability();
  if (pollTimer_ == 0) pollTimer_ = ::SetTimer(hwnd_, kPollTimerId, 200, nullptr);
  UpdateState(ClientState::kConnecting, "正在连接中继 " + cfg_.relayHost + ":" + std::to_string(cfg_.relayPort));
}

void MainWindow::OnDisconnect() {
  if (!session_ && !viewer_) {
    AddLog(2, "当前没有连接");
    return;
  }
  sessionStopRequested_ = true;
  if (session_) session_->RequestStop();
  HandleViewerDisconnect();
  UpdateState(ClientState::kDisconnected, "已断开");
  AddLog(2, "已断开连接");
  UpdateControlAvailability();
  if (pollTimer_ == 0 && session_) pollTimer_ = ::SetTimer(hwnd_, kPollTimerId, 200, nullptr);
}

void MainWindow::StopSession(bool waitForWorker) {
  if (!session_) return;
  session_->RequestStop();
  if (waitForWorker) {
    const bool done = session_->WaitDone(8000);
    if (done) {
      session_->Join();
    } else {
      rdp::Logger::Instance().Error("ui.error", rdp::Fields().Add("stage", "session_stop").Add("detail",
                                                                                               "worker timeout").str());
      session_->Detach();
    }
  } else if (!session_->WaitDone(0)) {
    // Never block the message pump on a socket read; the worker owns no state the
    // process needs once the window is gone.
    session_->Detach();
  }
  session_.reset();
  if (pollTimer_ != 0) {
    ::KillTimer(hwnd_, pollTimer_);
    pollTimer_ = 0;
  }
  busy_ = false;
  UpdateControlAvailability();
}

void MainWindow::OnTimer(UINT_PTR id) {
  if (id != kPollTimerId) return;
  MaybeInitSideChannel();
  PollSessionDone();
}

void MainWindow::MaybeInitSideChannel() {
  if (sideChannelTried_ || !sideChannel_ || !viewer_ || !viewer_->connected() || !session_) return;
  if (!session_->proxy_stats().accepted) return;  // the viewer has not even dialled the proxy yet
  // Opt-in only (see HandleViewerConnect): wait until the RDP session is surely up.
  if (::GetTickCount64() - viewerConnectedTick_ < 3000) return;
  sideChannelTried_ = true;
  std::string why;
  if (sideChannel_->Init(viewer_->viewer(), &why)) {
    if (sideChannel_->events_ok()) {
      AddLog(2, "虚拟通道 RDPCMD 已就绪（可发送命令/下载请求）");
    } else {
      AddLog(3, "虚拟通道已创建，但事件不可用: " + why);
    }
  } else {
    AddLog(3, "虚拟通道不可用: " + why + "；命令/下载功能已禁用");
  }
  rdp::Logger::Instance().Info("sc.init_after_connect",
                               rdp::Fields().Add("available", sideChannel_->available() ? "1" : "0")
                                   .Add("events", sideChannel_->events_ok() ? "1" : "0")
                                   .Add("detail", why)
                                   .str());
  UpdateControlAvailability();
}

void MainWindow::PollSessionDone() {
  if (!session_) {
    if (pollTimer_ != 0) {
      ::KillTimer(hwnd_, pollTimer_);
      pollTimer_ = 0;
    }
    return;
  }
  if (!session_->WaitDone(0)) return;

  session_->Join();
  session_.reset();
  if (pollTimer_ != 0) {
    ::KillTimer(hwnd_, pollTimer_);
    pollTimer_ = 0;
  }
  busy_ = false;
  UpdateControlAvailability();
  if (!closing_) {
    // The worker always posts a terminal state; only fall back when it did not.
    if (state_ == ClientState::kConnecting || state_ == ClientState::kWaiting ||
        state_ == ClientState::kMatched || state_ == ClientState::kInviteReady) {
      UpdateState(ClientState::kDisconnected, "会话已结束");
    }
  }
}

void MainWindow::OnRequestControl() {
  if (!viewer_ || !viewer_->connected()) {
    AddLog(2, "尚未连接查看器，无法申请控制");
    return;
  }
  std::string err;
  if (viewer_->RequestControl(&err)) {
    AddLog(2, "已发送控制权申请，等待被控端授权");
  } else {
    AddLog(4, "申请控制失败: " + err);
  }
}

void MainWindow::OnExecCommand() {
  if (!sideChannel_ || !sideChannel_->available()) {
    const std::string why = sideChannel_ ? sideChannel_->unavailable_reason() : std::string("虚拟通道未初始化");
    AddLog(3, "命令功能不可用: " + why);
    ::MessageBoxW(hwnd_, L"虚拟通道不可用，命令功能已禁用（详见日志）", L"RDP 主控端", MB_ICONINFORMATION | MB_OK);
    return;
  }
  const std::string text = TrimAscii(rdp::ToUtf8(ReadEditText(hEditCmd_)));
  if (text.empty()) {
    AddLog(3, "命令为空");
    return;
  }
  std::vector<std::string> args;
  std::string command;
  size_t pos = 0;
  while (pos < text.size()) {
    while (pos < text.size() && text[pos] == ' ') ++pos;
    size_t end = text.find(' ', pos);
    if (end == std::string::npos) end = text.size();
    if (end > pos) {
      const std::string token = text.substr(pos, end - pos);
      if (command.empty()) {
        command = token;
      } else {
        args.push_back(token);
      }
    }
    pos = end + 1;
  }
  uint32_t reqId = 0;
  std::string err;
  if (sideChannel_->SendExec(command, args, &reqId, &err)) {
    AddLog(2, "已发送命令请求: " + command + "（req=" + std::to_string(reqId) + "）");
  } else {
    AddLog(4, "发送命令失败: " + err);
  }
}

void MainWindow::OnDownload() {
  if (!sideChannel_ || !sideChannel_->available()) {
    const std::string why = sideChannel_ ? sideChannel_->unavailable_reason() : std::string("虚拟通道未初始化");
    AddLog(3, "下载功能不可用: " + why);
    ::MessageBoxW(hwnd_, L"虚拟通道不可用，下载功能已禁用（详见日志）", L"RDP 主控端",
                  MB_ICONINFORMATION | MB_OK);
    return;
  }
  const std::string url = TrimAscii(rdp::ToUtf8(ReadEditText(hEditUrl_)));
  if (url.rfind("https://", 0) != 0) {
    AddLog(3, "下载地址必须是 https:// 开头");
    return;
  }
  std::string relative = "download.bin";
  const size_t slash = url.find_last_of('/');
  if (slash != std::string::npos && slash + 1 < url.size()) {
    relative = url.substr(slash + 1);
    const size_t q = relative.find_first_of("?#");
    if (q != std::string::npos) relative = relative.substr(0, q);
    relative = SanitizeClientName(relative, "download.bin");
  }
  uint32_t reqId = 0;
  std::string err;
  if (sideChannel_->SendDownload(url, relative, &reqId, &err)) {
    AddLog(2, "已发送下载请求: " + url + " -> " + relative + "（req=" + std::to_string(reqId) + "）");
  } else {
    AddLog(4, "发送下载请求失败: " + err);
  }
}

void MainWindow::OnAbout() {
  std::wstring text = Str(IDS_ABOUT_TEXT);
  text += L"\n\n";
  text += L"架构: ";
  text += rdp::ToWide(ArchString());
  text += L"\n系统: Windows ";
  text += rdp::ToWide(OsVersionString());
  ::MessageBoxW(hwnd_, text.c_str(), Str(IDS_APP_TITLE).c_str(), MB_ICONINFORMATION | MB_OK);
}

// ---------------------------------------------------------------- events
void MainWindow::HandleEvent(const UiEvent& ev) {
  switch (ev.kind) {
    case UiEventKind::kLog:
      AddLog(ev.level, ev.text);
      break;
    case UiEventKind::kState:
      UpdateState(ev.state, ev.text);
      if (!ev.text.empty()) AddLog(ev.state == ClientState::kError ? 4 : 2, ev.text);
      break;
    case UiEventKind::kViewerConnect:
      HandleViewerConnect(ev.text);
      break;
    case UiEventKind::kViewerDisconnect:
      HandleViewerDisconnect();
      break;
    case UiEventKind::kProxyEnd:
      AddLog(2, "隧道统计: " + ev.text);
      break;
    case UiEventKind::kViewerEvent:
      break;
    default:
      break;
  }
}

void MainWindow::HandleViewerConnect(const std::string& invitation) {
  AddLog(2, "正在创建 OLE 查看器…");
  if (!hwndViewerPane_) {
    AddLog(4, "查看器宿主窗口不存在");
    UpdateState(ClientState::kError, "查看器宿主窗口不存在");
    if (session_) session_->RequestStop();
    return;
  }
  if (viewer_) {
    HandleViewerDisconnect();
  }
  viewer_ = std::make_unique<ViewerHost>();
  std::string err;
  if (!viewer_->Init(hwndViewerPane_, cfg_.smartSizing, &err)) {
    AddLog(4, "查看器初始化失败: " + err);
    UpdateState(ClientState::kError, "查看器初始化失败: " + err);
    viewer_.reset();
    if (session_) session_->RequestStop();
    UpdateControlAvailability();
    return;
  }
  AddLog(2, "OLE 控件已内嵌（控件窗口 " + std::to_string(reinterpret_cast<uintptr_t>(viewer_->control_window())) +
                "）");
  if (!viewer_->Connect(invitation, cfg_.clientName, &err)) {
    AddLog(4, "查看器连接失败: " + err);
    UpdateState(ClientState::kError, "查看器连接失败: " + err);
    viewer_->Shutdown();
    viewer_.reset();
    if (session_) session_->RequestStop();
    UpdateControlAvailability();
    return;
  }
  UpdateState(ClientState::kStreaming, std::string());
  viewerConnectedTick_ = ::GetTickCount64();

  if (!sideChannel_) sideChannel_ = std::make_unique<SideChannel>();
  sideChannel_->SetCallbacks(
      [this](const std::string& text) {
        AddLog(2, text);
        rdp::Logger::Instance().Info("sc.ui", rdp::Fields().Add("detail", text).str());
      },
      [this](ViewerEventKind kind, const std::string& detail) { HandleViewerEvent(kind, detail); });

  // P0-06 finding (measured on this host, Windows 11 26200):
  //   * CreateVirtualChannel("RDPCMD") *before* Connect() makes the RDP sharing
  //     listener reset the session ~1.5s into the handshake (client 10054).
  //   * creating it after Connect() fails with 0x8000FFFF (E_UNEXPECTED).
  // So the client never joins the channel by default: the command/download row is
  // disabled with an explicit message (API_CONTRACTS §9 degradation rule).
  // RDP_CLIENT_ENABLE_SIDECHANNEL=1 opts in for platforms where it works.
  sideChannelTried_ = true;
  wchar_t scOpt[8] = {};
  const DWORD scOptLen = ::GetEnvironmentVariableW(L"RDP_CLIENT_ENABLE_SIDECHANNEL", scOpt, 8);
  if (scOptLen > 0 && scOpt[0] == L'1') {
    sideChannelTried_ = false;
    AddLog(3, "已启用虚拟通道实验开关（连接 3s 后尝试加入 RDPCMD）");
    rdp::Logger::Instance().Warn("sc.pending", rdp::Fields().Add("mode", "opt_in").str());
  } else {
    AddLog(3, "虚拟通道不可用（本机 RDP 分享不支持 RDPCMD 动态通道，实测 0x8000FFFF；"
              "预连接创建会导致会话被重置）。命令/下载功能已禁用。");
    rdp::Logger::Instance().Warn("sc.unavailable",
                                 rdp::Fields().Add("stage", "platform").Add("hr", "0x8000FFFF(E_UNEXPECTED)").str());
  }

  if (cfg_.requestControl) {
    if (viewer_->RequestControl(&err)) {
      AddLog(2, "已自动申请控制权，等待被控端授权");
    } else {
      AddLog(3, "自动申请控制权失败: " + err);
    }
  }
  UpdateControlAvailability();
}

void MainWindow::HandleViewerDisconnect() {
  if (sideChannel_) {
    sideChannel_->SetCallbacks(nullptr, nullptr);
    sideChannel_->Shutdown();
  }
  sideChannelTried_ = false;
  viewerConnectedTick_ = 0;
  if (viewer_) {
    viewer_->Disconnect();
    viewer_->Shutdown();
    viewer_.reset();
  }
  UpdateControlAvailability();
}

void MainWindow::HandleViewerEvent(ViewerEventKind kind, const std::string& detail) {
  rdp::Logger::Instance().Info("viewer.event", rdp::Fields().Add("kind", Num(static_cast<long long>(kind)))
                                                    .Add("detail", detail)
                                                    .str());
  switch (kind) {
    case ViewerEventKind::kViewerConnected:
      UpdateState(ClientState::kStreaming, std::string());
      break;
    case ViewerEventKind::kViewerDisconnected:
      if (!sessionStopRequested_) {
        UpdateState(ClientState::kDisconnected, "被控端已断开");
      }
      break;
    case ViewerEventKind::kViewerConnectFailed:
      UpdateState(ClientState::kError, "查看器连接失败" + (detail.empty() ? std::string() : (": " + detail)));
      break;
    case ViewerEventKind::kControlLevelResponse:
      AddLog(2, "控制权响应: " + detail);
      break;
    case ViewerEventKind::kChannelData:
      if (!detail.empty()) AddLog(2, "侧信道: " + detail);
      break;
    default:
      break;
  }
}

void MainWindow::HandleProxyEnd(const std::string& summary) { AddLog(2, summary); }

// ---------------------------------------------------------------- helpers
void MainWindow::UpdateState(ClientState state, const std::string& detail) {
  state_ = state;
  int stringId = IDS_STATE_IDLE;
  switch (state) {
    case ClientState::kIdle: stringId = IDS_STATE_IDLE; break;
    case ClientState::kConnecting: stringId = IDS_STATE_CONNECTING; break;
    case ClientState::kWaiting: stringId = IDS_STATE_WAITING; break;
    case ClientState::kMatched: stringId = IDS_STATE_MATCHED; break;
    case ClientState::kInviteReady: stringId = IDS_STATE_INVITE; break;
    case ClientState::kStreaming: stringId = IDS_STATE_STREAMING; break;
    case ClientState::kDisconnected: stringId = IDS_STATE_DISCONNECTED; break;
    case ClientState::kError: stringId = IDS_STATE_ERROR; break;
    default: break;
  }
  std::wstring status = Str(stringId);
  if (!detail.empty()) {
    status += L" — ";
    status += rdp::ToWide(detail);
  }
  if (hStaticStatus_) ::SetWindowTextW(hStaticStatus_, status.c_str());
  UpdateControlAvailability();
}

void MainWindow::AddLog(int level, const std::string& utf8) {
  SYSTEMTIME st;
  ::GetLocalTime(&st);
  wchar_t prefix[32] = {};
  _snwprintf_s(prefix, sizeof(prefix) / sizeof(prefix[0]), _TRUNCATE, L"[%02u:%02u:%02u] ", st.wHour, st.wMinute,
               st.wSecond);
  std::wstring line(prefix);
  switch (level) {
    case 0:
    case 1:
      break;
    case 3:
      line += L"[警告] ";
      break;
    case 4:
      line += L"[错误] ";
      break;
    default:
      break;
  }
  line += rdp::ToWide(utf8);
  AddLogW(line);
}

void MainWindow::AddLogW(const std::wstring& text) {
  if (!hListLog_) return;
  ::SendMessageW(hListLog_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
  const LRESULT count = ::SendMessageW(hListLog_, LB_GETCOUNT, 0, 0);
  if (count > static_cast<LRESULT>(kMaxLogLines)) {
    ::SendMessageW(hListLog_, LB_DELETESTRING, 0, 0);
  }
  const LRESULT top = ::SendMessageW(hListLog_, LB_GETCOUNT, 0, 0) - 1;
  if (top >= 0) ::SendMessageW(hListLog_, LB_SETTOPINDEX, static_cast<WPARAM>(top), 0);
}

void MainWindow::SetBusy(bool busy) {
  busy_ = busy;
  UpdateControlAvailability();
}

void MainWindow::UpdateControlAvailability() {
  if (!hwnd_) return;
  const bool sessionRunning = session_ && session_->running();
  if (hBtnConnect_) {
    ::EnableWindow(hBtnConnect_, !busy_ && !sessionRunning);
  }
  if (hBtnDisconnect_) {
    const bool canDisconnect = sessionRunning || (viewer_ && viewer_->connected());
    ::EnableWindow(hBtnDisconnect_, canDisconnect ? TRUE : FALSE);
  }
  if (hBtnControl_) {
    ::EnableWindow(hBtnControl_, (viewer_ && viewer_->connected()) ? TRUE : FALSE);
  }
  const bool scReady = sideChannel_ && sideChannel_->available();
  if (hBtnExec_) ::EnableWindow(hBtnExec_, scReady ? TRUE : FALSE);
  if (hBtnDownload_) ::EnableWindow(hBtnDownload_, scReady ? TRUE : FALSE);
}

void MainWindow::ApplySmartSizing() {
  if (viewer_) viewer_->Resize();
}

std::wstring MainWindow::ReadEditText(HWND edit) const {
  if (!edit) return std::wstring();
  const int len = ::GetWindowTextLengthW(edit);
  if (len <= 0) return std::wstring();
  std::wstring buf(static_cast<size_t>(len) + 1, L'\0');
  const int got = ::GetWindowTextW(edit, &buf[0], len + 1);
  if (got <= 0) return std::wstring();
  buf.resize(static_cast<size_t>(got));
  return buf;
}

void MainWindow::SetEditText(HWND edit, const std::wstring& text) const {
  if (edit) ::SetWindowTextW(edit, text.c_str());
}

void MainWindow::OnClose() {
  if (closing_) return;
  closing_ = true;
  if (pollTimer_ != 0) {
    ::KillTimer(hwnd_, pollTimer_);
    pollTimer_ = 0;
  }
  StopSession(true);
  HandleViewerDisconnect();
  ::DestroyWindow(hwnd_);
}

void MainWindow::OnDestroy() {
  if (pollTimer_ != 0) {
    ::KillTimer(hwnd_, pollTimer_);
    pollTimer_ = 0;
  }
  StopSession(false);
  HandleViewerDisconnect();
  ::PostQuitMessage(0);
}

}  // namespace rdpc
