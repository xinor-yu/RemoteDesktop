// prototypes/p0_sharing.cpp — P0-02 probe: can this machine create an RDP Sharing session
// and produce an invitation? Prints HRESULTs and the real invitation so P0-04 can be
// built on observed data instead of guesses.
//
// Usage: p0_sharing.exe [out-dir]
// Exit codes: 0 = sharing session created and invitation read, 2 = COM setup failed,
//             3 = CoCreateInstance failed, 4 = Open failed, 5 = CreateInvitation failed.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <rdpencomapi.h>

#include "rdp/log.h"
#include "rdp/utf.h"
#include "rdp/win32.h"

namespace {

void Print(const std::string& s) {
  std::printf("%s\n", s.c_str());
  std::fflush(stdout);
  rdp::Logger::Instance().Info("p0_sharing", s);
}

std::string HrLine(const char* what, HRESULT hr) {
  char buf[256];
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%-28s hr=0x%08lX (%s)", what, static_cast<unsigned long>(hr),
              rdp::HResultName(hr));
  return buf;
}

bool WriteFileBytes(const std::wstring& path, const std::string& data) {
  HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  BOOL ok = ::WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
  ::CloseHandle(h);
  return ok && written == data.size();
}

std::string HexDump(const std::string& s, size_t maxBytes) {
  static const char* kHex = "0123456789abcdef";
  std::string out;
  size_t n = s.size() < maxBytes ? s.size() : maxBytes;
  out.reserve(n * 3);
  for (size_t i = 0; i < n; ++i) {
    unsigned char b = static_cast<unsigned char>(s[i]);
    if (i) out.push_back(' ');
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0F]);
  }
  if (s.size() > n) out.append(" ...");
  return out;
}

// The connection string is a BSTR. Depending on the platform it may contain
// UTF-16LE text; detect a NUL-heavy pattern and convert accordingly.
std::string BstrToUtf8(BSTR b) {
  const UINT len = ::SysStringLen(b);
  if (!b || len == 0) return std::string();
  // A BSTR is UTF-16LE by definition.
  return rdp::ToUtf8(std::wstring(b, len));
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const std::wstring outDir = (argc > 1) ? argv[1] : L"artifacts\\p0-02";
  ::CreateDirectoryW(outDir.c_str(), nullptr);
  rdp::Logger::Instance().SetLevel(rdp::LogLevel::kDebug);
  rdp::Logger::Instance().SetFile((outDir + L"\\p0_sharing.log").c_str());

  Print("== P0-02 RDP Sharing (IRDPSRAPISession) probe ==");
  Print("exe=" + std::string("p0_sharing") + " pid=" + std::to_string(::GetCurrentProcessId()));

  HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  Print(HrLine("CoInitializeEx", hr));
  if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return 2;

  // Resolve the COM class through its registered ProgID so we do not need a .lib.
  CLSID clsid{};
  hr = ::CLSIDFromProgID(L"Rdpcomapi.RDPSession", &clsid);
  Print(HrLine("CLSIDFromProgID(RDPSession)", hr));
  if (FAILED(hr)) {
    Print("FATAL: Rdpcomapi.RDPSession is not registered on this system");
    ::CoUninitialize();
    return 3;
  }
  wchar_t clsidText[64] = {};
  ::StringFromGUID2(clsid, clsidText, 64);
  Print("CLSID=" + rdp::ToUtf8(clsidText));

  rdp::ComPtr<IRDPSRAPISharingSession> session;
  hr = ::CoCreateInstance(clsid, nullptr, CLSCTX_ALL, __uuidof(IRDPSRAPISharingSession),
                          reinterpret_cast<void**>(session.Put()));
  Print(HrLine("CoCreateInstance(SharingSession)", hr));
  if (FAILED(hr)) {
    ::CoUninitialize();
    return 3;
  }
  Print("step=created");

  // Session properties are optional; report failures instead of hiding them.
  rdp::ComPtr<IRDPSRAPISessionProperties> props;
  if (SUCCEEDED(session->get_Properties(props.Put()))) {
    Print("props=available");
    VARIANT v;
    ::VariantInit(&v);
    if (SUCCEEDED(props->get_Property(BSTR(SysAllocString(L"Port")), &v))) {
      Print("prop.Port=" + std::to_string(v.lVal));
      ::VariantClear(&v);
    } else {
      Print("prop.Port=<unavailable>");
    }
  } else {
    Print("props=unavailable");
  }

  hr = session->Open();
  Print(HrLine("SharingSession::Open", hr));
  if (FAILED(hr)) {
    ::CoUninitialize();
    return 4;
  }
  Print("step=open");
  ::Sleep(500);

  rdp::ComPtr<IRDPSRAPIInvitationManager> invMgr;
  hr = session->get_Invitations(invMgr.Put());
  Print(HrLine("get_Invitations", hr));

  rdp::ComPtr<IRDPSRAPIInvitation> invitation;
  if (invMgr) {
    // CreateInvitation(authString, groupName, password, attendeeLimit, out)
    BSTR auth = ::SysAllocString(L"rdp-demo");
    BSTR group = ::SysAllocString(L"");
    BSTR pwd = ::SysAllocString(L"");
    hr = invMgr->CreateInvitation(auth, group, pwd, 5, invitation.Put());
    ::SysFreeString(auth);
    ::SysFreeString(group);
    ::SysFreeString(pwd);
    Print(HrLine("CreateInvitation", hr));
  }
  if (!invitation) {
    ::CoUninitialize();
    return 5;
  }

  BSTR conn = nullptr;
  hr = invitation->get_ConnectionString(&conn);
  Print(HrLine("get_ConnectionString", hr));
  if (FAILED(hr) || !conn) {
    session->Close();
    ::CoUninitialize();
    return 5;
  }

  const UINT bstrLen = ::SysStringLen(conn);
  const std::string utf8 = BstrToUtf8(conn);
  Print("invitation.bstrLen=" + std::to_string(bstrLen));
  Print("invitation.utf8Len=" + std::to_string(utf8.size()));
  Print("invitation.utf8=" + utf8);
  Print("invitation.firstBytes=" + HexDump(std::string(reinterpret_cast<const char*>(conn), bstrLen * sizeof(wchar_t)), 64));

  const std::string txtPath = rdp::ToUtf8(outDir) + "\\invitation-sample.txt";
  WriteFileBytes(rdp::ToWide(txtPath), utf8);
  Print("written=" + txtPath);

  ::SysFreeString(conn);
  invitation.Reset();

  hr = session->Close();
  Print(HrLine("SharingSession::Close", hr));
  session.Reset();
  ::CoUninitialize();
  Print("step=done");
  return 0;
}




