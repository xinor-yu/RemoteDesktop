// prototypes/p0_session_probe.cpp — KI-11 root cause probe.
//
// Test A: Windows session / window station / desktop of this process.
// Test B: IRDPSRAPISharingSession2::get_FrameBuffer pixel sampling (Win10+ only;
//         report UNSUPPORTED instead of a failure when the QI fails).
// Test C: change the desktop while sampling, to see whether the framebuffer and the
//         RDP byte counters react.
//
// Exit codes: 0 = probe ran (see RESULT lines), 2 = COM/session failure.
#include <cstdio>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include <rdpencomapi.h>

#include "rdp/log.h"
#include "rdp/sha256.h"
#include "rdp/utf.h"
#include "rdp/win32.h"

namespace {

volatile LONG g_windowRun = 1;
HWND g_window = nullptr;

void Print(const std::string& s) {
  std::printf("%s\n", s.c_str());
  std::fflush(stdout);
  rdp::Logger::Instance().Info("p0_session_probe", s);
}

std::string Hr(const char* what, HRESULT h) {
  char buf[256];
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%-34s hr=0x%08lX (%s)", what, static_cast<unsigned long>(h),
              rdp::HResultName(h));
  return buf;
}

std::string UserObjectName(HANDLE h, int index) {
  DWORD need = 0;
  ::GetUserObjectInformationW(h, index, nullptr, 0, &need);
  if (need == 0) return std::string();
  std::vector<wchar_t> buf(need / sizeof(wchar_t) + 1, 0);
  if (!::GetUserObjectInformationW(h, index, buf.data(), need, &need)) return std::string();
  return rdp::ToUtf8(buf.data());
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_PAINT) {
    PAINTSTRUCT ps;
    HDC dc = ::BeginPaint(hwnd, &ps);
    HBRUSH brush = ::CreateSolidBrush(static_cast<COLORREF>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA)));
    ::FillRect(dc, &ps.rcPaint, brush);
    ::DeleteObject(brush);
    ::EndPaint(hwnd, &ps);
    return 0;
  }
  if (msg == WM_DESTROY) {
    ::PostQuitMessage(0);
    return 0;
  }
  return ::DefWindowProcW(hwnd, msg, wp, lp);
}

// A visible window that changes colour, so the desktop actually changes pixels.
unsigned __stdcall WindowThread(void*) {
  WNDCLASSW wc = {};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = ::GetModuleHandleW(nullptr);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  wc.lpszClassName = L"p0SessionProbeWindow";
  ::RegisterClassW(&wc);
  g_window = ::CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"KI-11 desktop change",
                               WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 900, 600, nullptr, nullptr,
                               wc.hInstance, nullptr);
  if (!g_window) return 1;
  ::ShowWindow(g_window, SW_SHOW);
  ::UpdateWindow(g_window);

  int tick = 0;
  while (::InterlockedCompareExchange(&g_windowRun, 1, 1) == 1) {
    const unsigned char phase = static_cast<unsigned char>((tick * 37) & 0xFF);
    COLORREF color = RGB(255, phase, 255 - phase);  // high luminance, changes every tick
    ::SetWindowLongPtrW(g_window, GWLP_USERDATA, static_cast<LONG_PTR>(color));
    ::SetWindowPos(g_window, HWND_TOPMOST, 100 + (tick % 5) * 40, 100 + (tick % 3) * 30, 900, 600,
                   SWP_SHOWWINDOW | SWP_NOACTIVATE);
    ::InvalidateRect(g_window, nullptr, TRUE);
    ::UpdateWindow(g_window);
    ++tick;
    ::Sleep(700);
  }
  ::DestroyWindow(g_window);
  return 0;
}

struct FrameStats {
  long width = 0;
  long height = 0;
  long bpp = 0;
  size_t bytes = 0;
  unsigned long long sumLum = 0;
  size_t nonBlack = 0;
  std::string digest;
  std::string note;
};

