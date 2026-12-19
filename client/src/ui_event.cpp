#include "rdp_client/ui_event.h"

namespace rdpc {

const char* ClientStateName(ClientState s) {
  switch (s) {
    case ClientState::kIdle: return "idle";
    case ClientState::kConnecting: return "connecting";
    case ClientState::kWaiting: return "waiting_match";
    case ClientState::kMatched: return "matched";
    case ClientState::kInviteReady: return "invite_ready";
    case ClientState::kStreaming: return "streaming";
    case ClientState::kDisconnected: return "disconnected";
    case ClientState::kError: return "error";
    default: return "unknown";
  }
}

UiEvent UiEvent::Log(int level, const std::string& text) {
  UiEvent ev;
  ev.kind = UiEventKind::kLog;
  ev.level = level;
  ev.text = text;
  return ev;
}

UiEvent UiEvent::State(ClientState s, const std::string& detail) {
  UiEvent ev;
  ev.kind = UiEventKind::kState;
  ev.state = s;
  ev.text = detail;
  return ev;
}

UiEvent UiEvent::ViewerConnect(const std::string& invitation) {
  UiEvent ev;
  ev.kind = UiEventKind::kViewerConnect;
  ev.text = invitation;
  return ev;
}

UiEvent UiEvent::ViewerDisconnect() {
  UiEvent ev;
  ev.kind = UiEventKind::kViewerDisconnect;
  return ev;
}

UiEvent UiEvent::ProxyEnd(const std::string& summary) {
  UiEvent ev;
  ev.kind = UiEventKind::kProxyEnd;
  ev.text = summary;
  return ev;
}

UiEvent UiEvent::ViewerEvent(int code, const std::string& detail) {
  UiEvent ev;
  ev.kind = UiEventKind::kViewerEvent;
  ev.code = code;
  ev.text = detail;
  return ev;
}

void EventQueue::Push(const UiEvent& ev) {
  std::lock_guard<std::mutex> lock(mu_);
  q_.push_back(ev);
}

void EventQueue::Drain(std::vector<UiEvent>* out) {
  if (!out) return;
  std::lock_guard<std::mutex> lock(mu_);
  out->clear();
  out->reserve(q_.size());
  while (!q_.empty()) {
    out->push_back(std::move(q_.front()));
    q_.pop_front();
  }
}

size_t EventQueue::size() const {
  std::lock_guard<std::mutex> lock(mu_);
  return q_.size();
}

}  // namespace rdpc
