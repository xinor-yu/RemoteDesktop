// app/src/unified_window.h — the single UI of RemoteDesktop.exe.
//
// One window = one device:
//   * passive side (always on): rdp::server::ServerApp (Sharing + relay REG + slots)
//   * active side (on demand): rdpc::ClientSession (relay CONN + invite) + ViewerHost (OLE)
// Both sides live in this process; the window never shows a second management UI.
#pragma once

#include <windows.h>

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "discovery.h"
#include "rdp_unified/app_config.h"
#include "relay_manager.h"

#include "rdp_client/client_session.h"
#include "rdp_client/ui_event.h"
#include "rdp_client/viewer_host.h"
#include "app.h"

namespace rdpu {

class UnifiedWindow : public rdp::server::UiSink {
 public:
  enum class NetworkState { kNotReady = 0, kStarting, kOnline, kFailed };

 public:
  UnifiedWindow();
  ~UnifiedWindow() override;

  bool Create(HINSTANCE instance, const AppConfig& cfg, std::string* err);
  int RunMessageLoop();
  HWND hwnd() const { return hwnd_; }

  // rdp::server::UiSink (passive side callbacks; may run on worker threads)
  void OnLogLine(const std::string& line) override;
  void OnStatus(const std::string& text) override;
  void OnInviteInfo(const std::string& text) override;
  void OnVirtualChannelInfo(const std::string& text) override;
  void OnAttendees(const std::vector<rdp::server::AttendeeRowView>& rows) override;
  void OnControlRequest(long id, const std::string& name) override;
  void OnSlotEvent(const std::string& text) override;
  void OnScResponseReady() override {}
  void OnStartFailed(const std::string& why) override;
  void OnSessionRequest(const std::string& join_id, const std::string& client_name) override;
  void OnRelayLost() override;

 private:
  static LRESULT CALLBACK WndProcThunk(HWND, UINT, WPARAM, LPARAM);
  LRESULT WndProc(UINT, WPARAM, LPARAM);

  void BuildUi();
  void Layout();
  void AppendLog(int level, const std::string& line);
  void SetStatus(const std::string& text);

  void StartNetworking();
  void RefreshDevices();
  void RefreshStatusText();
  void OnDeviceSelected();
  void OnDeviceActivated();
  void OnAutoLanClicked();
  void OnRefreshDevicesClicked();
  void OnClearLogClicked();
  std::string ResolveRelayForTarget(const std::string& target, std::string* why);
  void StartPassive();
  void StopPassive();

  void OnConnectClicked();
  void OnDisconnectClicked();
  void OnRequestControlClicked();
  void OnApplyRelayClicked();
  void DrainClientEvents();
  void DrainSinkQueue();
  void TearDownViewer();
  void HandleSessionRequest();
  void HandleControlRequest();
  void HandleIncomingHelpRequest(const std::string& fromId, const std::string& fromName);
  void ShutdownAll();

  // sink marshalling
  void PostSink(std::function<void()> fn);
  void PostSessionRequest(const std::string& join, const std::string& name);
  void PostControlRequest(long id, const std::string& name);

  HINSTANCE instance_ = nullptr;
  HWND hwnd_ = nullptr;
  HWND viewerPane_ = nullptr;
  HWND targetEdit_ = nullptr;
  HWND relayEdit_ = nullptr;
  HWND relayPortEdit_ = nullptr;
  HWND relayTlsCheck_ = nullptr;
  HWND relayTokenLabel_ = nullptr;
  HWND relayTokenEdit_ = nullptr;
  HWND relayPinLabel_ = nullptr;
  HWND relayPinEdit_ = nullptr;
  HWND statusLabel_ = nullptr;
  HWND deviceLabel_ = nullptr;
  HWND logEdit_ = nullptr;
  HWND deviceHeader_ = nullptr;
  HWND refreshDevicesBtn_ = nullptr;
  HWND deviceList_ = nullptr;
  HWND autoLanBtn_ = nullptr;
  HWND clearLogBtn_ = nullptr;
  HWND relayLabel_ = nullptr;
  HWND controlledBanner_ = nullptr;
  HWND revokeBtn_ = nullptr;
  HWND kickAttendeesBtn_ = nullptr;
  std::vector<rdp::server::AttendeeRowView> attendees_;
  bool beingControlled_ = false;
  bool beingViewed_ = false;
  HBRUSH bannerControlledBrush_ = nullptr;
  HBRUSH bannerViewedBrush_ = nullptr;
  HFONT boldFont_ = nullptr;
  void UpdateControlledBanner();
  void OnRevokeControlClicked();
  void OnKickAttendeesClicked();
  std::unique_ptr<Discovery> discovery_;
  std::unique_ptr<RelayManager> relayMgr_;
  std::vector<DiscoveredDevice> devices_;
  bool autoRelay_ = false;
  std::string relay_label_text_ = "未配置";
  bool relayManual_ = false;
  bool netFailed_ = false;
  uint16_t relayPortInUse_ = 0;
  void OnRelayReady(uint16_t port);
  void SetNetworkState(NetworkState s, const std::string& detail);
  void UpdateStatusBar();
  void UpdateViewerLayout();
  void ToggleFullscreen(bool on);
  void ApplyAdvancedVisibility(bool show);
  void CopyDeviceId();
  bool fullscreen_ = false;
  bool advancedShown_ = false;
  WINDOWPLACEMENT fsPrev_ = {};
  LONG fsStyle_ = 0;
  NetworkState net_state_ = NetworkState::kNotReady;
  // Last status text pushed by ServerApp. Kept verbatim (it is the only place the
  // real relay state surfaces) and rendered into the status bar by UpdateStatusBar.
  std::wstring server_state_text_;
  std::string NewAttemptId();
  void LogConn(const char* event, const std::string& detail);
  std::string attempt_id_;
  uint64_t connect_start_ms_ = 0;
  bool waiting_discovery_ = false;
  std::string activeText_ = "空闲";
  HFONT font_ = nullptr;
  HFONT monoFont_ = nullptr;
  int dpi_ = 96;
  int S(int px) const { return ::MulDiv(px, dpi_, 96); }

  AppConfig cfg_;
  std::unique_ptr<rdp::server::ServerApp> server_;
  bool passiveStarted_ = false;

  rdpc::EventQueue events_;
  std::unique_ptr<rdpc::ClientSession> session_;
  std::unique_ptr<rdpc::ViewerHost> viewer_;
  std::string pendingInvitation_;

  std::mutex sinkMu_;
  std::deque<std::function<void()>> sinkQ_;

  std::mutex requestMu_;
  std::string reqJoin_;
  std::string reqClient_;
  long reqAttendee_ = 0;
  std::string reqAttendeeName_;

  bool shuttingDown_ = false;
  bool relayouting_ = false;
};

}  // namespace rdpu










