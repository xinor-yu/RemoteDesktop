// server/src/slot_worker.h — one data-slot thread per JOIN (SESSION_MODEL.md §3).
//
// Slot thread sequence (PROTOCOL v1.0.3 §4.2/§6):
//   TCP to relay -> "SLOT 1 <token> <joinID>" -> "OK 1" -> INVITE prelude (UTF-8
//   invitation bytes) -> TCP to the locally selected RDP endpoint -> byte pump.
// Slot threads never touch COM; they only own sockets and copy immutable strings.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "rdp/net.h"

namespace rdp {
namespace server {

struct SlotParams {
  std::string relay_host;
  uint16_t relay_port = 0;
  RelayTransport relay_transport;
  std::string slot_token;  // 32 lowercase hex (session scoped)
  std::string join_id;     // 16 lowercase hex
  std::string client_name;
  std::string invitation;  // UTF-8 bytes, never logged in clear text
  std::string endpoint_address;
  uint16_t endpoint_port = 0;
  // When non-empty the slot connects, writes "DENY 1 <reason>\r\n" and closes:
  // the viewer sees an explicit refusal instead of waiting for the 10s slot timeout.
  std::string deny_reason;
};

class SlotManager {
 public:
  struct Handlers {
    // event is one of slot.connected / slot.invite_sent / slot.error / slot.pump_end.
    std::function<void(const std::string& event, const std::string& join_id,
                       const std::string& detail, bool ok)>
        event;
  };
  static constexpr int kMaxActive = 8;  // matches relay maxSlotsPerSession

  SlotManager();
  ~SlotManager();
  SlotManager(const SlotManager&) = delete;
  SlotManager& operator=(const SlotManager&) = delete;

  void SetHandlers(Handlers handlers);
  bool Start(const SlotParams& params, std::string* err);
  void StopAll();

  int active() const;
  int total_started() const { return total_started_.load(); }
  int total_connected() const { return total_connected_.load(); }

 private:
  struct SharedState {
    std::mutex mu;
    Socket relay;
    Socket rdp;
    std::atomic<bool> stop{false};
  };
  struct Worker {
    std::shared_ptr<SharedState> state;
    std::thread thread;
    std::string join_id;
    std::atomic<bool> done{false};
  };

  void Run(Worker* worker, SlotParams params);
  void Emit(const char* event, const std::string& join_id, const std::string& detail, bool ok) const;
  void PruneFinished();

  mutable std::mutex mu_;
  std::vector<std::unique_ptr<Worker>> workers_;
  Handlers handlers_;
  std::atomic<int> total_started_{0};
  std::atomic<int> total_connected_{0};
};

}  // namespace server
}  // namespace rdp

