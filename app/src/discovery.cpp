#include "discovery.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdio>
#include <cstring>
#include <sstream>

#include "netinfo.h"
#include "rdp/net.h"
#include "rdp/utf.h"

namespace rdpu {
namespace {

constexpr uint64_t kExpireMs = 4500;
constexpr uint64_t kQueryPeriodMs = 1200;
constexpr uint64_t kBeaconPeriodMs = 1500;

uint64_t NowMs() { return ::GetTickCount64(); }

std::string SanitizeToken(const std::string& s) {
  std::string out;
  for (char c : s) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
                    c == '-' || c == '.';
    out.push_back(ok ? c : '_');
    if (out.size() >= 40) break;
  }
  return out.empty() ? "device" : out;
}

}  // namespace

bool Discovery::Start(uint16_t listenPort, std::string selfId, std::string selfName, std::string version,
                      std::function<void()> onChange, std::string* err) {
  if (running_.load()) return true;
  if (!rdp::InitializeSockets()) {
    if (err) *err = "WSAStartup 失败";
    return false;
  }
  selfId_ = std::move(selfId);
  selfName_ = SanitizeToken(selfName);
  version_ = SanitizeToken(version);
  listenPort_ = listenPort;
  onChange_ = std::move(onChange);

  running_ = true;
  thread_ = std::thread([this]() { Run(); });
  return true;
}

void Discovery::Stop() {
  if (!running_.exchange(false)) return;
  SendBye();
  if (thread_.joinable()) thread_.join();
}

void Discovery::SetAdvertisement(uint16_t relayPort, uint16_t directPort) {
  relayPort_ = relayPort;
  directPort_ = directPort;
  if (running_.load()) SendBeacon();
}

void Discovery::ProbeNow() {
  if (!running_.load()) return;
  SendQuery();
  SendBeacon();
}

void Discovery::SetHelpHandler(HelpHandler fn) {
  std::lock_guard<std::mutex> lock(mu_);
  helpHandler_ = std::move(fn);
}

bool Discovery::SendHelpRequest(const std::string& targetIp) {
  if (targetIp.empty() || selfId_.empty() || listenPort_ == 0) return false;
  SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock == INVALID_SOCKET) return false;
  char line[256] = {};
  _snprintf_s(line, sizeof(line), _TRUNCATE, "RDPD 1 H %s %s %u\n", selfId_.c_str(), selfName_.c_str(),
              static_cast<unsigned>(relayPort_.load()));
  sockaddr_in to = {};
  to.sin_family = AF_INET;
  to.sin_port = htons(listenPort_);
  bool ok = false;
  if (::inet_pton(AF_INET, targetIp.c_str(), &to.sin_addr) == 1) {
    ok = (::sendto(sock, line, static_cast<int>(::strlen(line)), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to)) > 0);
  }
  ::closesocket(sock);
  return ok;
}

void Discovery::Run() {
  SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock == INVALID_SOCKET) {
    running_ = false;
    return;
  }
  BOOL yes = TRUE;
  ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
  ::setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));

  sockaddr_in local = {};
  local.sin_family = AF_INET;
  local.sin_addr.s_addr = htonl(INADDR_ANY);
  local.sin_port = htons(listenPort_);
  if (::bind(sock, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
    ::closesocket(sock);
    running_ = false;
    return;
  }

  uint64_t lastQuery = 0;
  uint64_t lastBeacon = 0;
  char buf[1024];
  while (running_.load()) {
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(sock, &rd);
    timeval tv = {0, 200 * 1000};
    const int rc = ::select(0, &rd, nullptr, nullptr, &tv);
    if (rc > 0 && FD_ISSET(sock, &rd)) {
      sockaddr_in from = {};
      int fromLen = sizeof(from);
      const int n = ::recvfrom(sock, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
      if (n > 0) {
        buf[n] = 0;
        char ip[INET_ADDRSTRLEN] = {};
        ::inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
        HandleDatagram(buf, static_cast<size_t>(n), ip);
      }
    }
    const uint64_t now = NowMs();
    if (now - lastQuery >= kQueryPeriodMs) {
      lastQuery = now;
      SendQuery();
    }
    if (now - lastBeacon >= kBeaconPeriodMs) {
      lastBeacon = now;
      SendBeacon();
    }
    // expire
    bool changed = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      for (auto it = table_.begin(); it != table_.end();) {
        if (now - it->second.lastSeenMs > kExpireMs) {
          it = table_.erase(it);
          changed = true;
        } else {
          ++it;
        }
      }
    }
    if (changed && onChange_) onChange_();
  }
  ::closesocket(sock);
}

