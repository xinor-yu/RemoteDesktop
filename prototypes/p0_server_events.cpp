// prototypes/p0_server_events.cpp — KI-11 targeted diagnosis (server side).
//
// Answers, on this machine and without a second PC:
//   * what _IRDPSessionEvents actually fires, in what order (301..325)
//   * what the attendee object reports (Id / RemoteName / ControlLevel / Flags)
//   * whether the Sharing Session's frame buffer has pixels at the same time
//   * whether the RDP listener ever produces media (observed via the byte counts
//     of a capturing proxy, run separately)
//
// Usage: p0_server_events.exe <invitation-out> [seconds=35]
#include <cstdio>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <rdpencomapi.h>

#include "rdp/log.h"
#include "rdp/sha256.h"
#include "rdp/utf.h"
#include "rdp/win32.h"

namespace {

std::mutex g_printMutex;
int g_grantMode = 0;  // 0 none, 1 grant interactive, 2 grant then downgrade to view
rdp::ComPtr<IRDPSRAPIAttendee> g_downgradeAttendee;
ULONGLONG g_downgradeAt = 0;
volatile LONG g_run = 1;

void Print(const std::string& s) {
  std::lock_guard<std::mutex> lock(g_printMutex);
  std::printf("%s\n", s.c_str());
  std::fflush(stdout);
}

std::string Hr(const char* what, HRESULT h) {
  char buf[256];
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%-32s hr=0x%08lX (%s)", what, static_cast<unsigned long>(h),
              rdp::HResultName(h));
  return buf;
}

const char* EventName(DISPID id) {
  switch (id) {
    case 301: return "OnAttendeeConnected";
    case 302: return "OnAttendeeDisconnected";
    case 303: return "OnAttendeeUpdate";
    case 304: return "OnError";
    case 305: return "OnViewerConnected";
    case 306: return "OnViewerDisconnected";
    case 307: return "OnViewerAuthenticated";
    case 308: return "OnViewerConnectFailed";
    case 309: return "OnControlLevelChangeRequest";
    case 310: return "OnGraphicsStreamPaused";
    case 311: return "OnGraphicsStreamResumed";
    case 312: return "OnVirtualChannelJoin";
    case 313: return "OnVirtualChannelLeave";
    case 314: return "OnVirtualChannelDataReceived";
    case 315: return "OnVirtualChannelSendCompleted";
    case 316: return "OnApplicationOpen";
    case 317: return "OnApplicationClose";
    case 318: return "OnApplicationUpdate";
    case 319: return "OnWindowOpen";
    case 320: return "OnWindowClose";
    case 321: return "OnWindowUpdate";
    case 322: return "OnAppFilterUpdate";
    case 323: return "OnSharedRectChanged";
    case 324: return "OnFocusReleased";
    case 325: return "OnSharedDesktopSettingsChanged";
    default: return "UnknownEvent";
  }
}