// Samples the Sharing Session's own frame buffer (server side capture path).
FrameStats SampleFrameBuffer(IRDPSRAPIFrameBuffer* fb) {
  FrameStats st;
  if (!fb) {
    st.note = "no framebuffer";
    return st;
  }
  if (FAILED(fb->get_Width(&st.width)) || FAILED(fb->get_Height(&st.height)) || FAILED(fb->get_Bpp(&st.bpp))) {
    st.note = "get_Width/Height/Bpp failed";
    return st;
  }
  if (st.width <= 0 || st.height <= 0) {
    st.note = "zero dimensions";
    return st;
  }
  SAFEARRAY* psa = nullptr;
  HRESULT hr = fb->GetFrameBufferBits(0, 0, st.width, st.height, &psa);
  if (FAILED(hr) || !psa) {
    char buf[128];
    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "GetFrameBufferBits failed hr=0x%08lX (%s)",
                static_cast<unsigned long>(hr), rdp::HResultName(hr));
    st.note = buf;
    return st;
  }
  BYTE* data = nullptr;
  long lb = 0, ub = 0;
  if (SUCCEEDED(::SafeArrayGetLBound(psa, 1, &lb)) && SUCCEEDED(::SafeArrayGetUBound(psa, 1, &ub)) &&
      SUCCEEDED(::SafeArrayAccessData(psa, reinterpret_cast<void**>(&data)))) {
    st.bytes = static_cast<size_t>(ub - lb + 1);
    const size_t bppBytes = st.bpp > 0 ? static_cast<size_t>(st.bpp / 8) : 4;
    const size_t pixels = st.bytes / (bppBytes > 0 ? bppBytes : 1);
    for (size_t i = 0; i < pixels; ++i) {
      const BYTE* px = data + i * bppBytes;
      const unsigned lum = (px[0] + px[1] + px[2]) / 3;
      st.sumLum += lum;
      if (px[0] + px[1] + px[2] > 30) ++st.nonBlack;
    }
    rdp::Sha256Ctx ctx;
    ctx.Update(data, st.bytes);
    st.digest = ctx.FinalHex().substr(0, 12);
    ::SafeArrayUnaccessData(psa);
    st.note = "ok";
  } else {
    st.note = "SAFEARRAY access failed";
  }
  ::SafeArrayDestroy(psa);
  return st;
}

HRESULT CreateSharingSession(rdp::ComPtr<IRDPSRAPISharingSession>* session, rdp::ComPtr<IRDPSRAPIInvitation>* invite) {
  CLSID clsid{};
  HRESULT hr = ::CLSIDFromProgID(L"Rdpcomapi.RDPSession", &clsid);
  if (FAILED(hr)) return hr;
  hr = ::CoCreateInstance(clsid, nullptr, CLSCTX_ALL, __uuidof(IRDPSRAPISharingSession),
                          reinterpret_cast<void**>(session->Put()));
  if (FAILED(hr)) return hr;
  hr = (*session)->Open();
  if (FAILED(hr)) return hr;
  rdp::ComPtr<IRDPSRAPIInvitationManager> mgr;
  if (SUCCEEDED((*session)->get_Invitations(mgr.Put())) && mgr) {
    BSTR auth = ::SysAllocString(L"ki11");
    BSTR group = ::SysAllocString(L"");
    BSTR pwd = ::SysAllocString(L"");
    hr = mgr->CreateInvitation(auth, group, pwd, 5, invite->Put());
    ::SysFreeString(auth);
    ::SysFreeString(group);
    ::SysFreeString(pwd);
  }
  return hr;
}

