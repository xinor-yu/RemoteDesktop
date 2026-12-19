#include "rdp_client/viewer_host.h"

#include <algorithm>
#include <commctrl.h>
#include <ole2.h>

#include "rdp/log.h"
#include "rdp/utf.h"
#include "rdp_client/util.h"

namespace rdpc {
namespace {

constexpr wchar_t kProgId[] = L"Rdpvcomapi.RDPViewer";

// The ProgID is the documented entry point (API_CONTRACTS §3.2); the SDK class
// id is only a fallback when the ProgID is missing from the registry.
HRESULT ResolveViewerClsid(CLSID* clsid) {
  HRESULT hr = ::CLSIDFromProgID(kProgId, clsid);
  if (SUCCEEDED(hr)) return hr;
  *clsid = __uuidof(RDPViewer);
  return S_OK;
}

// The remote pointer is rendered by the RDP ActiveX control through its pointer
// channel, which replaces the local cursor shape exactly like mstsc does. Forcing
// SetCursor(nullptr) on every WM_MOUSEMOVE fought that path and made the pointer
// blink (hidden by us, restored by the control, hidden again on the next move).
// The cursor subclass was therefore removed: the control owns the pointer.

}  // namespace

class ViewerHost::EventSink : public IDispatch {
 public:
  explicit EventSink(ViewerHost* owner) : owner_(owner) {}

  void Detach() { owner_ = nullptr; }

  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDispatch) || riid == __uuidof(_IRDPSessionEvents)) {
      *ppv = static_cast<IDispatch*>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(::InterlockedIncrement(&ref_)); }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG r = static_cast<ULONG>(::InterlockedDecrement(&ref_));
    if (r == 0) delete this;
    return r;
  }

  STDMETHODIMP GetTypeInfoCount(UINT* pctinfo) override {
    if (pctinfo) *pctinfo = 0;
    return S_OK;
  }
  STDMETHODIMP GetTypeInfo(UINT, LCID, ITypeInfo**) override { return E_NOTIMPL; }
  STDMETHODIMP GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override { return E_NOTIMPL; }

  STDMETHODIMP Invoke(DISPID dispid, REFIID, LCID, WORD, DISPPARAMS* params, VARIANT* result,
                      EXCEPINFO*, UINT*) override {
    if (result) ::VariantInit(result);
    if (!owner_) return S_OK;
    switch (dispid) {
      case 325: {  // OnSharedDesktopSettingsChanged(width, height, colorDepth)
        // Parameters in reverse order: [2]=width, [1]=height, [0]=colorDepth
        if (params && params->cArgs >= 3) {
          const int w = VariantToInt(params->rgvarg[params->cArgs - 1]);
          const int h = VariantToInt(params->rgvarg[params->cArgs - 2]);
          if (w > 0 && h > 0) owner_->OnDesktopSettingsChanged(w, h);
        }
        break;
      }
      case DISPID_RDPSRAPI_EVENT_ON_CTRLLEVEL_CHANGE_RESPONSE: {
        // _IRDPSessionEvents::OnControlLevelChangeResponse(pAttendee, RequestedLevel, ReasonCode)
        // IDispatch rgvarg is in REVERSE order:
        //   rgvarg[0] = ReasonCode (0 = success), rgvarg[1] = RequestedLevel (3 = INTERACTIVE).
        long level = -1;
        long reason = 0;
        if (params && params->cArgs >= 2) {
          reason = VariantToInt(params->rgvarg[0]);
          level = VariantToInt(params->rgvarg[1]);
        } else if (params && params->cArgs == 1) {
          level = VariantToInt(params->rgvarg[0]);
        }
        rdp::Logger::Instance().Info("viewer.ctrl_response",
                                     rdp::Fields().Add("level", static_cast<long long>(level))
                                         .Add("reason", static_cast<long long>(reason)).str());
        if (reason == 0 && level >= 0) {
          owner_->OnControlLevelChanged(level);
        }
        break;
      }
      case DISPID_RDPSRAPI_EVENT_ON_VIEWER_DISCONNECTED:
        owner_->OnControlLevelChanged(CTRL_LEVEL_NONE);
        break;
      default:
        break;
    }
    return S_OK;
  }

 private:
  static int VariantToInt(const VARIANT& v) {
    if (v.vt == VT_I4) return static_cast<int>(v.lVal);
    if (v.vt == VT_UI4) return static_cast<int>(v.ulVal);
    if (v.vt == VT_I2) return static_cast<int>(v.iVal);
    if (v.vt == VT_INT) return v.intVal;
    return 0;
  }

  LONG ref_ = 1;
  ViewerHost* owner_ = nullptr;
};

