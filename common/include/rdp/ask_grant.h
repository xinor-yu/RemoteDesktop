// common/include/rdp/ask_grant.h — single-use, TTL-bounded store of locally
// accepted ASK ids (the askgrant credential behind JOIN auto-approval).
//
// The controlled side records an id when its local user accepts an ASK, and
// consumes it exactly once when a matching JOIN (askgrant=<id>) arrives. The
// store is thread-safe: Record/Clear run on the UI thread while Consume runs on
// the relay control read thread.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>

namespace rdp {

class AskGrantStore {
 public:
  using Clock = std::function<uint64_t()>;

  explicit AskGrantStore(uint64_t ttl_ms = 60000, Clock clock = {})
      : ttl_ms_(ttl_ms), clock_(clock ? std::move(clock) : DefaultClock) {}

  AskGrantStore(const AskGrantStore&) = delete;
  AskGrantStore& operator=(const AskGrantStore&) = delete;

  // Records that the local user accepted an ASK. Re-recording refreshes the
  // expiry of a still-live id.
  void Record(const std::string& ask_id) {
    if (ask_id.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    SweepLocked();
    accepted_[ask_id] = clock_();
  }

  // Consumes a recorded id exactly once. Returns false for unknown, expired or
  // already-consumed ids, so a repeated or stale askgrant never auto-approves.
  bool Consume(const std::string& ask_id) {
    std::lock_guard<std::mutex> lk(mu_);
    SweepLocked();
    const auto it = accepted_.find(ask_id);
    if (it == accepted_.end()) return false;
    accepted_.erase(it);
    return true;
  }

  // Drops a recorded id (deny / expired / cancel paths).
  void Clear(const std::string& ask_id) {
    std::lock_guard<std::mutex> lk(mu_);
    accepted_.erase(ask_id);
  }

  // Reaps every id past its TTL.
  void Sweep() {
    std::lock_guard<std::mutex> lk(mu_);
    SweepLocked();
  }

  // Drops every recorded id (server teardown / reconnect).
  void ClearAll() {
    std::lock_guard<std::mutex> lk(mu_);
    accepted_.clear();
  }

  // Live (non-expired) id count. Diagnostics / tests only.
  size_t Size() const {
    std::lock_guard<std::mutex> lk(mu_);
    return accepted_.size();
  }

 private:
  static uint64_t DefaultClock() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
  }

  void SweepLocked() {
    const uint64_t now = clock_();
    for (auto it = accepted_.begin(); it != accepted_.end();) {
      if (now - it->second >= ttl_ms_) {
        it = accepted_.erase(it);
      } else {
        ++it;
      }
    }
  }

  uint64_t ttl_ms_;
  Clock clock_;
  mutable std::mutex mu_;
  std::map<std::string, uint64_t> accepted_;
};

}  // namespace rdp
