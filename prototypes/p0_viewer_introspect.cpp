// prototypes/p0_viewer_introspect.cpp — dump the RDPViewer / RDPSession dispatch surface.
// The SDK header does not declare a rendering entry point for IRDPSRAPIViewer, so the
// real method set is read from the object's own type information instead of guessing.
#include <cstdio>
#include <string>

#include <oaidl.h>
#include <rdpencomapi.h>

#include "rdp/log.h"
#include "rdp/utf.h"
#include "rdp/win32.h"

namespace {

std::string Hr(const char* what, HRESULT h) {
  char buf[256];
  _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%-34s hr=0x%08lX (%s)", what, static_cast<unsigned long>(h),
              rdp::HResultName(h));
  return buf;
}

const char* KindName(DWORD kind) {
  switch (kind) {
    case INVOKE_FUNC: return "method";
    case INVOKE_PROPERTYGET: return "propget";
    case INVOKE_PROPERTYPUT: return "propput";
    case INVOKE_PROPERTYPUTREF: return "propputref";
    default: return "?";
  }
}

void DumpTypeInfo(ITypeInfo* ti, const char* label) {
  TYPEATTR* ta = nullptr;
  if (!ti || FAILED(ti->GetTypeAttr(&ta)) || !ta) return;
  std::printf("---- %s: %u functions, %u vars\n", label, ta->cFuncs, ta->cVars);
  std::printf("     typekind=%d\n", static_cast<int>(ta->typekind));
  for (unsigned i = 0; i < ta->cFuncs; ++i) {
    FUNCDESC* fd = nullptr;
    if (FAILED(ti->GetFuncDesc(i, &fd)) || !fd) continue;
    BSTR name = nullptr;
    unsigned names = 0;
    if (SUCCEEDED(ti->GetNames(fd->memid, &name, 1, &names)) && name) {
      std::printf("  #%-4u %-11s dispid=%-5d args=%d  %s\n", i, KindName(fd->invkind), fd->memid, fd->cParams,
                  rdp::ToUtf8(name).c_str());
      ::SysFreeString(name);
    }
    ti->ReleaseFuncDesc(fd);
  }
  for (unsigned i = 0; i < ta->cVars; ++i) {
    VARDESC* vd = nullptr;
    if (FAILED(ti->GetVarDesc(i, &vd)) || !vd) continue;
    BSTR name = nullptr;
    unsigned names = 0;
    if (SUCCEEDED(ti->GetNames(vd->memid, &name, 1, &names)) && name) {
      std::printf("  var  dispid=%-5d %s\n", vd->memid, rdp::ToUtf8(name).c_str());
      ::SysFreeString(name);
    }
    ti->ReleaseVarDesc(vd);
  }
  ti->ReleaseTypeAttr(ta);
  std::printf("\n");
}

IUnknown* CreateByProgId(const wchar_t* progId, REFIID iid) {
  CLSID clsid{};
  if (FAILED(::CLSIDFromProgID(progId, &clsid))) return nullptr;
  IUnknown* out = nullptr;
  if (FAILED(::CoCreateInstance(clsid, nullptr, CLSCTX_ALL, iid, reinterpret_cast<void**>(&out)))) return nullptr;
  return out;
}

}  // namespace

int wmain() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  std::printf("%s\n", Hr("CoInitializeEx", hr).c_str());

  // --- viewer object surface
  IUnknown* viewer = CreateByProgId(L"Rdpvcomapi.RDPViewer", __uuidof(IUnknown));
  std::printf("viewer=%p\n", static_cast<void*>(viewer));
  if (viewer) {
    rdp::ComPtr<IDispatch> disp;
    if (SUCCEEDED(viewer->QueryInterface(__uuidof(IDispatch), reinterpret_cast<void**>(disp.Put())))) {
      ITypeInfo* ti = nullptr;
      if (SUCCEEDED(disp->GetTypeInfo(0, LOCALE_USER_DEFAULT, &ti)) && ti) {
        DumpTypeInfo(ti, "IRDPSRAPIViewer (Rdpvcomapi.RDPViewer)");
        ti->Release();
      } else {
        std::printf("viewer: no type info on IDispatch\n");
      }
      // try the dispatch-level property used by the RDPViewer control
      DISPID id = 0;
      LPOLESTR names[] = {const_cast<LPOLESTR>(L"FrameBuffer")};
      if (SUCCEEDED(disp->GetIDsOfNames(IID_NULL, names, 1, LOCALE_USER_DEFAULT, &id))) {
        std::printf("viewer supports 'FrameBuffer' dispid=%d\n", id);
      } else {
        std::printf("viewer does NOT expose 'FrameBuffer'\n");
      }
      LPOLESTR names2[] = {const_cast<LPOLESTR>(L"AttachToWindow")};
      if (SUCCEEDED(disp->GetIDsOfNames(IID_NULL, names2, 1, LOCALE_USER_DEFAULT, &id))) {
        std::printf("viewer supports 'AttachToWindow' dispid=%d\n", id);
      } else {
        std::printf("viewer does NOT expose 'AttachToWindow'\n");
      }
      LPOLESTR names3[] = {const_cast<LPOLESTR>(L"SetRenderingSurface")};
      if (SUCCEEDED(disp->GetIDsOfNames(IID_NULL, names3, 1, LOCALE_USER_DEFAULT, &id))) {
        std::printf("viewer supports 'SetRenderingSurface' dispid=%d\n", id);
      } else {
        std::printf("viewer does NOT expose 'SetRenderingSurface'\n");
      }
    }
    // does it implement OLE embedding (host it as a control)?
    OLECHAR* riidText = nullptr;
    for (REFIID riid : {__uuidof(IOleObject), __uuidof(IOleInPlaceObject), __uuidof(IOleWindow),
                        __uuidof(IRDPSRAPIViewer), __uuidof(IRDPSRAPIFrameBuffer)}) {
      void* p = nullptr;
      HRESULT q = viewer->QueryInterface(riid, &p);
      if (SUCCEEDED(q)) {
        ::StringFromIID(riid, &riidText);
        std::printf("viewer QI %s -> OK\n", rdp::ToUtf8(riidText).c_str());
        ::CoTaskMemFree(riidText);
        static_cast<IUnknown*>(p)->Release();
      }
    }
    viewer->Release();
  }

  // --- session object surface (frame buffer / virtual channel / attendees)
  IUnknown* sess = CreateByProgId(L"Rdpcomapi.RDPSession", __uuidof(IUnknown));
  if (sess) {
    rdp::ComPtr<IDispatch> disp;
    if (SUCCEEDED(sess->QueryInterface(__uuidof(IDispatch), reinterpret_cast<void**>(disp.Put())))) {
      ITypeInfo* ti = nullptr;
      if (SUCCEEDED(disp->GetTypeInfo(0, LOCALE_USER_DEFAULT, &ti)) && ti) {
        DumpTypeInfo(ti, "IRDPSRAPISharingSession (Rdpcomapi.RDPSession)");
        ti->Release();
      }
    }
    sess->Release();
  }

  ::CoUninitialize();
  return 0;
}


