// server/src/app.h 鈥?main-thread orchestration of the controlled side.
//
// Threading (API_CONTRACTS 搂2): all COM work (SharingManager, AttendeePolicy,
// virtual channel sends) happens on the thread that owns ServerApp (the STA UI
// thread). Probe/relay/slot/side-channel workers only push results through
// PostToMain() or UiSink callbacks.
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "attendee_policy.h"
#include "config.h"
#include "relay_control.h"
#include "sharing.h"
#include "side_channel_server.h"
#include "slot_worker.h"

namespace rdp {
namespace server {

struct AttendeeRowView {
  long id = 0;
  std::string name;
  int level = kCtrlLevelView;
  bool controller = false;
};

// Implemented by the Win32 window (or the headless diag sink). Callbacks may run on
// worker threads; implementations marshal to their own loop.
class UiSink {
 public:
  virtual ~UiSink() = default;
  virtual void OnLogLine(const std::string& line) = 0;
  virtual void OnStatus(const std::string& text) = 0;
  virtual void OnInviteInfo(const std::string& text) = 0;
  virtual void OnVirtualChannelInfo(const std::string& text) = 0;
  virtual void OnAttendees(const std::vector<AttendeeRowView>& rows) = 0;
  virtual void OnControlRequest(long id, const std::string& name) = 0;
  virtual void OnSlotEvent(const std::string& text) = 0;
  virtual void OnScResponseReady() = 0;
  virtual void OnStartFailed(const std::string& why) = 0;
  // A remote device asked to view this machine; answer with ResolveSession().
  virtual void OnSessionRequest(const std::string& join_id, const std::string& client_name) {
    (void)join_id;
    (void)client_name;
  }
  // The relay control channel dropped. The relay drops a session's ASK state on
  // disconnect, so any UI that depends on a live ask must be cleared here.
  virtual void OnRelayLost() {}
};

class ServerApp {
 public:
  explicit ServerApp(UiSink* ui);
  ~ServerApp();
  ServerApp(const ServerApp&) = delete;
  ServerApp& operator=(const ServerApp&) = delete;

  // wakeup: posts a message/event to the loop that calls RunPendingTasks().
  bool Start(const ServerConfig& cfg, std::function<void()> wakeup, std::string* err);
  void Stop();
  void Shutdown();  // Stop + COM release; must run before CoUninitialize()

  void PostToMain(std::function<void()> fn);
  void RunPendingTasks();

  // User actions / timers on the main thread.
  void GrantControl(long id);
  void RevokeControl();
  void DisconnectAllAttendees();
  // Auto-approves the next incoming JOIN + RequestControl within ttl_ms when the
  // local user actively requested a remote peer to take control of this PC.
  void GrantNextHelpSession(uint64_t ttl_ms = 60000);
  void ResolveControlRequest(long id, bool allow);
  // Approve or deny a pending remote-view request (require_approval).
  void ResolveSession(const std::string& join_id, bool allow, const std::string& reason);
  // Sets the askgrant approver: a callback that consumes a locally accepted ASK
  // id exactly once and returns true when it was valid. Called before a JOIN can
  // arrive; may be invoked from the relay control read thread (STEP 6).
  void SetAskGrantApprover(std::function<bool(const std::string& ask_id)> fn);
  void RefreshAttendees();
  void DrainSideChannel();
  void SweepSideChannel();
  // Drops remote-view requests the local user did not answer in time. Without
  // this, an unanswered JOIN stays in pending_ forever (relay already gave up).
  // Returns the join ids that were dropped so the UI can close a stale prompt.
  std::vector<std::string> SweepPendingJoins();
  // How long a require_approval JOIN may stay pending. Must stay below the
  // relay's slotAttachTimeout (30s), otherwise the user "approves" a join the
  // relay has already dropped.
  static constexpr uint64_t kPendingJoinTtlMs = 25000;

  bool running() const { return running_.load(); }
  bool starting() const { return starting_.load(); }
  const ServerConfig& config() const { return cfg_; }
  const AttendeePolicy& policy() const { return policy_; }
  SharingManager& sharing() { return sharing_; }
  const SharingManager& sharing() const { return sharing_; }
  RelayControl& relay() { return relay_; }
  SlotManager& slots() { return slots_; }
  const std::string& invitation() const { return invitation_; }
  const std::string& endpoint_address() const { return endpoint_address_; }
  uint16_t endpoint_port() const { return endpoint_port_; }

 private:
  struct MainQueue {
    std::mutex mu;
    std::deque<std::function<void()>> tasks;
    std::function<void()> wakeup;
  };

  void SetStatus(const std::string& text);
  void Note(const std::string& text);
  void FailStart(const std::string& why);
  void StartProbe(const std::string& invitation);
  void OnProbeDone(bool ok, const std::string& address, uint16_t port, const std::string& why);
  void StartRelay();
  // Side-effect-free probe of the configured relay: which transport (TLS/plain)
  // and token combination does it actually accept? Runs off the UI thread; the
  // result is logged as "中继自检: …". Never registers the device.
  static std::string DiagnoseRelay(const ServerConfig& cfg);
  void StartRelayDiagnosis();
  void OnJoin(const std::string& join_id, const std::string& client_name,
              const std::string& invitation, const std::string& address, uint16_t port,
              const std::string& ask_grant);
  std::string NameOf(long id) const;
  void StartSlotForJoin(const std::string& join_id, const std::string& client_name,
                        const std::string& invitation, const std::string& address, uint16_t port,
                        const std::string& deny_reason);

  UiSink* ui_ = nullptr;
  bool side_channel_ready_ = false;
  ServerConfig cfg_;
  SharingManager sharing_;
  RelayControl relay_;
  SlotManager slots_;
  AttendeePolicy policy_;
  SideChannelServer side_channel_;
  std::mutex approver_mu_;
  std::function<bool(const std::string& ask_id)> ask_grant_approver_;
  std::atomic<uint64_t> ask_auto_control_until_ms_{0};
  std::atomic<uint64_t> help_auto_join_until_ms_{0};
  std::atomic<bool> diag_running_{false};
  std::atomic<uint64_t> last_conn_note_ms_{0};
  struct PendingJoin {
    std::string join_id;
    std::string client_name;
    std::string invitation;
    std::string address;
    uint16_t port = 0;
    uint64_t created_ms = 0;  // GetTickCount64 at OnJoin (expiry via kPendingJoinTtlMs)
  };
  std::mutex pending_mu_;
  std::vector<PendingJoin> pending_;
  uint64_t last_pending_sweep_ms_ = 0;  // main thread only (RunPendingTasks)
  std::string invitation_;
  std::string endpoint_address_;
  uint16_t endpoint_port_ = 0;
  std::string status_;
  std::atomic<bool> running_{false};
  std::atomic<bool> starting_{false};
  std::atomic<bool> stopping_{false};
  struct Life {
    std::mutex mu;
    bool alive = true;
  };
  std::shared_ptr<Life> life_ = std::make_shared<Life>();
  std::shared_ptr<MainQueue> queue_ = std::make_shared<MainQueue>();
};

}  // namespace server
}  // namespace rdp



