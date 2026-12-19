#include <cstdio>
#include <string>

#include "rdp/win32.h"

namespace rdp {
namespace {

thread_local char g_hrBuf[64];
thread_local char g_errBuf[96];

}  // namespace

const char* HResultName(HRESULT hr) {
  switch (static_cast<unsigned long>(hr)) {
    case 0x00000000ul: return "S_OK";
    case 0x00000001ul: return "S_FALSE";
    case 0x80004001ul: return "E_NOTIMPL";
    case 0x80004002ul: return "E_NOINTERFACE";
    case 0x80004003ul: return "E_POINTER";
    case 0x80004004ul: return "E_ABORT";
    case 0x80004005ul: return "E_FAIL";
    case 0x80070005ul: return "E_ACCESSDENIED";
    case 0x80070006ul: return "E_HANDLE";
    case 0x8007000Eul: return "E_OUTOFMEMORY";
    case 0x80070057ul: return "E_INVALIDARG";
    case 0x80040154ul: return "REGDB_E_CLASSNOTREG";
    case 0x800401F0ul: return "CO_E_NOTINITIALIZED";
    case 0x80040201ul: return "DISP_E_UNKNOWNNAME";
    case 0x80040200ul: return "DISP_E_MEMBERNOTFOUND";
    case 0x800706BAul: return "RPC_S_SERVER_UNAVAILABLE";
    case 0x800706BEul: return "RPC_S_CALL_FAILED";
    case 0x80010108ul: return "RPC_E_DISCONNECTED";
    case 0x8001010Eul: return "RPC_E_WRONG_THREAD";
    default: break;
  }
  _snprintf_s(g_hrBuf, sizeof(g_hrBuf), _TRUNCATE, "0x%08lX", static_cast<unsigned long>(hr));
  return g_hrBuf;
}

char* FormatLastError(DWORD err) {
  _snprintf_s(g_errBuf, sizeof(g_errBuf), _TRUNCATE, "%lu", static_cast<unsigned long>(err));
  return g_errBuf;
}

}  // namespace rdp
