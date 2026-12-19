// client/include/rdp_client/side_channel.h — RDP virtual channel side channel (client side).
//
// API_CONTRACTS.md §6 + §9, PROTOCOL.md §8:
//   * obtain IRDPSRAPIVirtualChannelManager from IRDPSRAPIViewer
//   * CreateVirtualChannel("RDPCMD", ...) and send EXEC_REQ / DOWNLOAD_REQ frames
//     built by rdp::sc (never hand-rolled framing, never inside the RDP byte stream)
//   * listen for *_RESP frames through the viewer event connection point and
//     surface them in the UI log
//
// When the channel or the event connection point is unavailable this module
// reports it explicitly (available()==false + reason) instead of pretending the
// feature works: the UI disables the command/download buttons.
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include <oaidl.h>
#include <rdpencomapi.h>

#include "rdp/sidechannel.h"
#include "rdp/win32.h"

namespace rdpc {

// Viewer events we surface to the UI (DISPIDs from rdpencomapi.h).
enum class ViewerEventKind {
  kViewerConnected = 0,   // 305
  kViewerDisconnected,    // 306
  kViewerConnectFailed,   // 308
  kControlLevelResponse,  // 338
  kChannelData,           // 314
};

class SideChannel : public IDispatch {
 public:
  SideChannel();
  ~SideChannel();

  SideChannel(const SideChannel&) = delete;
  SideChannel& operator=(const SideChannel&) = delete;

  // Must run on the viewer's STA thread (UI thread). Advises the viewer event
  // sink and creates the "RDPCMD" channel. Never throws.
  bool Init(IRDPSRAPIViewer* viewer, std::string* why);
  // KI-11: subscribe to _IRDPSessionEvents only. Safe before Connect (unlike Init,
  // which creates the virtual channel and resets the RDP session when done pre-Connect).
  bool SubscribeEvents(IRDPSRAPIViewer* viewer, std::string* why);

  // Releases the channel and the event connection. Idempotent, must run before
  // the viewer is released / OleUninitialize().
  void Shutdown();

  bool available() const { return available_.load(); }
  bool events_ok() const { return eventsOk_.load(); }
  const std::string& unavailable_reason() const { return reason_; }

  // Sends one EXEC_REQ. `reqId` receives the generated request id.
  bool SendExec(const std::string& command, const std::vector<std::string>& args, uint32_t* reqId, std::string* err);
  // Sends one DOWNLOAD_REQ (https URL + relative path).
  bool SendDownload(const std::string& url, const std::string& relativePath, uint32_t* reqId, std::string* err);

  // UI hooks (called on the thread that advises = UI thread).
  using LogFn = std::function<void(const std::string& text)>;
  using EventFn = std::function<void(ViewerEventKind kind, const std::string& detail)>;
  void SetCallbacks(LogFn log, EventFn event);

  // ---- IDispatch ----------------------------------------------------------
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
  STDMETHODIMP_(ULONG) AddRef() override;
  STDMETHODIMP_(ULONG) Release() override;
  STDMETHODIMP GetTypeInfoCount(UINT* count) override;
  STDMETHODIMP GetTypeInfo(UINT index, LCID lcid, ITypeInfo** info) override;
  STDMETHODIMP GetIDsOfNames(REFIID riid, LPOLESTR* names, UINT count, LCID lcid, DISPID* ids) override;
  STDMETHODIMP Invoke(DISPID dispid, REFIID riid, LCID lcid, WORD flags, DISPPARAMS* params, VARIANT* result,
                      EXCEPINFO* excep, UINT* argErr) override;

 private:
  bool SendFrame(const rdp::sc::Message& message, std::string* err);
  void OnViewerEvent(DISPID dispid, DISPPARAMS* params);
  void OnChannelData(DISPPARAMS* params);
  void EmitLog(const std::string& text);
  void EmitEvent(ViewerEventKind kind, const std::string& detail);

  LONG ref_ = 1;  // clamped: the connection point must not delete us

  rdp::ComPtr<IRDPSRAPIViewer> viewer_;
  rdp::ComPtr<IRDPSRAPIVirtualChannelManager> manager_;
  rdp::ComPtr<IRDPSRAPIVirtualChannel> channel_;
  rdp::ComPtr<IConnectionPoint> connectionPoint_;
  DWORD cookie_ = 0;

  std::atomic<bool> available_{false};
  std::atomic<bool> eventsOk_{false};
  std::atomic<uint32_t> nextReq_{1};
  std::string reason_;

  std::mutex mu_;
  LogFn log_;
  EventFn event_;
};

// Human readable one-liners for a decoded side-channel frame (used by the UI).
std::string DescribeSideChannelMessage(const rdp::sc::Message& message);

}  // namespace rdpc

