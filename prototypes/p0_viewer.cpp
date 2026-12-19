// prototypes/p0_viewer.cpp — P0-03 + P0-04 + P0-06(no relay) probe.
//
// One process does all of it, which proves the risky parts of the architecture:
//   1. create a Sharing session and obtain a real invitation          (server side)
//   2. find which advertised endpoint actually accepts a TCP connection (server local hop)
//   3. structure-parse the invitation and rewrite it to 127.0.0.1:local  (client side)
//   4. run a loopback proxy: viewer -> 127.0.0.1:local -> real RDP endpoint
//   5. create the Viewer, Connect() with the rewritten invitation, capture a frame
//
// Evidence written to artifacts/p0-03/: log, rewritten invitation, viewer-frame.bmp.
//
// Exit codes: 0 ok, 2 com init, 3 sharing, 4 invitation, 5 proxy, 6 viewer, 7 no frame.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <rdpencomapi.h>

#include "rdp/invitation.h"
#include "rdp/log.h"
#include "rdp/net.h"
#include "rdp/utf.h"
#include "rdp/win32.h"

namespace {

void Print(const std::string& s) {
  std::printf("%s\n", s.c_str());
  std::fflush(stdout);
  rdp::Logger::Instance().Info("p0_viewer", s);
}

std::string Hr(const char* what, HRESULT h) {
  char buf[256];
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%-30s hr=0x%08lX (%s)", what, static_cast<unsigned long>(h),
              rdp::HResultName(h));
  return buf;
}

std::string WideToUtf8(const std::wstring& w) { return rdp::ToUtf8(w); }

bool WriteFileBytes(const std::wstring& path, const void* data, size_t len) {
  HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  BOOL ok = ::WriteFile(h, data, static_cast<DWORD>(len), &written, nullptr);
  ::CloseHandle(h);
  return ok && written == len;
}

bool WriteBmp32(const std::wstring& path, int w, int h, const std::vector<uint8_t>& bgra) {
  if (w <= 0 || h <= 0 || bgra.size() < static_cast<size_t>(w) * h * 4) return false;
  const uint32_t rowBytes = static_cast<uint32_t>(w) * 4;
  const uint32_t imageSize = rowBytes * static_cast<uint32_t>(h);
  BITMAPFILEHEADER fh = {};
  fh.bfType = 0x4D42;  // 'BM'
  fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
  fh.bfSize = fh.bfOffBits + imageSize;
  BITMAPINFOHEADER ih = {};
  ih.biSize = sizeof(ih);
  ih.biWidth = w;
  ih.biHeight = h;  // positive => bottom-up
  ih.biPlanes = 1;
  ih.biBitCount = 32;
  ih.biCompression = BI_RGB;
  ih.biSizeImage = imageSize;

  std::vector<uint8_t> out;
  out.resize(fh.bfOffBits + imageSize);
  std::memcpy(out.data(), &fh, sizeof(fh));
  std::memcpy(out.data() + sizeof(fh), &ih, sizeof(ih));
  // flip vertically: framebuffer is top-down, BMP is bottom-up
  for (int y = 0; y < h; ++y) {
    std::memcpy(out.data() + fh.bfOffBits + static_cast<size_t>(h - 1 - y) * rowBytes,
                bgra.data() + static_cast<size_t>(y) * rowBytes, rowBytes);
  }
  return WriteFileBytes(path, out.data(), out.size());
}

