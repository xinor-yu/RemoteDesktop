// server/src/config.h — INI + environment + command line configuration (API_CONTRACTS §4).
//
// Precedence: built-in defaults < <exeDir>\server.ini < RDP_* environment < argv.
// All strings on the wire/log are UTF-8; Win32 paths are UTF-16.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "rdp/log.h"
#include "rdp/net.h"

namespace rdp {
namespace server {

enum class ControlPolicy {
  kPrompt = 0,  // ask the local user for every control request
  kAllow = 1,   // grant control automatically (still single controller)
  kDeny = 2,    // never grant control (view only)
};

const char* ControlPolicyName(ControlPolicy p);  // "prompt" / "allow" / "deny"
const char* LogLevelName(LogLevel level);

struct ServerConfig {
  // [relay]
  std::string relay_host = "127.0.0.1";
  uint16_t relay_port = 7443;
  rdp::RelayTransport relay_transport;

  // [key]
  std::string key;  // [A-Za-z0-9_-]{8,64}; never logged in clear text

  // [server]
  std::string server_name;  // REG display name, [A-Za-z0-9_.-]{1,32}

  // [sharing]
  int attendee_limit = 5;  // 1..8
  ControlPolicy control_policy = ControlPolicy::kPrompt;
  // Unified client: ask the local user before accepting a remote view request.
  bool require_approval = true;
  std::string auth_group = "rdp-share";  // CreateInvitation auth string / group id

  // [download]
  std::wstring download_dir_w;
  std::string download_dir_display;  // for logs (directory only, no user data)
  uint64_t download_max_mb = 256;
  std::vector<std::string> download_allow_hosts;  // empty = deny everything

  // [log]
  LogLevel log_level = LogLevel::kInfo;
  std::wstring log_file_w;       // empty = file logging disabled
  std::string log_file_display;  // UTF-8 for cfg.loaded

  // computed
  std::wstring exe_dir_w;
  std::wstring ini_path_w;
  std::string ini_path;
  std::wstring scripts_dir_w;  // C:\ProgramData\RdpRemote\scripts (API_CONTRACTS §11.1)
  bool ini_loaded = false;

  // --diag / --auto-start
  std::string diag_mode;  // ""|sharing|attendee|relay|selfcheck|serving
  int diag_timeout_ms = 20000;
  bool diag_timeout_from_env = false;
  // --diag attendee: where to write the unmodified UTF-8 invitation (default CWD\invitation.txt)
  std::wstring invite_out_w;
  std::string invite_out_display;
  int hold_sec = 60;       // --hold-sec for --diag attendee
  bool hold_sec_set = false;
  bool auto_start = false;
  bool help = false;
};

// Returns false with a human readable reason when a value is invalid.
bool LoadServerConfig(int argc, wchar_t** argv, ServerConfig* cfg, std::string* err);

// Machine name sanitised to [A-Za-z0-9_.-]{1,32} (fallback "rdp-server").
std::string DefaultServerName();

// KEY syntax check (PROTOCOL.md §3). Never logs the value.
bool ValidateKey(const std::string& key, std::string* why);

// Usage text for --help.
std::string UsageText();

}  // namespace server
}  // namespace rdp