std::string VariantText(const VARIANT& v) {
  switch (v.vt) {
    case VT_EMPTY: return "<empty>";
    case VT_NULL: return "<null>";
    case VT_I4: return "i4=" + std::to_string(v.lVal);
    case VT_UI4: return "ui4=" + std::to_string(v.ulVal);
    case VT_I2: return "i2=" + std::to_string(v.iVal);
    case VT_BOOL: return std::string("bool=") + (v.boolVal ? "true" : "false");
    case VT_BSTR: return "bstr=" + rdp::ToUtf8(v.bstrVal ? std::wstring(v.bstrVal, ::SysStringLen(v.bstrVal)) : L"");
    case VT_DISPATCH: {
      rdp::ComPtr<IRDPSRAPIAttendee> att;
      if (v.pdispVal &&
          SUCCEEDED(v.pdispVal->QueryInterface(__uuidof(IRDPSRAPIAttendee), reinterpret_cast<void**>(att.Put()))) &&
          att) {
        long id = 0;
        CTRL_LEVEL level = CTRL_LEVEL_INVALID;
        att->get_Id(&id);
        att->get_ControlLevel(&level);
        long flags = 0;
        if (SUCCEEDED(att->get_Flags(&flags))) {
          Print("  attendee.flags id=" + std::to_string(id) + " flags=0x" + std::to_string(flags));
        }
        if (g_grantMode == 3) {
          const HRESULT vh = att->put_ControlLevel(CTRL_LEVEL_VIEW);
          CTRL_LEVEL vafter = CTRL_LEVEL_INVALID;
          att->get_ControlLevel(&vafter);
          char vbuf[160];
          _snprintf_s(vbuf, sizeof(vbuf), _TRUNCATE, "  attendee.grant_view hr=0x%08lX before=%d after=%d",
                      static_cast<unsigned long>(vh), static_cast<int>(level), static_cast<int>(vafter));
          Print(vbuf);
        }
        if (g_grantMode == 1 || g_grantMode == 2) {
          const HRESULT gh = att->put_ControlLevel(CTRL_LEVEL_INTERACTIVE);
          CTRL_LEVEL after = CTRL_LEVEL_INVALID;
          att->get_ControlLevel(&after);
          char gbuf[160];
          _snprintf_s(gbuf, sizeof(gbuf), _TRUNCATE, "  attendee.grant_control hr=0x%08lX before=%d after=%d",
                      static_cast<unsigned long>(gh), static_cast<int>(level), static_cast<int>(after));
          Print(gbuf);
          if (g_grantMode == 2) {
            g_downgradeAttendee = rdp::ComPtr<IRDPSRAPIAttendee>(att.Get());
            g_downgradeAt = ::GetTickCount64() + 1500;
            Print("  attendee.downgrade_scheduled in_ms=1500");
          }
        }
        BSTR name = nullptr;
        att->get_RemoteName(&name);
        std::string text = "attendee{id=" + std::to_string(id) + ",level=" + std::to_string(static_cast<int>(level));
        if (name) {
          text += ",remote=" + rdp::ToUtf8(name);
          ::SysFreeString(name);
        }
        text += "}";
        return text;
      }
      return "dispatch";
    }
    default: return "vt=" + std::to_string(v.vt);
  }
}

// Minimal IDispatch sink: logs every session event with its arguments.
class EventSink : public IDispatch {
 public:
  void SetEventIid(const GUID& iid) { eventIid_ = iid; hasEventIid_ = true; }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDispatch) ||
        (hasEventIid_ && ::IsEqualIID(riid, eventIid_))) {
      *ppv = static_cast<IDispatch*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(::InterlockedIncrement(&ref_)); }
  ULONG STDMETHODCALLTYPE Release() override {
    const LONG n = ::InterlockedDecrement(&ref_);
    return static_cast<ULONG>(n);
  }
  HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* count) override {
    if (count) *count = 0;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override { return E_NOTIMPL; }

  HRESULT STDMETHODCALLTYPE Invoke(DISPID dispid, REFIID, LCID, WORD wFlags, DISPPARAMS* params, VARIANT*,
                                   EXCEPINFO*, UINT*) override {
    const ULONGLONG now = ::GetTickCount64();
    std::string line = "EVENT t=" + std::to_string(now) + "ms dispid=" + std::to_string(static_cast<int>(dispid)) +
                       " name=" + EventName(dispid) + " flags=0x" + std::to_string(wFlags) + " argc=" +
                       std::to_string(params ? params->cArgs : 0);
    if (params && params->cArgs > 0) {
      // DISPPARAMS args are in reverse order.
      for (int i = static_cast<int>(params->cArgs) - 1; i >= 0; --i) {
        line += " arg" + std::to_string(static_cast<int>(params->cArgs) - 1 - i) + "=" +
                VariantText(params->rgvarg[i]);
      }
    }
    Print(line);
    return S_OK;
  }

 private:
  LONG ref_ = 1;
  GUID eventIid_ = {};
  bool hasEventIid_ = false;
};

