#include "side_channel_server.h"

#include <algorithm>
#include <cstdio>

#include "rdp/log.h"
#include "rdp/paths.h"
#include "rdp/utf.h"

namespace rdp {
namespace server {
namespace {

std::string LowerAscii(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

std::string ResultText(sc::Result r) { return std::string(sc::ResultName(r)); }

}  // namespace

SideChannelServer::SideChannelServer() = default;

SideChannelServer::~SideChannelServer() { Stop(); }

void SideChannelServer::Configure(const Settings& settings) { settings_ = settings; }

void SideChannelServer::SetNotifyUi(std::function<void()> notify) { notify_ui_ = std::move(notify); }

void SideChannelServer::Start() {
  if (worker_.joinable()) return;
  stop_ = false;
  worker_ = std::thread(&SideChannelServer::WorkerMain, this);
}

void SideChannelServer::Stop() {
  stop_ = true;
  cv_.notify_all();
  if (worker_.joinable()) worker_.join();
}

bool SideChannelServer::CommandAllowed(const std::string& command) const {
  // Hard-coded allow list (API_CONTRACTS 搂8). The extension runner re-validates.
  return command == "bat.run" || command == "proc.kill" || command == "sys.info";
}

void SideChannelServer::PushOutgoing(sc::Message* msg, long attendee_id, const std::string& task_id,
                                     const char* kind) {
  if (!msg) return;
  std::string frame;
  std::string err;
  if (!msg->Encode(&frame, &err)) {
    Logger::Instance().Error("sc.tx",
                             Fields().Add("kind", kind ? kind : "?").Add("error", "encode").Add("detail", err).str());
    return;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    Outgoing out;
    out.frame = std::move(frame);
    out.attendee_id = attendee_id;
    out.task_id = task_id;
    out.kind = kind ? kind : "?";
    uint8_t result = 0;
    if (msg->GetU8(sc::Tag::kResult, &result)) out.result = result;
    outgoing_.push_back(std::move(out));
  }
  Logger::Instance().Info(
      "sc.tx",
      Fields().Add("type", sc::TypeName(msg->type()))
          .Add("req", static_cast<unsigned long long>(msg->req_id()))
          .Add("task", task_id)
          .Add("kind", kind ? kind : "?")
          .str());
  if (notify_ui_) notify_ui_();
}

void SideChannelServer::RespondExec(uint32_t req_id, const std::string& task_id, sc::Result result,
                                    const std::string& message, long attendee_id) {
  sc::Message resp = sc::MakeExecResponse(req_id, task_id, result, message, std::string(), std::string(), 0);
  PushOutgoing(&resp, attendee_id, task_id, "exec");
}

void SideChannelServer::RespondDownload(uint32_t req_id, const std::string& task_id,
                                        sc::Result result, const std::string& message,
                                        long attendee_id) {
  sc::Message resp = sc::MakeDownloadResponse(req_id, task_id, result, message, 0, std::string());
  PushOutgoing(&resp, attendee_id, task_id, "download");
}

void SideChannelServer::OnFrame(const std::string& frame, long attendee_id) {
  if (frame.empty() || frame.size() > sc::kMaxFrame) {
    Logger::Instance().Warn("sc.denied",
                            Fields().Add("why", "size")
                                .Add("bytes", static_cast<unsigned long long>(frame.size()))
                                .Add("attendee", static_cast<long long>(attendee_id))
                                .str());
    return;
  }
  sc::Message msg;
  std::string err;
  if (!msg.Decode(frame, &err)) {
    Logger::Instance().Warn("sc.denied",
                            Fields().Add("why", "decode").Add("detail", err).Add("attendee", static_cast<long long>(attendee_id)).str());
    return;
  }

  switch (msg.type()) {
    case sc::Type::kPing: {
      sc::Message pong(sc::Type::kPong);
      pong.set_req_id(msg.req_id());
      PushOutgoing(&pong, attendee_id, std::string(), "pong");
      break;
    }
    case sc::Type::kExecReq: {
      const uint32_t req_id = msg.req_id();
      std::string task_id;
      if (!msg.GetString(sc::Tag::kTaskId, &task_id) || !sc::Message::ValidTaskId(task_id)) {
        Logger::Instance().Warn("sc.denied", Fields().Add("why", "bad_task_id").Add("req", static_cast<long long>(req_id)).str());
        RespondExec(req_id, task_id, sc::Result::kBadRequest, "invalid or missing TASK_ID",
                    attendee_id);
        return;
      }
      std::string command;
      if (!msg.GetString(sc::Tag::kCommand, &command) || command.empty()) {
        Logger::Instance().Warn("sc.denied",
                                Fields().Add("why", "missing_command").Add("task", task_id).str());
        RespondExec(req_id, task_id, sc::Result::kBadRequest, "missing COMMAND", attendee_id);
        return;
      }
      std::vector<std::string> args = msg.GetAllStrings(sc::Tag::kArg);
      if (args.size() > 16) {
        RespondExec(req_id, task_id, sc::Result::kBadRequest, "too many ARG fields", attendee_id);
        return;
      }
      size_t argBytes = 0;
      for (const std::string& a : args) {
        if (a.size() > 256) {
          RespondExec(req_id, task_id, sc::Result::kBadRequest, "ARG too long", attendee_id);
          return;
        }
        argBytes += a.size();
      }
      if (argBytes > 1024) {
        RespondExec(req_id, task_id, sc::Result::kBadRequest, "ARG total too long", attendee_id);
        return;
      }
      if (command.size() > 32 || !CommandAllowed(command)) {
        Logger::Instance().Warn("sc.denied",
                                Fields().Add("why", "command").Add("task", task_id).Add("command", command).str());
        RespondExec(req_id, task_id, sc::Result::kNotAllowed, "command not allowed", attendee_id);
        return;
      }

      auto entry = std::make_shared<TaskEntry>();
      entry->task_id = task_id;
      entry->req_id = req_id;
      entry->kind = Kind::kExec;
      entry->attendee_id = attendee_id;
      entry->start_tick = ::GetTickCount64();
      TaskItem item;
      item.entry = entry;
      item.exec.task_id = task_id;
      item.exec.command = command;
      item.exec.args = std::move(args);
      bool accepted = false;
      bool duplicate = false;
      {
        std::lock_guard<std::mutex> lock(mu_);
        if (tasks_.size() >= kMaxTasks) {
          // task table full
        } else if (tasks_.find(task_id) != tasks_.end()) {
          duplicate = true;
        } else {
          tasks_[task_id] = entry;
          queue_.push_back(std::move(item));
          accepted = true;
        }
      }
      if (!accepted) {
        RespondExec(req_id, task_id, sc::Result::kFailed,
                    duplicate ? "duplicate TASK_ID" : "task limit (32) reached", attendee_id);
        return;
      }
      ++total_tasks_;
      Logger::Instance().Info(
          "sc.rx",
          Fields().Add("type", sc::TypeName(msg.type()))
              .Add("req", static_cast<unsigned long long>(req_id))
              .Add("task", task_id)
              .Add("command", command)
              .Add("argc", static_cast<unsigned long long>(args.size()))
              .Add("bytes", static_cast<unsigned long long>(frame.size()))
              .str());
      cv_.notify_all();
      break;
    }
    case sc::Type::kDownloadReq: {
      const uint32_t req_id = msg.req_id();
      std::string task_id;
      std::string url;
      std::string path;
      if (!msg.GetString(sc::Tag::kTaskId, &task_id) || !sc::Message::ValidTaskId(task_id)) {
        Logger::Instance().Warn("sc.denied",
                                Fields().Add("why", "bad_task_id").Add("req", static_cast<long long>(req_id)).Add("kind", "download").str());
        RespondDownload(req_id, task_id, sc::Result::kBadRequest, "invalid or missing TASK_ID",
                        attendee_id);
        return;
      }
      if (!msg.GetString(sc::Tag::kUrl, &url) || !msg.GetString(sc::Tag::kPath, &path)) {
        Logger::Instance().Warn("sc.denied",
                                Fields().Add("why", "missing_url_or_path").Add("task", task_id).str());
        RespondDownload(req_id, task_id, sc::Result::kBadRequest, "missing URL or PATH", attendee_id);
        return;
      }
      if (LowerAscii(url).rfind("https://", 0) != 0) {
        Logger::Instance().Warn("sc.denied",
                                Fields().Add("why", "https_only").Add("task", task_id).str());
        RespondDownload(req_id, task_id, sc::Result::kNotAllowed, "only https is allowed", attendee_id);
        return;
      }
      std::wstring full;
      path::PathError perr = path::PathError::kNone;
      if (!path::JoinUnder(settings_.download_dir, path, &full, &perr)) {
        Logger::Instance().Warn("sc.denied",
                                Fields().Add("why", "path").Add("task", task_id)
                                    .Add("detail", path::PathErrorName(perr)).str());
        RespondDownload(req_id, task_id, sc::Result::kNotAllowed, "PATH not allowed", attendee_id);
        return;
      }
      auto entry = std::make_shared<TaskEntry>();
      entry->task_id = task_id;
      entry->req_id = req_id;
      entry->kind = Kind::kDownload;
      entry->attendee_id = attendee_id;
      entry->start_tick = ::GetTickCount64();
      TaskItem item;
      item.entry = entry;
      item.download.task_id = task_id;
      item.download.url = url;
      item.download.relative_path = path;
      std::string shaHex;
      if (msg.GetString(sc::Tag::kSha256, &shaHex)) item.download.sha256_expect_hex = shaHex;
      uint64_t size = 0;
      if (msg.GetU64(sc::Tag::kSize, &size)) item.download.expect_size = size;
      bool accepted = false;
      bool duplicate = false;
      {
        std::lock_guard<std::mutex> lock(mu_);
        if (tasks_.size() >= kMaxTasks) {
          // task table full
        } else if (tasks_.find(task_id) != tasks_.end()) {
          duplicate = true;
        } else {
          tasks_[task_id] = entry;
          queue_.push_back(std::move(item));
          accepted = true;
        }
      }
      if (!accepted) {
        RespondDownload(req_id, task_id, sc::Result::kFailed,
                        duplicate ? "duplicate TASK_ID" : "task limit (32) reached", attendee_id);
        return;
      }
      ++total_tasks_;
      Logger::Instance().Info(
          "sc.rx",
          Fields().Add("type", sc::TypeName(msg.type()))
              .Add("req", static_cast<unsigned long long>(req_id))
              .Add("task", task_id)
              .Add("bytes", static_cast<unsigned long long>(frame.size()))
              .str());
      cv_.notify_all();
      break;
    }
    default:
      Logger::Instance().Debug("sc.rx",
                               Fields().Add("type", sc::TypeName(msg.type()))
                                   .Add("ignored", 1LL)
                                   .Add("attendee", static_cast<long long>(attendee_id))
                                   .str());
      break;
  }
}

bool SideChannelServer::FinishTask(const std::shared_ptr<TaskEntry>& entry) {
  bool expected = false;
  if (!entry->settled.compare_exchange_strong(expected, true)) return false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    tasks_.erase(entry->task_id);
  }
  return true;
}

void SideChannelServer::WorkerMain() {
  for (;;) {
    TaskItem item;
    {
      std::unique_lock<std::mutex> lock(mu_);
      cv_.wait(lock, [&]() { return stop_.load() || !queue_.empty(); });
      if (queue_.empty()) {
        if (stop_.load()) break;
        continue;
      }
      item = std::move(queue_.front());
      queue_.pop_front();
    }
    if (!item.entry || item.entry->settled.load()) continue;

    if (item.entry->kind == Kind::kExec) {
      const ext::ExecResult r = ext::RunCommand(item.exec, settings_.scripts_dir);
      if (!FinishTask(item.entry)) continue;
      sc::Message resp = sc::MakeExecResponse(item.entry->req_id, item.entry->task_id, r.result,
                                              r.message, r.std_out, r.std_err, r.exit_code);
      PushOutgoing(&resp, item.entry->attendee_id, item.entry->task_id, "exec");
      Logger::Instance().Info(
          "sc.exec",
          Fields().Add("task", item.entry->task_id)
              .Add("command", item.exec.command)
              .Add("result", ResultText(r.result))
              .Add("exit", static_cast<unsigned long long>(r.exit_code))
              .Add("out", static_cast<unsigned long long>(r.std_out.size()))
              .str());
    } else {
      const ext::DownloadResult r =
          ext::DownloadToFile(item.download, settings_.download_dir, settings_.max_download_bytes,
                              settings_.allow_hosts);
      if (!FinishTask(item.entry)) continue;
      sc::Message resp = sc::MakeDownloadResponse(item.entry->req_id, item.entry->task_id, r.result,
                                                  r.message, r.size, r.sha256_hex);
      PushOutgoing(&resp, item.entry->attendee_id, item.entry->task_id, "download");
      Logger::Instance().Info("sc.download",
                              Fields().Add("task", item.entry->task_id)
                                  .Add("result", ResultText(r.result))
                                  .Add("size", static_cast<unsigned long long>(r.size))
                                  .str());
    }
  }
}

void SideChannelServer::SweepTimeouts() {
  if (tasks_.empty()) return;
  const ULONGLONG now = ::GetTickCount64();
  std::vector<std::shared_ptr<TaskEntry>> expired;
  {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& kv : tasks_) {
      if (kv.second && now - kv.second->start_tick > static_cast<ULONGLONG>(kTaskTimeoutMs)) {
        expired.push_back(kv.second);
      }
    }
  }
  for (const auto& entry : expired) {
    if (!FinishTask(entry)) continue;
    if (entry->kind == Kind::kExec) {
      RespondExec(entry->req_id, entry->task_id, sc::Result::kTimeout, "task timed out (120s)",
                  entry->attendee_id);
    } else {
      RespondDownload(entry->req_id, entry->task_id, sc::Result::kTimeout, "task timed out (120s)",
                      entry->attendee_id);
    }
    Logger::Instance().Warn("sc.timeout", Fields().Add("task", entry->task_id).str());
  }
}

void SideChannelServer::Drain(std::vector<Outgoing>* out) {
  if (!out) return;
  std::lock_guard<std::mutex> lock(mu_);
  out->insert(out->end(), outgoing_.begin(), outgoing_.end());
  outgoing_.clear();
}

int SideChannelServer::active_tasks() const {
  std::lock_guard<std::mutex> lock(mu_);
  return static_cast<int>(tasks_.size());
}

}  // namespace server
}  // namespace rdp


