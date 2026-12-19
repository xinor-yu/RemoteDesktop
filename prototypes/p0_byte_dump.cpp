// prototypes/p0_byte_dump.cpp — capture and classify the bytes between the RDP
// Viewer and the Sharing listener (KI-11 item 6).
//
// Usage: p0_byte_dump.exe <listen-ip> <listen-port> <target-ip> <target-port> <seconds>
// Prints per-direction totals plus a record-type histogram, so we can tell whether
// the listener ever emits graphics data (TPKT/MCS) or only TLS/control bytes.
#include <cstdio>
#include <cstdint>
#include <map>
#include <mutex>
#include <vector>
#include <string>
#include <chrono>
#include <thread>

#include "rdp/log.h"
#include "rdp/net.h"
#include "rdp/utf.h"

namespace {

struct Stats {
  uint64_t total = 0;
  uint64_t chunks = 0;
  std::map<std::string, uint64_t> kinds;  // classification -> bytes
  std::string firstHex;
};

void Classify(Stats* st, const unsigned char* data, size_t len) {
  std::string kind;
  if (len >= 2 && data[0] == 0x03 && data[1] == 0x00) {
    kind = "tls_or_tpkt";  // 0x03 0x00 can be TPKT (RDP) or TLS handshake
    if (len >= 3) {
      const unsigned char t = data[2];
      if (t >= 0x14 && t <= 0x17) kind = "tls_record";
      else kind = "tpkt";
    }
  } else if (len >= 1 && data[0] >= 0x14 && data[0] <= 0x17) {
    kind = "tls_record";
  } else if (len >= 1 && data[0] == 0x16) {
    kind = "tls_handshake";
  } else if (len >= 1 && data[0] == 0x15) {
    kind = "tls_alert";
  } else {
    char buf[32];
    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "other_0x%02x", data[0]);
    kind = buf;
  }
  st->kinds[kind] += len;
}

std::vector<std::string> g_timeline;
std::mutex g_timelineMutex;
const ULONGLONG g_start = ::GetTickCount64();

void PumpDirection(rdp::Socket* from, rdp::Socket* to, Stats* st, bool toClient) {
  char buf[65536];
  for (;;) {
    rdp::NetError err;
    size_t got = 0;
    const auto r = rdp::RecvSome(*from, buf, sizeof(buf), &got, 60000, &err);
    if (r != rdp::IoResult::kOk) {
      const char* what = (r == rdp::IoResult::kEof) ? "FIN" : (r == rdp::IoResult::kError ? "RST/ERR" : "TIMEOUT");
      std::printf("CLOSE %s from %s at %llums code=%d %s\n", what,
                  toClient ? "listener(server)" : "viewer(client)",
                  static_cast<unsigned long long>(::GetTickCount64() - g_start), err.code, err.text.c_str());
      std::fflush(stdout);
      break;
    }
    const auto* p = reinterpret_cast<const unsigned char*>(buf);
    st->total += got;
    ++st->chunks;
    {
      std::lock_guard<std::mutex> lock(g_timelineMutex);
      if (g_timeline.size() < 60) {
        char line[128];
        _snprintf_s(line, sizeof(line), _TRUNCATE, "%6llums %-14s %5u bytes  %02x %02x %02x %02x", 
                    static_cast<unsigned long long>(::GetTickCount64() - g_start),
                    toClient ? "listener->view" : "viewer->list", static_cast<unsigned>(got), p[0], p[1],
                    got > 2 ? p[2] : 0, got > 3 ? p[3] : 0);
        g_timeline.emplace_back(line);
      }
    }
    Classify(st, p, got);
    if (st->firstHex.empty()) {
      char hex[3 * 24 + 8] = {};
      size_t n = got < 24 ? got : 24;
      for (size_t i = 0; i < n; ++i) {
        _snprintf_s(hex + i * 3, 4, _TRUNCATE, "%02x ", p[i]);
      }
      st->firstHex = hex;
    }
    if (!rdp::SendAll(*to, buf, got, 30000, &err)) break;
    (void)toClient;
  }
}

