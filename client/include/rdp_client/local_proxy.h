// client/include/rdp_client/local_proxy.h — 127.0.0.1 listener + relay<->viewer pump.
//
// SESSION_MODEL.md §4 / API_CONTRACTS.md §6:
//   ListenTcp("127.0.0.1", 0) -> port() -> viewer connects -> AcceptSocket (30s)
//   -> PumpSockets(accepted, relayData)
//
// The pump runs on its own thread; Interrupt() calls shutdown() on the live
// sockets (never closes them) so a blocked recv/select wakes up and PumpSockets
// returns within its 2s drain window. Sockets stay owned by this object and are
// closed after the thread is joined (see Stop()).
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

#include "rdp/net.h"

namespace rdpc {

struct ProxyStats {
  bool accepted = false;
  bool pumpOk = false;
  uint64_t up = 0;    // viewer -> relay
  uint64_t down = 0;  // relay -> viewer
  int endViewer = 0;  // rdp::IoResult as int
  int endRelay = 0;
  std::string peer;
};

class LocalProxy {
 public:
  LocalProxy();
  ~LocalProxy();
  LocalProxy(const LocalProxy&) = delete;
  LocalProxy& operator=(const LocalProxy&) = delete;

  // Binds `bindAddr`:0 (system assigned) and starts listening.
  bool Listen(std::string* err);
  // Binds `bindAddr`:`port` (initially one of the invitation's declared ports,
  // on a non-loopback local IPv4 because RDPViewer does not dial 127.0.0.1).
  bool ListenOn(const std::string& bindAddr, uint16_t port, std::string* err);
  int port() const { return port_; }
  const std::string& bind_address() const { return bindAddr_; }

  // Starts the accept+pump worker; `relay` (the matched relay data socket) is
  // moved in and must still be valid.
  bool Start(rdp::Socket relay, int acceptTimeoutMs, std::string* err);

  // shutdown() on both live sockets; safe from any thread, idempotent.
  void Interrupt();

  // Waits up to timeoutMs for the pump to finish. Returns true when finished.
  bool WaitForEnd(int timeoutMs);

  // Interrupt + join + close everything. Idempotent.
  void Stop();

  ProxyStats stats() const;
  bool accepted() const;
  bool running() const { return running_.load(); }
  bool finished() const { return finished_.load(); }
  std::string listenerName() const;

 private:
  void Run(int acceptTimeoutMs);
  void Finish();

  rdp::Socket listener_;  // owned by this object (UI/session thread)
  rdp::Socket relay_;     // owned by this object, pumped by the worker
  rdp::Socket peer_;      // accepted viewer connection, assigned by the worker
  mutable std::mutex mu_;
  SOCKET relayRaw_ = INVALID_SOCKET;  // mirror handles for cross-thread shutdown()
  SOCKET peerRaw_ = INVALID_SOCKET;
  std::thread thread_;
  std::atomic<bool> started_{false};
  std::atomic<bool> stop_{false};
  std::atomic<bool> interrupted_{false};
  std::atomic<bool> running_{false};
  std::atomic<bool> finished_{false};
  HANDLE endEvent_ = nullptr;
  ProxyStats stats_;
  int port_ = 0;
  std::string bindAddr_ = "127.0.0.1";
};

}  // namespace rdpc
