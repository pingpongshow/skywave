// Broadcast + CW ID (ROADMAP 4.5): CQ/BEACON/BCAST_DATA fragmenting and
// monitor-side reassembly; Morse renderer timing; CW ID emission after
// disconnect and on the 10-minute in-session cadence.
#include <algorithm>
#include <cstdlib>
#include <utility>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "dsp/morse.hpp"
#include "link/engine.hpp"
#include "link/monitor.hpp"
#include "phy/framer.hpp"
#include "sim/chansim.hpp"
#include "skytest.hpp"

using namespace skw;

TEST_CASE(morse_timing_and_tone) {
  // PARIS at 20 WPM: 46 units rendered (the trailing word gap is the
  // 47..50th and is not emitted), dit = 60 ms.
  const int wpm = 20;
  const double dit = 1.2 / wpm;
  CHECK_NEAR(morseDurationSec("PARIS", wpm), 46 * dit, 1e-9);
  auto s = renderMorseBaseband("PARIS", wpm);
  CHECK_EQ(int(s.size()), int(46 * dit * kFsBaseband));
  // Keyed-on sample count: PARIS has 22 on-units.
  int on = 0;
  for (auto& v : s) {
    if (std::abs(v) > 0.25) ++on;
  }
  const double onExpected = 22 * dit * kFsBaseband;
  CHECK(std::abs(on - onExpected) < 0.05 * onExpected);
  // Tone frequency: average phase advance over the loudest run should
  // land at audioTone - center = 800 - 1500 = -700 Hz.
  std::complex<double> acc = 0;
  for (size_t i = 1; i < s.size(); ++i) {
    if (std::abs(s[i]) > 0.4f && std::abs(s[i - 1]) > 0.4f) {
      acc += std::complex<double>(s[i]) * std::conj(std::complex<double>(s[i - 1]));
    }
  }
  const double fHz = std::arg(acc) * kFsBaseband / (2 * M_PI);
  std::printf("cw tone: %.1f Hz baseband\n", fHz);
  CHECK(std::abs(fHz - (-700.0)) < 5.0);
}

// Every keying edge is shaped, the first one included: it once started at
// full amplitude (a key click), because edges were found by comparing
// neighbouring samples and the first element has no sample before it.
TEST_CASE(morse_first_edge_shaped) {
  const auto s = renderMorseBaseband("K6XYZ", 20);
  CHECK(std::abs(s[0]) < 0.01f);
  float step = 0.0f;
  for (size_t i = 1; i < s.size(); ++i) {
    step = std::max(step, std::fabs(std::abs(s[i]) - std::abs(s[i - 1])));
  }
  CHECK(step < 0.03f);
  CHECK_NEAR(std::abs(s[60]), 0.5, 1e-3);  // full level after 5 ms
}

TEST_CASE(broadcast_monitor_reassembly) {
  // Idle engine transmits CQ, BEACON, and a 3-fragment broadcast; a
  // passive monitor decodes everything and reassembles the chain.
  EngineConfig ec;
  ec.policy.ownCall = "W1AW";
  LinkEngine a(ec);
  Monitor mon(Family::Wide);

  a.sendCq();
  a.sendBeacon(-12.0);
  std::vector<uint8_t> payload(700);
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = uint8_t(i * 29 + 1);
  }
  CHECK(a.sendBroadcast(payload));
  CHECK(!a.sendBroadcast({}));  // empty rejected
  std::vector<uint8_t> tooBig(16 * kBcastMaxPayload + 1);
  CHECK(!a.sendBroadcast(tooBig));

  double now = 0.0;
  int monLines = 0, sawCq = 0, sawBeacon = 0, sawFrag = 0;
  uint64_t seed = 1;
  for (int i = 0; i < 40; ++i) {
    auto burst = a.tick(now);
    now += 1.0;
    if (!burst) break;
    std::vector<cfloat> x(1500, cfloat(0, 0));
    x.insert(x.end(), burst->begin(), burst->end());
    x.insert(x.end(), 2000, cfloat(0, 0));
    ChansimParams cp;
    cp.fading = false;
    cp.snr3kDb = 20.0;
    cp.seed = 100 + seed++;
    auto y = Chansim::run(cp, x);
    if (auto ev = mon.rxBurst(y)) {
      ++monLines;
      if (ev->monLine.find(":20:") != std::string::npos) ++sawCq;
      if (ev->monLine.find(":19:") != std::string::npos) ++sawBeacon;
      if (ev->monLine.find(":21:") != std::string::npos) ++sawFrag;
      if (ev->monLine.find("W1AW") != std::string::npos) {
        // src attribution flows from the CQ/BEACON callsign cache
      }
    }
  }
  std::printf("bcast monitor: %d lines cq=%d beacon=%d frags=%d\n",
              monLines, sawCq, sawBeacon, sawFrag);
  CHECK_EQ(sawCq, 1);
  CHECK_EQ(sawBeacon, 1);
  CHECK_EQ(sawFrag, 3);  // 700 B -> 256+256+188
  auto got = mon.takeBroadcasts();
  CHECK_EQ(int(got.size()), 1);
  CHECK(got[0].second == payload);
  // Attributed to the station whose CQ/BEACON announced it.
  CHECK(got[0].first == "W1AW");
}

