// server/src/attendee_policy.h 鈥?viewing/control separation and the single controller rule
// (SESSION_MODEL.md 搂3.1). All methods run on the STA/UI thread.
#pragma once

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "config.h"
#include "sharing.h"

namespace rdp {
namespace server {

// CTRL_LEVEL values from rdpencomapi.h (kept local so this header stays COM free).
constexpr int kCtrlLevelNone = 1;
constexpr int kCtrlLevelView = 2;
constexpr int kCtrlLevelInteractive = 3;

class AttendeePolicy {
 public:
  struct Handlers {
    std::function<void()> changed;  // refresh the attendee list / buttons
    std::function<void(long id, const std::string& name)> prompt_request;  // ask the local user
    std::function<void(const std::string& text)> note;                     // UI/log note
  };

  using ApplyControlLevel = std::function<bool(long id, int level, std::string* err)>;

  void Configure(ControlPolicy policy, ApplyControlLevel apply, Handlers handlers);

  // COM events (dispids 301/302/303/309), UI thread.
  void OnConnected(long id, const std::string& name, int level);
  void OnDisconnected(long id);
  void OnUpdated(long id, int level);
  void OnControlRequest(long id, const std::string& name, int requested_level);

  // Local user decisions / buttons.
  bool Grant(long id, std::string* err);
  void Revoke();
  bool ResolvePrompt(long id, bool allow, std::string* err);

  long control_owner() const { return owner_; }
  bool has_pending() const { return pending_ != 0; }
  long pending_id() const { return pending_; }

  // Merge the authoritative list from COM so unnamed/expired entries disappear.
  void SyncFromCom(const std::vector<AttendeeInfo>& attendees);

  std::string NameOf(long id) const;

  struct Row {
    long id = 0;
    std::string name;
    int level = kCtrlLevelView;
    bool controller = false;
  };
  std::vector<Row> Rows() const;

 private:
  bool Apply(long id, int level, std::string* err);
  void DenyInternal(long id);

  ControlPolicy policy_ = ControlPolicy::kPrompt;
  ApplyControlLevel apply_;
  Handlers handlers_;
  std::map<long, Row> rows_;
  long owner_ = 0;
  long pending_ = 0;
};

}  // namespace server
}  // namespace rdp