ViewerHost::ViewerHost() = default;

ViewerHost::~ViewerHost() { Shutdown(); }

// ---------------------------------------------------------------- IUnknown
STDMETHODIMP ViewerHost::QueryInterface(REFIID riid, void** ppv) {
  if (!ppv) return E_POINTER;
  *ppv = nullptr;
  if (riid == __uuidof(IUnknown) || riid == __uuidof(IOleClientSite)) {
    *ppv = static_cast<IOleClientSite*>(this);
  } else if (riid == __uuidof(IOleInPlaceSite)) {
    *ppv = static_cast<IOleInPlaceSite*>(this);
  } else if (riid == __uuidof(IOleInPlaceFrame)) {
    *ppv = static_cast<IOleInPlaceFrame*>(this);
  } else if (riid == __uuidof(IOleInPlaceUIWindow)) {
    *ppv = static_cast<IOleInPlaceUIWindow*>(static_cast<IOleInPlaceFrame*>(this));
  } else if (riid == __uuidof(IOleWindow)) {
    *ppv = static_cast<IOleWindow*>(static_cast<IOleInPlaceSite*>(this));
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

STDMETHODIMP_(ULONG) ViewerHost::AddRef() { return static_cast<ULONG>(++ref_); }

STDMETHODIMP_(ULONG) ViewerHost::Release() {
  // The object is owned by MainWindow/diag, never by COM: clamp at 1 and never
  // delete from Release(). Every interface is still released in Shutdown().
  if (ref_ > 1) --ref_;
  return static_cast<ULONG>(ref_);
}

// ---------------------------------------------------------------- IOleClientSite
STDMETHODIMP ViewerHost::SaveObject() { return S_OK; }
STDMETHODIMP ViewerHost::GetMoniker(DWORD, DWORD, IMoniker**) { return E_NOTIMPL; }
STDMETHODIMP ViewerHost::GetContainer(IOleContainer** container) {
  if (container) *container = nullptr;
  return E_NOTIMPL;
}
STDMETHODIMP ViewerHost::ShowObject() { return S_OK; }
STDMETHODIMP ViewerHost::OnShowWindow(BOOL) { return S_OK; }
STDMETHODIMP ViewerHost::RequestNewObjectLayout() { return E_NOTIMPL; }

// ---------------------------------------------------------------- IOleWindow
STDMETHODIMP ViewerHost::GetWindow(HWND* phwnd) {
  if (!phwnd) return E_POINTER;
  *phwnd = host_;
  return host_ ? S_OK : E_FAIL;
}

STDMETHODIMP ViewerHost::ContextSensitiveHelp(BOOL) { return E_NOTIMPL; }

// ---------------------------------------------------------------- IOleInPlaceSite
STDMETHODIMP ViewerHost::CanInPlaceActivate() { return S_OK; }

STDMETHODIMP ViewerHost::OnInPlaceActivate() {
  inPlaceActive_ = true;
  return S_OK;
}

STDMETHODIMP ViewerHost::OnUIActivate() { return S_OK; }

STDMETHODIMP ViewerHost::GetWindowContext(IOleInPlaceFrame** frame, IOleInPlaceUIWindow** doc, LPRECT posRect,
                                          LPRECT clipRect, LPOLEINPLACEFRAMEINFO frameInfo) {
  if (frame) {
    *frame = static_cast<IOleInPlaceFrame*>(this);
    AddRef();
  }
  if (doc) *doc = nullptr;
  const RECT rc = HostClientRect();
  rect_ = rc;
  if (posRect) *posRect = rc;
  if (clipRect) *clipRect = rc;
  if (frameInfo) {
    frameInfo->cb = sizeof(OLEINPLACEFRAMEINFO);
    frameInfo->fMDIApp = FALSE;
    frameInfo->hwndFrame = host_;
    frameInfo->haccel = nullptr;
    frameInfo->cAccelEntries = 0;
  }
  return S_OK;
}

STDMETHODIMP ViewerHost::Scroll(SIZE) { return E_NOTIMPL; }
STDMETHODIMP ViewerHost::OnUIDeactivate(BOOL) { return S_OK; }

STDMETHODIMP ViewerHost::OnInPlaceDeactivate() {
  inPlaceActive_ = false;
  return S_OK;
}

STDMETHODIMP ViewerHost::DiscardUndoState() { return S_OK; }
STDMETHODIMP ViewerHost::DeactivateAndUndo() { return E_NOTIMPL; }

STDMETHODIMP ViewerHost::OnPosRectChange(LPCRECT posRect) {
  if (!posRect) return E_POINTER;
  rect_ = *posRect;
  if (inPlace_) inPlace_->SetObjectRects(posRect, posRect);
  return S_OK;
}

// ---------------------------------------------------------------- IOleInPlaceUIWindow / frame
STDMETHODIMP ViewerHost::GetBorder(LPRECT) { return E_NOTIMPL; }
STDMETHODIMP ViewerHost::RequestBorderSpace(LPCBORDERWIDTHS) { return E_NOTIMPL; }
STDMETHODIMP ViewerHost::SetBorderSpace(LPCBORDERWIDTHS) { return E_NOTIMPL; }
STDMETHODIMP ViewerHost::SetActiveObject(IOleInPlaceActiveObject*, LPCOLESTR) { return S_OK; }
STDMETHODIMP ViewerHost::InsertMenus(HMENU, LPOLEMENUGROUPWIDTHS) { return S_OK; }
STDMETHODIMP ViewerHost::SetMenu(HMENU, HOLEMENU, HWND) { return S_OK; }
STDMETHODIMP ViewerHost::RemoveMenus(HMENU) { return S_OK; }
STDMETHODIMP ViewerHost::SetStatusText(LPCOLESTR) { return S_OK; }
STDMETHODIMP ViewerHost::EnableModeless(BOOL) { return S_OK; }
STDMETHODIMP ViewerHost::TranslateAccelerator(LPMSG, WORD) { return S_FALSE; }

// ---------------------------------------------------------------- helpers
RECT ViewerHost::HostClientRect() const {
  RECT rc = {};
  if (host_ && ::IsWindow(host_)) {
    ::GetClientRect(host_, &rc);
  }
  return rc;
}

void ViewerHost::ComputeWindowSize() {
  int w = 0;
  int h = 0;
  if (HasUsableWindowSize(control_, &w, &h)) {
    info_.width = w;
    info_.height = h;
  } else {
    info_.width = rect_.right - rect_.left;
    info_.height = rect_.bottom - rect_.top;
  }
}

// ---------------------------------------------------------------- lifecycle
bool ViewerHost::Init(HWND host, bool smartSizing, std::string* err) {
  Shutdown();
  host_ = host;
  info_ = ViewerEmbedInfo();
  info_.host = host;

  if (!host_ || !::IsWindow(host_)) {
    if (err) *err = "查看器宿主窗口无效";
    return false;
  }

  CLSID clsid = {};
  HRESULT hr = ResolveViewerClsid(&clsid);
  if (FAILED(hr)) {
    rdp::Logger::Instance().Error("viewer.error",
                                  rdp::Fields().Add("stage", "clsid").Add("hr", FormatHr(hr)).str());
    if (err) *err = "无法解析 RDPViewer 的 CLSID: " + FormatHr(hr);
    return false;
  }

  rdp::ComPtr<IUnknown> unknown;
  hr = ::CoCreateInstance(clsid, nullptr, CLSCTX_ALL, __uuidof(IUnknown), reinterpret_cast<void**>(unknown.Put()));
  info_.createHr = hr;
  if (FAILED(hr) || !unknown) {
    rdp::Logger::Instance().Error("viewer.error",
                                  rdp::Fields().Add("stage", "cocreate").Add("hr", FormatHr(hr)).str());
    if (err) {
      *err = "创建 RDPViewer 失败: " + FormatHr(hr) + "（RDP 共享组件可能未注册/未安装）";
    }
    return false;
  }
  info_.created = true;

  hr = unknown->QueryInterface(IID_PPV_ARGS(viewer_.Put()));
  if (FAILED(hr) || !viewer_) {
    rdp::Logger::Instance().Error("viewer.error",
                                  rdp::Fields().Add("stage", "qi_viewer").Add("hr", FormatHr(hr)).str());
    if (err) *err = "RDPViewer 不支持 IRDPSRAPIViewer: " + FormatHr(hr);
    return false;
  }

  hr = unknown->QueryInterface(IID_PPV_ARGS(ole_.Put()));
  if (FAILED(hr) || !ole_) {
    rdp::Logger::Instance().Error("viewer.error",
                                  rdp::Fields().Add("stage", "qi_ole").Add("hr", FormatHr(hr)).str());
    if (err) *err = "RDPViewer 不支持 IOleObject: " + FormatHr(hr);
    return false;
  }
  // Optional, only used for SetObjectRects / GetWindow.
  unknown->QueryInterface(IID_PPV_ARGS(inPlace_.Put()));
  unknown->QueryInterface(IID_PPV_ARGS(oleWindow_.Put()));

  if (smartSizing) {
    HRESULT shr = viewer_->put_SmartSizing(VARIANT_TRUE);
    rdp::Logger::Instance().Debug("viewer.smartsizing", rdp::Fields().Add("hr", FormatHr(shr)).str());
  }

  // Subscribe to _IRDPSessionEvents so we receive the authoritative remote desktop
  // dimensions (dispid 325) for aspect-preserving layout and control-level responses
  // (dispid 310) for hiding the duplicate local cursor during interactive control.
  {
    rdp::ComPtr<IConnectionPointContainer> cpc;
    if (SUCCEEDED(viewer_->QueryInterface(IID_PPV_ARGS(cpc.Put()))) && cpc) {
      if (SUCCEEDED(cpc->FindConnectionPoint(__uuidof(_IRDPSessionEvents), eventCp_.Put())) && eventCp_) {
        eventSink_ = new EventSink(this);
        HRESULT ahr = eventCp_->Advise(static_cast<IDispatch*>(eventSink_), &eventCookie_);
        if (FAILED(ahr)) {
          eventSink_->Detach();
          eventSink_->Release();
          eventSink_ = nullptr;
          eventCp_.Reset();
          eventCookie_ = 0;
        }
        rdp::Logger::Instance().Info("viewer.host_events", rdp::Fields().Add("hr", FormatHr(ahr)).str());
      }
    }
  }

  hr = ole_->SetClientSite(static_cast<IOleClientSite*>(this));
  info_.clientSite = SUCCEEDED(hr);
  if (FAILED(hr)) {
    rdp::Logger::Instance().Error("viewer.error",
                                  rdp::Fields().Add("stage", "setclientsite").Add("hr", FormatHr(hr)).str());
    if (err) *err = "SetClientSite 失败: " + FormatHr(hr);
    return false;
  }
  ::OleSetContainedObject(ole_.Get(), TRUE);
  ole_->SetHostNames(L"RdpClient", L"RdpClient Viewer");

  RECT rc = HostClientRect();
  const int hostW = rc.right - rc.left;
  const int hostH = rc.bottom - rc.top;
  WINDOWPLACEMENT savedPlacement = {};
  savedPlacement.length = sizeof(savedPlacement);
  bool grewHost = false;
  if (hostW < 64 || hostH < 64) {
    // Never activate an OLE control against a degenerate surface (P0-06 e2e:
    // width=0 made the viewer drop the RDP session). Give it 800x600 for the
    // activation, then restore the real host geometry.
    rdp::Logger::Instance().Warn("viewer.host_resize",
                                 rdp::Fields().Add("client", std::to_string(hostW) + "x" + std::to_string(hostH)).str());
    ::GetWindowPlacement(host_, &savedPlacement);
    ::SetWindowPos(host_, nullptr, 0, 0, 800, 600, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    rc = HostClientRect();
    grewHost = true;
    ::UpdateWindow(host_);
  }
  if (rc.right <= rc.left || rc.bottom <= rc.top) {
    rc.right = rc.left + 800;
    rc.bottom = rc.top + 600;
  }
  rect_ = rc;

  hr = ole_->DoVerb(OLEIVERB_INPLACEACTIVATE, nullptr, static_cast<IOleClientSite*>(this), 0, host_, &rc);
  info_.doVerbHr = hr;
  info_.usedVerb = OLEIVERB_INPLACEACTIVATE;
  if (SUCCEEDED(hr)) {
    info_.inPlace = true;
    inPlaceActive_ = true;
    // KI-11 experiment: some builds only start the RDP rendering engine after
    // OLEIVERB_SHOW. In-place activation stays (it drives sizing), and we also
    // ask the control to show itself. Logged so the effect is measurable.
    const HRESULT showHr = ole_->DoVerb(OLEIVERB_SHOW, nullptr, static_cast<IOleClientSite*>(this), 0, host_, &rc);
    rdp::Logger::Instance().Info("viewer.show", rdp::Fields().AddHr("hr", showHr).str());
  } else {
    rdp::Logger::Instance().Warn("viewer.error",
                                 rdp::Fields().Add("stage", "doverb_inplace").Add("hr", FormatHr(hr)).str());
    hr = ole_->DoVerb(OLEIVERB_SHOW, nullptr, static_cast<IOleClientSite*>(this), 0, host_, &rc);
    info_.doVerbHr = hr;
    info_.usedVerb = OLEIVERB_SHOW;
    if (FAILED(hr)) {
      rdp::Logger::Instance().Error("viewer.error",
                                    rdp::Fields().Add("stage", "doverb_show").Add("hr", FormatHr(hr)).str());
      if (err) *err = "OLE 激活失败（DoVerb）: " + FormatHr(hr);
      return false;
    }
  }
  ::UpdateWindow(host_);

  // The control creates its window during DoVerb; GetWindow may need a moment.
  HRESULT ghr = E_FAIL;
  for (int attempt = 0; attempt < 20 && !control_; ++attempt) {
    if (oleWindow_) ghr = oleWindow_->GetWindow(&control_);
    if (SUCCEEDED(ghr) && control_ && ::IsWindow(control_)) break;
    control_ = nullptr;
    ::Sleep(50);
  }
  info_.getWindowHr = ghr;
  if (!control_ || !::IsWindow(control_)) {
    rdp::Logger::Instance().Error("viewer.error",
                                  rdp::Fields().Add("stage", "getwindow").Add("hr", FormatHr(ghr)).str());
    if (err) *err = "控件未创建窗口（GetWindow 失败）: " + FormatHr(ghr);
    return false;
  }
  info_.windowValid = true;

  if (::GetParent(control_) != host_) ::SetParent(control_, host_);
  if (grewHost) {
    // Restore the host geometry the UI laid out; Resize() re-applies SetObjectRects.
    ::SetWindowPos(host_, nullptr, 0, 0, savedPlacement.rcNormalPosition.right - savedPlacement.rcNormalPosition.left,
                   savedPlacement.rcNormalPosition.bottom - savedPlacement.rcNormalPosition.top,
                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
  }
  Resize();
  ::ShowWindow(control_, SW_SHOW);
  ::UpdateWindow(control_);
  ComputeWindowSize();

  RECT controlRect = {};
  if (control_ && ::IsWindow(control_)) ::GetWindowRect(control_, &controlRect);
  const int controlRectW = controlRect.right - controlRect.left;
  const int controlRectH = controlRect.bottom - controlRect.top;
  if (info_.width <= 0 || info_.height <= 0 || controlRectW <= 0 || controlRectH <= 0) {
    rdp::Logger::Instance().Error("viewer.surface_invalid",
                                  rdp::Fields().Add("client", std::to_string(info_.width) + "x" +
                                                                std::to_string(info_.height))
                                      .Add("rect", std::to_string(controlRectW) + "x" + std::to_string(controlRectH))
                                      .Add("flag", "VIEWER_SURFACE_INVALID")
                                      .str());
  }
  rdp::Logger::Instance().Info(
      "viewer.embedded",
      rdp::Fields().Add("host", NumU(reinterpret_cast<uintptr_t>(host_)))
          .Add("control", NumU(reinterpret_cast<uintptr_t>(control_)))
          .Add("verb", Num(static_cast<long long>(info_.usedVerb)))
          .Add("inplace", info_.inPlace ? "1" : "0")
          .Add("width", Num(info_.width))
          .Add("height", Num(info_.height))
          .Add("rect", std::to_string(controlRectW) + "x" + std::to_string(controlRectH))
          .Add("host_client", std::to_string(rect_.right - rect_.left) + "x" +
                                  std::to_string(rect_.bottom - rect_.top))
          .Add("grew_host", grewHost ? "1" : "0")
          .str());
  return true;
}

void ViewerHost::Resize() {
  if (!host_ || !::IsWindow(host_)) return;
  RECT rc = HostClientRect();
  if (rc.right <= rc.left || rc.bottom <= rc.top) return;
  rect_ = rc;
  if (inPlace_) inPlace_->SetObjectRects(&rc, &rc);
  if (control_ && ::IsWindow(control_)) {
    ::SetWindowPos(control_, HWND_TOP, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                   SWP_NOACTIVATE | SWP_SHOWWINDOW);
  }
  ComputeWindowSize();
}

int ViewerHost::DesktopWidth() const { return remoteW_; }
int ViewerHost::DesktopHeight() const { return remoteH_; }

void ViewerHost::ResizeTo(const RECT& rc) {
  if (!host_ || !::IsWindow(host_)) return;
  if (rc.right <= rc.left || rc.bottom <= rc.top) { Resize(); return; }
  rect_ = rc;
  if (inPlace_) inPlace_->SetObjectRects(&rc, &rc);
  if (control_ && ::IsWindow(control_)) {
    ::SetWindowPos(control_, HWND_TOP, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
  }
}

bool ViewerHost::Connect(const std::string& invitationUtf8, const std::string& name, std::string* err) {
  if (!viewer_) {
    if (err) *err = "查看器未初始化";
    return false;
  }
  const std::wstring wideInvite = rdp::ToWide(invitationUtf8);
  const std::wstring wideName = rdp::ToWide(name);
  BSTR inv = ::SysAllocString(wideInvite.c_str());
  BSTR nm = ::SysAllocString(wideName.c_str());
  if (!inv || !nm) {
    if (inv) ::SysFreeString(inv);
    if (nm) ::SysFreeString(nm);
    if (err) *err = "内存不足（BSTR 分配失败）";
    return false;
  }
  HRESULT hr = viewer_->Connect(inv, nm, nullptr);
  ::SysFreeString(inv);
  ::SysFreeString(nm);
  if (SUCCEEDED(hr)) {
    // Remote desktop dimensions arrive asynchronously via OnSharedDesktopSettingsChanged
    // (dispid 325); do NOT overwrite remoteW_/remoteH_ with the local control client rect.
    rdp::Logger::Instance().Info("viewer.remote_size",
                                 rdp::Fields().Add("w", static_cast<long long>(remoteW_))
                                     .Add("h", static_cast<long long>(remoteH_)).str());
  }
  if (FAILED(hr)) {
    rdp::Logger::Instance().Error("viewer.error",
                                  rdp::Fields().Add("stage", "connect").Add("hr", FormatHr(hr)).str());
    if (err) *err = "Viewer::Connect 失败: " + FormatHr(hr);
    return false;
  }
  connected_ = true;
  // Request 16bpp color depth to minimize frame encoding/network latency.
  viewer_->RequestColorDepthChange(16);
  rdp::Logger::Instance().Info("viewer.connect",
                               rdp::Fields().Add("hr", FormatHr(hr)).Add("name", name).str());
  return true;
}

bool ViewerHost::RequestControl(std::string* err) {
  if (!viewer_) {
    if (err) *err = "查看器未初始化";
    return false;
  }
  if (!connected_) {
    if (err) *err = "尚未连接，无法申请控制";
    return false;
  }
  HRESULT hr = viewer_->RequestControl(CTRL_LEVEL_INTERACTIVE);
  if (FAILED(hr)) {
    rdp::Logger::Instance().Error("viewer.error",
                                  rdp::Fields().Add("stage", "request_control").Add("hr", FormatHr(hr)).str());
    if (err) *err = "申请控制失败: " + FormatHr(hr);
    return false;
  }
  rdp::Logger::Instance().Info("viewer.control_request", rdp::Fields().Add("hr", FormatHr(hr)).str());
  // The RDP control renders the remote pointer itself (pointer channel); no cursor
  // meddling here, otherwise the pointer blinks while the mouse moves.
  interactive_ = true;
  if (onControlStateChanged_) onControlStateChanged_(true);
  return true;
}

void ViewerHost::Disconnect() {
  if (viewer_ && connected_) {
    HRESULT hr = viewer_->Disconnect();
    rdp::Logger::Instance().Info("viewer.disconnect", rdp::Fields().Add("hr", FormatHr(hr)).str());
  }
  connected_ = false;
}

void ViewerHost::OnDesktopSettingsChanged(int w, int h) {
  remoteW_ = w;
  remoteH_ = h;
  rdp::Logger::Instance().Info("viewer.desktop_settings",
                               rdp::Fields().Add("w", static_cast<long long>(w))
                                   .Add("h", static_cast<long long>(h)).str());
  if (onDesktopSizeChanged_) onDesktopSizeChanged_(w, h);
}

void ViewerHost::OnControlLevelChanged(long level) {
  const bool nowInteractive = (level == CTRL_LEVEL_INTERACTIVE);
  interactive_ = nowInteractive;
  rdp::Logger::Instance().Info("viewer.control_level",
                               rdp::Fields().Add("level", static_cast<long long>(level))
                                   .Add("interactive", nowInteractive ? "1" : "0").str());
  if (onControlStateChanged_) onControlStateChanged_(nowInteractive);
}

void ViewerHost::Shutdown() {
  if (eventCp_ && eventCookie_ != 0) {
    eventCp_->Unadvise(eventCookie_);
  }
  eventCookie_ = 0;
  eventCp_.Reset();
  if (eventSink_) {
    eventSink_->Detach();
    eventSink_->Release();
    eventSink_ = nullptr;
  }
  Disconnect();
  inPlace_.Reset();
  oleWindow_.Reset();
  if (ole_) {
    // OLECLOSE_NOSAVE: no storage, just shut the control down. (The contract text
    // says OLEOBJ_CLOSE_ONLY; no such SDK constant exists, this is the equivalent.)
    ole_->Close(OLECLOSE_NOSAVE);
    ole_->SetClientSite(nullptr);
  }
  viewer_.Reset();
  ole_.Reset();
  control_ = nullptr;
  remoteW_ = 0;
  remoteH_ = 0;
  interactive_ = false;
  inPlaceActive_ = false;
}

}  // namespace rdpc