// Two stations broadcasting in the same period must NOT collapse into one
// reassembly chain. Before the per-sender tag they shared a single global
// chain and silently corrupted each other's payloads.
TEST_CASE(broadcast_two_senders_do_not_corrupt_each_other) {
  Monitor mon(Family::Wide);

  auto send = [&](const char* call, uint8_t fill, size_t len) {
    EngineConfig c;
    c.policy.ownCall = call;
    c.policy.family = Family::Wide;
    LinkEngine e(c);
    std::vector<uint8_t> payload(len, fill);
    // Announce first so the monitor can attribute the chain.
    e.sendCq();
    CHECK(e.sendBroadcast(payload));
    std::vector<std::vector<cfloat>> bursts;
    for (int i = 0; i < 12; ++i) {
      if (auto b = e.tick(double(i) * 5.0)) bursts.push_back(std::move(*b));
    }
    return std::pair{payload, bursts};
  };

  auto [payA, burstsA] = send("W1AW", 0xA5, 700);
  auto [payB, burstsB] = send("K6XYZ", 0x5C, 700);

  // INTERLEAVE the two stations' bursts - the case that used to fail.
  const size_t n = std::max(burstsA.size(), burstsB.size());
  for (size_t i = 0; i < n; ++i) {
    if (i < burstsA.size()) mon.rxBurst(burstsA[i]);
    if (i < burstsB.size()) mon.rxBurst(burstsB[i]);
  }

  auto got = mon.takeBroadcasts();
  CHECK_EQ(int(got.size()), 2);
  bool sawA = false, sawB = false;
  for (const auto& [src, data] : got) {
    if (data == payA) sawA = true;
    if (data == payB) sawB = true;
  }
  CHECK(sawA);   // W1AW's payload arrived intact
  CHECK(sawB);   // and so did K6XYZ's
}

namespace {

// One crafted BCAST_DATA frame on air (clean channel), for reassembly
// edge cases the engine itself never produces.
std::vector<cfloat> bcastFrame(uint16_t tag, uint8_t idx, uint8_t count,
                               std::vector<uint8_t> payload) {
  BcastDataBody b;
  b.fragIndex = idx;
  b.fragCount = count;
  b.payload = std::move(payload);
  LinkEnvelope env;
  env.type = LinkType::BcastData;
  env.sessionId = tag;
  TxFrameParams tp;
  tp.family = Family::Wide;
  tp.sig = ChirpSig::Calling;
  tp.mode = 4;
  tp.frameType = uint8_t(LinkType::BcastData);
  const auto raw = packFrame(env, b.pack());  // tp.payload is a span
  tp.payload = raw;
  auto x = buildFrameBaseband(tp);
  std::vector<cfloat> y(1500, cfloat(0, 0));
  y.insert(y.end(), x.begin(), x.end());
  y.insert(y.end(), 2000, cfloat(0, 0));
  return y;
}

}  // namespace

