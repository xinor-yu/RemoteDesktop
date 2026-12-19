// client/include/rdp_client/invite_reader.h — INVITE prelude -> Invitation -> loopback rewrite.
//
// API_CONTRACTS.md §3 / PROTOCOL.md §6-§7:
//   * read "INVITE 1 <len>\r\n" + exactly <len> raw bytes (10s timeout)
//   * structure-parse with rdp::Invitation (never string/regex rewriting)
//   * rewrite every endpoint to 127.0.0.1:<local proxy port>
//
// The raw invitation is never logged: only <len=.. sha8=..> through RedactInvite().
#pragma once

#include <string>

#include "rdp/invitation.h"
#include "rdp/net.h"

namespace rdpc {

class InviteReader {
 public:
  struct Result {
    rdp::Invitation invitation;
    std::string raw;
    std::string rewritten;  // ready for IRDPSRAPIViewer::Connect
    int endpointCount = 0;
    std::string groupId;
  };

  // Reads and structurally parses the prelude. The local listener is not created
  // yet: the caller needs the declared endpoint ports first (the RDP sharing
  // ticket is expected to reference them, so the loopback proxy reuses one).
  static bool ReadAndParse(rdp::Socket& data, int timeoutMs, Result* out, std::string* err);

  // Rewrites every <T><L P= N=> to `bindAddress`:`bindPort`, preserving the
  // ticket in <A> verbatim, and self-checks the result.
  static bool Rewrite(const Result& parsed, const std::string& bindAddress, int bindPort, Result* out,
                      std::string* err);

  // Convenience: ReadAndParse + Rewrite in one call.
  static bool ReadAndRewrite(rdp::Socket& data, const std::string& bindAddress, int bindPort, int timeoutMs,
                             Result* out, std::string* err);
};

}  // namespace rdpc
