// server/src/main_window.h — native Win32 UI (no UI framework), message loop and the
// UiSink implementation that marshals worker callbacks onto the STA thread.
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "app.h"

namespace rdp {
namespace server {

class MainWindow : public UiSink {
 public:
  MainWindow();
  ~MainWindow() override;
  MainWindow(const MainWindow&) = delete;
  MainWindow& operator=(const MainWindow&) = delete;

  bool Create(HINSTANCE instance, const ServerConfig& cfg);
  void Show(int cmd_show);
  int RunMessageLoop();

  // UiSink — safe to call from any thread.
  void OnLogLine(const std::string& line) override;
  void OnStatus(const std::string& text) override;
  void OnInviteInfo(const std::string& text) override;
  void OnVirtualChannelInfo(const std::string& text) override;
  void OnAttendees(const std::vector<AttendeeRowView>& rows) override;
  void OnControlRequest(long id, const std::string& name) override;
  void OnSlotEvent(const std::string& text) override;
  void OnScResponseReady() override;
  void OnStartFailed(const std::string& why) override;
  // A remote device asked to view this machine (require_approval). Without this
  // override the inherited no-op left joins in ServerApp::pending_ forever and
  // the client timed out without the local user ever seeing a prompt.
  void OnSessionRequest(const std::string& join_id, const std::string& client_name) override;
  // The relay control channel dropped: every pending approval is stale.
  void OnRelayLost() override;

 private:
  // Payload for kMsgSessionRequest (two strings cannot ride on one LPARAM).
  struct SessionRequestPayload {
    std::string join_id;
    std::string client_name;
  };

  static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
  LRESULT HandleMessage(UINT msg, WPARAM wp, LPARAM lp);

  void CreateControls();
  void Layout(int cx, int cy);
  void ApplyFont();
  void AppendLog(const std::string& utf8);
  void SetStatusText(const std::string& utf8);
  void SetAttendeeRows(const std::vector<AttendeeRowView>& rows);
  void UpdateButtons();
  void StartServer();
  void StopServer();
  void ToggleKeyVisibility();
  void CopyKey();
  void ElevateAndRestart();
  void ShowControlPrompt(long id, const std::string& name);
  // Modeless approval prompt. A MessageBox cannot be dismissed reliably from
  // code, which left stale prompts (and unbounded pending JOINs) on unattended
  // machines, so the prompt is a small owned window with its own countdown.
  void ShowSessionPrompt(const std::string& join_id, const std::string& client_name);
  void EndSessionPrompt(bool allow, const char* reason);
  void DiscardSessionPrompt();
  std::wstring SessionPromptText() const;
  void LayoutSessionPrompt(HWND prompt, int cx, int cy);
  static LRESULT CALLBACK SessionPromptProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
  LRESULT HandleSessionPromptMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
  void ShowAbout();
  long SelectedAttendeeId() const;

  template <typename T>
  void PostPtr(UINT msg, WPARAM wp, T* payload) {
    if (!hwnd_ || !payload) {
      delete payload;
      return;
    }
    if (!::PostMessageW(hwnd_, msg, wp, reinterpret_cast<LPARAM>(payload))) {
      delete payload;
    }
  }

  HWND hwnd_ = nullptr;
  HINSTANCE instance_ = nullptr;
  HFONT font_ = nullptr;
  ServerConfig cfg_;
  ServerApp app_{this};

  HWND relay_label_ = nullptr;
  HWND relay_value_ = nullptr;
  HWND key_label_ = nullptr;
  HWND key_edit_ = nullptr;
  HWND key_toggle_ = nullptr;
  HWND status_text_ = nullptr;
  HWND invite_text_ = nullptr;
  HWND vc_text_ = nullptr;
  HWND start_btn_ = nullptr;
  HWND stop_btn_ = nullptr;
  HWND allow_btn_ = nullptr;
  HWND revoke_btn_ = nullptr;
  HWND elevate_btn_ = nullptr;
  HWND attendees_ = nullptr;
  HWND log_label_ = nullptr;
  HWND log_edit_ = nullptr;

  bool key_visible_ = false;
  bool started_ = false;
  bool elevating_ = false;
  // Incremented when the relay control channel is lost, so a prompt that is
  // still open cannot approve a join the relay has already dropped.
  std::atomic<unsigned> relay_epoch_{0};
  // The single open approval prompt (hwnd == nullptr when idle).
  struct ActivePrompt {
    HWND hwnd = nullptr;
    HWND text = nullptr;
    HWND countdown = nullptr;
    std::string join_id;
    std::string client_name;
    uint64_t deadline_ms = 0;
    unsigned epoch = 0;
  };
  ActivePrompt prompt_;
};

}  // namespace server
}  // namespace rdp
