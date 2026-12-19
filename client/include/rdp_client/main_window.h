// client/include/rdp_client/main_window.h — native Win32 main window (API_CONTRACTS §6 UI).
//
// Window layout: relay/KEY configuration row, status line, OLE viewer pane, log
// list box and the side-channel command/download row. All controls are created
// with CreateWindowExW; the Chinese captions come from client.rc (LoadStringW).
#pragma once

#include <memory>
#include <string>

#include "rdp/win32.h"

#include "rdp_client/client_session.h"
#include "rdp_client/config.h"
#include "rdp_client/side_channel.h"
#include "rdp_client/ui_event.h"
#include "rdp_client/viewer_host.h"

namespace rdpc {

class MainWindow {
 public:
  explicit MainWindow(HINSTANCE instance);
  ~MainWindow();

  MainWindow(const MainWindow&) = delete;
  MainWindow& operator=(const MainWindow&) = delete;

  bool Create(const ClientConfig& cfg);
  int Run();

 private:
  static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
  LRESULT WndProc(UINT msg, WPARAM wp, LPARAM lp);

  bool CreateControls();
  void Layout();
  void InitFont();
  void DestroyFont();

  void OnCommand(int id);
  void OnConnect();
  void OnDisconnect();
  void OnRequestControl();
  void OnExecCommand();
  void OnDownload();
  void OnAbout();
  void OnTimer(UINT_PTR id);
  void OnClose();
  void OnDestroy();

  void HandleEvent(const UiEvent& ev);
  void HandleViewerConnect(const std::string& invitation);
  void HandleViewerDisconnect();
  void HandleViewerEvent(ViewerEventKind kind, const std::string& detail);
  void HandleProxyEnd(const std::string& summary);
  // Creates the RDPCMD virtual channel only once the RDP stream is flowing
  // (see the P0-06 note in main_window.cpp).
  void MaybeInitSideChannel();

  void StartSession();
  void StopSession(bool waitForWorker);
  void PollSessionDone();
  void FinishSession();

  void UpdateState(ClientState state, const std::string& detail);
  void AddLog(int level, const std::string& utf8);
  void AddLogW(const std::wstring& text);
  void SetBusy(bool busy);
  void UpdateControlAvailability();
  void ApplySmartSizing();

  std::wstring Str(int id) const;
  std::wstring ReadEditText(HWND edit) const;
  void SetEditText(HWND edit, const std::wstring& text) const;

  HINSTANCE instance_ = nullptr;
  HWND hwnd_ = nullptr;
  HWND hwndViewerPane_ = nullptr;
  HWND hEditRelay_ = nullptr;
  HWND hEditPort_ = nullptr;
  HWND hEditKey_ = nullptr;
  HWND hBtnConnect_ = nullptr;
  HWND hBtnDisconnect_ = nullptr;
  HWND hBtnControl_ = nullptr;
  HWND hStaticStatus_ = nullptr;
  HWND hListLog_ = nullptr;
  HWND hEditCmd_ = nullptr;
  HWND hBtnExec_ = nullptr;
  HWND hEditUrl_ = nullptr;
  HWND hBtnDownload_ = nullptr;
  HFONT font_ = nullptr;
  WNDPROC viewerPaneProc_ = nullptr;

  ClientConfig cfg_;
  EventQueue events_;
  std::unique_ptr<ClientSession> session_;
  std::unique_ptr<ViewerHost> viewer_;
  std::unique_ptr<SideChannel> sideChannel_;

  ClientState state_ = ClientState::kIdle;
  bool busy_ = false;
  bool closing_ = false;
  bool sessionStopRequested_ = false;
  bool sideChannelTried_ = false;
  ULONGLONG viewerConnectedTick_ = 0;
  UINT_PTR pollTimer_ = 0;
};

// Registers/creates the child window class used as the OLE viewer host pane.
bool RegisterViewerPaneClass(HINSTANCE instance);

}  // namespace rdpc
