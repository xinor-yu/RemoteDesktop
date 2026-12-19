// server/src/relay_control.h — Relay control channel: REG handshake, JOIN dispatch,
// 30s PING keepalive, ERR handling (incl. 1013 takeover) and exponential reconnect.
// PROTO-1 v1.0.3: every control message carries the version token "1".
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "rdp/net.h"

namespace rdp {
namespace server {

class RelayControl {
 public:
  struct Handlers {
    std::function<void(const std::string& session_id, const std::string& slot_token, uint32_t ttl)>
        registered;
    // join_id + client_name from the relay, plus the optional askgrant (16 hex
    // ask id or empty) that a token-carrying CONN produced (STEP 6).
    std::function<void(const std::string& join_id, const std::string& client_name,
                       const std::string& ask_grant)>
        join;
    std::function<void(int code, const std::string& text)> error;
    std::function<void(const std::string& reason)> disconnected;
    std::function<void(bool connected)> state;
    // Fired after every failed connection / registration / handshake attempt,
    // before the backoff sleep: code is the WinSock or Schannel status, detail
    // the human readable reason, attempt is 1-based and elapsed_ms counts from
    // Start(). Lets the UI explain why "正在注册中继…" is not progressing instead
    // of waiting silently forever when a firewall drops the SYN.
    std::function<void(int code, const std::string& detail, int attempt, uint64_t elapsed_ms)>
        connect_failed;
    // REG refused with a non-retryable code (1001/1002/1003/1012): the control
    // loop stops here. Without this callback the process went completely silent —
    // no log line, no status, no diagnosis — which is exactly how a Chinese
    // display name (rejected as "name syntax") looked like a hang.
    std::function<void(int code, const std::string& detail)> fatal;
    // ASK extension: the raw line (ASKED / ASKREQ / ASKRSP). Called on the
    // control read thread, so the handler must return quickly and must not
    // touch UI directly.
    std::function<void(const std::string& line)> ask;
  };

  RelayControl();
  ~RelayControl();
  RelayControl(const RelayControl&) = delete;
  RelayControl& operator=(const RelayControl&) = delete;

  void SetHandlers(Handlers handlers);
  void Start(const std::string& host, uint16_t port, const std::string& key,
             const std::string& server_name, const RelayTransport& transport = RelayTransport());
  void Stop();  // interruptible, joins the thread

  // Blocks until registered / fatal / timeout. Used by --diag relay.
  bool WaitRegistered(int timeout_ms);

  // Sends one control line on the registered socket (thread safe). Used by
  // the ASK extension; the caller supplies the complete CRLF-terminated line.
  bool SendLine(const std::string& line);

  // Registers (or clears) the ASK line sink without touching Handlers, so the
  // server keeps its JOIN/ERR callbacks. Called on the control read thread.
  void SetAskHandler(std::function<void(const std::string& line)> handler);

  // Clears the ASK sink and waits until any in-flight callback has returned.
  // Must be called before the captured object is destroyed.
  void ClearAskHandler();

  bool registered() const { return registered_.load(); }
  bool fatal() const { return fatal_.load(); }
  std::string fatal_error() const;
  std::string session_id() const;
  std::string slot_token() const;
  int join_count() const { return join_count_.load(); }
  int reconnect_count() const { return reconnect_count_.load(); }
  // Failures of the current connect/register cycle (reset by Start()).
  int failed_attempts() const { return failed_attempts_.load(); }
  int last_error_code() const;
  std::string last_error() const;

 private:
  void ThreadMain();
  bool AttemptConnection(bool* registered_ok);
  void SetSocket(void* socket);
  void ClearSocket();
  void SetFatal(const std::string& why);
  void SetLastError(int code, const std::string& text);
  void SleepInterruptible(int ms) const;

  std::string host_;
  uint16_t port_ = 0;
  std::string key_;
  std::string server_name_;
  RelayTransport transport_;
  Handlers handlers_;

  mutable std::mutex mu_;
  std::mutex wmu_;  // serializes writes on the control socket
  Socket* active_socket_ = nullptr;  // guarded by wmu_ (valid while AttemptConnection is active)
  std::function<void(const std::string& line)> ask_handler_;  // guarded by mu_
  std::mutex ask_cv_mu_;
  std::condition_variable ask_cv_;
  int ask_inflight_ = 0;  // callbacks currently running (guarded by ask_cv_mu_)
  std::condition_variable cv_;
  std::string session_;
  std::string token_;
  std::string fatal_error_;
  std::string last_error_;
  int last_err_code_ = 0;  // guarded by mu_
  void* socket_ = nullptr;  // SOCKET, guarded by mu_ (only used for shutdown())

  std::atomic<bool> run_{false};
  std::atomic<bool> registered_{false};
  std::atomic<bool> fatal_{false};
  std::atomic<int> join_count_{0};
  std::atomic<int> reconnect_count_{0};
  std::atomic<int> failed_attempts_{0};
  uint64_t start_ms_ = 0;  // GetTickCount64 at Start(), for elapsed_ms
  std::thread thread_;
};

}  // namespace server
}  // namespace rdp



