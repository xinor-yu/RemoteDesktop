// rdp_ext/command_runner.h — allow-listed task execution on the controlled side.
// Interface frozen by the Tech Lead (docs/API_CONTRACTS.md §11.1); implementation
// lives in extensions/src/command_runner.cpp. Never throws.
#pragma once

#include <string>
#include <vector>

#include "rdp/sidechannel.h"

namespace rdp {
namespace ext {

struct ExecRequest {
  std::string task_id;  // sc::Message::ValidTaskId
  std::string command;  // bat.run | proc.kill | sys.info
  std::vector<std::string> args;
};

struct ExecResult {
  sc::Result result = sc::Result::kBadRequest;
  std::string message;
  std::string std_out;  // truncated to 3000 bytes
  std::string std_err;
  uint32_t exit_code = 0;
};

// scriptsDir: only *.bat directly inside this directory may be executed.
ExecResult RunCommand(const ExecRequest& req, const std::wstring& scripts_dir);

// Commands the runner accepts (for UI/whitelist display).
std::vector<std::string> AllowedCommands();

}  // namespace ext
}  // namespace rdp
