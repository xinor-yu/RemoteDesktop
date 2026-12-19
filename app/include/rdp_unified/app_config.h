// app/include/rdp_unified/app_config.h — configuration for the unified client.
//
// One process = one device. The device id doubles as the relay pairing KEY
// (PROTOCOL §3: [A-Za-z0-9_-]{8,64}); it is generated on first run and persisted
// next to the exe in remotedesktop.ini.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rdpu {

struct AppConfig {
  // Relay: deliberately empty by default; a loopback address must never be the
  // shipped default (the product has to work across two real machines).
  std::string relayHost;
  uint16_t relayPort = 7443;
  bool relayTls = false;      // encrypt relay control & data channels via Schannel TLS
  std::string relayToken;     // pre-shared AUTH 1 <token> for relay access control
  std::string relayTlsPin;    // optional server leaf cert SHA-256 hex fingerprint

  std::string deviceId;     // relay KEY for this device
  std::string displayName;  // shown to peers / REG name
  bool generatedDeviceId = false;

  bool requireApproval = true;  // ask the local user before accepting a viewer
  bool smartSizing = true;
  std::string logLevel = "info";
  std::string logFile;  // resolved: <exe dir>\logs\remotedesktop.log
  std::string autoConnectId;  // --connect <deviceId>: used by automated tests
  bool enableSharing = true;  // --no-sharing: viewer-only instance (test/debug)
  std::string iniPath;

  std::vector<std::string> notes;  // config parse hints (never contains secrets)
};

// Loads <exe dir>\remotedesktop.ini (created with defaults when missing),
// applies environment overrides (RDP_RELAY_HOST/RDP_RELAY_PORT/RDP_DEVICE_ID/
// RDP_DISPLAY_NAME/RDP_LOG_LEVEL) and command line (--relay host:port,
// --device-id, --name, --log-level, --no-approval).
bool LoadAppConfig(int argc, wchar_t** argv, AppConfig* cfg, std::string* err);

// "DESKTOP-1A2B3C": sanitized host name + random suffix, persisted by the caller.
std::string MakeDeviceId();

// Persists deviceId/displayName/relay if the ini is missing those keys.
bool SaveAppConfig(const AppConfig& cfg, std::string* err);

bool ValidDeviceId(const std::string& id, std::string* why);

}  // namespace rdpu


