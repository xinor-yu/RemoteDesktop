// client/include/rdp_client/client_session.h — worker thread: relay -> invite -> proxy.
//
// Thread layout (API_CONTRACTS.md §2, SESSION_MODEL.md §4):
//   UI thread (STA)     : window, OLE viewer, side channel
//   ClientSession thread: CONN handshake + WAIT/MATCH + INVITE prelude
//   LocalProxy thread   : accept(viewer) + PumpSockets(relay <-> viewer)
//
// The session thread never touches COM and never calls into the UI directly; it
// only pushes UiEvent records and wakes the window with PostMessage.
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include "rdp_client/config.h"
#include "rdp_client/local_proxy.h"
#include "rdp_client/relay_link.h"
#include "rdp_client/ui_event.h"

namespace rdpc {

struct SessionParams {
  std::string relayHost;
  uint16_t relayPort = 7443;
  rdp::RelayTransport relayTransport;
  std::string key;
  std::string clientName;
  std::string connToken;  // C1 one-time token (empty for plain CONN)
  bool requestControl = false;
  int connectTimeoutMs = 5000;
  int matchTimeoutMs = 30000;
  int inviteTimeoutMs = 10000;
  int acceptTimeoutMs = 30000;
  int maxAttempts = 3;
};

class ClientSession {
 public:
  ClientSession(const SessionParams& params, EventQueue* queue, HWND notifyWnd);
  ~ClientSession();

  ClientSession(const ClientSession&) = delete;
  ClientSession& operator=(const ClientSession&) = delete;

  bool Start();  // spawns the worker thread
  // Asks the worker to stop; interrupts blocking socket reads. Safe from the UI thread.
  void RequestStop();
  bool running() const { return running_.load(); }
  // Waits up to timeoutMs for the worker to finish. True when finished.
  bool WaitDone(int timeoutMs);
  void Join();  // requires a finished worker
  // Last-resort shutdown path: lets the process exit even if the worker is stuck.
  void Detach();
  HANDLE done_event() const { return doneEvent_; }
  int proxy_port() const { return proxyPort_.load(); }
  // Thread safe snapshot of the local proxy counters (used by the UI to detect
  // that the RDP session is really flowing before touching virtual channels).
  ProxyStats proxy_stats() const { return proxy_.stats(); }

 private:
  void Run();
  void Post(const UiEvent& ev);
  void PostState(ClientState state, const std::string& detail);
  void PostLog(int level, const std::string& text);

  SessionParams params_;
  EventQueue* queue_ = nullptr;
  HWND wnd_ = nullptr;
  RelayLink relay_;
  LocalProxy proxy_;

  std::thread thread_;
  HANDLE doneEvent_ = nullptr;
  std::atomic<bool> stop_{false};
  std::atomic<bool> running_{false};
  std::atomic<int> proxyPort_{0};
};

}  // namespace rdpc