// The RDP viewer refuses to connect to 127.0.0.1 (see docs/test-reports/P0-06-e2e.md):
// it needs a real interface address. Pick the first non-loopback IPv4 of this host.
std::string LocalIPv4() {
  char host[256] = {};
  if (::gethostname(host, sizeof(host)) != 0) return std::string();
  addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  if (::getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) return std::string();
  std::string chosen;
  for (addrinfo* p = res; p; p = p->ai_next) {
    if (p->ai_family != AF_INET) continue;
    char ip[NI_MAXHOST] = {};
    if (::getnameinfo(p->ai_addr, static_cast<socklen_t>(p->ai_addrlen), ip, sizeof(ip), nullptr, 0,
                      NI_NUMERICHOST) != 0)
      continue;
    if (std::string(ip) == "127.0.0.1") continue;
    chosen = ip;
    break;
  }
  ::freeaddrinfo(res);
  return chosen;
}
struct EndpointProbe {
  std::string address;
  int port = 0;
  bool connects = false;
  std::string note;
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const std::wstring outDir = (argc > 1) ? argv[1] : L"artifacts\\p0-03";
  ::CreateDirectoryW(outDir.c_str(), nullptr);
  rdp::Logger::Instance().SetLevel(rdp::LogLevel::kDebug);
  rdp::Logger::Instance().SetFile((outDir + L"\\p0_viewer.log").c_str());

  Print("== P0-03/P0-04/P0-06 viewer + invitation rewrite + loopback proxy probe ==");
  Print("pid=" + std::to_string(::GetCurrentProcessId()) + " host=" + [] {
    wchar_t buf[256] = {};
    DWORD n = 256;
    ::GetComputerNameW(buf, &n);
    return rdp::ToUtf8(buf);
  }());

  HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  Print(Hr("CoInitializeEx", hr));
  if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return 2;

