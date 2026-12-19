#include "sharing.h"

#include <rdpencomapi.h>

#include <ocidl.h>

#include <cstdio>
#include <string>

#include "rdp/log.h"
#include "rdp/utf.h"

namespace rdp {
namespace server {
namespace {

std::string HrText(HRESULT hr) {
  char buf[64] = {};
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "hr=0x%08lX(%s)", static_cast<unsigned long>(hr),
              HResultName(hr));
  return std::string(buf);
}

int VariantToInt(const VARIANT& v, int dflt) {
  switch (v.vt) {
    case VT_I1: return v.cVal;
    case VT_UI1: return v.bVal;
    case VT_I2: return v.iVal;
    case VT_UI2: return v.uiVal;
    case VT_I4: return v.lVal;
    case VT_UI4: return static_cast<int>(v.ulVal);
    case VT_INT: return v.intVal;
    case VT_UINT: return static_cast<int>(v.uintVal);
    case VT_BOOL: return v.boolVal ? 1 : 0;
    default: return dflt;
  }
}

}  // namespace

// ---------------------------------------------------------------- event sink
class SharingManager::Sink : public IDispatch {
 public:
  explicit Sink(SharingManager* owner) : owner_(owner) {}

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == IID_IUnknown || riid == IID_IDispatch || riid == __uuidof(_IRDPSessionEvents)) {
      *ppv = static_cast<IDispatch*>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override {
    return static_cast<ULONG>(::InterlockedIncrement(reinterpret_cast<volatile LONG*>(&ref_)));
  }
  ULONG STDMETHODCALLTYPE Release() override {
    LONG n = ::InterlockedDecrement(reinterpret_cast<volatile LONG*>(&ref_));
    if (n == 0) delete this;
    return static_cast<ULONG>(n);
  }

  // IDispatch (events arrive as DISPIDs; type info is not needed)
  HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* pctinfo) override {
    if (!pctinfo) return E_POINTER;
    *pctinfo = 0;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo** pptinfo) override {
    if (pptinfo) *pptinfo = nullptr;
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE Invoke(DISPID disp_id, REFIID, LCID, WORD, DISPPARAMS* params,
                                   VARIANT*, EXCEPINFO*, UINT*) override;

 private:
  static IDispatch* ArgDispatch(DISPPARAMS* p, UINT i) {
    if (!p || p->cArgs <= i) return nullptr;
    VARIANT& v = p->rgvarg[i];
    return v.vt == VT_DISPATCH ? v.pdispVal : nullptr;
  }
  static IUnknown* ArgUnknown(DISPPARAMS* p, UINT i) {
    if (!p || p->cArgs <= i) return nullptr;
    VARIANT& v = p->rgvarg[i];
    if (v.vt == VT_UNKNOWN) return v.punkVal;
    if (v.vt == VT_DISPATCH) return v.pdispVal;
    return nullptr;
  }
  static std::string ArgBstrBytes(DISPPARAMS* p, UINT i) {
    if (!p || p->cArgs <= i) return std::string();
    VARIANT& v = p->rgvarg[i];
    if (v.vt != VT_BSTR || !v.bstrVal) return std::string();
    // Virtual-channel payloads are binary frames transported inside a BSTR built with
    // SysAllocStringByteLen: SysStringByteLen (not SysStringLen) is the exact byte count.
    const UINT bytes = ::SysStringByteLen(v.bstrVal);
    return std::string(reinterpret_cast<const char*>(v.bstrVal), bytes);
  }
  static std::string ArgBstrText(DISPPARAMS* p, UINT i) {
    if (!p || p->cArgs <= i) return std::string();
    VARIANT& v = p->rgvarg[i];
    if (v.vt != VT_BSTR || !v.bstrVal) return std::string();
    return ToUtf8(std::wstring(v.bstrVal, ::SysStringLen(v.bstrVal)));
  }
  static int ArgInt(DISPPARAMS* p, UINT i, int dflt) {
    if (!p || p->cArgs <= i) return dflt;
    return VariantToInt(p->rgvarg[i], dflt);
  }

  void DescribeAttendee(IUnknown* obj, long* id, std::string* name, int* level);

  LONG ref_ = 1;
  SharingManager* owner_ = nullptr;
};

void SharingManager::Sink::DescribeAttendee(IUnknown* obj, long* id, std::string* name,
                                            int* level) {
  if (id) *id = 0;
  if (name) name->clear();
  if (level) *level = 0;
  if (!obj) return;
  IRDPSRAPIAttendee* attendee = nullptr;
  if (FAILED(obj->QueryInterface(__uuidof(IRDPSRAPIAttendee), reinterpret_cast<void**>(&attendee))) ||
      !attendee) {
    return;
  }
  long aid = 0;
  if (SUCCEEDED(attendee->get_Id(&aid))) {
    if (id) *id = aid;
  }
  BSTR remote = nullptr;
  if (SUCCEEDED(attendee->get_RemoteName(&remote)) && remote) {
    if (name) *name = ToUtf8(std::wstring(remote, ::SysStringLen(remote)));
    ::SysFreeString(remote);
  }
  CTRL_LEVEL cl = CTRL_LEVEL_INVALID;
  if (SUCCEEDED(attendee->get_ControlLevel(&cl))) {
    if (level) *level = static_cast<int>(cl);
  }
  attendee->Release();
}

HRESULT STDMETHODCALLTYPE SharingManager::Sink::Invoke(DISPID disp_id, REFIID, LCID, WORD,
                                                       DISPPARAMS* params, VARIANT*, EXCEPINFO*,
                                                       UINT*) {
  if (!owner_) return S_OK;
  switch (disp_id) {
    case DISPID_RDPSRAPI_EVENT_ON_ATTENDEE_CONNECTED: {  // 301
      long id = 0;
      std::string name;
      int level = 0;
      DescribeAttendee(ArgUnknown(params, 0), &id, &name, &level);
      if (owner_->handlers_.attendee_connected) owner_->handlers_.attendee_connected(id, name, level);
      break;
    }
    case DISPID_RDPSRAPI_EVENT_ON_ATTENDEE_DISCONNECTED: {  // 302
      IDispatch* info = ArgDispatch(params, 0);
      long id = 0;
      if (info) {
        IRDPSRAPIAttendeeDisconnectInfo* di = nullptr;
        if (SUCCEEDED(info->QueryInterface(__uuidof(IRDPSRAPIAttendeeDisconnectInfo),
                                           reinterpret_cast<void**>(&di))) &&
            di) {
          IRDPSRAPIAttendee* attendee = nullptr;
          if (SUCCEEDED(di->get_Attendee(&attendee)) && attendee) {
            long aid = 0;
            if (SUCCEEDED(attendee->get_Id(&aid))) id = aid;
            attendee->Release();
          }
          di->Release();
        }
      }
      if (owner_->handlers_.attendee_disconnected) owner_->handlers_.attendee_disconnected(id);
      break;
    }
    case DISPID_RDPSRAPI_EVENT_ON_ATTENDEE_UPDATE: {  // 303
      long id = 0;
      std::string name;
      int level = 0;
      DescribeAttendee(ArgUnknown(params, 0), &id, &name, &level);
      if (owner_->handlers_.attendee_updated) owner_->handlers_.attendee_updated(id, level);
      break;
    }
    case DISPID_RDPSRAPI_EVENT_ON_ERROR: {  // 304
      int code = ArgInt(params, 0, 0);
      std::string msg = ArgBstrText(params, 0);
      if (owner_->handlers_.error) owner_->handlers_.error(code, msg);
      break;
    }
    case DISPID_RDPSRAPI_EVENT_ON_CTRLLEVEL_CHANGE_REQUEST: {  // 309
      // DISPPARAMS order is reversed: [0] = RequestedLevel, [1] = pAttendee.
      long id = 0;
      std::string name;
      int level = 0;
      DescribeAttendee(ArgUnknown(params, 1), &id, &name, &level);
      const int requested = ArgInt(params, 0, 0);
      if (owner_->handlers_.control_requested) owner_->handlers_.control_requested(id, requested);
      break;
    }
    case DISPID_RDPSRAPI_EVENT_ON_VIRTUAL_CHANNEL_JOIN: {  // 312 OnChannelBound
      const long attendee_id = ArgInt(params, 0, 0);
      if (owner_->handlers_.channel_bound) owner_->handlers_.channel_bound(attendee_id);
      break;
    }
    case DISPID_RDPSRAPI_EVENT_ON_VIRTUAL_CHANNEL_DATARECEIVED: {  // 314
      // [0] = bstrData, [1] = lAttendeeId, [2] = pChannel
      const std::string data = ArgBstrBytes(params, 0);
      const long attendee_id = ArgInt(params, 1, 0);
      if (owner_->handlers_.channel_data) owner_->handlers_.channel_data("RDPCMD", data, attendee_id);
      break;
    }
    default:
      break;  // unrelated events are ignored
  }
  return S_OK;
}

// ---------------------------------------------------------------- SharingManager
SharingManager::SharingManager() = default;

SharingManager::~SharingManager() { Reset(); }

void SharingManager::SetHandlers(Handlers handlers) { handlers_ = std::move(handlers); }

bool SharingManager::Create(std::string* err) {
  Reset();
  CLSID clsid{};
  HRESULT hr = ::CLSIDFromProgID(L"Rdpcomapi.RDPSession", &clsid);
  if (FAILED(hr)) {
    if (err) *err = "CLSIDFromProgID(Rdpcomapi.RDPSession) failed " + HrText(hr);
    Logger::Instance().Error("sharing.create", Fields().AddHr("hr", hr).Add("step", "clsid").str());
    return false;
  }
  hr = ::CoCreateInstance(clsid, nullptr, CLSCTX_ALL, __uuidof(IRDPSRAPISharingSession),
                          reinterpret_cast<void**>(&session_));
  if (FAILED(hr) || !session_) {
    if (err) *err = "CoCreateInstance(IRDPSRAPISharingSession) failed " + HrText(hr);
    Logger::Instance().Error("sharing.create", Fields().AddHr("hr", hr).Add("step", "cocreate").str());
    return false;
  }
  Logger::Instance().Info("sharing.create", Fields().AddHr("hr", hr).str());

  // Event sink is mandatory: attendee policy and virtual channel depend on it.
  hr = session_->QueryInterface(__uuidof(IConnectionPointContainer), reinterpret_cast<void**>(&cpc_));
  if (FAILED(hr) || !cpc_) {
    if (err) *err = "session has no IConnectionPointContainer " + HrText(hr);
    Logger::Instance().Error("sharing.events",
                             Fields().AddHr("hr", hr).Add("step", "cpc").str());
    return false;
  }
  hr = cpc_->FindConnectionPoint(__uuidof(_IRDPSessionEvents), &cp_);
  if (FAILED(hr) || !cp_) {
    if (err) *err = "FindConnectionPoint(_IRDPSessionEvents) failed " + HrText(hr);
    Logger::Instance().Error("sharing.events", Fields().AddHr("hr", hr).Add("step", "findcp").str());
    return false;
  }
  sink_ = new Sink(this);  // ref 1 owned by SharingManager
  hr = cp_->Advise(static_cast<IDispatch*>(sink_), &advise_cookie_);
  if (FAILED(hr)) {
    if (err) *err = "IConnectionPoint::Advise failed " + HrText(hr);
    Logger::Instance().Error("sharing.events", Fields().AddHr("hr", hr).Add("step", "advise").str());
    sink_->Release();
    sink_ = nullptr;
    return false;
  }
  advised_ = true;
  Logger::Instance().Info("sharing.events", Fields().Add("advised", 1LL).str());
  return true;
}

bool SharingManager::Open(std::string* err) {
  if (!session_) {
    if (err) *err = "sharing session not created";
    return false;
  }
  // FrameCaptureIntervalInMs MUST be set BEFORE Open() (otherwise E_INVALIDARG).
  // 16ms (~60 FPS) cuts capture latency from default 33-100ms down to 16ms.
  {
    IRDPSRAPISessionProperties* props = nullptr;
    if (SUCCEEDED(session_->get_Properties(&props)) && props) {
      BSTR propName = ::SysAllocString(L"FrameCaptureIntervalInMs");
      if (propName) {
        VARIANT val;
        ::VariantInit(&val);
        val.vt = VT_I4;
        val.lVal = 16;
        const HRESULT fhr = props->put_Property(propName, val);
        ::SysFreeString(propName);
        Logger::Instance().Info("sharing.capture_interval",
                                Fields().Add("ms", 16LL).AddHr("hr", fhr).str());
      }
      props->Release();
    }
  }
  const HRESULT hr = session_->Open();
  Logger::Instance().Info("sharing.open", Fields().AddHr("hr", hr).str());
  if (FAILED(hr)) {
    if (err) *err = "IRDPSRAPISharingSession::Open failed " + HrText(hr);
    return false;
  }
  open_ = true;
  return true;
}

bool SharingManager::CreateInvitation(int attendee_limit, const std::string& auth_group,
                                      std::string* invitation, std::string* err) {
  if (!session_ || !open_) {
    if (err) *err = "sharing session is not open";
    return false;
  }
  HRESULT hr = session_->get_Invitations(&invitations_);
  if (FAILED(hr) || !invitations_) {
    if (err) *err = "get_Invitations failed " + HrText(hr);
    Logger::Instance().Error("sharing.invite", Fields().AddHr("hr", hr).Add("step", "manager").str());
    return false;
  }
  const std::wstring wideGroup = ToWide(auth_group);
  BSTR auth = ::SysAllocString(wideGroup.c_str());
  BSTR group = ::SysAllocString(L"");
  BSTR pwd = ::SysAllocString(L"");  // invitation itself is the bearer secret
  hr = invitations_->CreateInvitation(auth, group, pwd, static_cast<long>(attendee_limit),
                                      &invitation_);
  ::SysFreeString(auth);
  ::SysFreeString(group);
  ::SysFreeString(pwd);
  if (FAILED(hr) || !invitation_) {
    if (err) *err = "CreateInvitation failed " + HrText(hr);
    Logger::Instance().Error("sharing.invite",
                             Fields().AddHr("hr", hr).Add("step", "create").str());
    return false;
  }
  BSTR conn = nullptr;
  hr = invitation_->get_ConnectionString(&conn);
  if (FAILED(hr) || !conn) {
    if (err) *err = "get_ConnectionString failed " + HrText(hr);
    Logger::Instance().Error("sharing.invite", Fields().AddHr("hr", hr).Add("step", "connstr").str());
    return false;
  }
  // BSTR is UTF-16; the wire payload is UTF-8 without BOM (PROTOCOL 搂6 v1.0.3).
  invitation_text_ = ToUtf8(std::wstring(conn, ::SysStringLen(conn)));
  ::SysFreeString(conn);
  if (invitation_text_.empty()) {
    if (err) *err = "invitation connection string is empty";
    return false;
  }
  if (invitation) *invitation = invitation_text_;
  Logger::Instance().Info("sharing.invite",
                          Fields()
                              .Add("limit", static_cast<long long>(attendee_limit))
                              .Add("group", auth_group)
                              .Add("inviteLen", static_cast<unsigned long long>(invitation_text_.size()))
                              .Add("inviteSha8", Sha8(invitation_text_))
                              .str());
  return true;
}

bool SharingManager::ApplyDesktopSharing(int width, int height, int color_depth,
                                         DesktopConfigResult* out, std::string* err) {
  if (!session_ || !open_) {
    if (err) *err = "sharing session is not open";
    return false;
  }
  DesktopConfigResult r;
  r.screen_width = width > 0 ? width : ::GetSystemMetrics(SM_CXSCREEN);
  r.screen_height = height > 0 ? height : ::GetSystemMetrics(SM_CYSCREEN);
  if (r.screen_width <= 0) r.screen_width = 1920;
  if (r.screen_height <= 0) r.screen_height = 1080;
  r.requested_color_depth = color_depth;

  // Every HRESULT is recorded: none of these knobs may fail silently.
  r.color_depth_get_hr = session_->get_ColorDepth(&r.color_depth_before);
  r.color_depth_set_hr = session_->put_ColorDepth(static_cast<long>(color_depth));
  r.color_depth_after_hr = session_->get_ColorDepth(&r.color_depth_after);

  r.rect_before_hr = session_->GetDesktopSharedRect(&r.rect_before[0], &r.rect_before[1],
                                                    &r.rect_before[2], &r.rect_before[3]);
  r.rect_set_hr = session_->SetDesktopSharedRect(0, 0, static_cast<long>(r.screen_width),
                                                 static_cast<long>(r.screen_height));
  r.rect_after_hr = session_->GetDesktopSharedRect(&r.rect_after[0], &r.rect_after[1],
                                                   &r.rect_after[2], &r.rect_after[3]);

  IRDPSRAPIApplicationFilter* filter = nullptr;
  r.app_filter_hr = session_->get_ApplicationFilter(&filter);
  if (SUCCEEDED(r.app_filter_hr) && filter) {
    r.app_filter_available = true;
    VARIANT_BOOL enabled = VARIANT_FALSE;
    r.app_filter_enabled_hr = filter->get_Enabled(&enabled);
    r.app_filter_enabled = (enabled == VARIANT_TRUE);
    filter->Release();
  } else if (filter) {
    filter->Release();
  }

  auto rectText = [](const long* v) {
    return std::to_string(v[0]) + "," + std::to_string(v[1]) + "," + std::to_string(v[2]) + "," +
           std::to_string(v[3]);
  };
  Logger::Instance().Info(
      "sharing.desktop",
      Fields()
          .Add("screen", std::to_string(r.screen_width) + "x" + std::to_string(r.screen_height))
          .Add("reqDepth", static_cast<long long>(color_depth))
          .Add("depthBefore", static_cast<long long>(r.color_depth_before))
          .AddHr("depthGetHr", r.color_depth_get_hr)
          .AddHr("depthSetHr", r.color_depth_set_hr)
          .Add("depthAfter", static_cast<long long>(r.color_depth_after))
          .AddHr("depthAfterHr", r.color_depth_after_hr)
          .Add("rectBefore", rectText(r.rect_before))
          .AddHr("rectBeforeHr", r.rect_before_hr)
          .AddHr("rectSetHr", r.rect_set_hr)
          .Add("rectAfter", rectText(r.rect_after))
          .AddHr("rectAfterHr", r.rect_after_hr)
          .AddHr("appFilterHr", r.app_filter_hr)
          .Add("appFilter",
               r.app_filter_available ? (r.app_filter_enabled ? "enabled" : "disabled")
                                      : "unavailable")
          .AddHr("appFilterEnabledHr", r.app_filter_enabled_hr)
          .str());
  if (out) *out = r;
  return true;
}

bool SharingManager::EnsureVirtualChannel(std::string* err) {
  if (channel_) return true;
  if (!session_) {
    vc_error_ = "sharing session not created";
    if (err) *err = vc_error_;
    return false;
  }
  HRESULT hr = session_->get_VirtualChannelManager(&vc_manager_);
  if (FAILED(hr) || !vc_manager_) {
    vc_error_ = "get_VirtualChannelManager failed " + HrText(hr);
    if (err) *err = vc_error_;
    Logger::Instance().Warn("vc.unavailable", Fields().AddHr("hr", hr).Add("step", "manager").str());
    return false;
  }
  BSTR name = ::SysAllocString(L"RDPCMD");
  // Measured on Windows 11 26200: CreateVirtualChannel succeeds BEFORE Open() and can
  // return E_UNEXPECTED (0x8000FFFF) right after Open(); callers therefore try both.
  for (int attempt = 1; attempt <= 3; ++attempt) {
    hr = vc_manager_->CreateVirtualChannel(name, CHANNEL_PRIORITY_MED, CHANNEL_FLAGS_UNCOMPRESSED,
                                           &channel_);
    Logger::Instance().Debug(
        "vc.create_attempt",
        Fields().AddHr("hr", hr).Add("attempt", static_cast<long long>(attempt)).Add("name", "RDPCMD").str());
    if (SUCCEEDED(hr) && channel_) break;
    if (attempt < 3) ::Sleep(100);
  }
  ::SysFreeString(name);
  if (FAILED(hr) || !channel_) {
    vc_error_ = "CreateVirtualChannel(RDPCMD) failed " + HrText(hr);
    if (err) *err = vc_error_;
    Logger::Instance().Warn("vc.unavailable", Fields().AddHr("hr", hr).Add("step", "create").str());
    return false;
  }
  Logger::Instance().Info("vc.create", Fields().AddHr("hr", hr).Add("name", "RDPCMD").str());
  return true;
}

bool SharingManager::ActivateVirtualChannel(std::string* err) {
  if (!channel_) {
    if (err) *err = vc_error_.empty() ? "virtual channel unavailable" : vc_error_;
    return false;
  }
  Logger::Instance().Info("vc.created", Fields().Add("name", "RDPCMD").str());
  // Access is granted per attendee when DISPID 312 (OnChannelBound) fires: on this
  // platform SetAccess(CONST_ATTENDEE_ID_EVERYONE, ...) returns E_INVALIDARG.
  return true;
}

bool SharingManager::GrantChannelAccess(long attendee_id, std::string* err) {
  if (!channel_) {
    if (err) *err = "virtual channel unavailable";
    return false;
  }
  const HRESULT hr = channel_->SetAccess(attendee_id, CHANNEL_ACCESS_ENUM_SENDRECEIVE);
  Logger::Instance().Info("vc.access",
                          Fields().Add("attendee", static_cast<long long>(attendee_id))
                              .AddHr("hr", hr)
                              .str());
  if (FAILED(hr)) {
    if (err) *err = "SetAccess(" + std::to_string(attendee_id) + ") failed " + HrText(hr);
    return false;
  }
  return true;
}

bool SharingManager::SendVirtualChannel(const std::string& bytes, long attendee_id,
                                        std::string* err) {
  if (!channel_) {
    if (err) *err = "virtual channel unavailable";
    return false;
  }
  if (bytes.empty() || bytes.size() > 4096) {
    if (err) *err = "virtual channel frame size out of range";
    return false;
  }
  // Binary payload: SysAllocStringByteLen preserves embedded NULs, SysStringLen recovers
  // the exact byte count on the receiving side.
  BSTR data = ::SysAllocStringByteLen(bytes.data(), static_cast<UINT>(bytes.size()));
  if (!data) {
    if (err) *err = "SysAllocStringByteLen failed";
    return false;
  }
  const HRESULT hr = channel_->SendData(data, attendee_id, 0);
  ::SysFreeString(data);
  if (FAILED(hr)) {
    if (err) *err = "SendData failed " + HrText(hr);
    return false;
  }
  return true;
}

bool SharingManager::EnsureAttendeeManager(std::string* err) {
  if (attendees_) return true;
  if (!session_) {
    if (err) *err = "sharing session not created";
    return false;
  }
  HRESULT hr = session_->get_Attendees(&attendees_);
  if (FAILED(hr) || !attendees_) {
    if (err) *err = "get_Attendees failed " + HrText(hr);
    return false;
  }
  return true;
}

bool SharingManager::EnumerateAttendees(std::vector<AttendeeInfo>* out, std::string* err) {
  if (!out) return false;
  out->clear();
  if (!EnsureAttendeeManager(err)) return false;
  IUnknown* raw = nullptr;
  HRESULT hr = attendees_->get__NewEnum(&raw);
  if (FAILED(hr) || !raw) {
    if (err) *err = "AttendeeManager::get__NewEnum failed " + HrText(hr);
    return false;
  }
  IEnumUnknown* en = nullptr;
  hr = raw->QueryInterface(__uuidof(IEnumUnknown), reinterpret_cast<void**>(&en));
  raw->Release();
  if (FAILED(hr) || !en) {
    if (err) *err = "attendee enumerator is not IEnumUnknown " + HrText(hr);
    return false;
  }
  for (;;) {
    IUnknown* item = nullptr;
    ULONG fetched = 0;
    hr = en->Next(1, &item, &fetched);
    if (hr != S_OK || fetched != 1 || !item) break;
    IRDPSRAPIAttendee* attendee = nullptr;
    if (SUCCEEDED(item->QueryInterface(__uuidof(IRDPSRAPIAttendee),
                                       reinterpret_cast<void**>(&attendee))) &&
        attendee) {
      AttendeeInfo info;
      long id = 0;
      if (SUCCEEDED(attendee->get_Id(&id))) info.id = id;
      BSTR remote = nullptr;
      if (SUCCEEDED(attendee->get_RemoteName(&remote)) && remote) {
        info.name = ToUtf8(std::wstring(remote, ::SysStringLen(remote)));
        ::SysFreeString(remote);
      }
      CTRL_LEVEL cl = CTRL_LEVEL_INVALID;
      if (SUCCEEDED(attendee->get_ControlLevel(&cl))) info.control_level = static_cast<int>(cl);
      attendee->Release();
      out->push_back(std::move(info));
    }
    item->Release();
  }
  en->Release();
  return true;
}

bool SharingManager::GetAttendee(long id, IRDPSRAPIAttendee** out, std::string* err) {
  if (out) *out = nullptr;
  if (!EnsureAttendeeManager(err)) return false;
  IRDPSRAPIAttendee* attendee = nullptr;
  const HRESULT hr = attendees_->get_Item(id, &attendee);
  if (FAILED(hr) || !attendee) {
    if (err) *err = "AttendeeManager::get_Item(" + std::to_string(id) + ") failed " + HrText(hr);
    return false;
  }
  if (out) *out = attendee;
  return true;
}

bool SharingManager::SetControlLevel(long attendee_id, int level, std::string* err) {
  IRDPSRAPIAttendee* attendee = nullptr;
  if (!GetAttendee(attendee_id, &attendee, err)) return false;
  const HRESULT hr = attendee->put_ControlLevel(static_cast<CTRL_LEVEL>(level));
  attendee->Release();
  if (FAILED(hr)) {
    if (err) *err = "put_ControlLevel(" + std::to_string(attendee_id) + ") failed " + HrText(hr);
    return false;
  }
  return true;
}

bool SharingManager::TerminateAttendee(long attendee_id, std::string* err) {
  IRDPSRAPIAttendee* attendee = nullptr;
  if (!GetAttendee(attendee_id, &attendee, err)) return false;
  const HRESULT hr = attendee->TerminateConnection();
  attendee->Release();
  if (FAILED(hr)) {
    if (err) *err = "TerminateConnection(" + std::to_string(attendee_id) + ") failed " + HrText(hr);
    return false;
  }
  return true;
}

int SharingManager::DisconnectAllAttendees(std::string* err) {
  std::vector<AttendeeInfo> list;
  if (!EnumerateAttendees(&list, err)) return 0;
  int kicked = 0;
  for (const auto& a : list) {
    std::string terr;
    if (TerminateAttendee(a.id, &terr)) ++kicked;
  }
  return kicked;
}

void SharingManager::Close() {
  if (session_ && open_) {
    const HRESULT hr = session_->Close();
    Logger::Instance().Info("sharing.close", Fields().AddHr("hr", hr).str());
    open_ = false;
  }
}

void SharingManager::Reset() {
  if (advised_ && cp_) {
    const HRESULT hr = cp_->Unadvise(advise_cookie_);
    Logger::Instance().Debug("sharing.events", Fields().AddHr("hr", hr).Add("step", "unadvise").str());
    advised_ = false;
    advise_cookie_ = 0;
  }
  if (cp_) { cp_->Release(); cp_ = nullptr; }
  if (cpc_) { cpc_->Release(); cpc_ = nullptr; }
  if (channel_) {
    channel_->Release();
    channel_ = nullptr;
  }
  if (vc_manager_) {
    vc_manager_->Release();
    vc_manager_ = nullptr;
  }
  if (attendees_) {
    attendees_->Release();
    attendees_ = nullptr;
  }
  if (invitation_) {
    invitation_->Release();
    invitation_ = nullptr;
  }
  if (invitations_) {
    invitations_->Release();
    invitations_ = nullptr;
  }
  if (session_) {
    if (open_) {
      const HRESULT hr = session_->Close();
      Logger::Instance().Debug("sharing.close", Fields().AddHr("hr", hr).Add("step", "reset").str());
      open_ = false;
    }
    session_->Release();
    session_ = nullptr;
  }
  if (sink_) {
    sink_->Release();  // unadvise already released the COM reference
    sink_ = nullptr;
  }
  invitation_text_.clear();
  vc_error_.clear();
}

}  // namespace server
}  // namespace rdp