// Dedicated STA thread with a message loop: the documented requirement for the
// Sharing Session (one instance per Winlogon session, STA, message pumping).
void SharingThread(const std::wstring& inviteOut, int samples) {
  HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  Print(Hr("sta.CoInitializeEx", hr));
  {
    rdp::ComPtr<IRDPSRAPISharingSession> session;
    rdp::ComPtr<IRDPSRAPIInvitation> invite;
    hr = CreateSharingSession(&session, &invite);
    Print(Hr("session.create+open+invite", hr));
    if (FAILED(hr) || !session) {
      ::CoUninitialize();
      return;
    }
    if (!inviteOut.empty() && invite) {
      BSTR conn = nullptr;
      if (SUCCEEDED(invite->get_ConnectionString(&conn)) && conn) {
        const std::string text = rdp::ToUtf8(std::wstring(conn, ::SysStringLen(conn)));
        ::SysFreeString(conn);
        HANDLE h = ::CreateFileW(inviteOut.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
          DWORD written = 0;
          ::WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
          ::CloseHandle(h);
        }
        Print("invitation.written=" + rdp::ToUtf8(inviteOut) + " len=" + std::to_string(text.size()));
      }
    }

    rdp::ComPtr<IRDPSRAPISharingSession2> session2;
    HRESULT qi = session->QueryInterface(__uuidof(IRDPSRAPISharingSession2),
                                        reinterpret_cast<void**>(session2.Put()));
    Print(Hr("QI IRDPSRAPISharingSession2", qi));
    if (FAILED(qi) || !session2) {
      Print("FRAMEBUFFER=UNSUPPORTED (interface not available on this OS/build)");
      session->Close();
      ::CoUninitialize();
      return;
    }

    rdp::ComPtr<IRDPSRAPIFrameBuffer> fb;
    HRESULT fbh = session2->get_FrameBuffer(fb.Put());
    Print(Hr("SharingSession2::get_FrameBuffer", fbh));
    if (FAILED(fbh) || !fb) {
      Print("FRAMEBUFFER=UNAVAILABLE hr=0x" +
            std::to_string(static_cast<unsigned long>(fbh)));
      session->Close();
      ::CoUninitialize();
      return;
    }

    for (int i = 0; i < samples; ++i) {
      MSG msg;
      for (int k = 0; k < 20; ++k) {  // pump the STA message queue
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
          ::TranslateMessage(&msg);
          ::DispatchMessageW(&msg);
        }
        ::Sleep(10);
      }
      FrameStats st = SampleFrameBuffer(fb.Get());
      char line[512];
      const double avg = (st.bytes > 0 && st.bpp > 0)
                             ? (static_cast<double>(st.sumLum) / static_cast<double>(st.bytes / (st.bpp / 8)))
                             : 0.0;
      const double nonBlackRatio =
          (st.bytes > 0 && st.bpp > 0)
              ? (100.0 * static_cast<double>(st.nonBlack) / static_cast<double>(st.bytes / (st.bpp / 8)))
              : 0.0;
      _snprintf_s(line, sizeof(line), _TRUNCATE,
                  "sample=%d %ldx%ld bpp=%ld bytes=%u avgLum=%.1f nonBlack=%.1f%% digest=%s note=%s", i + 1,
                  st.width, st.height, st.bpp, static_cast<unsigned>(st.bytes), avg, nonBlackRatio,
                  st.digest.c_str(), st.note.c_str());
      Print(line);
      ::Sleep(900);
    }

    session->Close();
    session.Reset();
  }
  ::CoUninitialize();
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const std::wstring inviteOut = (argc > 1) ? argv[1] : L"artifacts\\ki11\\invitation.txt";
  const int samples = (argc > 2) ? _wtoi(argv[2]) : 10;
  rdp::Logger::Instance().SetLevel(rdp::LogLevel::kDebug);
  Print("=== KI-11 session/framebuffer probe ===");

  DWORD pid = ::GetCurrentProcessId();
  DWORD sessionId = 0;
  ::ProcessIdToSessionId(pid, &sessionId);
  const DWORD consoleSession = ::WTSGetActiveConsoleSessionId();
  Print("process.pid=" + std::to_string(pid) + " process.sessionId=" + std::to_string(sessionId) +
        " console.sessionId=" + std::to_string(consoleSession) +
        (sessionId == consoleSession ? " (interactive console session)" : " (NOT the console session)"));

  HWINSTA wsta = ::GetProcessWindowStation();
  HDESK desk = ::GetThreadDesktop(::GetCurrentThreadId());
  Print("windowStation=" + UserObjectName(wsta, UOI_NAME) + " desktop=" + UserObjectName(desk, UOI_NAME));

  HDESK input = ::OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS | DESKTOP_SWITCHDESKTOP);
  if (input) {
    Print("OpenInputDesktop=ok name=" + UserObjectName(input, UOI_NAME));
  } else {
    Print("OpenInputDesktop=FAILED err=" + std::to_string(::GetLastError()));
  }

  DWORD mySession = 0;
  ::ProcessIdToSessionId(::GetCurrentProcessId(), &mySession);
  Print(mySession == consoleSession ? "SESSION_CHECK=PASS (server runs in the active console session)"
                                    : "SESSION_CHECK=FAIL (server is NOT in the active console session)");

  std::thread win(WindowThread, nullptr);
  ::Sleep(1200);

  std::thread sta(SharingThread, inviteOut, samples);
  sta.join();

  ::InterlockedExchange(&g_windowRun, 0);
  if (win.joinable()) win.join();

  Print("probe.done");
  return 0;
}

