#include "netinfo.h"

#include <winsock2.h>
#include <iphlpapi.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "rdp/net.h"
#include "rdp/utf.h"
#include "rdp/win32.h"

namespace rdpu {
namespace {

std::string FormatIpv4(DWORD addr) {
  IN_ADDR a;
  a.S_un.S_addr = addr;
  char buf[INET_ADDRSTRLEN] = {};
  if (!::inet_ntop(AF_INET, &a, buf, sizeof(buf))) return std::string();
  return buf;
}

bool IsVirtualName(const std::string& name) {
  const std::string lower = [&]() {
    std::string s = name;
    for (char& c : s) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
  }();
  static const char* kMarkers[] = {"vmware", "virtualbox", "hyper-v", "vethernet", "loopback", "tap"};
  for (const char* m : kMarkers) {
    if (lower.find(m) != std::string::npos) return true;
  }
  return false;
}

}  // namespace

std::vector<NetIface> EnumerateInterfaces() {
  std::vector<NetIface> out;
  rdp::InitializeSockets();

  ULONG size = 16 * 1024;
  std::vector<unsigned char> buffer(size);
  ULONG flags = GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                GAA_FLAG_SKIP_DNS_SERVER;
  auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
  ULONG rc = ::GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &size);
  if (rc == ERROR_BUFFER_OVERFLOW) {
    buffer.resize(size);
    addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    rc = ::GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &size);
  }
  if (rc != NO_ERROR) return out;

  for (auto* a = addrs; a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp) continue;
    if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
    for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
      if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
      auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
      NetIface iface;
      iface.name = rdp::ToUtf8(a->FriendlyName ? a->FriendlyName : L"");
      iface.ip = FormatIpv4(sin->sin_addr.S_un.S_addr);
      if (iface.ip.empty()) continue;
      if (iface.ip.rfind("127.", 0) == 0 || iface.ip.rfind("169.254.", 0) == 0) continue;
      // OnLinkPrefixLength -> dotted mask -> broadcast

      const unsigned prefix = u->OnLinkPrefixLength;
      DWORD maskBits = prefix == 0 ? 0 : (prefix >= 32 ? 0xFFFFFFFFul : (0xFFFFFFFFul << (32 - prefix)));
      IN_ADDR m;
      m.S_un.S_addr = htonl(maskBits);
      char maskBuf[INET_ADDRSTRLEN] = {};
      ::inet_ntop(AF_INET, &m, maskBuf, sizeof(maskBuf));
      iface.mask = maskBuf;
      DWORD bcast = ntohl(sin->sin_addr.S_un.S_addr) | (~maskBits);
      iface.broadcast = FormatIpv4(htonl(bcast));
      iface.isVirtual = IsVirtualName(iface.name);
      for (auto* g = a->FirstGatewayAddress; g; g = g->Next) {
        if (g->Address.lpSockaddr && g->Address.lpSockaddr->sa_family == AF_INET) {
          auto* gin = reinterpret_cast<sockaddr_in*>(g->Address.lpSockaddr);
          iface.gateway = FormatIpv4(gin->sin_addr.S_un.S_addr);
          iface.hasGateway = !iface.gateway.empty();
          break;
        }
      }
      out.push_back(iface);
      break;  // one IPv4 per adapter is enough for discovery
    }
  }

  // Prefer real adapters first.
  std::stable_sort(out.begin(), out.end(), [](const NetIface& x, const NetIface& y) {
    return (x.isVirtual ? 1 : 0) < (y.isVirtual ? 1 : 0);
  });
  return out;
}

std::string PrimaryLanIp() {
  const auto ifaces = EnumerateInterfaces();
  for (const auto& i : ifaces) {
    if (!i.isVirtual && i.hasGateway) return i.ip;
  }
  for (const auto& i : ifaces) {
    if (!i.isVirtual) return i.ip;
  }
  if (!ifaces.empty()) return ifaces.front().ip;
  return std::string();
}

}  // namespace rdpu

