// app/src/relay_manager.h — relay lifecycle state machine.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace rdpu {

class RelayManager {
 public:
  enum class State { kStopped = 0, kStarting, kHealthCheck, kReady, kFailed, kRestarting };
  static const char* StateName(State s);

  RelayManager() = default;
  ~RelayManager() { Stop(); }
  RelayManager(const RelayManager&) = delete;
  RelayManager& operator=(const RelayManager&) = delete;

  bool Start(std::string* err);
  void Stop();

  bool healthy() const { return healthy_.load(); }
  uint16_t port() const { return port_.load(); }
  State state() const { return static_cast<State>(state_.load()); }
  int restarts() const { return restarts_.load(); }
  std::string exe_path() const { return exe_; }

  // Invoked on a worker thread whenever the relay becomes READY (initial start or
  // after a restart). The port may differ from the previous one.
  void SetOnReady(std::function<void(uint16_t port)> fn) { onReady_ = std::move(fn); }

 private:
  void Monitor();
  bool Spawn(uint16_t port, std::string* err);
  bool HealthCheck(uint16_t port, std::string* why);
  bool HealthCheckTcp(uint16_t port, std::string* why);
  static bool PickPort(uint16_t* port);
  static std::string LocateExe();
  bool EnsureRelayBinary(std::string* path, std::string* err);

  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> healthy_{false};
  std::atomic<int> state_{0};
  std::atomic<uint16_t> port_{0};
  std::atomic<int> restarts_{0};
  std::atomic<unsigned long> pid_{0};
  void* process_ = nullptr;
  std::string exe_;
  std::string log_file_;
  std::string relay_path_;
  std::function<void(uint16_t)> onReady_;
};

}  // namespace rdpu

