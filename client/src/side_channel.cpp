#include "rdp_client/side_channel.h"

#include <cstring>

#include <oleauto.h>

#include "rdp/log.h"
#include "rdp/utf.h"
#include "rdp_client/util.h"

namespace rdpc {
namespace {

constexpr wchar_t kChannelName[] = L"RDPCMD";
constexpr size_t kMaxLogField = 200;

std::string Clamp(const std::string& s, size_t maxLen) {
  if (s.size() <= maxLen) return s;
  return s.substr(0, maxLen) + "...";
}

bool IsAsciiName(const std::string& s) {
  if (s.empty() || s.size() > 64) return false;
  for (unsigned char c : s) {
    if (c < 0x20 || c > 0x7E) return false;
  }
  return true;
}

}  // namespace

SideChannel::SideChannel() = default;

SideChannel::~SideChannel() { Shutdown(); }

// ---------------------------------------------------------------- IUnknown
STDMETHODIMP SideChannel::QueryInterface(REFIID riid, void** ppv) {
  if (!ppv) return E_POINTER;
  *ppv = nullptr;
  if (riid == __uuidof(IUnknown) || riid == __uuidof(IDispatch) || riid == __uuidof(_IRDPSessionEvents)) {
    *ppv = static_cast<IDispatch*>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

STDMETHODIMP_(ULONG) SideChannel::AddRef() { return static_cast<ULONG>(++ref_); }

STDMETHODIMP_(ULONG) SideChannel::Release() {
  // Owned by MainWindow; the connection point must never delete us.
  if (ref_ > 1) --ref_;
  return static_cast<ULONG>(ref_);
}

// ---------------------------------------------------------------- IDispatch
STDMETHODIMP SideChannel::GetTypeInfoCount(UINT* count) {
  if (count) *count = 0;
  return S_OK;
}

STDMETHODIMP SideChannel::GetTypeInfo(UINT, LCID, ITypeInfo**) { return E_NOTIMPL; }

STDMETHODIMP SideChannel::GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) { return E_NOTIMPL; }

STDMETHODIMP SideChannel::Invoke(DISPID dispid, REFIID, LCID, WORD, DISPPARAMS* params, VARIANT* result,
                                 EXCEPINFO*, UINT*) {
  if (result) ::VariantInit(result);
  // KI-11: log every viewer event (dispid + payload) so the connection/auth/error
  // state is observable even when the side channel itself is unavailable.
  {
    std::string summary;
    if (params && params->cArgs > 0) {
      for (int i = static_cast<int>(params->cArgs) - 1; i >= 0; --i) {
        const VARIANT& v = params->rgvarg[i];
        if (v.vt == VT_I4) summary += " i4=" + std::to_string(v.lVal);
        else if (v.vt == VT_UI4) summary += " ui4=" + std::to_string(v.ulVal);
        else if (v.vt == VT_BSTR && v.bstrVal) summary += " bstr=" + rdp::ToUtf8(v.bstrVal);
      }
    }
    rdp::Logger::Instance().Info(
        "viewer.event",
        rdp::Fields().Add("dispid", static_cast<long long>(dispid)).Add("args", summary).str());
  }
  switch (dispid) {
    case DISPID_RDPSRAPI_EVENT_ON_VIEWER_CONNECTED:
      EmitLog("查看器事件: 已连接到被控端");
      EmitEvent(ViewerEventKind::kViewerConnected, std::string());
      break;
    case DISPID_RDPSRAPI_EVENT_ON_VIEWER_DISCONNECTED:
      EmitLog("查看器事件: 与被控端的连接已断开");
      EmitEvent(ViewerEventKind::kViewerDisconnected, std::string());
      break;
    case DISPID_RDPSRAPI_EVENT_ON_VIEWER_CONNECTFAILED: {
      std::string detail;
      if (params) {
        for (UINT i = 0; i < params->cArgs; ++i) {
          const VARIANT& v = params->rgvarg[i];
          if (v.vt == VT_BSTR && v.bstrVal) {
            detail = rdp::ToUtf8(v.bstrVal);
            break;
          }
        }
      }
      EmitLog("查看器事件: 连接失败 " + Clamp(detail, kMaxLogField));
      EmitEvent(ViewerEventKind::kViewerConnectFailed, detail);
      break;
    }
    case DISPID_RDPSRAPI_EVENT_ON_CTRLLEVEL_CHANGE_RESPONSE: {
      long level = -1;
      if (params) {
        for (UINT i = 0; i < params->cArgs; ++i) {
          const VARIANT& v = params->rgvarg[i];
          if (v.vt == VT_I4 || v.vt == VT_UI4) {
            level = static_cast<long>(v.lVal);
            break;
          }
        }
      }
      const std::string detail = "控制级别=" + std::to_string(level);
      EmitLog("查看器事件: 控制权响应（" + detail + "）");
      EmitEvent(ViewerEventKind::kControlLevelResponse, detail);
      break;
    }
    case DISPID_RDPSRAPI_EVENT_ON_VIRTUAL_CHANNEL_DATARECEIVED:
      OnChannelData(params);
      break;
    default:
      break;  // unknown events are ignored on purpose (PROTOCOL §13)
  }
  return S_OK;
}

// ---------------------------------------------------------------- lifecycle
bool SideChannel::Init(IRDPSRAPIViewer* viewer, std::string* why) {
  Shutdown();
  reason_.clear();
  if (why) why->clear();
  if (!viewer) {
    reason_ = "查看器未创建";
    if (why) *why = reason_;
    return false;
  }
  viewer_ = rdp::ComPtr<IRDPSRAPIViewer>(viewer);
  viewer_->AddRef();

  // KI-11: subscribe to the viewer events FIRST. They carry the connection /
  // authentication / error state and must not depend on the side channel being
  // available (the virtual channel is often unavailable on this platform).
  HRESULT hr = S_OK;
  {
    rdp::ComPtr<IConnectionPointContainer> container;
    hr = viewer_->QueryInterface(IID_PPV_ARGS(container.Put()));
    if (SUCCEEDED(hr) && container) {
      hr = container->FindConnectionPoint(__uuidof(_IRDPSessionEvents), connectionPoint_.Put());
      if (SUCCEEDED(hr) && connectionPoint_) {
        hr = connectionPoint_->Advise(static_cast<IDispatch*>(this), &cookie_);
        eventsOk_ = SUCCEEDED(hr) && cookie_ != 0;
      }
    }
    rdp::Logger::Instance().Info("viewer.events_subscribe",
                                 rdp::Fields().Add("ok", eventsOk_.load() ? "1" : "0")
                                     .Add("hr", FormatHr(hr))
                                     .str());
  }

  hr = viewer_->get_VirtualChannelManager(manager_.Put());
  if (FAILED(hr) || !manager_) {
    reason_ = "VirtualChannelManager 不可用: " + FormatHr(hr);
    rdp::Logger::Instance().Warn("sc.unavailable",
                                 rdp::Fields().Add("stage", "manager").Add("hr", FormatHr(hr)).str());
    if (why) *why = reason_;
    return false;
  }

  BSTR name = ::SysAllocString(kChannelName);
  if (!name) {
    reason_ = "内存不足（BSTR）";
    if (why) *why = reason_;
    return false;
  }
  hr = manager_->CreateVirtualChannel(name, CHANNEL_PRIORITY_MED, CHANNEL_FLAGS_UNCOMPRESSED, channel_.Put());
  ::SysFreeString(name);
  if (FAILED(hr) || !channel_) {
    reason_ = "创建虚拟通道 RDPCMD 失败: " + FormatHr(hr);
    rdp::Logger::Instance().Warn("sc.unavailable",
                                 rdp::Fields().Add("stage", "create_channel").Add("hr", FormatHr(hr)).str());
    if (why) *why = reason_;
    return false;
  }

  if (!eventsOk_) {
    rdp::Logger::Instance().Warn("sc.events_unavailable",
                                 rdp::Fields().Add("hr", FormatHr(hr)).Add("detail", "viewer event sink").str());
    reason_ = "虚拟通道可发送，但查看器事件不可用（收不到回包）";
  }

  available_.store(true);
  rdp::Logger::Instance().Info("sc.ready", rdp::Fields().Add("channel", "RDPCMD")
                                               .Add("events", eventsOk_ ? "1" : "0")
                                               .str());
  if (why) *why = reason_;
  return true;
}


// KI-11: event subscription without touching the virtual channel.
bool SideChannel::SubscribeEvents(IRDPSRAPIViewer* viewer, std::string* why) {
  if (why) why->clear();
  if (!viewer) {
    if (why) *why = "查看器未创建";
    return false;
  }
  if (!viewer_) {
    viewer_ = rdp::ComPtr<IRDPSRAPIViewer>(viewer);
    viewer_->AddRef();
  }
  if (eventsOk_.load()) return true;
  HRESULT hr = E_FAIL;
  rdp::ComPtr<IConnectionPointContainer> container;
  hr = viewer_->QueryInterface(IID_PPV_ARGS(container.Put()));
  if (SUCCEEDED(hr) && container) {
    hr = container->FindConnectionPoint(__uuidof(_IRDPSessionEvents), connectionPoint_.Put());
    if (SUCCEEDED(hr) && connectionPoint_) {
      hr = connectionPoint_->Advise(static_cast<IDispatch*>(this), &cookie_);
      eventsOk_ = SUCCEEDED(hr) && cookie_ != 0;
    }
  }
  rdp::Logger::Instance().Info("viewer.events_subscribe",
                               rdp::Fields().Add("ok", eventsOk_.load() ? "1" : "0").Add("hr", FormatHr(hr)).str());
  if (!eventsOk_ && why) *why = "事件订阅失败: " + FormatHr(hr);
  return eventsOk_.load();
}
void SideChannel::Shutdown() {
  if (connectionPoint_ && cookie_ != 0) {
    connectionPoint_->Unadvise(cookie_);
  }
  cookie_ = 0;
  connectionPoint_.Reset();
  channel_.Reset();
  manager_.Reset();
  viewer_.Reset();
  available_.store(false);
  eventsOk_.store(false);
}

void SideChannel::SetCallbacks(LogFn log, EventFn event) {
  std::lock_guard<std::mutex> lock(mu_);
  log_ = std::move(log);
  event_ = std::move(event);
}

void SideChannel::EmitLog(const std::string& text) {
  LogFn fn;
  {
    std::lock_guard<std::mutex> lock(mu_);
    fn = log_;
  }
  if (fn) fn(text);
}

void SideChannel::EmitEvent(ViewerEventKind kind, const std::string& detail) {
  EventFn fn;
  {
    std::lock_guard<std::mutex> lock(mu_);
    fn = event_;
  }
  if (fn) fn(kind, detail);
}

// ---------------------------------------------------------------- send
bool SideChannel::SendFrame(const rdp::sc::Message& message, std::string* err) {
  if (!available_.load() || !channel_) {
    if (err) *err = "虚拟通道不可用" + (reason_.empty() ? std::string() : (": " + reason_));
    return false;
  }
  std::string frame;
  std::string encErr;
  if (!message.Encode(&frame, &encErr)) {
    if (err) *err = "侧信道编码失败: " + encErr;
    return false;
  }
  // IRDPSRAPIVirtualChannel::SendData takes a BSTR, so binary frames travel as a
  // byte-length BSTR (SysAllocStringByteLen) exactly as the SDK expects.
  BSTR data = ::SysAllocStringByteLen(frame.data(), static_cast<UINT>(frame.size()));
  if (!data) {
    if (err) *err = "内存不足（BSTR）";
    return false;
  }
  HRESULT hr = channel_->SendData(data, 0, 0);
  ::SysFreeString(data);
  if (FAILED(hr)) {
    rdp::Logger::Instance().Error("sc.error", rdp::Fields().Add("stage", "send").Add("hr", FormatHr(hr)).str());
    if (err) *err = "SendData 失败: " + FormatHr(hr);
    return false;
  }
  rdp::Logger::Instance().Info("sc.tx", rdp::Fields().Add("type", rdp::sc::TypeName(message.type()))
                                             .Add("req", NumU(message.req_id()))
                                             .Add("bytes", NumU(frame.size()))
                                             .str());
  return true;
}

bool SideChannel::SendExec(const std::string& command, const std::vector<std::string>& args, uint32_t* reqId,
                           std::string* err) {
  if (err) err->clear();
  if (!available_.load()) {
    if (err) *err = "虚拟通道不可用" + (reason_.empty() ? std::string() : (": " + reason_));
    return false;
  }
  if (command.empty()) {
    if (err) *err = "命令为空";
    return false;
  }
  const uint32_t id = nextReq_.fetch_add(1);
  const std::string taskId = rdp::sc::Message::TaskIdFrom(id);
  rdp::sc::Message msg = rdp::sc::MakeExecRequest(id, taskId, command, args);
  if (!SendFrame(msg, err)) return false;
  if (reqId) *reqId = id;
  return true;
}

bool SideChannel::SendDownload(const std::string& url, const std::string& relativePath, uint32_t* reqId,
                               std::string* err) {
  if (err) err->clear();
  if (!available_.load()) {
    if (err) *err = "虚拟通道不可用" + (reason_.empty() ? std::string() : (": " + reason_));
    return false;
  }
  if (url.rfind("https://", 0) != 0) {
    if (err) *err = "只允许 https:// 下载地址";
    return false;
  }
  if (relativePath.empty()) {
    if (err) *err = "下载相对路径为空";
    return false;
  }
  const uint32_t id = nextReq_.fetch_add(1);
  const std::string taskId = rdp::sc::Message::TaskIdFrom(id);
  rdp::sc::Message msg = rdp::sc::MakeDownloadRequest(id, taskId, url, relativePath);
  if (!SendFrame(msg, err)) return false;
  if (reqId) *reqId = id;
  return true;
}

// ---------------------------------------------------------------- receive
void SideChannel::OnChannelData(DISPPARAMS* params) {
  std::string channelName;
  std::string bytes;
  bool haveBytes = false;

  if (params) {
    for (UINT i = 0; i < params->cArgs; ++i) {
      VARIANT& v = params->rgvarg[i];
      if (v.vt == VT_BSTR && v.bstrVal) {
        const UINT byteLen = ::SysStringByteLen(v.bstrVal);
        std::string raw(reinterpret_cast<const char*>(v.bstrVal), byteLen);
        if (!IsAsciiName(raw)) continue;  // binary payload, not the channel name
        if (channelName.empty()) {
          channelName = raw;
        } else if (!haveBytes) {
          bytes = raw;
          haveBytes = true;
        }
      } else if ((v.vt & VT_ARRAY) && (v.vt & VT_UI1) && v.parray) {
        SAFEARRAY* sa = v.parray;
        const LONG count = static_cast<LONG>(sa->rgsabound[0].cElements);
        if (count <= 0) continue;
        std::string data(static_cast<size_t>(count), '\0');
        void* raw = nullptr;
        if (SUCCEEDED(::SafeArrayAccessData(sa, &raw)) && raw) {
          std::memcpy(&data[0], raw, static_cast<size_t>(count));
          ::SafeArrayUnaccessData(sa);
          bytes.swap(data);
          haveBytes = true;
        }
      }
    }
  }

  if (!channelName.empty() && channelName != "RDPCMD") {
    EmitLog("侧信道: 忽略其他通道数据（" + Clamp(channelName, kMaxLogField) + "）");
    return;
  }
  if (!haveBytes || bytes.empty()) return;

  rdp::sc::Message msg;
  std::string err;
  if (!msg.Decode(bytes, &err)) {
    EmitLog("侧信道: 收到非法帧: " + Clamp(err, kMaxLogField));
    rdp::Logger::Instance().Warn("sc.error", rdp::Fields().Add("stage", "decode").Add("detail", err).str());
    return;
  }
  rdp::Logger::Instance().Info("sc.rx", rdp::Fields().Add("type", rdp::sc::TypeName(msg.type()))
                                             .Add("req", NumU(msg.req_id()))
                                             .Add("bytes", NumU(bytes.size()))
                                             .str());
  EmitLog("侧信道回包: " + DescribeSideChannelMessage(msg));
  EmitEvent(ViewerEventKind::kChannelData, DescribeSideChannelMessage(msg));
}

// ---------------------------------------------------------------- formatting
std::string DescribeSideChannelMessage(const rdp::sc::Message& message) {
  std::string out = std::string("type=") + rdp::sc::TypeName(message.type()) +
                    " req=" + std::to_string(message.req_id());

  std::string taskId;
  if (message.GetString(rdp::sc::Tag::kTaskId, &taskId)) out += " task=" + Clamp(taskId, 40);

  uint8_t result = 0;
  if (message.GetU8(rdp::sc::Tag::kResult, &result)) {
    out += " result=";
    out += rdp::sc::ResultName(static_cast<rdp::sc::Result>(result));
    out += "(" + std::to_string(result) + ")";
  }

  std::string text;
  if (message.GetString(rdp::sc::Tag::kMessage, &text) && !text.empty()) {
    out += " msg=" + Clamp(text, kMaxLogField);
  }

  uint32_t exitCode = 0;
  if (message.GetU32(rdp::sc::Tag::kExitCode, &exitCode)) out += " exit=" + std::to_string(exitCode);

  std::string stdoutText;
  if (message.GetString(rdp::sc::Tag::kStdout, &stdoutText) && !stdoutText.empty()) {
    out += " stdout=\"" + Clamp(stdoutText, kMaxLogField) + "\"";
  }
  std::string stderrText;
  if (message.GetString(rdp::sc::Tag::kStderr, &stderrText) && !stderrText.empty()) {
    out += " stderr=\"" + Clamp(stderrText, kMaxLogField) + "\"";
  }

  uint64_t size = 0;
  if (message.GetU64(rdp::sc::Tag::kSize, &size)) out += " size=" + std::to_string(size);

  std::string url;
  if (message.GetString(rdp::sc::Tag::kUrl, &url) && !url.empty()) out += " url=" + Clamp(url, kMaxLogField);

  return out;
}

}  // namespace rdpc



