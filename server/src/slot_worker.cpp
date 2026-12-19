#include "slot_worker.h"

#include <windows.h>

#include <cstdio>

#include "rdp/log.h"
#include "rdp/protocol.h"

namespace rdp {
namespace server {
namespace {

constexpr int kRelayConnectMs = 5000;
constexpr int kSlotHandshakeMs = 5000;
constexpr int kLocalConnectMs = 5000;
constexpr int kPumpDrainMs = 2000;

std::string RelayPeer(const SlotParams& p) { return p.relay_host + ":" + std::to_string(p.relay_port); }

}  // namespace

SlotManager::SlotManager() = default;

SlotManager::~SlotManager() { StopAll(); }

void SlotManager::SetHandlers(Handlers handlers) { handlers_ = std::move(handlers); }

void SlotManager::Emit(const char* event, const std::string& join_id, const std::string& detail,
                       bool ok) const {
  if (handlers_.event) handlers_.event(event, join_id, detail, ok);
}

void SlotManager::PruneFinished() {
  // Join finished threads before dropping them. Start() runs on the relay thread,
  // never on the UI thread, so a short join here cannot freeze the window.
  std::lock_guard<std::mutex> lock(mu_);
  for (auto it = workers_.begin(); it != workers_.end();) {
    if ((*it)->done.load()) {
      if ((*it)->thread.joinable()) (*it)->thread.join();
      it = workers_.erase(it);
    } else {
      ++it;
    }
  }
}

bool SlotManager::Start(const SlotParams& params, std::string* err) {
  PruneFinished();
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (static_cast<int>(workers_.size()) >= kMaxActive) {
      if (err) *err = "too many active slots (" + std::to_string(workers_.size()) + ")";
      return false;
    }
  }
  auto worker = std::make_unique<Worker>();
  worker->state = std::make_shared<SharedState>();
  worker->join_id = params.join_id;
  Worker* raw = worker.get();
  {
    std::lock_guard<std::mutex> lock(mu_);
    workers_.push_back(std::move(worker));
  }
  ++total_started_;
  try {
    raw->thread = std::thread([this, raw, params]() { Run(raw, params); });
  } catch (...) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = workers_.begin(); it != workers_.end(); ++it) {
      if (it->get() == raw) {
        workers_.erase(it);
        break;
      }
    }
    if (err) *err = "failed to create slot thread";
    return false;
  }
  return true;
}

