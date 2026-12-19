#include "attendee_policy.h"

#include "rdp/log.h"

namespace rdp {
namespace server {

void AttendeePolicy::Configure(ControlPolicy policy, ApplyControlLevel apply, Handlers handlers) {
  policy_ = policy;
  apply_ = std::move(apply);
  handlers_ = std::move(handlers);
}

void AttendeePolicy::OnConnected(long id, const std::string& name, int level) {
  Row& row = rows_[id];
  row.id = id;
  row.name = name;
  if (level > 0) row.level = level;
  if (row.level < kCtrlLevelView) row.level = kCtrlLevelView;
  row.controller = (owner_ == id);
  // KI-11 fix: the RDP attendee starts at CTRL_LEVEL_NONE (1) and the Sharing
  // Session sends NO graphics until it is at least CTRL_LEVEL_VIEW. The climb
  // below only fixed the UI value; apply the real control level too.
  {
    std::string applyErr;
    if (!Apply(id, kCtrlLevelView, &applyErr) && handlers_.note) {
      handlers_.note("set view level failed: " + applyErr);
    }
  }
  Logger::Instance().Info("attendee.connect",
                          Fields().Add("id", static_cast<long long>(id)).Add("level", static_cast<long long>(row.level)).Add("name", name).str());

  if (handlers_.note) {
    handlers_.note("attendee " + std::to_string(id) + " connected (" + name + ")");
  }
  if (policy_ == ControlPolicy::kAllow) {
    std::string err;
    if (!Grant(id, &err) && handlers_.note) {
      handlers_.note("auto control grant failed: " + err);
    }
  }
  if (handlers_.changed) handlers_.changed();
}

void AttendeePolicy::OnDisconnected(long id) {
  auto it = rows_.find(id);
  if (it != rows_.end()) rows_.erase(it);
  if (owner_ == id) {
    owner_ = 0;
    if (handlers_.note) handlers_.note("control released: attendee " + std::to_string(id) + " left");
  }
  if (pending_ == id) pending_ = 0;
  Logger::Instance().Info("attendee.disconnect", Fields().Add("id", static_cast<long long>(id)).str());
  if (handlers_.changed) handlers_.changed();
}

void AttendeePolicy::OnUpdated(long id, int level) {
  auto it = rows_.find(id);
  if (it == rows_.end()) return;
  it->second.level = level;
  if (level == kCtrlLevelInteractive) {
    // COM is authoritative: only one controller can hold INTERACTIVE.
    if (owner_ != 0 && owner_ != id) {
      Logger::Instance().Warn("attendee.control",
                              Fields().Add("id", static_cast<long long>(owner_)).Add("level", static_cast<long long>(kCtrlLevelView))
                                  .Add("why", "superseded_by_com").str());
    }
    owner_ = id;
    pending_ = 0;
  } else if (owner_ == id) {
    owner_ = 0;
  }
  it->second.controller = (owner_ == id);
  if (handlers_.changed) handlers_.changed();
}

void AttendeePolicy::OnControlRequest(long id, const std::string& name, int requested_level) {
  Logger::Instance().Info(
      "attendee.control",
      Fields().Add("id", static_cast<long long>(id)).Add("requested", static_cast<long long>(requested_level)).Add("policy", ControlPolicyName(policy_)).str());
  switch (policy_) {
    case ControlPolicy::kDeny: {
      DenyInternal(id);
      break;
    }
    case ControlPolicy::kAllow: {
      std::string err;
      if (!Grant(id, &err) && handlers_.note) handlers_.note("control grant failed: " + err);
      break;
    }
    case ControlPolicy::kPrompt: {
      if (handlers_.prompt_request) {
        pending_ = id;
        handlers_.prompt_request(id, name);
      } else {
        // Headless (--diag): no way to ask the local user, so deny explicitly.
        Logger::Instance().Warn("attendee.control",
                                Fields().Add("id", static_cast<long long>(id)).Add("why", "prompt_headless").str());
        DenyInternal(id);
      }
      break;
    }
  }
  if (handlers_.changed) handlers_.changed();
}

void AttendeePolicy::DenyInternal(long id) {
  // Keep the attendee watching, but make sure it is not interactive.
  std::string err;
  if (!Apply(id, kCtrlLevelView, &err)) {
    Logger::Instance().Warn("attendee.control", Fields().Add("id", static_cast<long long>(id)).Add("err", err).str());
  }
  if (owner_ == id) owner_ = 0;
  if (pending_ == id) pending_ = 0;
  if (handlers_.note) handlers_.note("control request denied for attendee " + std::to_string(id));
}

bool AttendeePolicy::Grant(long id, std::string* err) {
  if (id == 0) {
    if (err) *err = "invalid attendee id";
    return false;
  }
  if (policy_ == ControlPolicy::kDeny) {
    if (err) *err = "control policy is deny";
    return false;
  }
  if (owner_ == id) {
    return Apply(id, kCtrlLevelInteractive, err);
  }
  long previous = owner_;
  if (previous != 0) {
    // Global mutual exclusion: revoke the old controller before granting a new one.
    std::string revokeErr;
    if (!Apply(previous, kCtrlLevelView, &revokeErr)) {
      Logger::Instance().Warn("attendee.control",
                              Fields().Add("id", static_cast<long long>(previous)).Add("err", revokeErr).str());
    }
    auto it = rows_.find(previous);
    if (it != rows_.end()) it->second.controller = false;
    owner_ = 0;
    if (handlers_.note) {
      handlers_.note("control revoked from attendee " + std::to_string(previous) +
                     " (single controller policy)");
    }
  }
  if (!Apply(id, kCtrlLevelInteractive, err)) {
    if (previous != 0) {
      // Best effort: restore the previous controller so we do not end up with none.
      std::string restoreErr;
      if (Apply(previous, kCtrlLevelInteractive, &restoreErr)) owner_ = previous;
    }
    return false;
  }
  owner_ = id;
  pending_ = 0;
  auto it = rows_.find(id);
  if (it != rows_.end()) it->second.controller = true;
  Logger::Instance().Info("attendee.control",
                          Fields().Add("id", static_cast<long long>(id)).Add("level", static_cast<long long>(kCtrlLevelInteractive)).Add("granted", 1LL).str());
  if (handlers_.note) handlers_.note("control granted to attendee " + std::to_string(id));
  if (handlers_.changed) handlers_.changed();
  return true;
}

void AttendeePolicy::Revoke() {
  if (owner_ == 0) {
    if (handlers_.note) handlers_.note("no controller to revoke");
    return;
  }
  const long previous = owner_;
  std::string err;
  if (!Apply(previous, kCtrlLevelView, &err)) {
    Logger::Instance().Warn("attendee.control", Fields().Add("id", static_cast<long long>(previous)).Add("err", err).str());
  }
  auto it = rows_.find(previous);
  if (it != rows_.end()) it->second.controller = false;
  owner_ = 0;
  Logger::Instance().Info("attendee.control",
                          Fields().Add("id", static_cast<long long>(previous)).Add("level", static_cast<long long>(kCtrlLevelView)).Add("revoked", 1LL).str());
  if (handlers_.note) handlers_.note("control revoked from attendee " + std::to_string(previous));
  if (handlers_.changed) handlers_.changed();
}

bool AttendeePolicy::ResolvePrompt(long id, bool allow, std::string* err) {
  if (pending_ != id) {
    if (err) *err = "no pending request for this attendee";
    return false;
  }
  pending_ = 0;
  if (!allow) {
    DenyInternal(id);
    if (handlers_.changed) handlers_.changed();
    return true;
  }
  return Grant(id, err);
}

void AttendeePolicy::SyncFromCom(const std::vector<AttendeeInfo>& attendees) {
  std::map<long, Row> merged;
  for (const AttendeeInfo& a : attendees) {
    Row row;
    row.id = a.id;
    row.name = a.name;
    row.level = a.control_level > 0 ? a.control_level : kCtrlLevelView;
    auto old = rows_.find(a.id);
    if (old != rows_.end() && row.name.empty()) row.name = old->second.name;
    row.controller = (owner_ == a.id);
    merged[a.id] = row;
  }
  rows_.swap(merged);
  if (owner_ != 0 && rows_.find(owner_) == rows_.end()) {
    owner_ = 0;  // controller disappeared without a disconnect event
  }
  // No handlers_.changed() here: the caller (RefreshAttendees) refreshes the UI after
  // merging, otherwise SyncFromCom would recurse through changed -> RefreshAttendees.
}

std::string AttendeePolicy::NameOf(long id) const {
  auto it = rows_.find(id);
  return it == rows_.end() ? std::string() : it->second.name;
}

std::vector<AttendeePolicy::Row> AttendeePolicy::Rows() const {
  std::vector<Row> out;
  out.reserve(rows_.size());
  for (const auto& kv : rows_) {
    Row r = kv.second;
    r.controller = (owner_ == r.id);
    out.push_back(r);
  }
  return out;
}

bool AttendeePolicy::Apply(long id, int level, std::string* err) {
  if (!apply_) {
    if (err) *err = "no control applier";
    return false;
  }
  return apply_(id, level, err);
}

}  // namespace server
}  // namespace rdp




