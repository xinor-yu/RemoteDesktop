// client/include/rdp_client/viewer_host.h — minimal OLE container for Rdpvcomapi.RDPViewer.
//
// API_CONTRACTS.md §3.2 (P0-03 evidence): the RDPViewer object has no
// FrameBuffer/AttachToWindow; it is an OLE control and renders itself. The client
// must therefore be a real in-place container:
//
//   CoCreateInstance(CLSID_RDPViewer) -> SetClientSite -> DoVerb(OLEIVERB_INPLACEACTIVATE)
//   -> IOleWindow::GetWindow (control HWND) -> IOleInPlaceObject::SetObjectRects on resize
//   -> IRDPSRAPIViewer::Connect / Disconnect / RequestControl
//
// Only the container interfaces OLE actually calls are implemented; every other
// method returns E_NOTIMPL/S_OK as documented in §3.2 item 2.
//
// Lifetime: this object is owned by the UI (STA) thread. Shutdown() releases every
// COM interface and must run before OleUninitialize()/CoUninitialize() (P0-02).
#pragma once

#include <functional>
#include <string>
#include <vector>

#include <oaidl.h>
#include <rdpencomapi.h>

#include "rdp/win32.h"

namespace rdpc {

struct ViewerEmbedInfo {
  HWND host = nullptr;
  HWND control = nullptr;
  bool created = false;      // CoCreateInstance succeeded
  bool clientSite = false;   // SetClientSite succeeded
  bool inPlace = false;      // OLEIVERB_INPLACEACTIVATE succeeded
  bool windowValid = false;  // GetWindow returned a real HWND
  int width = 0;
  int height = 0;
  HRESULT createHr = E_FAIL;
  HRESULT doVerbHr = E_FAIL;
  HRESULT getWindowHr = E_FAIL;
  DWORD usedVerb = 0;
};

class ViewerHost : public IOleClientSite, public IOleInPlaceSite, public IOleInPlaceFrame {
 public:
  ViewerHost();
  ~ViewerHost();

  ViewerHost(const ViewerHost&) = delete;
  ViewerHost& operator=(const ViewerHost&) = delete;

  // Creates the control, embeds it into `host` and positions it over the client
  // area. Must be called on the OLE STA thread (the UI thread).
  bool Init(HWND host, bool smartSizing, std::string* err);

  // IRDPSRAPIViewer::Connect with an already rewritten invitation.
  bool Connect(const std::string& invitationUtf8, const std::string& name, std::string* err);

  void Resize();  // SetObjectRects + control window position from the host client rect
  // Aspect-preserving layout: caller computes the letterboxed rect (host client coords).
  void ResizeTo(const RECT& rc);
  int DesktopWidth() const;
  int DesktopHeight() const;
  bool interactive() const { return interactive_; }
  void SetOnDesktopSizeChanged(std::function<void(int w, int h)> fn) { onDesktopSizeChanged_ = std::move(fn); }
  void SetOnControlStateChanged(std::function<void(bool interactive)> fn) { onControlStateChanged_ = std::move(fn); }
  bool RequestControl(std::string* err);
  void Disconnect();

  // Releases every COM interface (safe to call repeatedly). Call before
  // OleUninitialize() and before the host window is destroyed.
  void Shutdown();

  HWND control_window() const { return control_; }
  HWND host_window() const { return host_; }
  bool in_place_active() const { return inPlaceActive_; }
  bool connected() const { return connected_; }
  const ViewerEmbedInfo& info() const { return info_; }
  IRDPSRAPIViewer* viewer() const { return viewer_.Get(); }

  // ---- IUnknown -----------------------------------------------------------
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
  STDMETHODIMP_(ULONG) AddRef() override;
  STDMETHODIMP_(ULONG) Release() override;

  // ---- IOleClientSite -----------------------------------------------------
  STDMETHODIMP SaveObject() override;
  STDMETHODIMP GetMoniker(DWORD assign, DWORD which, IMoniker** ppmk) override;
  STDMETHODIMP GetContainer(IOleContainer** ppContainer) override;
  STDMETHODIMP ShowObject() override;
  STDMETHODIMP OnShowWindow(BOOL show) override;
  STDMETHODIMP RequestNewObjectLayout() override;

  // ---- IOleWindow (via IOleInPlaceSite / IOleInPlaceFrame) ----------------
  STDMETHODIMP GetWindow(HWND* phwnd) override;
  STDMETHODIMP ContextSensitiveHelp(BOOL enterMode) override;

  // ---- IOleInPlaceSite ----------------------------------------------------
  STDMETHODIMP CanInPlaceActivate() override;
  STDMETHODIMP OnInPlaceActivate() override;
  STDMETHODIMP OnUIActivate() override;
  STDMETHODIMP GetWindowContext(IOleInPlaceFrame** ppFrame, IOleInPlaceUIWindow** ppDoc, LPRECT posRect,
                                LPRECT clipRect, LPOLEINPLACEFRAMEINFO frameInfo) override;
  STDMETHODIMP Scroll(SIZE scrollExtant) override;
  STDMETHODIMP OnUIDeactivate(BOOL undoable) override;
  STDMETHODIMP OnInPlaceDeactivate() override;
  STDMETHODIMP DiscardUndoState() override;
  STDMETHODIMP DeactivateAndUndo() override;
  STDMETHODIMP OnPosRectChange(LPCRECT posRect) override;

  // ---- IOleInPlaceUIWindow / IOleInPlaceFrame ----------------------------
  STDMETHODIMP GetBorder(LPRECT border) override;
  STDMETHODIMP RequestBorderSpace(LPCBORDERWIDTHS widths) override;
  STDMETHODIMP SetBorderSpace(LPCBORDERWIDTHS widths) override;
  STDMETHODIMP SetActiveObject(IOleInPlaceActiveObject* activeObject, LPCOLESTR name) override;
  STDMETHODIMP InsertMenus(HMENU sharedMenu, LPOLEMENUGROUPWIDTHS widths) override;
  STDMETHODIMP SetMenu(HMENU sharedMenu, HOLEMENU oleMenu, HWND activeObject) override;
  STDMETHODIMP RemoveMenus(HMENU sharedMenu) override;
  STDMETHODIMP SetStatusText(LPCOLESTR text) override;
  STDMETHODIMP EnableModeless(BOOL enable) override;
  STDMETHODIMP TranslateAccelerator(LPMSG msg, WORD id) override;

 private:
  class EventSink;
  friend class EventSink;

  RECT HostClientRect() const;
  void ComputeWindowSize();
  void OnDesktopSettingsChanged(int w, int h);
  void OnControlLevelChanged(long level);

  LONG ref_ = 1;  // clamped, never reaches 0: the object is owned by MainWindow
  HWND host_ = nullptr;
  HWND control_ = nullptr;
  RECT rect_{};
  int remoteW_ = 0;
  int remoteH_ = 0;
  bool inPlaceActive_ = false;
  bool connected_ = false;
  bool interactive_ = false;
  ViewerEmbedInfo info_;

  std::function<void(int w, int h)> onDesktopSizeChanged_;
  std::function<void(bool interactive)> onControlStateChanged_;

  rdp::ComPtr<IOleObject> ole_;
  rdp::ComPtr<IOleInPlaceObject> inPlace_;
  rdp::ComPtr<IOleWindow> oleWindow_;
  rdp::ComPtr<IRDPSRAPIViewer> viewer_;
  rdp::ComPtr<IConnectionPoint> eventCp_;
  DWORD eventCookie_ = 0;
  EventSink* eventSink_ = nullptr;
};

}  // namespace rdpc


