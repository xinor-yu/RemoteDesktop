// client/include/rdp_client/ui_event.h — session -> UI notification mailbox.
//
// SESSION_MODEL.md §2: worker threads may only notify the UI through
// PostMessage(hwnd, WM_APP_*). Pointers posted through messages would leak when
// the window disappears, so the payload lives in this mutex protected queue and
// the message is only a wake-up signal.
#pragma once

#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "rdp/win32.h"

namespace rdpc {

// Client state machine (SESSION_MODEL.md §4).
enum class ClientState {
  kIdle = 0,
  kConnecting,
  kWaiting,
  kMatched,
  kInviteReady,
  kStreaming,
  kDisconnected,
  kError,
};

const char* ClientStateName(ClientState s);

enum class UiEventKind {
  kLog = 0,        // text = UTF-8 line, level = 0..4
  kState,          // state + text (UTF-8 status detail)
  kViewerConnect,  // text = rewritten invitation (never logged)
  kViewerDisconnect,
  kProxyEnd,  // text = stats summary
  kViewerEvent,
};

struct UiEvent {
  UiEventKind kind = UiEventKind::kLog;
  ClientState state = ClientState::kIdle;
  int level = 2;  // rdp::LogLevel value
  int code = 0;   // relay error code / HRESULT / sc result
  std::string text;
  std::string text2;

  static UiEvent Log(int level, const std::string& text);
  static UiEvent State(ClientState s, const std::string& detail);
  static UiEvent ViewerConnect(const std::string& invitation);
  static UiEvent ViewerDisconnect();
  static UiEvent ProxyEnd(const std::string& summary);
  static UiEvent ViewerEvent(int code, const std::string& detail);
};

class EventQueue {
 public:
  void Push(const UiEvent& ev);
  // Moves every pending event into `out` (out is cleared first).
  void Drain(std::vector<UiEvent>* out);
  size_t size() const;

 private:
  mutable std::mutex mu_;
  std::deque<UiEvent> q_;
};

// Posted by worker threads after pushing into the queue (wParam/lParam unused).
constexpr UINT WM_APP_EVENT = WM_APP + 1;

}  // namespace rdpc
