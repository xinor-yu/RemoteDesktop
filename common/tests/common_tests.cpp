// common/tests/common_tests.cpp — self contained unit tests for the common library.
// Build: scripts\build\build.ps1 -Target tests   -> build\<arch>\<cfg>\common_tests.exe
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "rdp/ask_grant.h"
#include "rdp/invitation.h"
#include "rdp/log.h"
#include "rdp/net.h"
#include "rdp/paths.h"
#include "rdp/sidechannel.h"
#include "rdp/protocol.h"
#include "rdp/sha256.h"
#include "rdp/utf.h"
#include "rdp/xml.h"

namespace {

int g_checks = 0;
int g_failures = 0;
const char* g_current = "";

void Fail(const char* file, int line, const std::string& what) {
  ++g_failures;
  std::printf("FAIL [%s] %s:%d  %s\n", g_current, file, line, what.c_str());
}

#define CHECK(cond)                                                             \
  do {                                                                          \
    ++g_checks;                                                                 \
    if (!(cond)) Fail(__FILE__, __LINE__, std::string("CHECK(" #cond ")"));      \
  } while (0)

#define CHECK_EQ_STR(a, b)                                                       \
  do {                                                                          \
    ++g_checks;                                                                 \
    const std::string va = (a), vb = (b);                                        \
    if (va != vb) Fail(__FILE__, __LINE__, "expected '" + vb + "' got '" + va + "'"); \
  } while (0)

#define CHECK_EQ_INT(a, b)                                                       \
  do {                                                                          \
    ++g_checks;                                                                 \
    const long long va = (long long)(a), vb = (long long)(b);                    \
    if (va != vb) Fail(__FILE__, __LINE__, "expected " + std::to_string(vb) + " got " + std::to_string(va)); \
  } while (0)

#define TEST(name)                 \
  static void name();              \
  static void Run_##name() {       \
    g_current = #name;             \
    name();                        \
  }                                \
  static void name()

// ---------------------------------------------------------------- sha256
TEST(Sha256Vectors) {
  CHECK_EQ_STR(rdp::Sha256("").Hex(), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK_EQ_STR(rdp::Sha256("abc").Hex(), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK_EQ_STR(rdp::Sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq").Hex(),
               "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  // one block boundary: 55, 56, 64 bytes
  std::string a(55, 'a'), b(56, 'a'), c(64, 'a');
  rdp::Sha256Ctx ctx;
  ctx.Update(a.data(), a.size());
  CHECK_EQ_STR(ctx.FinalHex(), rdp::Sha256(a).Hex());
  rdp::Sha256Ctx ctx2;
  ctx2.Update(b.data(), b.size());
  CHECK_EQ_STR(ctx2.FinalHex(), rdp::Sha256(b).Hex());
  rdp::Sha256Ctx ctx3;
  ctx3.Update(c.data(), 10);
  ctx3.Update(c.data() + 10, c.size() - 10);
  CHECK_EQ_STR(ctx3.FinalHex(), rdp::Sha256(c).Hex());
  CHECK_EQ_INT(rdp::Sha256("abc").Hex().size(), 64u);
}

// ---------------------------------------------------------------- log helpers
TEST(LogRedaction) {
  CHECK_EQ_STR(rdp::RedactKey("0123456789abcdef").substr(0, 4), "0123");
  CHECK(rdp::RedactKey("0123456789abcdef").find("456789") == std::string::npos);
  CHECK_EQ_INT(rdp::Sha8("abc").size(), 8u);
  const std::string invite = "<E><A Host=\"10.0.0.1\"/></E>";
  const std::string red = rdp::RedactInvite(invite);
  CHECK(red.find("10.0.0.1") == std::string::npos);
  CHECK(red.find("len=") != std::string::npos);
  CHECK_EQ_STR(rdp::Sanitize("a\r\nb\tc"), "a|b|c");
}

// ---------------------------------------------------------------- utf
TEST(UtfRoundTrip) {
  const std::wstring w = L"远程桌面 RDP ✓";
  CHECK_EQ_STR(rdp::ToUtf8(rdp::ToWide(rdp::ToUtf8(w))), rdp::ToUtf8(w));
  CHECK_EQ_STR(rdp::ToUtf8(L"abc"), "abc");
  CHECK(rdp::ToWide("abc") == L"abc");
  CHECK(rdp::ToWide(rdp::ToUtf8(w)) == w);
}

// ---------------------------------------------------------------- protocol
using rdp::proto::Err;
using rdp::proto::Message;

TEST(ProtocolValidators) {
  CHECK(rdp::proto::ValidKey("12345678"));
  CHECK(rdp::proto::ValidKey("abcDEF_09-xyz"));
  CHECK(!rdp::proto::ValidKey("short"));
  CHECK(!rdp::proto::ValidKey(std::string(65, 'a')));
  CHECK(!rdp::proto::ValidKey("has space1"));
  CHECK(!rdp::proto::ValidKey("bad!chars12"));
  CHECK(rdp::proto::ValidName("server-1.local"));
  CHECK(!rdp::proto::ValidName(""));
  CHECK(!rdp::proto::ValidName(std::string(33, 'a')));
  CHECK(rdp::proto::ValidHexId("0123456789abcdef", 16));
  CHECK(!rdp::proto::ValidHexId("0123456789ABCDEF", 16));
  uint64_t v = 0;
  CHECK(rdp::proto::ValidDecimal("12345", 5, &v));
  CHECK_EQ_INT(v, 12345);
  CHECK(!rdp::proto::ValidDecimal("123456", 5, &v));
  CHECK(!rdp::proto::ValidDecimal("12a", 5, &v));
}

TEST(ProtocolParseReg) {
  Message m;
  Err e = Err::kNone;
  std::string d;
  CHECK(rdp::proto::ParseMessage("REG 1 12345678 my-server", &m, &e, &d));
  CHECK_EQ_STR(m.type, "REG");
  CHECK_EQ_INT(m.version, 1);
  CHECK_EQ_INT(m.ArgCount(), 2u);
  CHECK_EQ_STR(m.Arg(0), "12345678");
  CHECK_EQ_STR(m.Arg(1), "my-server");
}

TEST(ProtocolParseErrors) {
  Message m;
  Err e = Err::kNone;
  std::string d;
  CHECK(!rdp::proto::ParseMessage("REG 2 12345678 s", &m, &e, &d));
  CHECK(e == Err::kBadVersion);
  CHECK(!rdp::proto::ParseMessage("REG  1 x", &m, &e, &d));  // double space
  CHECK(e == Err::kBadMessage);
  // generic parser: "REG 1" is syntactically valid; arg-count checks belong to the
  // role handler (relay answers 1002 BAD_MESSAGE for a REG without a key).
  CHECK(rdp::proto::ParseMessage("REG 1", &m, &e, &d));
  CHECK_EQ_INT(m.ArgCount(), 0u);
  CHECK(!rdp::proto::ParseMessage("REG 1 a\tb c", &m, &e, &d));
  CHECK(e == Err::kBadMessage);
  CHECK(!rdp::proto::ParseMessage(std::string(600, 'A'), &m, &e, &d));
  CHECK(e == Err::kBadMessage);
  CHECK(!rdp::proto::ParseMessage("reg 1 x y", &m, &e, &d));  // lowercase type
  CHECK(e == Err::kBadMessage);
  CHECK(!rdp::proto::ParseMessage("", &m, &e, &d));
  CHECK(e == Err::kBadMessage);
  // unknown but well formed messages are accepted (forward compatibility)
  CHECK(rdp::proto::ParseMessage("FUTURE 1 a b", &m, &e, &d));
  CHECK_EQ_STR(m.type, "FUTURE");
}

TEST(ProtocolBuilders) {
  CHECK_EQ_STR(rdp::proto::BuildOkAck(), "OK 1\r\n");
  CHECK_EQ_STR(rdp::proto::BuildMatch("0123456789abcdef"), "MATCH 1 0123456789abcdef\r\n");
  CHECK_EQ_STR(rdp::proto::BuildErr(Err::kNoServer, "NO_SERVER"), "ERR 1 1005 NO_SERVER\r\n");
  CHECK_EQ_STR(rdp::proto::BuildPing(), "PING 1\r\n");
  CHECK_EQ_STR(rdp::proto::BuildReg("12345678", "srv"), "REG 1 12345678 srv\r\n");
  CHECK_EQ_STR(rdp::proto::BuildWait("0123456789abcdef", 30), "WAIT 1 0123456789abcdef 30\r\n");
  CHECK_EQ_STR(rdp::proto::BuildJoin("0123456789abcdef", "cli"), "JOIN 1 0123456789abcdef cli\r\n");
  CHECK_EQ_STR(rdp::proto::ErrName(Err::kSuperseded), "SUPERSEDED");
  CHECK(rdp::proto::ErrFromCode(1004) == Err::kBadSlot);
}

TEST(ProtocolInvitePrelude) {
  const std::string payload = "<E><A Host=\"1.2.3.4\" Port=\"9000\"/></E>";
  const std::string frame = rdp::proto::BuildInvitePrelude(payload);
  const std::string expectHeader = "INVITE 1 " + std::to_string(payload.size()) + "\r\n";
  CHECK_EQ_STR(frame.substr(0, expectHeader.size()), expectHeader);
  CHECK_EQ_INT(frame.size(), expectHeader.size() + payload.size());
  CHECK(rdp::proto::BuildInvitePrelude("").empty());
  CHECK_EQ_INT(rdp::proto::RandomHex(8).size(), 16u);
  CHECK(rdp::proto::RandomHex(8) != rdp::proto::RandomHex(8));
}

// ---------------------------------------------------------------- net
TEST(NetLoopbackTcp) {
  CHECK(rdp::InitializeSockets());
  rdp::Socket listener;
  rdp::NetError err;
  CHECK(rdp::ListenTcp("127.0.0.1", 0, 4, &listener, &err));
  const uint16_t port = listener.LocalPort();
  CHECK(port != 0);

  rdp::Socket client;
  CHECK(rdp::ConnectTcp("127.0.0.1", port, 2000, &client, &err));
  rdp::Socket server;
  CHECK(rdp::AcceptSocket(listener, 2000, &server, &err));

  const std::string msg = "hello-rDP-远程";
  CHECK(rdp::SendAll(client, msg.data(), msg.size(), 2000, &err));
  std::string got(msg.size(), '\0');
  CHECK(rdp::RecvExact(server, &got[0], got.size(), 2000, &err) == rdp::IoResult::kOk);
  CHECK_EQ_STR(got, msg);

  std::string line;
  CHECK(rdp::SendAll(server, "PING 1\r\n", 8, 2000, &err));
  CHECK(rdp::ReadLine(client, &line, 512, 2000, &err) == rdp::IoResult::kOk);
  CHECK_EQ_STR(line, "PING 1");

  // bounded line: 600 bytes without terminator must be rejected
  std::string big(600, 'x');
  CHECK(rdp::SendAll(server, big.data(), big.size(), 2000, &err));
  CHECK(rdp::ReadLine(client, &line, 512, 2000, &err) == rdp::IoResult::kError);
}

// ---------------------------------------------------------------- TLS policy
TEST(TlsPeerPolicy) {
  // A remote peer without a pin must never be treated as "unverified ok".
  CHECK(!rdp::TlsAllowUnverifiedPeer("120.26.62.220", ""));
  CHECK(!rdp::TlsAllowUnverifiedPeer("example.com", ""));
  CHECK(!rdp::TlsAllowUnverifiedPeer("192.168.5.5", ""));
  CHECK(!rdp::TlsAllowUnverifiedPeer("8.8.8.8", ""));
  // A pin always selects manual validation + strict fingerprint comparison.
  CHECK(rdp::TlsAllowUnverifiedPeer("120.26.62.220", "00112233445566778899aabbccddeeff"));
  // Loopback is the only unverified-without-pin case (local relay only).
  CHECK(rdp::TlsAllowUnverifiedPeer("127.0.0.1", ""));
  CHECK(rdp::TlsAllowUnverifiedPeer("127.255.255.255", ""));
  CHECK(rdp::TlsAllowUnverifiedPeer("::1", ""));
  CHECK(rdp::TlsAllowUnverifiedPeer("localhost", ""));
  // Loopback detection must not over-match.
  CHECK(rdp::IsLoopbackHost("127.0.0.1"));
  CHECK(rdp::IsLoopbackHost("127.10.20.30"));
  CHECK(rdp::IsLoopbackHost("::1"));
  CHECK(rdp::IsLoopbackHost("localhost"));
  CHECK(!rdp::IsLoopbackHost("::2"));
  CHECK(!rdp::IsLoopbackHost("0.0.0.0"));
  CHECK(!rdp::IsLoopbackHost("192.168.1.1"));
  CHECK(!rdp::IsLoopbackHost("120.26.62.220"));
  CHECK(!rdp::IsLoopbackHost("example.com"));
  CHECK(!rdp::IsLoopbackHost(""));
}

// Live Schannel certificate-validation test. Driven by environment variables so
// the default unit-test run stays completely offline:
//   RDP_TLS_TEST_HOST    host/IP of the TLS relay to dial (unset -> skip)
//   RDP_TLS_TEST_PORT    TCP port (default 7443)
//   RDP_TLS_TEST_PIN     optional SHA-256 pin (hex); empty/absent = no pin
//   RDP_TLS_TEST_EXPECT  "ok" or "fail"
//   RDP_TLS_TEST_MODE    "connect" (default, uses ConnectRelaySocket) or
//                        "raw-unverified" (calls UpgradeToTls with
//                        insecureSkipVerify=true and no pin, to document the
//                        Schannel "manual validation" behaviour and the guard)
TEST(TlsClientValidation) {
  const char* host = std::getenv("RDP_TLS_TEST_HOST");
  if (!host || !*host) return;  // offline run: nothing to check

  const char* portStr = std::getenv("RDP_TLS_TEST_PORT");
  const char* pinEnv = std::getenv("RDP_TLS_TEST_PIN");
  const char* expectEnv = std::getenv("RDP_TLS_TEST_EXPECT");
  const char* modeEnv = std::getenv("RDP_TLS_TEST_MODE");
  const uint16_t port = static_cast<uint16_t>(portStr && *portStr ? std::atoi(portStr) : 7443);
  const std::string wantPin = pinEnv ? pinEnv : "";
  const bool wantOk = expectEnv && std::string(expectEnv) == "ok";
  const bool rawUnverified = modeEnv && std::string(modeEnv) == "raw-unverified";

  rdp::InitializeSockets();
  rdp::Socket sock;
  rdp::NetError err;
  bool ok = false;
  if (rawUnverified) {
    // Deliberately exercise the unsafe "manual validation, no pin" path. This is
    // what the old IP-literal shortcut relied on; the guard must reject it for a
    // non-loopback peer.
    ok = rdp::ConnectTcp(host, port, 5000, &sock, &err) &&
         sock.UpgradeToTls(host, true, std::string(), 5000, &err);
  } else {
    rdp::RelayTransport transport;
    transport.tls = true;
    transport.tlsPin = wantPin;
    ok = rdp::ConnectRelaySocket(host, port, transport, 5000, &sock, &err);
  }
  ++g_checks;
  if (ok != wantOk) {
    Fail(__FILE__, __LINE__,
         std::string("TLS connect host=") + host + " pin=" + (wantPin.empty() ? "<none>" : "<set>") +
             " mode=" + (rawUnverified ? "raw-unverified" : "connect") +
             " expected=" + (wantOk ? "ok" : "fail") + " got=" + (ok ? "ok" : "fail") +
             " code=" + std::to_string(err.code) + " detail=" + err.text);
  } else {
    std::printf("TLS case: host=%s pin=%s mode=%s expected=%s -> %s (%s)\n", host,
                wantPin.empty() ? "<none>" : "<set>", rawUnverified ? "raw-unverified" : "connect",
                wantOk ? "ok" : "fail", ok ? "ok" : "fail", err.text.c_str());
  }
}

// ---------------------------------------------------------------- xml
TEST(XmlRoundTrip) {
  rdp::xml::Document doc;
  std::string err;
  const std::string src =
      "<?xml version=\"1.0\"?><E A=\"1 &amp; 2\" B='x'><T><L P=\"9\" N=\"::1\"/></T></E>";
  CHECK(rdp::xml::Parse(src, &doc, &err));
  CHECK_EQ_STR(doc.declaration, "<?xml version=\"1.0\"?>");
  CHECK(doc.root.Is("e"));  // case insensitive local-name compare
  CHECK_EQ_STR(doc.root.AttrOr("a", ""), "1 & 2");
  const std::string out = doc.Serialize();
  CHECK(out.find("<L P=\"9\" N=\"::1\"/>") != std::string::npos);
  CHECK(out.find("A=\"1 &amp; 2\"") != std::string::npos);
}

TEST(XmlRejectsMalformed) {
  rdp::xml::Document doc;
  std::string err;
  CHECK(!rdp::xml::Parse("<E><A></E>", &doc, &err));            // mismatched
  CHECK(!rdp::xml::Parse("<E A=1></E>", &doc, &err));           // unquoted value
  CHECK(!rdp::xml::Parse("<E/><F/>", &doc, &err));              // trailing content
  CHECK(!rdp::xml::Parse("not xml", &doc, &err));               // no root
  CHECK(!rdp::xml::Parse("<E A=\"&bogus;\"/>", &doc, &err));     // unknown entity
  CHECK(!rdp::xml::Parse("<E A=\"1\" A=\"2\"/>", &doc, &err));   // duplicate attr
  CHECK(!rdp::xml::Parse("", &doc, &err));                       // empty
}

// ---------------------------------------------------------------- invitation (P0-04)
namespace {

// Sanitized copy of a real invitation captured by prototypes/p0_sharing.exe
// (structure and attribute shapes preserved; ticket/cert replaced with fakes).
const char* kInviteSample =
    "<E><A KH=\"AAAABBBBCCCCDDDDEEEEFFFFGGGGHHHH=\" "
    "KH2=\"sha256:0000000000000000000000000000000000000000000000000000000000000000=\" "
    "CE=\"MIICzjCCAbagAwIBAgIQHiEzqDOgZ4dPIJWxn0JwoTANBgkqhkiG9w0BAQsFADAQ&#xA;"
    "MQ4wDAYDVQQDEwV4aW5vcjAeFw0yNjEyMDExMDU0MDFaFw0yNzA2MDIxMDU0MDFa&#xA;"
    "MBAxDjAMBgNVBAMTBXhpbm9yMIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKC&#xA;"
    "AQEApCDPRyR63UoEfzj00jcales0khOApHnTpF/JNy6dDzJANXpEN1AFx4psVROj\" ID=\"rdp-demo\"/>"
    "<C><T ID=\"1\" SID=\"0\">"
    "<L P=\"50593\" N=\"fe80::edef:ac91:c3b7:1d6a%24\"/>"
    "<L P=\"50595\" N=\"fe80::7811:7fdc:970a:3e1d%7\"/>"
    "<L P=\"50598\" N=\"192.0.2.10\"/>"
    "</T></C></E>";

}  // namespace

TEST(InvitationParse) {
  rdp::Invitation inv;
  rdp::InviteError err = rdp::InviteError::kNone;
  std::string detail;
  CHECK(inv.Parse(kInviteSample, &err, &detail));
  CHECK_EQ_INT(inv.EndpointCount(), 3);
  CHECK_EQ_INT(inv.Endpoints()[0].port, 50593);
  CHECK_EQ_STR(inv.Endpoints()[0].address, "fe80::edef:ac91:c3b7:1d6a%24");
  CHECK_EQ_STR(inv.Endpoints()[2].address, "192.0.2.10");
  CHECK_EQ_STR(inv.GroupId(), "rdp-demo");
  CHECK(rdp::LooksLikeInvitation(kInviteSample));
  CHECK(rdp::LooksLikeInvitation("  \r\n<E/>"));
  CHECK(!rdp::LooksLikeInvitation("<A/>"));
  CHECK(!rdp::LooksLikeInvitation(""));
}

TEST(InvitationRewrite) {
  rdp::Invitation inv;
  rdp::InviteError err = rdp::InviteError::kNone;
  std::string detail;
  CHECK(inv.Parse(kInviteSample, &err, &detail));

  std::string rewritten;
  CHECK(inv.RewriteToLoopback("127.0.0.1", 45001, &rewritten, &err, &detail));
  CHECK(rewritten.find("<L P=\"45001\" N=\"127.0.0.1\"/>") != std::string::npos);
  CHECK(rewritten.find("fe80::") == std::string::npos);
  CHECK(rewritten.find("192.0.2.10") == std::string::npos);
  // ticket must survive untouched
  CHECK(rewritten.find("KH=\"AAAABBBBCCCCDDDDEEEEFFFFGGGGHHHH=\"") != std::string::npos);
  CHECK(rewritten.find("ID=\"rdp-demo\"") != std::string::npos);
  CHECK(rewritten.find("MIICzjCCAbagAwIBAgIQHiEzqDOgZ4dPIJWxn0Jw") != std::string::npos);

  rdp::Invitation again;
  CHECK(again.Parse(rewritten, &err, &detail));
  CHECK_EQ_INT(again.EndpointCount(), 1);
  CHECK_EQ_INT(again.Endpoints()[0].port, 45001);
  CHECK_EQ_STR(again.Endpoints()[0].address, "127.0.0.1");

  // rewriting the rewritten document is stable
  std::string twice;
  CHECK(again.RewriteToLoopback("127.0.0.1", 45001, &twice, &err, &detail));
  CHECK_EQ_STR(twice, rewritten);
}

TEST(InvitationRejectsBadInput) {
  rdp::Invitation inv;
  rdp::InviteError err = rdp::InviteError::kNone;
  std::string detail;
  CHECK(!inv.Parse("", &err, &detail));
  CHECK(err == rdp::InviteError::kEmpty);
  CHECK(!inv.Parse("<A><B/></A>", &err, &detail));
  CHECK(err == rdp::InviteError::kNotAnInvitation);
  CHECK(!inv.Parse("<E><A></E>", &err, &detail));
  CHECK(err == rdp::InviteError::kInvalidXml);
  CHECK(!inv.Parse("<E><C><T ID=\"1\"/></C></E>", &err, &detail));
  CHECK(err == rdp::InviteError::kNoEndpoint);
  CHECK(!inv.Parse("<E><C><T><L P=\"abc\" N=\"1.2.3.4\"/></T></C></E>", &err, &detail));
  CHECK(err == rdp::InviteError::kBadEndpoint);
  CHECK(!inv.Parse("<E><C><T><L P=\"70000\" N=\"1.2.3.4\"/></T></C></E>", &err, &detail));
  CHECK(err == rdp::InviteError::kBadEndpoint);
  std::string oversized(70 * 1024, 'x');
  CHECK(!inv.Parse(oversized, &err, &detail));
  CHECK(err == rdp::InviteError::kTooLarge);
}

// ---------------------------------------------------------------- paths
TEST(PathNormalize) {
  std::string out;
  rdp::path::PathError e = rdp::path::PathError::kNone;
  CHECK(rdp::path::NormalizeRelative("a/b.txt", &out, &e));
  CHECK_EQ_STR(out, "a\\b.txt");
  CHECK(rdp::path::NormalizeRelative("a\\b\\c", &out, &e));
  CHECK_EQ_STR(out, "a\\b\\c");
  CHECK(rdp::path::NormalizeRelative("./a//b/./c.txt", &out, &e));
  CHECK_EQ_STR(out, "a\\b\\c.txt");

  CHECK(!rdp::path::NormalizeRelative("../etc/passwd", &out, &e));
  CHECK(e == rdp::path::PathError::kTraversal);
  CHECK(!rdp::path::NormalizeRelative("a/../../b", &out, &e));
  CHECK(e == rdp::path::PathError::kTraversal);
  CHECK(!rdp::path::NormalizeRelative("C:\\Windows", &out, &e));
  CHECK(e == rdp::path::PathError::kDriveLetter);
  CHECK(!rdp::path::NormalizeRelative("\\\\server\\share", &out, &e));
  CHECK(e == rdp::path::PathError::kAbsolute);
  CHECK(!rdp::path::NormalizeRelative("/etc/passwd", &out, &e));
  CHECK(e == rdp::path::PathError::kAbsolute);
  CHECK(!rdp::path::NormalizeRelative("con", &out, &e));
  CHECK(e == rdp::path::PathError::kReservedName);
  CHECK(!rdp::path::NormalizeRelative("a/lpt1.txt", &out, &e));
  CHECK(e == rdp::path::PathError::kReservedName);
  CHECK(!rdp::path::NormalizeRelative("a/b.", &out, &e));
  CHECK(e == rdp::path::PathError::kTrailingDotOrSpace);
  CHECK(!rdp::path::NormalizeRelative("a/b ", &out, &e));
  CHECK(e == rdp::path::PathError::kTrailingDotOrSpace);
  CHECK(!rdp::path::NormalizeRelative("a/b|c", &out, &e));
  CHECK(e == rdp::path::PathError::kInvalidChar);
  CHECK(!rdp::path::NormalizeRelative("", &out, &e));
  CHECK(e == rdp::path::PathError::kEmpty);
  CHECK(!rdp::path::NormalizeRelative(".", &out, &e));
  CHECK(e == rdp::path::PathError::kEmpty);
}

TEST(PathJoinUnder) {
  const std::wstring base = L"C:\\demo\\downloads";
  std::wstring full;
  rdp::path::PathError e = rdp::path::PathError::kNone;
  CHECK(rdp::path::JoinUnder(base, "a/b.txt", &full, &e));
  CHECK(rdp::path::IsWithin(base, full));
  CHECK(full.find(L"downloads\\a\\b.txt") != std::wstring::npos);
  CHECK(!rdp::path::JoinUnder(base, "../../windows/system32/x.dll", &full, &e));
  CHECK(rdp::path::IsWithin(base, L"C:\\demo\\downloads\\x"));
  CHECK(!rdp::path::IsWithin(base, L"C:\\demo\\downloads2\\x"));
  CHECK(rdp::path::IsWithin(base, base + L"\\sub"));
}

// ---------------------------------------------------------------- side channel
TEST(SideChannelRoundTrip) {
  std::string frame;
  std::string err;
  const std::vector<std::string> args = {"/c", "echo hello"};
  rdp::sc::Message req = rdp::sc::MakeExecRequest(7, "t00000007", "bat.run", args);
  CHECK(req.Encode(&frame, &err));
  CHECK_EQ_INT(frame.size() >= rdp::sc::kHeaderSize, true);
  CHECK_EQ_INT(static_cast<unsigned char>(frame[0]), 'S');
  CHECK_EQ_INT(static_cast<unsigned char>(frame[1]), 'C');

  rdp::sc::Message got;
  CHECK(got.Decode(frame, &err));
  CHECK(got.type() == rdp::sc::Type::kExecReq);
  CHECK_EQ_INT(got.req_id(), 7u);
  std::string task, cmd;
  CHECK(got.GetString(rdp::sc::Tag::kTaskId, &task));
  CHECK_EQ_STR(task, "t00000007");
  CHECK(got.GetString(rdp::sc::Tag::kCommand, &cmd));
  CHECK_EQ_STR(cmd, "bat.run");
  const auto all = got.GetAllStrings(rdp::sc::Tag::kArg);
  CHECK_EQ_INT(all.size(), 2u);
  CHECK_EQ_STR(all[1], "echo hello");
}

TEST(SideChannelRejects) {
  std::string err;
  rdp::sc::Message m;
  std::string frame;
  // short
  CHECK(!m.Decode("SC", &err));
  // bad magic
  std::string bad = "XX";
  bad.append(10, '\0');
  CHECK(!m.Decode(bad, &err));
  // unknown type
  std::string frame2;
  rdp::sc::Message ok(rdp::sc::Type::kPing);
  CHECK(ok.Encode(&frame2, &err));
  frame2[3] = static_cast<char>(0x7F);
  CHECK(!m.Decode(frame2, &err));
  // oversized field must fail to encode
  rdp::sc::Message big(rdp::sc::Type::kFileData);
  big.AddRaw(rdp::sc::Tag::kData, std::string(5000, 'x'));
  CHECK(!big.Encode(&frame2, &err));
  // result codes round trip
  rdp::sc::Message resp = rdp::sc::MakeExecResponse(1, "t00000001", rdp::sc::Result::kDenied, "denied", "out",
                                                    "err", 5);
  CHECK(resp.Encode(&frame2, &err));
  rdp::sc::Message back;
  CHECK(back.Decode(frame2, &err));
  uint8_t r = 0;
  CHECK(back.GetU8(rdp::sc::Tag::kResult, &r));
  CHECK_EQ_INT(r, static_cast<int>(rdp::sc::Result::kDenied));
  uint32_t code = 0;
  CHECK(back.GetU32(rdp::sc::Tag::kExitCode, &code));
  CHECK_EQ_INT(code, 5u);
  CHECK(rdp::sc::Message::ValidTaskId("t00000001"));
  CHECK(!rdp::sc::Message::ValidTaskId("bad id!"));
}

// ---------------------------------------------------------------- ask grant
TEST(ParseAskGrantField) {
  std::string id;
  CHECK(rdp::proto::ParseAskGrant("askgrant=0123456789abcdef", &id));
  CHECK_EQ_STR(id, "0123456789abcdef");
  // well-formed id is consumed even when the out pointer is null (no crash)
  CHECK(rdp::proto::ParseAskGrant("askgrant=0123456789abcdef", nullptr));
  // absent prefix
  CHECK(!rdp::proto::ParseAskGrant("0123456789abcdef", &id));
  CHECK_EQ_STR(id, "");
  // wrong prefix
  CHECK(!rdp::proto::ParseAskGrant("grant=0123456789abcdef", &id));
  // wrong length
  CHECK(!rdp::proto::ParseAskGrant("askgrant=0123456789abcde", &id));
  CHECK(!rdp::proto::ParseAskGrant("askgrant=0123456789abcdef0", &id));
  // non-hex / uppercase hex
  CHECK(!rdp::proto::ParseAskGrant("askgrant=0123456789abcdeg", &id));
  CHECK(!rdp::proto::ParseAskGrant("askgrant=0123456789ABCDEF", &id));
  // empty and too-short fields
  CHECK(!rdp::proto::ParseAskGrant("", &id));
  CHECK(!rdp::proto::ParseAskGrant("askgrant=", &id));
  // trailing junk is not a valid 16-hex value
  CHECK(!rdp::proto::ParseAskGrant("askgrant=0123456789abcdef extra", &id));
}

TEST(AskGrantStoreSingleUse) {
  rdp::AskGrantStore store;
  const std::string id = "0123456789abcdef";
  // unknown id never consumes
  CHECK(!store.Consume(id));
  store.Record(id);
  CHECK_EQ_INT(store.Size(), 1u);
  CHECK(store.Consume(id));       // first use
  CHECK(!store.Consume(id));      // already consumed -> rejected
  CHECK_EQ_INT(store.Size(), 0u);
  // empty id is never recorded and never consumes
  store.Record("");
  CHECK(!store.Consume(""));
  CHECK_EQ_INT(store.Size(), 0u);
}

TEST(AskGrantStoreClearAndTtl) {
  uint64_t now = 1000;
  rdp::AskGrantStore store(/*ttl_ms=*/60, [&now]() { return now; });
  const std::string id = "0123456789abcdef";

  // Before TTL: still valid.
  store.Record(id);           // recorded at 1000
  CHECK_EQ_INT(store.Size(), 1u);
  now = 1059;                 // 59ms elapsed (< 60)
  CHECK(store.Consume(id));   // valid -> consumed exactly once
  CHECK_EQ_INT(store.Size(), 0u);

  // Explicit clear drops a live id.
  store.Record(id);           // recorded at 1059
  store.Clear(id);
  CHECK(!store.Consume(id));
  CHECK_EQ_INT(store.Size(), 0u);

  // TTL expiry: an id past its lifetime is never consumable.
  now = 2000;
  store.Record(id);           // recorded at 2000
  CHECK_EQ_INT(store.Size(), 1u);
  now = 2060;                 // exactly at TTL boundary -> expired
  CHECK(!store.Consume(id));
  CHECK_EQ_INT(store.Size(), 0u);

  // Sweep drops stale entries.
  now = 3000;
  store.Record(id);
  store.Record("fedcba9876543210");
  now = 3100;                 // both stale (100ms >= 60ms)
  store.Sweep();
  CHECK_EQ_INT(store.Size(), 0u);
}

// A plaintext relay answers the TLS ClientHello with an ASCII PROTO-1 line. The
// handshake must fail AND the error must name the real cause instead of a bare
// "certificate or protocol error" (P3).
TEST(TlsPlaintextPeerIsDiagnosed) {
  CHECK(rdp::InitializeSockets());
  rdp::Socket listener;
  rdp::NetError err;
  CHECK(rdp::ListenTcp("127.0.0.1", 0, 4, &listener, &err));
  const uint16_t port = listener.LocalPort();
  CHECK(port != 0);

  std::thread peer([&listener]() {
    rdp::Socket s;
    rdp::NetError perr;
    if (!rdp::AcceptSocket(listener, 3000, &s, &perr)) return;
    // Drain the whole ClientHello (a few hundred bytes) before replying: unread
    // data in the receive queue would turn the later close into an RST that
    // discards the reply we are about to write.
    char buf[4096] = {};
    size_t got = 0;
    while (rdp::RecvSome(s, buf, sizeof(buf), &got, 300, &perr) == rdp::IoResult::kOk && got > 0) {
    }
    const char* reply = "ERR 1 1002 BAD_MESSAGE\r\n";
    rdp::SendAll(s, reply, std::strlen(reply), 3000, &perr);
    // Keep the socket open until the client gives up (see above).
    rdp::RecvSome(s, buf, sizeof(buf), &got, 2000, &perr);
    s.Close();
  });

  rdp::Socket sock;
  CHECK(rdp::ConnectTcp("127.0.0.1", port, 2000, &sock, &err));
  rdp::NetError tlsErr;
  const bool ok = sock.UpgradeToTls("127.0.0.1", true, std::string(), 3000, &tlsErr);
  ++g_checks;
  if (ok) {
    Fail(__FILE__, __LINE__, "TLS handshake against a plaintext peer must fail");
  } else {
    ++g_checks;
    if (tlsErr.text.find("non-TLS") == std::string::npos) {
      Fail(__FILE__, __LINE__, "TLS error must name non-TLS data, got: " + tlsErr.text);
    }
    ++g_checks;
    if (tlsErr.text.find("plaintext") == std::string::npos) {
      Fail(__FILE__, __LINE__, "TLS error must hint at a plaintext relay, got: " + tlsErr.text);
    }
  }
  sock.Close();
  peer.join();
  listener.Close();
}

// A peer that accepts TLS-shaped bytes and hangs up without ever answering must
// also be reported as "not a TLS peer", not as a bare socket error.
TEST(TlsPeerClosingBeforeRecordIsDiagnosed) {
  CHECK(rdp::InitializeSockets());
  rdp::Socket listener;
  rdp::NetError err;
  CHECK(rdp::ListenTcp("127.0.0.1", 0, 4, &listener, &err));
  const uint16_t port = listener.LocalPort();

  std::thread peer([&listener]() {
    rdp::Socket s;
    rdp::NetError perr;
    if (!rdp::AcceptSocket(listener, 3000, &s, &perr)) return;
    char buf[4096] = {};
    size_t got = 0;
    while (rdp::RecvSome(s, buf, sizeof(buf), &got, 300, &perr) == rdp::IoResult::kOk && got > 0) {
    }
    s.Close();  // no TLS record ever written back
  });

  rdp::Socket sock;
  CHECK(rdp::ConnectTcp("127.0.0.1", port, 2000, &sock, &err));
  rdp::NetError tlsErr;
  const bool ok = sock.UpgradeToTls("127.0.0.1", true, std::string(), 3000, &tlsErr);
  ++g_checks;
  if (ok) {
    Fail(__FILE__, __LINE__, "TLS handshake must fail when the peer hangs up");
  } else {
    ++g_checks;
    if (tlsErr.text.find("plaintext") == std::string::npos) {
      Fail(__FILE__, __LINE__, "error must hint at a plaintext/absent TLS peer, got: " + tlsErr.text);
    }
  }
  sock.Close();
  peer.join();
  listener.Close();
}

}  // namespace

int main() {
  Run_Sha256Vectors();
  Run_LogRedaction();
  Run_UtfRoundTrip();
  Run_ProtocolValidators();
  Run_ProtocolParseReg();
  Run_ProtocolParseErrors();
  Run_ProtocolBuilders();
  Run_ProtocolInvitePrelude();
  Run_NetLoopbackTcp();
  Run_TlsPeerPolicy();
  Run_TlsPlaintextPeerIsDiagnosed();
  Run_TlsPeerClosingBeforeRecordIsDiagnosed();
  Run_TlsClientValidation();
  Run_XmlRoundTrip();
  Run_XmlRejectsMalformed();
  Run_InvitationParse();
  Run_InvitationRewrite();
  Run_InvitationRejectsBadInput();
  Run_PathNormalize();
  Run_PathJoinUnder();
  Run_SideChannelRoundTrip();
  Run_SideChannelRejects();
  Run_ParseAskGrantField();
  Run_AskGrantStoreSingleUse();
  Run_AskGrantStoreClearAndTtl();

  std::printf("\n%u checks, %d failures\n", static_cast<unsigned>(g_checks), g_failures);
  if (g_failures == 0) {
    std::printf("ALL TESTS PASSED\n");
    return 0;
  }
  std::printf("TESTS FAILED\n");
  return 1;
}





