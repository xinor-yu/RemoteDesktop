#include "local_endpoint.h"

#include <algorithm>
#include <cstdio>

#include "rdp/log.h"
#include "rdp/net.h"

namespace rdp {
namespace server {
namespace {

bool IsIpv6(const std::string& a) { return a.find(':') != std::string::npos; }

bool IsLoopbackIpv4(const std::string& a) { return a.rfind("127.", 0) == 0; }

int Tier(const std::string& address) {
  if (IsIpv6(address)) {
    if (address == "::1") return 3;
    return 1;  // global / unique-local IPv6
  }
  if (IsLoopbackIpv4(address)) return 2;
  return 0;  // non-loopback IPv4 first
}

}  // namespace

std::vector<InviteEndpoint> OrderedEndpointCandidates(const std::vector<InviteEndpoint>& endpoints) {
  std::vector<InviteEndpoint> kept;
  kept.reserve(endpoints.size());
  for (const InviteEndpoint& ep : endpoints) {
    if (ep.address.empty()) continue;
    if (ep.address.find('%') != std::string::npos) continue;  // scoped link-local is unusable here
    if (ep.port <= 0 || ep.port > 65535) continue;
    kept.push_back(ep);
  }
  std::stable_sort(kept.begin(), kept.end(), [](const InviteEndpoint& a, const InviteEndpoint& b) {
    return Tier(a.address) < Tier(b.address);
  });
  return kept;
}

bool ChooseLocalEndpoint(const std::vector<InviteEndpoint>& endpoints, int perAttemptMs,
                         EndpointChoice* out, std::string* err) {
  if (!out) return false;
  *out = EndpointChoice();
  const std::vector<InviteEndpoint> ordered = OrderedEndpointCandidates(endpoints);
  if (ordered.empty()) {
    if (err) *err = "invitation has no usable endpoint (all skipped or invalid)";
    Logger::Instance().Warn("endpoint.selected",
                            Fields().Add("result", "none").Add("candidates", 0LL).str());
    return false;
  }
  const int timeout = perAttemptMs > 0 ? perAttemptMs : 1500;
  int attempted = 0;
  for (size_t i = 0; i < ordered.size(); ++i) {
    const InviteEndpoint& ep = ordered[i];
    ++attempted;
    Socket probe;
    NetError ne;
    const ULONGLONG t0 = ::GetTickCount64();
    const bool ok = ConnectTcp(ep.address, static_cast<uint16_t>(ep.port), timeout, &probe, &ne);
    const ULONGLONG dur = ::GetTickCount64() - t0;
    Logger::Instance().Debug(
        "endpoint.probe",
        Fields()
            .Add("addr", ep.address)
            .Add("port", static_cast<unsigned long long>(ep.port))
            .Add("ok", ok ? 1LL : 0LL)
            .Add("dur_ms", static_cast<unsigned long long>(dur))
            .Add("err", ok ? std::string() : ne.text)
            .str());
    if (ok) {
      // ConnectTcp succeeded: this connection is only a liveness probe. Closing it here
      // (Socket destructor) keeps the RDP listener free for the real Slot connections.
      out->address = ep.address;
      out->port = static_cast<uint16_t>(ep.port);
      out->source_index = static_cast<int>(i);
      out->attempted = attempted;
      Logger::Instance().Info(
          "endpoint.selected",
          Fields().Add("addr", ep.address)
              .Add("port", static_cast<unsigned long long>(ep.port))
              .Add("attempted", static_cast<long long>(attempted))
              .Add("dur_ms", static_cast<unsigned long long>(dur))
              .str());
      return true;
    }
  }
  Logger::Instance().Error("endpoint.selected",
                           Fields().Add("result", "unreachable").Add("attempted", static_cast<long long>(attempted)).str());
  if (err) {
    *err = "no local RDP endpoint reachable (" + std::to_string(attempted) + " probed)";
  }
  return false;
}

}  // namespace server
}  // namespace rdp

