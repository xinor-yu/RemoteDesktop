// server/src/local_endpoint.h — pick the locally reachable RDP listener advertised in
// the invitation (API_CONTRACTS §3.1). No hard coded 3389, ports come from the XML.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "rdp/invitation.h"

namespace rdp {
namespace server {

struct EndpointChoice {
  std::string address;
  uint16_t port = 0;
  int source_index = -1;  // index in the original Endpoints() vector
  int attempted = 0;      // how many candidates were probed
};

// Candidate order: non-loopback IPv4, then global IPv6, then loopback IPv4, then ::1.
// Addresses containing '%' (scoped link-local) are skipped.
std::vector<InviteEndpoint> OrderedEndpointCandidates(const std::vector<InviteEndpoint>& endpoints);

// Probes each candidate with ConnectTcp(perAttemptMs). The probe socket is closed
// immediately after a successful connect. Returns false when every candidate failed.
bool ChooseLocalEndpoint(const std::vector<InviteEndpoint>& endpoints, int perAttemptMs,
                         EndpointChoice* out, std::string* err);

}  // namespace server
}  // namespace rdp