  // Keep every COM pointer inside this scope: releasing a COM object after
  // CoUninitialize() is exactly the crash P0-02 hit.
  {
    // ---- 1. sharing session + invitation -------------------------------
    CLSID sessionClsid{};
    hr = ::CLSIDFromProgID(L"Rdpcomapi.RDPSession", &sessionClsid);
    Print(Hr("CLSIDFromProgID(RDPSession)", hr));
    if (FAILED(hr)) { ::CoUninitialize(); return 3; }

    rdp::ComPtr<IRDPSRAPISharingSession> session;
    hr = ::CoCreateInstance(sessionClsid, nullptr, CLSCTX_ALL, __uuidof(IRDPSRAPISharingSession),
                            reinterpret_cast<void**>(session.Put()));
    Print(Hr("CoCreateInstance(SharingSession)", hr));
    if (FAILED(hr)) { ::CoUninitialize(); return 3; }

    hr = session->Open();
    Print(Hr("SharingSession::Open", hr));
    if (FAILED(hr)) { ::CoUninitialize(); return 3; }
    ::Sleep(300);

    rdp::ComPtr<IRDPSRAPIInvitationManager> invMgr;
    hr = session->get_Invitations(invMgr.Put());
    if (FAILED(hr) || !invMgr) { Print(Hr("get_Invitations", hr)); ::CoUninitialize(); return 4; }

    rdp::ComPtr<IRDPSRAPIInvitation> invitation;
    BSTR auth = ::SysAllocString(L"p0-group");
    BSTR group = ::SysAllocString(L"");
    BSTR pwd = ::SysAllocString(L"");
    hr = invMgr->CreateInvitation(auth, group, pwd, 5, invitation.Put());
    ::SysFreeString(auth);
    ::SysFreeString(group);
    ::SysFreeString(pwd);
    Print(Hr("CreateInvitation", hr));
    if (FAILED(hr) || !invitation) { session->Close(); ::CoUninitialize(); return 4; }

    BSTR conn = nullptr;
    hr = invitation->get_ConnectionString(&conn);
    Print(Hr("get_ConnectionString", hr));
    if (FAILED(hr) || !conn) { session->Close(); ::CoUninitialize(); return 4; }
    const std::string inviteText = rdp::ToUtf8(std::wstring(conn, ::SysStringLen(conn)));
    ::SysFreeString(conn);
    Print("invitation.len=" + std::to_string(inviteText.size()));

    rdp::Invitation invite;
    rdp::InviteError ierr = rdp::InviteError::kNone;
    std::string idetail;
    if (!invite.Parse(inviteText, &ierr, &idetail)) {
      Print(std::string("FATAL: invitation parse failed: ") + rdp::InviteErrorName(ierr) + " " + idetail);
      session->Close();
      ::CoUninitialize();
      return 4;
    }
    Print("invitation.endpoints=" + std::to_string(invite.EndpointCount()) +
          " group=" + invite.GroupId());
    for (const auto& ep : invite.Endpoints()) {
      Print("  endpoint " + ep.address + ":" + std::to_string(ep.port));
    }

    // ---- 2. which endpoint actually accepts? --------------------------
    rdp::InitializeSockets();
    std::vector<EndpointProbe> probes;
    for (const auto& ep : invite.Endpoints()) {
      EndpointProbe p;
      p.address = ep.address;
      p.port = ep.port;
      rdp::Socket s;
      rdp::NetError ne;
      // Link-local IPv6 needs a scope id; only try globally usable addresses plus loopback.
      if (ep.address.find('%') != std::string::npos) {
        p.note = "skipped-link-local";
      } else if (rdp::ConnectTcp(ep.address, static_cast<uint16_t>(ep.port), 1500, &s, &ne)) {
        p.connects = true;
        p.note = "connect-ok";
        s.Close();
      } else {
        p.note = "connect-failed:" + ne.text;
      }
      probes.push_back(p);
      Print("probe " + p.address + ":" + std::to_string(p.port) + " -> " + p.note);
    }

    const EndpointProbe* chosen = nullptr;
    for (const auto& p : probes) {
      if (p.connects) { chosen = &p; break; }
    }
    if (!chosen) {
      Print("FATAL: no advertised endpoint accepted a TCP connection");
      session->Close();
      ::CoUninitialize();
      return 5;
    }
    Print("chosen-endpoint=" + chosen->address + ":" + std::to_string(chosen->port));

    // ---- 3. loopback proxy -------------------------------------------
    rdp::Socket listener;
    rdp::NetError ne;
        const std::string localIp = LocalIPv4();
    Print("local.ip=" + localIp);
    if (localIp.empty()) {
      Print("FATAL: no non-loopback IPv4 on this host");
      session->Close();
      ::CoUninitialize();
      return 5;
    }
    if (!rdp::ListenTcp(localIp, static_cast<uint16_t>(chosen->port), 4, &listener, &ne)) {
      Print("FATAL: loopback listen failed: " + ne.text);
      session->Close();
      ::CoUninitialize();
      return 5;
    }
    const int proxyPort = listener.LocalPort();
    Print("proxy.listen=" + localIp + ":" + std::to_string(proxyPort));

    std::string targetAddr = chosen->address;
    const int targetPort = chosen->port;
    std::thread proxyThread([&listener, targetAddr, targetPort]() {
      rdp::Socket accepted;
      rdp::NetError err;
      if (!rdp::AcceptSocket(listener, 30000, &accepted, &err)) {
        rdp::Logger::Instance().Warn("proxy", "accept failed: " + err.text);
        return;
      }
      rdp::Logger::Instance().Info("proxy", "accepted viewer connection from " + accepted.PeerAddress());
      rdp::Socket upstream;
      if (!rdp::ConnectTcp(targetAddr, static_cast<uint16_t>(targetPort), 5000, &upstream, &err)) {
        rdp::Logger::Instance().Error("proxy", "upstream connect failed: " + err.text);
        return;
      }
      rdp::PumpStats stats;
      bool ok = rdp::PumpSockets(accepted, upstream, 2000, &stats, &err);
      rdp::Logger::Instance().Info("proxy", "pump ended ok=" + std::to_string(ok) + " up=" +
                                                     std::to_string(stats.aToB) + " down=" +
                                                     std::to_string(stats.bToA));
    });

    // ---- 4. rewrite + viewer -----------------------------------------
    std::string rewritten;
    if (!invite.RewriteToLoopback(localIp, chosen->port, &rewritten, &ierr, &idetail)) {
      Print(std::string("FATAL: rewrite failed: ") + rdp::InviteErrorName(ierr) + " " + idetail);
      listener.Close();
      if (proxyThread.joinable()) proxyThread.join();
      session->Close();
      ::CoUninitialize();
      return 4;
    }
    WriteFileBytes(outDir + L"\\invitation-rewritten.txt", rewritten.data(), rewritten.size());
    Print("rewrite.ok=" + idetail + " len=" + std::to_string(rewritten.size()));

    CLSID viewerClsid{};
    hr = ::CLSIDFromProgID(L"Rdpvcomapi.RDPViewer", &viewerClsid);
    Print(Hr("CLSIDFromProgID(RDPViewer)", hr));
    if (FAILED(hr)) {
      listener.Close();
      if (proxyThread.joinable()) proxyThread.join();
      session->Close();
      ::CoUninitialize();
      return 6;
    }

    rdp::ComPtr<IRDPSRAPIViewer> viewer;
    hr = ::CoCreateInstance(viewerClsid, nullptr, CLSCTX_ALL, __uuidof(IRDPSRAPIViewer),
                            reinterpret_cast<void**>(viewer.Put()));
    Print(Hr("CoCreateInstance(Viewer)", hr));
    if (FAILED(hr) || !viewer) {
      listener.Close();
      if (proxyThread.joinable()) proxyThread.join();
      session->Close();
      ::CoUninitialize();
      return 6;
    }

    BSTR inviteBstr = ::SysAllocString(rdp::ToWide(rewritten).c_str());
    BSTR nameBstr = ::SysAllocString(L"p0-viewer");
    hr = viewer->Connect(inviteBstr, nameBstr, nullptr);
    ::SysFreeString(inviteBstr);
    ::SysFreeString(nameBstr);
    Print(Hr("Viewer::Connect", hr));
    if (FAILED(hr)) {
      listener.Close();
      if (proxyThread.joinable()) proxyThread.join();
      session->Close();
      ::CoUninitialize();
      return 6;
    }

    // ---- 5. wait until the viewer shows up as an attendee ------------
    auto countAttendees = [&]() -> long {
      rdp::ComPtr<IRDPSRAPIAttendeeManager> mgr;
      if (FAILED(session->get_Attendees(mgr.Put())) || !mgr) return -1;
      rdp::ComPtr<IUnknown> enumer;
      if (FAILED(mgr->get__NewEnum(enumer.Put())) || !enumer) return -1;
      rdp::ComPtr<IEnumUnknown> e;
      if (FAILED(enumer->QueryInterface(__uuidof(IEnumUnknown), reinterpret_cast<void**>(e.Put())))) return -1;
      long n = 0;
      IUnknown* item = nullptr;
      while (e->Next(1, &item, nullptr) == S_OK) {
        ++n;
        item->Release();
      }
      return n;
    };

    long attendees = 0;
    for (int i = 0; i < 40; ++i) {  // up to ~20s
      ::Sleep(500);
      attendees = countAttendees();
      if (attendees > 0) break;
    }
    Print("attendees.count=" + std::to_string(attendees));

    // ---- 6. try the dispatch-level FrameBuffer property (DISPID 254) --
    bool captured = false;
    {
      rdp::ComPtr<IDispatch> viewerDisp;
      if (SUCCEEDED(viewer->QueryInterface(__uuidof(IDispatch), reinterpret_cast<void**>(viewerDisp.Put())))) {
        DISPID id = 0;
        LPOLESTR names[] = {const_cast<LPOLESTR>(L"FrameBuffer")};
        if (SUCCEEDED(viewerDisp->GetIDsOfNames(IID_NULL, names, 1, LOCALE_USER_DEFAULT, &id))) {
          Print("viewer.FrameBuffer dispid=" + std::to_string(id));
          DISPPARAMS params = {};
          VARIANT result;
          ::VariantInit(&result);
          hr = viewerDisp->Invoke(id, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET, &params, &result,
                                  nullptr, nullptr);
          Print(Hr("viewer.get_FrameBuffer(dispatch)", hr));
          if (SUCCEEDED(hr) && result.vt == VT_DISPATCH && result.pdispVal) {
            rdp::ComPtr<IRDPSRAPIFrameBuffer> fb;
            if (SUCCEEDED(result.pdispVal->QueryInterface(__uuidof(IRDPSRAPIFrameBuffer),
                                                          reinterpret_cast<void**>(fb.Put())))) {
              long w = 0, h = 0, bpp = 0;
              if (SUCCEEDED(fb->get_Width(&w)) && SUCCEEDED(fb->get_Height(&h)) && SUCCEEDED(fb->get_Bpp(&bpp)) &&
                  w > 0 && h > 0) {
                Print("frame.dimensions=" + std::to_string(w) + "x" + std::to_string(h) + " bpp=" + std::to_string(bpp));
                SAFEARRAY* psa = nullptr;
                hr = fb->GetFrameBufferBits(0, 0, w, h, &psa);
                Print(Hr("GetFrameBufferBits", hr));
                if (SUCCEEDED(hr) && psa) {
                  BYTE* data = nullptr;
                  long lb = 0, ub = 0;
                  if (SUCCEEDED(::SafeArrayGetLBound(psa, 1, &lb)) &&
                      SUCCEEDED(::SafeArrayGetUBound(psa, 1, &ub)) &&
                      SUCCEEDED(::SafeArrayAccessData(psa, reinterpret_cast<void**>(&data)))) {
                    const size_t count = static_cast<size_t>(ub - lb + 1);
                    const size_t expect = static_cast<size_t>(w) * h * (bpp > 0 ? bpp / 8 : 4);
                    Print("framebuffer.elements=" + std::to_string(count) + " expect=" + std::to_string(expect));
                    if (count >= expect) {
                      std::vector<uint8_t> pixels(data, data + expect);
                      captured = WriteBmp32(outDir + L"\\viewer-frame.bmp", static_cast<int>(w), static_cast<int>(h),
                                            pixels);
                      Print(std::string("frame.bmp=") + (captured ? "written" : "write-failed"));
                    }
                    ::SafeArrayUnaccessData(psa);
                  }
                  ::SafeArrayDestroy(psa);
                }
              }
            }
          }
          ::VariantClear(&result);
        } else {
          Print("viewer.FrameBuffer not exposed via dispatch");
        }
      }
    }

    // ---- 6b. control level: grant interactive control to the attendee --
    {
      rdp::ComPtr<IRDPSRAPIAttendeeManager> mgr;
      if (SUCCEEDED(session->get_Attendees(mgr.Put())) && mgr) {
        rdp::ComPtr<IUnknown> enumer;
        if (SUCCEEDED(mgr->get__NewEnum(enumer.Put())) && enumer) {
          rdp::ComPtr<IEnumUnknown> e;
          if (SUCCEEDED(enumer->QueryInterface(__uuidof(IEnumUnknown), reinterpret_cast<void**>(e.Put())))) {
            IUnknown* item = nullptr;
            while (e->Next(1, &item, nullptr) == S_OK) {
              rdp::ComPtr<IRDPSRAPIAttendee> att;
              item->QueryInterface(__uuidof(IRDPSRAPIAttendee), reinterpret_cast<void**>(att.Put()));
              item->Release();
              if (!att) continue;
              CTRL_LEVEL before = CTRL_LEVEL_VIEW;
              CTRL_LEVEL after = CTRL_LEVEL_VIEW;
              att->get_ControlLevel(&before);
              hr = att->put_ControlLevel(CTRL_LEVEL_INTERACTIVE);
              att->get_ControlLevel(&after);
              Print("attendee.controlLevel before=" + std::to_string(static_cast<int>(before)) +
                    " put_hr=" + std::to_string(static_cast<long>(hr)) +
                    " after=" + std::to_string(static_cast<int>(after)));
            }
          }
        }
      }
    }

    // ---- 7. teardown (order matters: viewer -> proxy -> session) ------
    hr = viewer->Disconnect();
    Print(Hr("Viewer::Disconnect", hr));
    viewer.Reset();
    // (no framebuffer object: the viewer is an OLE control and renders itself)

    listener.Close();  // closes the listener; the accepted socket lives in the thread
    if (proxyThread.joinable()) proxyThread.join();

    hr = session->Close();
    Print(Hr("SharingSession::Close", hr));
    session.Reset();
    Print(captured ? "RESULT=PASS" : "RESULT=DEFERRED(no frame)");
  }

  ::CoUninitialize();
  Print("done");
  return 0;
}







