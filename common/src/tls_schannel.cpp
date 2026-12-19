// common/src/tls_schannel.cpp — Native Windows Schannel TLS client for rdp::Socket.
// Zero third-party dependencies; /MT static CRT and Win7 SP1+ compatible.
#ifndef SECURITY_WIN32
#define SECURITY_WIN32
#endif

#include "rdp/net.h"

#include <schannel.h>
#include <security.h>
#include <wincrypt.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <vector>

#include "rdp/sha256.h"
#include "rdp/utf.h"

namespace rdp {

struct TlsState {
  CredHandle cred{};
  CtxtHandle ctx{};
  bool hasCred = false;
  bool hasCtx = false;
  SecPkgContext_StreamSizes sizes{};
  std::vector<char> encBuf;    // undecrypted ciphertext received from wire
  std::vector<char> plainBuf;  // decrypted plaintext ready for caller
  size_t plainOff = 0;
  bool eof = false;

  ~TlsState() {
    if (hasCtx) {
      ::DeleteSecurityContext(&ctx);
      hasCtx = false;
    }
    if (hasCred) {
      ::FreeCredentialsHandle(&cred);
      hasCred = false;
    }
  }
};

void TlsStateDeleter::operator()(TlsState* p) const { delete p; }

namespace {

int WaitRawFd(SOCKET s, bool forWrite, int timeoutMs) {
  fd_set set;
  FD_ZERO(&set);
  FD_SET(s, &set);
  timeval tv;
  timeval* ptv = nullptr;
  if (timeoutMs >= 0) {
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    ptv = &tv;
  }
  const int rc = forWrite ? ::select(0, nullptr, &set, nullptr, ptv)
                          : ::select(0, &set, nullptr, nullptr, ptv);
  if (rc == SOCKET_ERROR) return -1;
  return rc > 0 ? 1 : 0;
}

bool RawSendAll(SOCKET s, const void* data, size_t len, int timeoutMs, NetError* err) {
  const char* p = static_cast<const char*>(data);
  size_t left = len;
  const ULONGLONG deadline = timeoutMs > 0 ? ::GetTickCount64() + static_cast<ULONGLONG>(timeoutMs) : 0;
  while (left > 0) {
    int remain = -1;
    if (timeoutMs > 0) {
      const ULONGLONG now = ::GetTickCount64();
      if (now >= deadline) {
        if (err) err->Set(WSAETIMEDOUT, "tls send");
        return false;
      }
      remain = static_cast<int>(deadline - now);
    }
    const int ready = WaitRawFd(s, true, remain);
    if (ready != 1) {
      if (err) err->Set(ready == 0 ? WSAETIMEDOUT : ::WSAGetLastError(), "tls send wait");
      return false;
    }
    const int sent = ::send(s, p, static_cast<int>(left > 65536 ? 65536 : left), 0);
    if (sent == SOCKET_ERROR) {
      const int code = ::WSAGetLastError();
      if (code == WSAEWOULDBLOCK) continue;
      if (err) err->Set(code, "tls send");
      return false;
    }
    p += sent;
    left -= static_cast<size_t>(sent);
  }
  return true;
}

IoResult RawRecvSome(SOCKET s, void* buf, size_t cap, size_t* got, int timeoutMs, NetError* err) {
  if (got) *got = 0;
  const int ready = WaitRawFd(s, false, timeoutMs);
  if (ready == 0) return IoResult::kTimeout;
  if (ready < 0) {
    if (err) err->Set(::WSAGetLastError(), "tls recv wait");
    return IoResult::kError;
  }
  const int n = ::recv(s, static_cast<char*>(buf), static_cast<int>(cap), 0);
  if (n == 0) return IoResult::kEof;
  if (n == SOCKET_ERROR) {
    const int code = ::WSAGetLastError();
    if (code == WSAEWOULDBLOCK) return IoResult::kTimeout;
    if (err) err->Set(code, "tls recv");
    return IoResult::kError;
  }
  if (got) *got = static_cast<size_t>(n);
  return IoResult::kOk;
}

std::string NormalizeHex(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (unsigned char c : in) {
    if (std::isxdigit(c)) out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

// Human readable Schannel status for the common certificate failures, so a
// failed handshake tells the operator why instead of a bare HRESULT.
const char* TlsStatusText(SECURITY_STATUS ss) {
  switch (ss) {
    case SEC_E_UNTRUSTED_ROOT: return "untrusted root (self-signed or unknown CA)";
    case SEC_E_WRONG_PRINCIPAL: return "hostname mismatch";
    case SEC_E_CERT_EXPIRED: return "certificate expired";
    case SEC_E_CERT_UNKNOWN: return "certificate unknown";
    case SEC_E_ILLEGAL_MESSAGE: return "illegal message";
    case SEC_E_ALGORITHM_MISMATCH: return "algorithm mismatch";
    case SEC_E_NO_CREDENTIALS: return "no credentials";
    case SEC_E_TARGET_UNKNOWN: return "target unknown";
    case SEC_E_UNSUPPORTED_FUNCTION: return "unsupported function";
    default: return "certificate or protocol error";
  }
}

// A TLS record always starts with one of these content types. Anything else on
// the wire after a ClientHello means the peer is not speaking TLS at all.
bool IsTlsRecordType(unsigned char t) { return t == 20 || t == 21 || t == 22 || t == 23; }

// First bytes of a non-TLS reply, printable only (a plaintext relay answers with
// an ASCII "ERR 1 <code> ..." line). Used exclusively for diagnostics.
std::string PrintablePrefix(const std::vector<char>& data) {
  const size_t n = data.size() < 16 ? data.size() : 16;
  std::string out;
  out.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const unsigned char c = static_cast<unsigned char>(data[i]);
    out.push_back((c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '.');
  }
  return out;
}

}  // namespace

// Internal helpers declared in net.cpp
bool TlsHasBufferedRead(const TlsState* tls) {
  if (!tls) return false;
  return (tls->plainOff < tls->plainBuf.size()) || !tls->encBuf.empty() || tls->eof;
}

bool TlsSendAll(SOCKET s, TlsState* tls, const void* data, size_t len, int timeoutMs, NetError* err) {
  if (!tls || !tls->hasCtx) {
    if (err) err->Set(WSAENOTCONN, "TlsSendAll");
    return false;
  }
  const char* p = static_cast<const char*>(data);
  size_t left = len;
  const size_t maxMsg = tls->sizes.cbMaximumMessage > 0 ? tls->sizes.cbMaximumMessage : 16384;
  std::vector<char> frame(tls->sizes.cbHeader + maxMsg + tls->sizes.cbTrailer);
  const ULONGLONG deadline = timeoutMs > 0 ? ::GetTickCount64() + static_cast<ULONGLONG>(timeoutMs) : 0;

  while (left > 0) {
    int remain = -1;
    if (timeoutMs > 0) {
      const ULONGLONG now = ::GetTickCount64();
      if (now >= deadline) {
        if (err) err->Set(WSAETIMEDOUT, "tls encrypt send");
        return false;
      }
      remain = static_cast<int>(deadline - now);
    }
    const size_t chunk = left > maxMsg ? maxMsg : left;
    std::memcpy(frame.data() + tls->sizes.cbHeader, p, chunk);

    SecBuffer bufs[4] = {};
    bufs[0].pvBuffer = frame.data();
    bufs[0].cbBuffer = tls->sizes.cbHeader;
    bufs[0].BufferType = SECBUFFER_STREAM_HEADER;
    bufs[1].pvBuffer = frame.data() + tls->sizes.cbHeader;
    bufs[1].cbBuffer = static_cast<unsigned long>(chunk);
    bufs[1].BufferType = SECBUFFER_DATA;
    bufs[2].pvBuffer = frame.data() + tls->sizes.cbHeader + chunk;
    bufs[2].cbBuffer = tls->sizes.cbTrailer;
    bufs[2].BufferType = SECBUFFER_STREAM_TRAILER;
    bufs[3].BufferType = SECBUFFER_EMPTY;

    SecBufferDesc desc = {SECBUFFER_VERSION, 4, bufs};
    const SECURITY_STATUS ss = ::EncryptMessage(&tls->ctx, 0, &desc, 0);
    if (ss != SEC_E_OK) {
      if (err) {
        err->code = static_cast<int>(ss);
        err->text = "Schannel EncryptMessage failed";
      }
      return false;
    }
    const size_t total = bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
    if (!RawSendAll(s, frame.data(), total, remain, err)) return false;
    p += chunk;
    left -= chunk;
  }
  return true;
}

IoResult TlsRecvSome(SOCKET s, TlsState* tls, void* buf, size_t cap, size_t* got, int timeoutMs, NetError* err) {
  if (got) *got = 0;
  if (!tls || !tls->hasCtx) {
    if (err) err->Set(WSAENOTCONN, "TlsRecvSome");
    return IoResult::kError;
  }

  // 1. Drain buffered decrypted plaintext first.
  if (tls->plainOff < tls->plainBuf.size()) {
    const size_t avail = tls->plainBuf.size() - tls->plainOff;
    const size_t n = avail > cap ? cap : avail;
    std::memcpy(buf, tls->plainBuf.data() + tls->plainOff, n);
    tls->plainOff += n;
    if (tls->plainOff >= tls->plainBuf.size()) {
      tls->plainBuf.clear();
      tls->plainOff = 0;
    }
    if (got) *got = n;
    return IoResult::kOk;
  }
  if (tls->eof) return IoResult::kEof;

  const ULONGLONG deadline = timeoutMs > 0 ? ::GetTickCount64() + static_cast<ULONGLONG>(timeoutMs) : 0;
  char tmp[16384];

  for (;;) {
    // 2. Try to decrypt what we already have in encBuf.
    if (!tls->encBuf.empty()) {
      SecBuffer bufs[4] = {};
      bufs[0].pvBuffer = tls->encBuf.data();
      bufs[0].cbBuffer = static_cast<unsigned long>(tls->encBuf.size());
      bufs[0].BufferType = SECBUFFER_DATA;
      bufs[1].BufferType = SECBUFFER_EMPTY;
      bufs[2].BufferType = SECBUFFER_EMPTY;
      bufs[3].BufferType = SECBUFFER_EMPTY;
      SecBufferDesc desc = {SECBUFFER_VERSION, 4, bufs};

      const SECURITY_STATUS ss = ::DecryptMessage(&tls->ctx, &desc, 0, nullptr);
      if (ss == SEC_E_OK || ss == SEC_I_CONTEXT_EXPIRED || ss == SEC_I_RENEGOTIATE) {
        std::vector<char> extra;
        for (int i = 0; i < 4; ++i) {
          if (bufs[i].BufferType == SECBUFFER_DATA && bufs[i].cbBuffer > 0) {
            const char* dp = static_cast<const char*>(bufs[i].pvBuffer);
            tls->plainBuf.insert(tls->plainBuf.end(), dp, dp + bufs[i].cbBuffer);
          } else if (bufs[i].BufferType == SECBUFFER_EXTRA && bufs[i].cbBuffer > 0) {
            const char* ep = static_cast<const char*>(bufs[i].pvBuffer);
            extra.assign(ep, ep + bufs[i].cbBuffer);
          }
        }
        tls->encBuf.swap(extra);

        if (ss == SEC_I_CONTEXT_EXPIRED) {
          tls->eof = true;
        }
        if (tls->plainOff < tls->plainBuf.size()) {
          const size_t avail = tls->plainBuf.size() - tls->plainOff;
          const size_t n = avail > cap ? cap : avail;
          std::memcpy(buf, tls->plainBuf.data() + tls->plainOff, n);
          tls->plainOff += n;
          if (tls->plainOff >= tls->plainBuf.size()) {
            tls->plainBuf.clear();
            tls->plainOff = 0;
          }
          if (got) *got = n;
          return IoResult::kOk;
        }
        if (tls->eof) return IoResult::kEof;
        continue;
      }
      if (ss != SEC_E_INCOMPLETE_MESSAGE) {
        if (err) {
          err->code = static_cast<int>(ss);
          err->text = "Schannel DecryptMessage failed";
        }
        return IoResult::kError;
      }
    }

    // 3. Need more ciphertext from the underlying TCP socket.
    int remain = -1;
    if (timeoutMs == 0) {
      remain = 0;
    } else if (timeoutMs > 0) {
      const ULONGLONG now = ::GetTickCount64();
      if (now >= deadline) return IoResult::kTimeout;
      remain = static_cast<int>(deadline - now);
    }
    size_t r = 0;
    const IoResult rr = RawRecvSome(s, tmp, sizeof(tmp), &r, remain, err);
    if (rr == IoResult::kTimeout) return IoResult::kTimeout;
    if (rr == IoResult::kEof) {
      tls->eof = true;
      return IoResult::kEof;
    }
    if (rr != IoResult::kOk) return rr;
    tls->encBuf.insert(tls->encBuf.end(), tmp, tmp + r);
  }
}

void TlsShutdownWrite(SOCKET s, TlsState* tls) {
  if (!tls || !tls->hasCtx) return;
  DWORD type = SCHANNEL_SHUTDOWN;
  SecBuffer sb = {sizeof(type), SECBUFFER_TOKEN, &type};
  SecBufferDesc sbd = {SECBUFFER_VERSION, 1, &sb};
  if (::ApplyControlToken(&tls->ctx, &sbd) == SEC_E_OK) {
    SecBuffer outBuf = {0, SECBUFFER_TOKEN, nullptr};
    SecBufferDesc outDesc = {SECBUFFER_VERSION, 1, &outBuf};
    DWORD flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                  ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
    DWORD outFlags = 0;
    TimeStamp expiry{};
    const SECURITY_STATUS ss = ::InitializeSecurityContextW(
        &tls->cred, &tls->ctx, nullptr, flags, 0, 0, nullptr, 0, nullptr, &outDesc, &outFlags, &expiry);
    if (SUCCEEDED(ss) && outBuf.pvBuffer && outBuf.cbBuffer > 0) {
      NetError ignored;
      RawSendAll(s, outBuf.pvBuffer, outBuf.cbBuffer, 1500, &ignored);
      ::FreeContextBuffer(outBuf.pvBuffer);
    }
  }
}

bool Socket::UpgradeToTls(const std::string& serverName, bool insecureSkipVerify,
                          const std::string& expectedSha256Hex, int timeoutMs, NetError* err) {
  if (!valid()) {
    if (err) err->Set(WSAENOTSOCK, "UpgradeToTls");
    return false;
  }
  if (tls_) return true;

  std::unique_ptr<TlsState, TlsStateDeleter> state(new TlsState());
  const std::string wantPin = NormalizeHex(expectedSha256Hex);
  // Defense in depth: never silently trust a non-loopback certificate. An
  // unverified peer is acceptable only when a fingerprint pin is enforced or the
  // peer is loopback (local relay). Remote peers without a pin must go through
  // Windows chain + hostname validation (SCH_CRED_AUTO_CRED_VALIDATION).
  if (insecureSkipVerify && wantPin.empty() && !rdp::IsLoopbackHost(serverName)) {
    if (err) {
      err->code = static_cast<int>(SEC_E_CERT_UNKNOWN);
      err->text = "TLS refused: unverified certificate for non-loopback peer (no pin)";
    }
    return false;
  }
  const bool manualCertCheck = insecureSkipVerify || !wantPin.empty();

  SCHANNEL_CRED cred = {};
  cred.dwVersion = SCHANNEL_CRED_VERSION;
  cred.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT | SP_PROT_TLS1_3_CLIENT;
  cred.dwFlags = SCH_CRED_NO_DEFAULT_CREDS |
                 (manualCertCheck ? SCH_CRED_MANUAL_CRED_VALIDATION : SCH_CRED_AUTO_CRED_VALIDATION);

  TimeStamp expiry{};
  SECURITY_STATUS ss = ::AcquireCredentialsHandleW(
      nullptr, const_cast<LPWSTR>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND, nullptr, &cred, nullptr, nullptr,
      &state->cred, &expiry);
  if (ss != SEC_E_OK) {
    // Fallback for Win7/older builds without TLS 1.3 flag support.
    cred.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
    ss = ::AcquireCredentialsHandleW(
        nullptr, const_cast<LPWSTR>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND, nullptr, &cred, nullptr, nullptr,
        &state->cred, &expiry);
  }
  if (ss != SEC_E_OK) {
    if (err) {
      err->code = static_cast<int>(ss);
      err->text = "Schannel AcquireCredentialsHandle failed";
    }
    return false;
  }
  state->hasCred = true;

  DWORD reqFlags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                   ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
  if (manualCertCheck) reqFlags |= ISC_REQ_MANUAL_CRED_VALIDATION;

  std::wstring targetW = rdp::ToWide(serverName);
  const ULONGLONG deadline = timeoutMs > 0 ? ::GetTickCount64() + static_cast<ULONGLONG>(timeoutMs) : 0;

  // Initial ClientHello
  SecBuffer outBuf = {0, SECBUFFER_TOKEN, nullptr};
  SecBufferDesc outDesc = {SECBUFFER_VERSION, 1, &outBuf};
  DWORD outFlags = 0;
  ss = ::InitializeSecurityContextW(
      &state->cred, nullptr, targetW.empty() ? nullptr : const_cast<LPWSTR>(targetW.c_str()),
      reqFlags, 0, 0, nullptr, 0, &state->ctx, &outDesc, &outFlags, &expiry);
  if (ss != SEC_I_CONTINUE_NEEDED && ss != SEC_E_OK) {
    if (err) {
      err->code = static_cast<int>(ss);
      err->text = "TLS ClientHello failed";
    }
    return false;
  }
  state->hasCtx = true;

  if (outBuf.pvBuffer && outBuf.cbBuffer > 0) {
    const bool sent = RawSendAll(s_, outBuf.pvBuffer, outBuf.cbBuffer, timeoutMs, err);
    ::FreeContextBuffer(outBuf.pvBuffer);
    if (!sent) return false;
  }

  std::vector<char> inData;
  char tmp[16384];

  while (ss == SEC_I_CONTINUE_NEEDED || ss == SEC_E_INCOMPLETE_MESSAGE) {
    int remain = -1;
    if (timeoutMs > 0) {
      const ULONGLONG now = ::GetTickCount64();
      if (now >= deadline) {
        if (err) err->Set(WSAETIMEDOUT, "TLS handshake timeout");
        return false;
      }
      remain = static_cast<int>(deadline - now);
    }

    if (inData.empty() || ss == SEC_E_INCOMPLETE_MESSAGE) {
      size_t r = 0;
      const IoResult rr = RawRecvSome(s_, tmp, sizeof(tmp), &r, remain, err);
      if (rr != IoResult::kOk) {
        const bool reset = err && err->code == WSAECONNRESET;
        if (rr == IoResult::kEof || reset) {
          // Nothing that looks like a TLS record ever arrived: a plaintext peer
          // (or anything that is not a TLS server) looks exactly like this.
          if (err) {
            err->Set(reset ? WSAECONNRESET : 0,
                     "TLS handshake failed: peer closed the connection before any TLS record "
                     "(a plaintext relay does the same; check relayd -tls vs. the client tls= setting)");
          }
        } else if (err && err->empty()) {
          err->Set(WSAETIMEDOUT, "TLS handshake recv");
        }
        return false;
      }
      inData.insert(inData.end(), tmp, tmp + r);
    }

    // The peer answered our ClientHello. If the first byte is not a TLS record
    // content type the peer is not speaking TLS at all: a plaintext relay
    // replies "ERR 1 1002 ..." and Schannel would otherwise only surface a
    // generic "certificate or protocol error", hiding the real misconfiguration.
    if (!inData.empty() && !IsTlsRecordType(static_cast<unsigned char>(inData[0]))) {
      if (err) {
        err->code = static_cast<int>(SEC_E_ILLEGAL_MESSAGE);
        err->text = "TLS handshake failed: peer sent non-TLS data \"" + PrintablePrefix(inData) +
                    "\" — the relay is probably plaintext; start relayd with -tls/-tls-auto, "
                    "or clear tls= in the client config";
      }
      return false;
    }

    SecBuffer inBufs[2] = {};
    inBufs[0].pvBuffer = inData.data();
    inBufs[0].cbBuffer = static_cast<unsigned long>(inData.size());
    inBufs[0].BufferType = SECBUFFER_TOKEN;
    inBufs[1].BufferType = SECBUFFER_EMPTY;
    SecBufferDesc inDesc = {SECBUFFER_VERSION, 2, inBufs};

    SecBuffer outBufs[2] = {};
    outBufs[0].BufferType = SECBUFFER_TOKEN;
    outBufs[1].BufferType = SECBUFFER_ALERT;
    SecBufferDesc outDescLoop = {SECBUFFER_VERSION, 2, outBufs};

    ss = ::InitializeSecurityContextW(
        &state->cred, &state->ctx, targetW.empty() ? nullptr : const_cast<LPWSTR>(targetW.c_str()),
        reqFlags, 0, 0, &inDesc, 0, nullptr, &outDescLoop, &outFlags, &expiry);

    if (ss == SEC_E_OK || ss == SEC_I_CONTINUE_NEEDED) {
      if (outBufs[0].pvBuffer && outBufs[0].cbBuffer > 0) {
        const bool sent = RawSendAll(s_, outBufs[0].pvBuffer, outBufs[0].cbBuffer, remain, err);
        ::FreeContextBuffer(outBufs[0].pvBuffer);
        if (!sent) return false;
      }
      if (outBufs[1].pvBuffer) ::FreeContextBuffer(outBufs[1].pvBuffer);

      if (inBufs[1].BufferType == SECBUFFER_EXTRA && inBufs[1].cbBuffer > 0) {
        const size_t extraLen = inBufs[1].cbBuffer;
        const size_t consumed = inData.size() - extraLen;
        std::vector<char> leftover(inData.begin() + static_cast<ptrdiff_t>(consumed), inData.end());
        inData.swap(leftover);
      } else {
        inData.clear();
      }
    } else if (ss == SEC_E_INCOMPLETE_MESSAGE) {
      if (outBufs[0].pvBuffer) ::FreeContextBuffer(outBufs[0].pvBuffer);
      if (outBufs[1].pvBuffer) ::FreeContextBuffer(outBufs[1].pvBuffer);
      continue;
    } else {
      if (outBufs[0].pvBuffer) ::FreeContextBuffer(outBufs[0].pvBuffer);
      if (outBufs[1].pvBuffer) ::FreeContextBuffer(outBufs[1].pvBuffer);
      if (err) {
        err->code = static_cast<int>(ss);
        err->text = std::string("TLS handshake failed (") + TlsStatusText(ss) + ")";
      }
      return false;
    }
  }

  if (ss != SEC_E_OK) {
    if (err) {
      err->code = static_cast<int>(ss);
      err->text = "TLS handshake incomplete";
    }
    return false;
  }

  // Save any application data piggybacked after ServerFinished.
  if (!inData.empty()) state->encBuf.swap(inData);

  // Verify pinned SHA-256 certificate fingerprint if configured.
  if (!wantPin.empty()) {
    PCCERT_CONTEXT certCtx = nullptr;
    ss = ::QueryContextAttributesW(&state->ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &certCtx);
    if (ss != SEC_E_OK || !certCtx) {
      if (err) {
        err->code = static_cast<int>(ss);
        err->text = "无法获取服务器 TLS 证书";
      }
      return false;
    }
    const std::string gotPin = rdp::Sha256(certCtx->pbCertEncoded, certCtx->cbCertEncoded).Hex();
    ::CertFreeCertificateContext(certCtx);
    if (gotPin != wantPin) {
      if (err) {
        err->code = static_cast<int>(SEC_E_CERT_UNKNOWN);
        err->text = "TLS 证书指纹不匹配（got=" + gotPin.substr(0, 16) + "...）";
      }
      return false;
    }
  }

  ss = ::QueryContextAttributesW(&state->ctx, SECPKG_ATTR_STREAM_SIZES, &state->sizes);
  if (ss != SEC_E_OK) {
    if (err) {
      err->code = static_cast<int>(ss);
      err->text = "Schannel QueryContextAttributes(STREAM_SIZES) failed";
    }
    return false;
  }

  tls_ = std::move(state);
  return true;
}

bool AuthenticateRelayToken(Socket& s, const std::string& token, int timeoutMs, NetError* err) {
  if (token.empty()) return true;
  const std::string line = "AUTH 1 " + token + "\r\n";
  if (!SendAll(s, line.data(), line.size(), timeoutMs, err)) return false;
  std::string reply;
  const IoResult r = ReadLine(s, &reply, 512, timeoutMs, err);
  if (r != IoResult::kOk) {
    if (err && err->empty()) {
      if (r == IoResult::kTimeout) {
        err->code = WSAETIMEDOUT;
        err->text = "Relay 鉴权超时";
      } else {
        // A clean EOF and a reset are both reported here: the relay closed before
        // answering AUTH, so nothing told us *why*. The caller turns this into an
        // actionable hint (TLS switch mismatch, token, middlebox).
        err->code = WSAECONNRESET;
        err->text = std::string("Relay 在鉴权阶段直接断开连接（") +
                    (r == IoResult::kEof ? "对端关闭了连接，未返回 AUTHOK/ERR" : "连接被重置") + "）";
      }
    }
    return false;
  }
  if (reply != "AUTHOK 1") {
    if (err) {
      err->code = WSAEACCES;
      err->text = "Relay 鉴权被拒绝（Token 无效或缺失）: " + reply;
    }
    return false;
  }
  return true;
}

}  // namespace rdp
