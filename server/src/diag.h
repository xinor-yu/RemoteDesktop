// server/src/diag.h — non-interactive self tests used by QA (API_CONTRACTS §4.2).
#pragma once

#include <string>

#include "config.h"

namespace rdp {
namespace server {

// Attach to the parent console (if any) and make stdout usable from a GUI subsystem exe.
void DiagSetupConsole();
// Writes UTF-8 bytes to the inherited stdout handle; safe when no console exists.
void DiagOut(const std::string& text);
void DiagErr(const std::string& text);

// Exit codes follow docs/API_CONTRACTS.md §4.2 (0 ok, 3 COM create, 4 Open, 5 invite,
// 6 relay handshake, 7 attendee timeout). "serving" is an extra QA aid with 0/5/6.
int RunDiagSharing(const ServerConfig& cfg);
int RunDiagAttendee(const ServerConfig& cfg);
int RunDiagRelay(const ServerConfig& cfg);
int RunDiagSelfcheck(const ServerConfig& cfg);
int RunDiagServing(const ServerConfig& cfg);

}  // namespace server
}  // namespace rdp