void Report(const char* tag, const Stats& st) {
  char line[512];
  _snprintf_s(line, sizeof(line), _TRUNCATE, "%s total=%llu bytes chunks=%llu first=%s", tag,
              static_cast<unsigned long long>(st.total), static_cast<unsigned long long>(st.chunks),
              st.firstHex.c_str());
  std::printf("%s\n", line);
  for (const auto& kv : st.kinds) {
    std::printf("    %-14s %llu bytes\n", kv.first.c_str(), static_cast<unsigned long long>(kv.second));
  }
  std::fflush(stdout);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 6) {
    std::printf("usage: p0_byte_dump.exe <listen-ip> <listen-port> <target-ip> <target-port> <seconds>\n");
    return 2;
  }
  const std::string listenIp = rdp::ToUtf8(argv[1]);
  const int listenPort = _wtoi(argv[2]);
  const std::string targetIp = rdp::ToUtf8(argv[3]);
  const int targetPort = _wtoi(argv[4]);
  const int seconds = _wtoi(argv[5]);

  rdp::InitializeSockets();
  rdp::Socket listener;
  rdp::NetError err;
  if (!rdp::ListenTcp(listenIp, static_cast<uint16_t>(listenPort), 4, &listener, &err)) {
    std::printf("FATAL: listen %s:%d failed: %s\n", listenIp.c_str(), listenPort, err.text.c_str());
    return 3;
  }
  std::printf("dumper listening on %s:%u -> target %s:%d (for %ds)\n", listenIp.c_str(), listener.LocalPort(),
              targetIp.c_str(), targetPort, seconds);
  std::fflush(stdout);

  rdp::Socket viewer;
  if (!rdp::AcceptSocket(listener, seconds * 1000, &viewer, &err)) {
    std::printf("FATAL: no viewer connection: %s\n", err.text.c_str());
    return 4;
  }
  std::printf("viewer connected from %s\n", viewer.PeerAddress().c_str());
  rdp::Socket upstream;
  if (!rdp::ConnectTcp(targetIp, static_cast<uint16_t>(targetPort), 5000, &upstream, &err)) {
    std::printf("FATAL: upstream connect failed: %s\n", err.text.c_str());
    return 5;
  }
  std::printf("upstream connected\n");
  std::fflush(stdout);

  Stats upstream2viewer;  // listener -> viewer (media direction)
  Stats viewer2upstream;  // viewer -> listener
  std::thread a([&]() { PumpDirection(&upstream, &viewer, &upstream2viewer, true); });
  std::thread b([&]() { PumpDirection(&viewer, &upstream, &viewer2upstream, false); });

  const int reportEvery = 5;
  for (int i = 0; i < seconds; i += reportEvery) {
    std::this_thread::sleep_for(std::chrono::seconds(reportEvery));
    std::printf("--- t=%ds ---\n", i + reportEvery);
    Report("listener->viewer", upstream2viewer);
    Report("viewer->listener", viewer2upstream);
    {
      std::lock_guard<std::mutex> lock(g_timelineMutex);
      if (!g_timeline.empty()) {
        std::printf("  timeline:\n");
        for (const auto& line : g_timeline) std::printf("    %s\n", line.c_str());
      }
    }
  }

  viewer.Close();
  upstream.Close();
  a.join();
  b.join();
  {
    std::lock_guard<std::mutex> lock(g_timelineMutex);
    std::printf("=== TIMELINE (first %zu chunks) ===\n", g_timeline.size());
    for (const auto& line : g_timeline) std::printf("%s\n", line.c_str());
  }
  std::printf("=== FINAL ===\n");
  Report("listener->viewer", upstream2viewer);
  Report("viewer->listener", viewer2upstream);
  return 0;
}




