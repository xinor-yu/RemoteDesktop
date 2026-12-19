// app/src/netinfo.h — usable IPv4 interfaces + broadcast addresses.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rdpu {

struct NetIface {
  std::string name;       // adapter friendly name (UTF-8)
  std::string ip;         // IPv4 address
  std::string mask;       // dotted mask
  std::string broadcast;  // subnet broadcast address
  std::string gateway;    // default gateway if known
  bool hasGateway = false;
  bool isVirtual = false;  // VMware / VirtualBox / Hyper-V heuristic
};

// Enumerates up, non-loopback, non-link-local IPv4 interfaces.
std::vector<NetIface> EnumerateInterfaces();

// Preferred LAN address: the interface that owns the default route, else the first
// non-virtual one. Empty when the machine has no usable LAN address.
std::string PrimaryLanIp();

}  // namespace rdpu