void SlotManager::Run(Worker* worker, SlotParams params) {
  const std::string join = params.join_id;
  auto state = worker->state;
  Logger::Instance().Info("slot.start",
                          Fields().Add("join", join).Add("client", params.client_name)
                              .Add("relay", RelayPeer(params)).str());

  auto shutdown_state = [&]() {
    std::lock_guard<std::mutex> lock(state->mu);
    if (state->relay.valid()) ::shutdown(state->relay.get(), SD_BOTH);
    if (state->rdp.valid()) ::shutdown(state->rdp.get(), SD_BOTH);
  };
  auto finish = [&]() {
    {
      std::lock_guard<std::mutex> lock(state->mu);
      state->relay.Close();
      state->rdp.Close();
    }
    worker->done = true;
  };
  auto fail = [&](const char* step, const std::string& detail) {
    Logger::Instance().Error("slot.error",
                             Fields().Add("join", join).Add("step", step).Add("detail", detail).str());
    Emit("slot.error", join, std::string(step) + ": " + detail, false);
    shutdown_state();
    finish();
  };

  if (state->stop.load()) {
    finish();
    return;
  }

  // ---- 1. relay data connection -------------------------------------
  NetError err;
  Socket relay;
  if (!ConnectRelaySocket(params.relay_host, params.relay_port, params.relay_transport, kRelayConnectMs, &relay,
                          &err)) {
    fail("relay_connect", err.text);
    return;
  }
  {
    std::lock_guard<std::mutex> lock(state->mu);
    state->relay = std::move(relay);
  }
  if (state->stop.load()) {
    fail("cancelled", "stop requested");
    return;
  }

  // ---- 2. SLOT handshake --------------------------------------------
  const std::string slotLine = proto::BuildSlot(params.slot_token, params.join_id);
  if (!SendAll(state->relay, slotLine.data(), slotLine.size(), kSlotHandshakeMs, &err)) {
    fail("slot_send", err.text);
    return;
  }
  std::string reply;
  const IoResult rr =
      ReadLine(state->relay, &reply, proto::kMaxLineBytes, kSlotHandshakeMs, &err);
  if (rr != IoResult::kOk) {
    fail("slot_reply",
         rr == IoResult::kTimeout ? std::string("timeout waiting for OK") : err.text);
    return;
  }
  proto::Message msg;
  proto::Err perr = proto::Err::kNone;
  std::string detail;
  if (!proto::ParseMessage(reply, &msg, &perr, &detail)) {
    fail("slot_reply_parse", std::string(proto::ErrName(perr)) + " " + detail);
    return;
  }
  if (msg.type == "ERR") {
    std::string code = msg.args.empty() ? std::string("?") : msg.args[0];
    std::string text = msg.args.size() >= 2 ? msg.args[1] : std::string();
    fail("slot_rejected", "ERR " + code + " " + text);
    return;
  }
  if (msg.type != "OK") {
    fail("slot_reply_unexpected", "expected OK, got " + msg.type);
    return;
  }

  // ---- 2b. explicit refusal (unified client session approval) --------
  if (!params.deny_reason.empty()) {
    const std::string line = "DENY 1 " + params.deny_reason.substr(0, 48) + "\r\n";
    (void)SendAll(state->relay, line.data(), line.size(), kSlotHandshakeMs, &err);
    Logger::Instance().Info("slot.denied", Fields().Add("join", join).Add("why", params.deny_reason).str());
    Emit("slot.denied", join, params.deny_reason, true);
    shutdown_state();
    finish();
    return;
  }

  // ---- 3. INVITE prelude (UTF-8 invitation bytes) -------------------
  if (params.invitation.empty()) {
    fail("invite_empty", "no invitation payload");
    return;
  }
  if (!proto::SendInvitePrelude(state->relay, params.invitation, kSlotHandshakeMs, &err)) {
    fail("invite_send", err.text);
    return;
  }
  Logger::Instance().Info(
      "slot.invite_sent",
      Fields().Add("join", join).Add("inviteLen", static_cast<unsigned long long>(params.invitation.size()))
          .Add("inviteSha8", Sha8(params.invitation)).str());
  Emit("slot.invite_sent", join,
       "len=" + std::to_string(params.invitation.size()) + " sha8=" + Sha8(params.invitation), true);

  // ---- 4. local RDP endpoint ----------------------------------------
  Socket rdp;
  const ULONGLONG t0 = ::GetTickCount64();
  if (!ConnectTcp(params.endpoint_address, params.endpoint_port, kLocalConnectMs, &rdp, &err)) {
    fail("rdp_connect", params.endpoint_address + ":" + std::to_string(params.endpoint_port) + " " +
                            err.text);
    return;
  }
  if (state->stop.load()) {
    fail("cancelled", "stop requested");
    return;
  }
  {
    std::lock_guard<std::mutex> lock(state->mu);
    state->rdp = std::move(rdp);
  }
  ++total_connected_;
  const ULONGLONG connectMs = ::GetTickCount64() - t0;
  Logger::Instance().Info("slot.connected",
                          Fields().Add("join", join)
                              .Add("endpoint", params.endpoint_address + ":" +
                                                   std::to_string(params.endpoint_port))
                              .Add("dur_ms", static_cast<unsigned long long>(connectMs))
                              .str());
  Emit("slot.connected", join,
       "endpoint=" + params.endpoint_address + ":" + std::to_string(params.endpoint_port), true);

  // ---- 5. pump ------------------------------------------------------
  PumpStats stats;
  NetError pumpErr;
  PumpSockets(state->relay, state->rdp, kPumpDrainMs, &stats, &pumpErr);
  Logger::Instance().Info(
      "slot.pump_end",
      Fields().Add("join", join)
          .Add("up", static_cast<unsigned long long>(stats.aToB))
          .Add("down", static_cast<unsigned long long>(stats.bToA))
          .Add("endA", static_cast<long long>(stats.endA))
          .Add("endB", static_cast<long long>(stats.endB))
          .Add("pumpErr", static_cast<long long>(pumpErr.code))
          .Add("detail", pumpErr.text)
          .str());
  Emit("slot.pump_end", join,
       "up=" + std::to_string(stats.aToB) + " down=" + std::to_string(stats.bToA), true);
  finish();
}

void SlotManager::StopAll() {
  std::vector<Worker*> snapshot;
  {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& w : workers_) snapshot.push_back(w.get());
  }
  for (Worker* w : snapshot) {
    w->state->stop = true;
    std::lock_guard<std::mutex> lock(w->state->mu);
    if (w->state->relay.valid()) ::shutdown(w->state->relay.get(), SD_BOTH);
    if (w->state->rdp.valid()) ::shutdown(w->state->rdp.get(), SD_BOTH);
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& w : workers_) {
      if (w->thread.joinable()) w->thread.join();
    }
    workers_.clear();
  }
}

int SlotManager::active() const {
  std::lock_guard<std::mutex> lock(mu_);
  int n = 0;
  for (const auto& w : workers_) {
    if (!w->done.load()) ++n;
  }
  return n;
}

}  // namespace server
}  // namespace rdp



