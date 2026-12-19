// app/src/discovery.h — LAN device discovery over UDP broadcast.
//
// Wire format (one ASCII line per datagram, no CRLF required):
//   query : "RDPD 1 Q"
//   beacon: "RDPD 1 B <id> <name> <version> <directPort> <relayPort>"
// The sender's IPv4 is taken from recvfrom(), never trusted from the payload.
// Discovery is only a hint: identity/authorization still use PROTO-1 + user approval.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <vector>

namespace rdpu {

struct DiscoveredDevice {
  std::string id;
  std::string name;
  std::string version;
  std::string ip;        // sender address (from recvfrom)
  uint16_t directPort = 0;  // 0 = no direct transport yet
  uint16_t relayPort = 0;   // 0 = does not provide a relay
  uint64_t lastSeenMs = 0;

  std::string RelayAddress() const {
    return relayPort ? (ip + ":" + std::to_string(relayPort)) : std::string();
  }
};

class Discovery {
 public:
  Discovery() = default;
  ~Discovery() { Stop(); }
  Discovery(const Discovery&) = delete;
  Discovery& operator=(const Discovery&) = delete;

  // onChange is called on the discovery thread whenever the table changes.
  bool Start(uint16_t listenPort, std::string selfId, std::string selfName, std::string version,
             std::function<void()> onChange, std::string* err);
  void Stop();

  using HelpHandler = std::function<void(const std::string& fromId, const std::string& fromName,
                                         const std::string& fromIp, uint16_t fromRelayPort)>;

  // What we advertise. relayPort 0 = no relay.
  void SetAdvertisement(uint16_t relayPort, uint16_t directPort);
  // Immediately broadcasts a query + beacon to refresh LAN peers.
  void ProbeNow();
  // Sends a reverse-assistance ("please control me") datagram to targetIp.
  bool SendHelpRequest(const std::string& targetIp);
  void SetHelpHandler(HelpHandler fn);

  std::vector<DiscoveredDevice> Snapshot();  // prunes expired entries
  size_t count();
  bool running() const { return running_.load(); }

 private:
  void Run();
  void HandleDatagram(const char* data, size_t len, const std::string& fromIp);
  void SendQuery();
  void SendBeacon();
  void SendBeacon(const std::string& unicastTo);
  void SendBye();

  std::thread thread_;
  std::atomic<bool> running_{false};
  std::mutex mu_;
  std::unordered_map<std::string, DiscoveredDevice> table_;

  uint16_t listenPort_ = 0;
  std::string selfId_;
  std::string selfName_;
  std::string version_;
  std::atomic<uint16_t> relayPort_{0};
  std::atomic<uint16_t> directPort_{0};
  std::function<void()> onChange_;
  HelpHandler helpHandler_;
};

}  // namespace rdpu

