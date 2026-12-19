// client/include/rdp_client/diag.h — --diag modes (API_CONTRACTS.md §4.2).
//
// Exit codes are part of the QA contract and must not change:
//   selfcheck : 0 pass / 2 fail
//   relay     : 0 MATCH received / 6 relay or connection error
//   viewer    : 0 OLE control embedded (HWND + size) / 2 usage / 6 viewer error
#pragma once

#include <string>

#include "rdp_client/config.h"

namespace rdpc {

// Runs the configured --diag mode. Returns the process exit code.
int RunDiag(const ClientConfig& cfg);

namespace diag {

int SelfCheck(const ClientConfig& cfg);
int RelayCheck(const ClientConfig& cfg);
int ViewerCheck(const ClientConfig& cfg);

}  // namespace diag
}  // namespace rdpc