struct AttendeeSnapshot {
  long id = 0;
  long level = -1;
  std::string remote;
  bool present = false;
};

std::vector<AttendeeSnapshot> SnapshotAttendees(IRDPSRAPIAttendeeManager* mgr) {
  std::vector<AttendeeSnapshot> out;
  if (!mgr) return out;
  for (long id = 1; id <= 8; ++id) {
    rdp::ComPtr<IRDPSRAPIAttendee> att;
    if (FAILED(mgr->get_Item(id, att.Put())) || !att) continue;
    AttendeeSnapshot s;
    s.present = true;
    long gotId = 0;
    CTRL_LEVEL level = CTRL_LEVEL_INVALID;
    att->get_Id(&gotId);
    att->get_ControlLevel(&level);
    BSTR name = nullptr;
    att->get_RemoteName(&name);
    s.id = gotId;
    s.level = static_cast<long>(level);
    if (name) {
      s.remote = rdp::ToUtf8(name);
      ::SysFreeString(name);
    }
    out.push_back(s);
  }
  return out;
}

struct PixelStats {
  bool ok = false;
  long w = 0, h = 0, bpp = 0;
  size_t bytes = 0;
  double avgLum = 0.0;
  double nonBlackPct = 0.0;
  std::string digest;
  std::string note;
};

PixelStats Sample(IRDPSRAPIFrameBuffer* fb) {
  PixelStats st;
  if (!fb) {
    st.note = "no fb";
    return st;
  }
  fb->get_Width(&st.w);
  fb->get_Height(&st.h);
  fb->get_Bpp(&st.bpp);
  SAFEARRAY* psa = nullptr;
  HRESULT hr = fb->GetFrameBufferBits(0, 0, st.w, st.h, &psa);
  if (FAILED(hr) || !psa) {
    char buf[96];
    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "GetFrameBufferBits hr=0x%08lX", static_cast<unsigned long>(hr));
    st.note = buf;
    return st;
  }
  BYTE* data = nullptr;
  long lb = 0, ub = 0;
  if (SUCCEEDED(::SafeArrayGetLBound(psa, 1, &lb)) && SUCCEEDED(::SafeArrayGetUBound(psa, 1, &ub)) &&
      SUCCEEDED(::SafeArrayAccessData(psa, reinterpret_cast<void**>(&data)))) {
    st.bytes = static_cast<size_t>(ub - lb + 1);
    const size_t bppBytes = st.bpp > 0 ? static_cast<size_t>(st.bpp / 8) : 4;
    const size_t pixels = st.bytes / (bppBytes ? bppBytes : 1);
    unsigned long long sum = 0;
    size_t nonBlack = 0;
    for (size_t i = 0; i < pixels; ++i) {
      const BYTE* px = data + i * bppBytes;
      sum += (px[0] + px[1] + px[2]) / 3;
      if (px[0] + px[1] + px[2] > 30) ++nonBlack;
    }
    st.avgLum = pixels ? static_cast<double>(sum) / static_cast<double>(pixels) : 0.0;
    st.nonBlackPct = pixels ? 100.0 * static_cast<double>(nonBlack) / static_cast<double>(pixels) : 0.0;
    rdp::Sha256Ctx ctx;
    ctx.Update(data, st.bytes);
    st.digest = ctx.FinalHex().substr(0, 12);
    ::SafeArrayUnaccessData(psa);
    st.ok = true;
    st.note = "ok";
  } else {
    st.note = "safearray access";
  }
  ::SafeArrayDestroy(psa);
  return st;
}

void PumpMessages(int ms) {
  const ULONGLONG end = ::GetTickCount64() + static_cast<ULONGLONG>(ms);
  MSG msg;
  while (::GetTickCount64() < end) {
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      ::TranslateMessage(&msg);
      ::DispatchMessageW(&msg);
    }
    ::Sleep(10);
  }
}

