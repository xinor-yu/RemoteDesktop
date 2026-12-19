// rdp/invitation.h — structured RDP invitation parse + loopback rewrite (P0-04).
//
// Observed real format (P0-02 evidence, docs/test-reports/P0-02-sharing.md):
//
//   <E>
//     <A KH="..." KH2="sha256:..." CE="<base64 cert>" ID="group"/>
//     <C>
//       <T ID="1" SID="0">
//         <L P="50593" N="fe80::1%24"/>
//         <L P="50598" N="192.168.5.3"/>
//       </T>
//     </C>
//   </E>
//
// The listener endpoints are the <L P="port" N="address"/> children of <T>.
// Rewriting replaces that list with a single loopback endpoint and MUST preserve
// the ticket in <A> verbatim (KH/KH2/CE), or the viewer cannot authenticate.
#pragma once

#include <string>
#include <vector>

#include "rdp/xml.h"

namespace rdp {

enum class InviteError {
  kNone = 0,
  kEmpty,
  kTooLarge,
  kInvalidXml,
  kNoRoot,
  kNotAnInvitation,   // root element is not <E>
  kNoEndpoint,        // no <L P= N=> endpoint to rewrite
  kBadEndpoint,       // P/N missing or unparsable
  kUnsupportedForm,   // endpoint element present but structurally unexpected
};

const char* InviteErrorName(InviteError e);

struct InviteEndpoint {
  std::string address;
  int port = 0;
};

class Invitation {
 public:
  // Parses and validates. On success Original()/Endpoints() are available.
  bool Parse(const std::string& xmlText, InviteError* err, std::string* detail);

  const std::string& Original() const { return original_; }

  // Endpoints observed in the invitation (first transport block; usually IPv6+IPv4).
  const std::vector<InviteEndpoint>& Endpoints() const { return endpoints_; }

  // Ticket-bearing auth element preserved verbatim (for diagnostics only).
  std::string GroupId() const;

  // Rewrites every listener endpoint to `address:port`, preserving the ticket and
  // all unknown elements/attributes. `out` is a valid invitation for Connect().
  bool RewriteToLoopback(const std::string& address, int port, std::string* out, InviteError* err,
                         std::string* detail) const;

  // Diagnostics: number of <L> endpoints found / rewritten.
  int EndpointCount() const { return static_cast<int>(endpoints_.size()); }

 private:
  std::string original_;
  xml::Document doc_;
  std::vector<InviteEndpoint> endpoints_;
};

// True when the string looks like an XML invitation (<E> root), used to detect a
// mis-framed INVITE prelude early.
bool LooksLikeInvitation(const std::string& s);

}  // namespace rdp