void Discovery::HandleDatagram(const char* data, size_t len, const std::string& fromIp) {
  std::istringstream in(std::string(data, len));
  std::string magic, ver, kind;
  in >> magic >> ver >> kind;
  if (magic != "RDPD" || ver != "1") return;
  if (kind == "Q") {
    // Someone is looking for devices: answer unicast (the beacon doubles as reply).
    SendBeacon(fromIp);
    return;
  }
  if (kind == "X") {
    // Peer is shutting down: remove immediately so the UI updates without waiting for timeout.
    std::string id;
    in >> id;
    if (id.empty() || id == selfId_) return;
    bool removed = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      removed = (table_.erase(id) > 0);
    }
    if (removed && onChange_) onChange_();
    return;
  }
  if (kind == "H") {
    // Reverse-assistance request: "please control my PC".
    std::string id, name;
    int relayPort = 0;
    in >> id >> name >> relayPort;
    if (id.empty() || id == selfId_) return;
    if (name.empty()) name = id;
    const uint16_t rp = static_cast<uint16_t>(relayPort > 0 && relayPort < 65536 ? relayPort : 0);
    HelpHandler cb;
    {
      std::lock_guard<std::mutex> lock(mu_);
      DiscoveredDevice& d = table_[id];
      d.id = id;
      d.name = name;
      d.ip = fromIp;
      if (rp != 0) d.relayPort = rp;
      d.lastSeenMs = NowMs();
      cb = helpHandler_;
    }
    if (onChange_) onChange_();
    if (cb) cb(id, name, fromIp, rp);
    return;
  }
  if (kind != "B") return;
  std::string id, name, ver2;
  int directPort = 0;
  int relayPort = 0;
  in >> id >> name >> ver2 >> directPort >> relayPort;
  if (id.empty() || id == selfId_) return;
  DiscoveredDevice d;
  d.id = id;
  d.name = name.empty() ? id : name;
  d.version = ver2;
  d.ip = fromIp;
  d.directPort = static_cast<uint16_t>(directPort > 0 && directPort < 65536 ? directPort : 0);
  d.relayPort = static_cast<uint16_t>(relayPort > 0 && relayPort < 65536 ? relayPort : 0);
  d.lastSeenMs = NowMs();

  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = table_.find(id);
    if (it == table_.end()) {
      table_[id] = d;
      changed = true;
    } else {
      const bool relayChanged = it->second.relayPort != d.relayPort;
      const bool ipChanged = it->second.ip != d.ip;
      it->second = d;
      changed = relayChanged || ipChanged;
    }
  }
  if (changed && onChange_) onChange_();
}

void Discovery::SendQuery() {
  SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock == INVALID_SOCKET) return;
  BOOL yes = TRUE;
  ::setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
  const char msg[] = "RDPD 1 Q\n";
  std::vector<std::string> targets;
  for (const auto& iface : EnumerateInterfaces()) {
    if (!iface.broadcast.empty() && !iface.isVirtual) targets.push_back(iface.broadcast);
  }
  targets.push_back("255.255.255.255");
  for (const auto& t : targets) {
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(listenPort_);
    if (::inet_pton(AF_INET, t.c_str(), &to.sin_addr) != 1) continue;
    ::sendto(sock, msg, static_cast<int>(::strlen(msg)), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
  }
  ::closesocket(sock);
}

void Discovery::SendBeacon() { SendBeacon(std::string()); }

void Discovery::SendBeacon(const std::string& unicastTo) {
  SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock == INVALID_SOCKET) return;
  BOOL yes = TRUE;
  ::setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));

  char line[256] = {};
  _snprintf_s(line, sizeof(line), _TRUNCATE, "RDPD 1 B %s %s %s %u %u\n", selfId_.c_str(), selfName_.c_str(),
              version_.c_str(), static_cast<unsigned>(directPort_.load()),
              static_cast<unsigned>(relayPort_.load()));

  if (!unicastTo.empty()) {
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(listenPort_);
    if (::inet_pton(AF_INET, unicastTo.c_str(), &to.sin_addr) == 1) {
      ::sendto(sock, line, static_cast<int>(::strlen(line)), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
    }
    ::closesocket(sock);
    return;
  }
  std::vector<std::string> targets;
  for (const auto& iface : EnumerateInterfaces()) {
    if (!iface.broadcast.empty() && !iface.isVirtual) targets.push_back(iface.broadcast);
  }
  targets.push_back("255.255.255.255");
  for (const auto& t : targets) {
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(listenPort_);
    if (::inet_pton(AF_INET, t.c_str(), &to.sin_addr) != 1) continue;
    ::sendto(sock, line, static_cast<int>(::strlen(line)), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
  }
  ::closesocket(sock);
}

void Discovery::SendBye() {
  if (selfId_.empty() || listenPort_ == 0) return;
  SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock == INVALID_SOCKET) return;
  BOOL yes = TRUE;
  ::setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
  char line[128] = {};
  _snprintf_s(line, sizeof(line), _TRUNCATE, "RDPD 1 X %s\n", selfId_.c_str());
  std::vector<std::string> targets;
  for (const auto& iface : EnumerateInterfaces()) {
    if (!iface.broadcast.empty() && !iface.isVirtual) targets.push_back(iface.broadcast);
  }
  targets.push_back("255.255.255.255");
  for (const auto& t : targets) {
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(listenPort_);
    if (::inet_pton(AF_INET, t.c_str(), &to.sin_addr) != 1) continue;
    ::sendto(sock, line, static_cast<int>(::strlen(line)), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
  }
  ::closesocket(sock);
}

std::vector<DiscoveredDevice> Discovery::Snapshot() {
  std::vector<DiscoveredDevice> out;
  const uint64_t now = NowMs();
  std::lock_guard<std::mutex> lock(mu_);
  for (auto it = table_.begin(); it != table_.end();) {
    if (now - it->second.lastSeenMs > kExpireMs) {
      it = table_.erase(it);
      continue;
    }
    out.push_back(it->second);
    ++it;
  }
  return out;
}

size_t Discovery::count() {
  std::lock_guard<std::mutex> lock(mu_);
  return table_.size();
}

}  // namespace rdpu