// Review D: a zero-length final fragment completes its chain, and a
// repeated fragment index from the same sender starts a NEW message
// instead of splicing two messages together.
TEST_CASE(broadcast_reassembly_edge_cases) {
  Monitor mon(Family::Wide);
  mon.rxBurst(bcastFrame(0x0101, 0, 2, {1, 2, 3}));
  mon.rxBurst(bcastFrame(0x0101, 1, 2, {}));
  auto got = mon.takeBroadcasts();
  CHECK_EQ(int(got.size()), 1);
  if (!got.empty()) CHECK(got[0].second == (std::vector<uint8_t>{1, 2, 3}));

  // Message X loses fragment 1; message Y (same sender, same count)
  // follows. Y must come out intact, never X0/X2 mixed into it.
  mon.rxBurst(bcastFrame(0x0202, 0, 3, {0xA0}));
  mon.rxBurst(bcastFrame(0x0202, 2, 3, {0xA2}));
  mon.rxBurst(bcastFrame(0x0202, 0, 3, {0xB0}));
  mon.rxBurst(bcastFrame(0x0202, 1, 3, {0xB1}));
  CHECK(mon.takeBroadcasts().empty());  // no spliced X0+B1+X2
  mon.rxBurst(bcastFrame(0x0202, 2, 3, {0xB2}));
  got = mon.takeBroadcasts();
  CHECK_EQ(int(got.size()), 1);
  if (!got.empty()) {
    CHECK(got[0].second == (std::vector<uint8_t>{0xB0, 0xB1, 0xB2}));
  }
}

namespace {

struct CwPair {
  LinkEngine a, b;
  double now = 0.0;
  uint64_t seedCtr = 1;
  size_t cwLen;

  CwPair()
      : a(mk("W1AW")), b(mk("K6XYZ")),
        cwLen(renderMorseBaseband("W1AW", 20).size()) {}

  static EngineConfig mk(const char* call) {
    EngineConfig c;
    c.policy.ownCall = call;
    c.policy.caps = kCapZstd | kCapResume;
    c.cwId = true;
    return c;
  }

  // Returns true if A emitted its CW ID this step (identified by the
  // exact rendered length - CW is not a PHY frame).
  bool step(int* cwCount = nullptr) {
    auto burstA = a.tick(now);
    auto burstB = b.tick(now);
    double dt = 0.05;
    bool cw = false;
    if (burstA) {
      dt += double(burstA->size()) / kFsBaseband;
      if (burstA->size() == cwLen) {
        cw = true;
        if (cwCount) ++*cwCount;
      } else {
        deliver(*burstA, b);
      }
    }
    if (burstB && burstB->size() != renderMorseBaseband("K6XYZ", 20).size()) {
      dt += double(burstB->size()) / kFsBaseband;
      deliver(*burstB, a);
    }
    now += dt;
    return cw;
  }

  void deliver(std::vector<cfloat>& burst, LinkEngine& to) {
    std::vector<cfloat> x(1500, cfloat(0, 0));
    x.insert(x.end(), burst.begin(), burst.end());
    x.insert(x.end(), 2000, cfloat(0, 0));
    ChansimParams cp;
    cp.fading = false;
    cp.snr3kDb = 25.0;
    cp.seed = 40 + (seedCtr++) * 7919;
    auto y = Chansim::run(cp, x);
    to.rxBurst(y, now);
  }
};

}  // namespace

TEST_CASE(cw_id_after_disconnect_and_periodic) {
  CwPair p;
  p.a.connectTo("K6XYZ", p.now);
  for (int i = 0; i < 400 && (p.a.state() != FsmState::Connected ||
                              p.b.state() != FsmState::Connected);
       ++i) {
    p.step();
  }
  CHECK(p.a.state() == FsmState::Connected);

  // Sparse traffic holds the session for > 10 min: the periodic CW ID
  // must fire in an idle gap, exactly once per 600 s.
  int cwInSession = 0;
  const std::vector<uint8_t> ping(24, 0x33);
  const double t0 = p.now;
  for (int i = 0; i < 20000 && p.now - t0 < 650.0; ++i) {
    if (i % 300 == 0) p.a.sendData(ping);
    p.step(&cwInSession);
    if (p.a.state() != FsmState::Connected) break;
  }
  CHECK(p.a.state() == FsmState::Connected);
  CHECK_EQ(cwInSession, 1);

  // Orderly teardown: both sides identify afterwards.
  p.a.disconnect(p.now);
  int cwAfter = 0;
  for (int i = 0; i < 80; ++i) {
    p.step(&cwAfter);
  }
  CHECK(p.a.state() == FsmState::Idle);
  CHECK_EQ(cwAfter, 1);
  std::printf("cw id: %zu samples (%.2f s), in-session=%d after-disc=%d\n",
              p.cwLen, double(p.cwLen) / kFsBaseband, cwInSession, cwAfter);
}

SKYTEST_MAIN
