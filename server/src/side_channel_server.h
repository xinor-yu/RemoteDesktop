// server/src/side_channel_server.h 鈥?RDP virtual channel side channel (PROTOCOL 搂8).
//
// Frames arrive on the STA thread from _IRDPSessionEvents DISPID 314. Commands run on a
// dedicated worker thread through extensions/ (allow-listed only); responses are queued
// back and sent from the STA thread, because IRDPSRAPIVirtualChannel is apartment bound.
// Task table: at most 32 concurrent tasks, 120s deadline -> RESULT=TIMEOUT.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "rdp/sidechannel.h"
#include "rdp/win32.h"
#include "rdp_ext/command_runner.h"
#include "rdp_ext/download_runner.h"

namespace rdp {
namespace server {

class SideChannelServer {
 public:
  struct Settings {
    std::wstring scripts_dir;
    std::wstring download_dir;
    uint64_t max_download_bytes = 256ull * 1024 * 1024;
    std::vector<std::string> allow_hosts;
  };

  struct Outgoing {
    std::string frame;  // encoded sc::Message
    long attendee_id = 0;
    std::string task_id;
    int result = 0;
    std::string kind;  // "exec" | "download" | "pong"
  };

  SideChannelServer();
  ~SideChannelServer();
  SideChannelServer(const SideChannelServer&) = delete;
  SideChannelServer& operator=(const SideChannelServer&) = delete;

  void Configure(const Settings& settings);
  void SetNotifyUi(std::function<void()> notify);  // posts WM_APP_SC_RESPONSE
  void Start();
  void Stop();

  // STA/UI thread: decode + validate + queue. Immediate responses land in outgoing_.
  void OnFrame(const std::string& frame, long attendee_id);

  // UI thread.
  void Drain(std::vector<Outgoing>* out);
  void SweepTimeouts();  // 120s task deadline
  int active_tasks() const;
  int total_tasks() const { return total_tasks_.load(); }

  static constexpr size_t kMaxTasks = 32;
  static constexpr int kTaskTimeoutMs = 120000;

 private:
  enum class Kind { kExec, kDownload };

  struct TaskEntry {
    std::string task_id;
    uint32_t req_id = 0;
    Kind kind = Kind::kExec;
    long attendee_id = 0;
    ULONGLONG start_tick = 0;
    std::atomic<bool> settled{false};
  };

  struct TaskItem {
    std::shared_ptr<TaskEntry> entry;
    ext::ExecRequest exec;
    ext::DownloadRequest download;
  };

  void WorkerMain();
  void PushOutgoing(sc::Message* msg, long attendee_id, const std::string& task_id,
                    const char* kind);
  void RespondExec(uint32_t req_id, const std::string& task_id, sc::Result result,
                   const std::string& message, long attendee_id);
  void RespondDownload(uint32_t req_id, const std::string& task_id, sc::Result result,
                       const std::string& message, long attendee_id);
  bool CommandAllowed(const std::string& command) const;
  bool FinishTask(const std::shared_ptr<TaskEntry>& entry);

  Settings settings_;
  std::function<void()> notify_ui_;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<TaskItem> queue_;
  std::map<std::string, std::shared_ptr<TaskEntry>> tasks_;
  std::vector<Outgoing> outgoing_;
  std::atomic<bool> stop_{false};
  std::thread worker_;
  std::atomic<int> total_tasks_{0};
};

}  // namespace server
}  // namespace rdp