bool WriteInvitation(IRDPSRAPIInvitation* invite, const std::wstring& path) {
  if (!invite) return false;
  BSTR conn = nullptr;
  if (FAILED(invite->get_ConnectionString(&conn)) || !conn) return false;
  const std::string text = rdp::ToUtf8(std::wstring(conn, ::SysStringLen(conn)));
  ::SysFreeString(conn);
  HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  const BOOL ok = ::WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
  ::CloseHandle(h);
  Print("invitation.written=" + rdp::ToUtf8(path) + " len=" + std::to_string(text.size()));
  return ok != FALSE;
}

void ServerThread(const std::wstring& inviteOut, int seconds) {
  HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  Print(Hr("CoInitializeEx(STA)", hr));
  {
    CLSID clsid{};
    hr = ::CLSIDFromProgID(L"Rdpcomapi.RDPSession", &clsid);
    if (FAILED(hr)) {
      Print("FATAL: CLSIDFromProgID failed");
      ::CoUninitialize();
      return;
    }
    rdp::ComPtr<IRDPSRAPISharingSession> session;
    hr = ::CoCreateInstance(clsid, nullptr, CLSCTX_ALL, __uuidof(IRDPSRAPISharingSession),
                            reinterpret_cast<void**>(session.Put()));
    Print(Hr("CoCreateInstance(session)", hr));
    if (FAILED(hr) || !session) {
      ::CoUninitialize();
      return;
    }

    // Subscribe to every session event BEFORE Open so nothing is missed.
    EventSink* sink = new EventSink();  // kept alive by COM ref until Unadvise/Release
    rdp::ComPtr<IConnectionPointContainer> cpc;
    rdp::ComPtr<IConnectionPoint> cp;
    DWORD cookie = 0;
    if (SUCCEEDED(session->QueryInterface(__uuidof(IConnectionPointContainer), reinterpret_cast<void**>(cpc.Put()))) &&
        cpc) {
      // The DIID__IRDPSessionEvents GUID needs a lib we do not link; the session
      // exposes exactly one connection point, so take the first enumerable one.
      rdp::ComPtr<IEnumConnectionPoints> points;
      hr = cpc->EnumConnectionPoints(points.Put());
      Print(Hr("EnumConnectionPoints", hr));
      if (SUCCEEDED(hr) && points) {
        ULONG fetched = 0;
        hr = points->Next(1, cp.Put(), &fetched);
        Print(Hr("Next(connection point)", hr) + " fetched=" + std::to_string(fetched));
        if (SUCCEEDED(hr) && cp) {
          GUID eventIid = {};
          const HRESULT iidHr = cp->GetConnectionInterface(&eventIid);
          wchar_t iidText[64] = {};
          if (SUCCEEDED(iidHr)) ::StringFromGUID2(eventIid, iidText, 64);
          Print(Hr("GetConnectionInterface", iidHr) + " iid=" + rdp::ToUtf8(iidText));
          if (SUCCEEDED(iidHr)) sink->SetEventIid(eventIid);
          hr = cp->Advise(static_cast<IDispatch*>(sink), &cookie);
          Print(Hr("Advise(session events)", hr) + " cookie=" + std::to_string(cookie));
        }
      }
    } else {
      Print("FATAL: session has no IConnectionPointContainer");
    }

    hr = session->Open();
    Print(Hr("SharingSession::Open", hr));
    if (FAILED(hr)) {
      ::CoUninitialize();
      return;
    }

    rdp::ComPtr<IRDPSRAPIInvitationManager> invMgr;
    rdp::ComPtr<IRDPSRAPIInvitation> invite;
    if (SUCCEEDED(session->get_Invitations(invMgr.Put())) && invMgr) {
      BSTR auth = ::SysAllocString(L"ki11-diag");
      BSTR group = ::SysAllocString(L"");
      BSTR pwd = ::SysAllocString(L"");
      hr = invMgr->CreateInvitation(auth, group, pwd, 5, invite.Put());
      ::SysFreeString(auth);
      ::SysFreeString(group);
      ::SysFreeString(pwd);
      Print(Hr("CreateInvitation", hr));
    }
    WriteInvitation(invite.Get(), inviteOut);

    rdp::ComPtr<IRDPSRAPIAttendeeManager> attendees;
    const HRESULT amHr = session->get_Attendees(attendees.Put());
    Print(Hr("get_Attendees", amHr));

    rdp::ComPtr<IRDPSRAPISharingSession2> session2;
    rdp::ComPtr<IRDPSRAPIFrameBuffer> fb;
    HRESULT qi = session->QueryInterface(__uuidof(IRDPSRAPISharingSession2),
                                         reinterpret_cast<void**>(session2.Put()));
    if (SUCCEEDED(qi) && session2) {
      session2->get_FrameBuffer(fb.Put());
    }
    Print(std::string("framebuffer=") + (fb ? "available" : "unavailable"));

    // Sample once per second while a viewer is expected to connect.
    for (int i = 0; i < seconds; ++i) {
      for (int slice = 0; slice < 10; ++slice) {
        PumpMessages(100);
        if (g_downgradeAt != 0 && ::GetTickCount64() >= g_downgradeAt) {
          CTRL_LEVEL before = CTRL_LEVEL_INVALID;
          CTRL_LEVEL after = CTRL_LEVEL_INVALID;
          g_downgradeAttendee->get_ControlLevel(&before);
          const HRESULT dh = g_downgradeAttendee->put_ControlLevel(CTRL_LEVEL_VIEW);
          g_downgradeAttendee->get_ControlLevel(&after);
          char dbuf[192];
          _snprintf_s(dbuf, sizeof(dbuf), _TRUNCATE,
                      "  attendee.downgrade hr=0x%08lX before=%d after=%d t=%llums",
                      static_cast<unsigned long>(dh), static_cast<int>(before), static_cast<int>(after),
                      static_cast<unsigned long long>(::GetTickCount64()));
          Print(dbuf);
          g_downgradeAt = 0;
          g_downgradeAttendee.Reset();
        }
      }
      auto list = SnapshotAttendees(attendees.Get());
      std::string line = "tick=" + std::to_string(i + 1) + " attendees=" + std::to_string(list.size());
      for (const auto& a : list) {
        line += " [id=" + std::to_string(a.id) + " level=" + std::to_string(a.level) +
                " remote=" + a.remote + "]";
      }
      PixelStats st = Sample(fb.Get());
      char pixel[220];
      _snprintf_s(pixel, sizeof(pixel), _TRUNCATE,
                  " fb=%s %ldx%ld bpp=%ld bytes=%u avgLum=%.1f nonBlack=%.1f%% digest=%s note=%s",
                  st.ok ? "ok" : "none", st.w, st.h, st.bpp, static_cast<unsigned>(st.bytes), st.avgLum,
                  st.nonBlackPct, st.digest.c_str(), st.note.c_str());
      Print(line + pixel);
    }

    Print("--- stopping ---");
    if (cp && cookie) cp->Unadvise(cookie);
    session->Close();
    session.Reset();
    fb.Reset();
    sink->Release();
  }
  ::CoUninitialize();
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  rdp::Logger::Instance().SetLevel(rdp::LogLevel::kDebug);
  const std::wstring inviteOut = (argc > 1) ? argv[1] : L"artifacts\\ki11\\events-invitation.txt";
  const int seconds = (argc > 2) ? _wtoi(argv[2]) : 35;
  if (argc > 3) {
    const std::wstring mode = argv[3];
    if (mode == L"grant") g_grantMode = 1;
    else if (mode == L"grant-view") g_grantMode = 2;
    else if (mode == L"view") g_grantMode = 3;
  }
  Print("=== KI-11 server event/attendee/framebuffer probe ===");
  Print("inviteOut=" + rdp::ToUtf8(inviteOut) + " seconds=" + std::to_string(seconds));
  ServerThread(inviteOut, seconds);
  Print("probe.done");
  return 0;
}




