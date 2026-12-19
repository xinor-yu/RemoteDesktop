// client/include/rdp_client/config.h — merged configuration (API_CONTRACTS.md §4).
//
// Precedence (highest first):
//   1. command line           --relay host:port, --key K, --ini P, --log-level L,
//                             --diag <mode>, --invite <file>, --auto-connect,
//                             --out <dir>, --client-name N
//   2. environment variables  RDP_RELAY_HOST, RDP_RELAY_PORT, RDP_KEY,
//                             RDP_LOG_LEVEL, RDP_DIAG_TIMEOUT_MS
//   3. INI file               <exe dir>\client.ini or --ini <path>
//   4. built-in defaults
//
// The contract fixes "command line > ini > defaults" (§4.1) and calls the
// environment variables an override "for testing" (§4.3); putting env between the
// command line and the INI keeps both statements true.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "rdp/log.h"

namespace rdpc {

struct ClientConfig {
  std::string relayHost = "127.0.0.1";
  uint16_t relayPort = 7443;
  std::string key;  // validated with rdp::proto::ValidKey (8..64 [A-Za-z0-9_-])
  std::string clientName;

  bool smartSizing = true;
  bool requestControl = false;
  bool autoConnect = false;

  std::string logLevelName = "info";
  rdp::LogLevel logLevel = rdp::LogLevel::kInfo;
  std::wstring logFile;  // absolute
  std::wstring iniPath;  // absolute or empty when the default did not exist

  // --diag support
  std::string diagMode;  // "" | "selfcheck" | "relay" | "viewer"
  bool directConnect = false;  // --direct: diag viewer connects without proxy/rewrite
  std::wstring invitePath;
  std::wstring outDir;  // diagnostics output directory (BMP/selfcheck log)
  int diagTimeoutMs = 20000;
  int connectTimeoutMs = 5000;
  int matchTimeoutMs = 30000;   // WAIT -> MATCH (PROTOCOL §9 clientMatchTimeout)
  int inviteTimeoutMs = 10000;  // INVITE prelude (handshakeTimeout)
  int acceptTimeoutMs = 30000;  // local proxy accept (SESSION_MODEL §4)

  bool iniFound = false;
  bool keyFromDefault = false;
  std::vector<std::string> notes;  // human readable parse notes (never contain the KEY)
};

struct ConfigResult {
  bool ok = false;
  std::string error;  // UTF-8, user facing (no KEY material)
  std::string exitHint;
};

// Parses argv (wide, from CommandLineToArgvW) and the environment/INI.
// Never logs the KEY; only lengths/hashes.
bool LoadClientConfig(int argc, const wchar_t* const* argv, ClientConfig* cfg, ConfigResult* res);

// Validates just the KEY rule so the UI can flag the edit box early.
bool ValidateKey(const std::string& key, std::string* why);

// "trace"/"debug"/"info"/"warn"/"error"/"off" -> LogLevel.
bool ParseLogLevel(const std::string& name, rdp::LogLevel* level);

// True when `mode` is one of the supported --diag modes (empty string included).
bool IsValidDiagMode(const std::string& mode);

}  // namespace rdpc
