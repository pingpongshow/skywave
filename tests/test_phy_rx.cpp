#include <algorithm>
#include <utility>
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

#include "core/constants.hpp"
#include "phy/framer.hpp"
#include "phy/receiver.hpp"
#include "sim/chansim.hpp"
#include "sim/radiochain.hpp"
#include "skytest.hpp"

using namespace skw;

namespace {

std::vector<uint8_t> testPayload(size_t n, uint8_t salt = 0) {
  std::vector<uint8_t> p(n);
  for (size_t i = 0; i < n; ++i) p[i] = uint8_t(i * 37 + 11 + salt);
  return p;
}

std::vector<cfloat> withPadding(std::vector<cfloat> frame, size_t lead,
                                size_t tail) {
  std::vector<cfloat> x(lead, cfloat(0, 0));
  x.insert(x.end(), frame.begin(), frame.end());
  x.insert(x.end(), tail, cfloat(0, 0));
  return x;
}

bool runOne(Family fam, ChirpSig sig, int mode, size_t payloadLen,
            const ChansimParams& cp, uint8_t salt = 0) {
  auto payload = testPayload(payloadLen, salt);
  TxFrameParams p;
  p.family = fam;
  p.sig = sig;
  p.mode = mode;
  p.frameType = 9;
  p.seqLow = 0x5A;
  p.payload = payload;
  auto frame = buildFrameBaseband(p);
  auto x = withPadding(std::move(frame), 3000, 6000);
  auto y = Chansim::run(cp, x);
  auto r = receiveFrame(fam, y);
  if (!r) return false;
  if (r->header.mode != mode || r->header.length != payloadLen) return false;
  if (!r->payloadOk) return false;
  return r->payload == payload;
}

ChansimParams cleanChannel(double snr3k = 99.0) {
  ChansimParams c;
  c.fading = false;
  c.snr3kDb = snr3k;
  c.seed = 1;
  return c;
}

}  // namespace

TEST_CASE(rx_loopback_clean_families_modes) {
  for (Family fam :
       {Family::Wide, Family::Mid, Family::Narrow, Family::Ultra}) {
    // Fast frame at M8 and M13.
    CHECK(runOne(fam, ChirpSig::Fast, 8, 120, cleanChannel()));
    CHECK(runOne(fam, ChirpSig::Fast, 13, 300, cleanChannel()));
  }
  // Robust frames (piggyback-only control payloads).
  CHECK(runOne(Family::Wide, ChirpSig::Robust, 4, 24, cleanChannel()));
  CHECK(runOne(Family::Narrow, ChirpSig::Robust, 4, 20, cleanChannel()));
}

TEST_CASE(rx_loopback_calling_with_cfo) {
  for (double cfo : {-40.0, 25.0}) {
    ChansimParams c = cleanChannel(15.0);
    c.cfoHz = cfo;
    c.seed = 3;
    CHECK(runOne(Family::Wide, ChirpSig::Calling, 5, 40, c));
  }
}

// RUNNER-UP SIGNATURE without stageOut (codereview P1). A CSS preamble
// (U D D U) preceded by a stray up-rep and with its last rep lost reads
// as CALLING (U U D D) one rep early: the winner's path (robust OFDM)
// finds no ZC block and the frame is only recovered by retrying the
// detector's runner-up (CSS) reading. That retry once ran only when the
// caller passed stageOut - the production monitor and fmsweep pass none
// and lost such frames.
TEST_CASE(rx_runner_up_signature_without_stage_out) {
  const Family fam = Family::Wide;
  auto payload = testPayload(20, 7);
  TxFrameParams p;
  p.family = fam;
  p.sig = ChirpSig::Css;
  p.mode = 3;
  p.frameType = 9;
  p.seqLow = 0x21;
  p.payload = payload;
  auto frame = buildFrameBaseband(p);
  const size_t rep = size_t(chirpRepSamples());
  // Lose the 4th preamble rep (U).
  for (size_t i = 3 * rep; i < 4 * rep; ++i) frame[i] = cfloat(0, 0);
  // A stray up-rep right before the preamble.
  const auto up = makeChirpPreamble(fam, ChirpSig::Fast);  // U U
  std::vector<cfloat> x(up.begin(), up.begin() + long(rep));
  x.insert(x.end(), frame.begin(), frame.end());
  auto y = Chansim::run(cleanChannel(0.0), withPadding(std::move(x), 3000,
                                                        6000));
  RxStage st = RxStage::NoDetect;
  auto withStage = receiveFrame(fam, y, &st);
  auto noStage = receiveFrame(fam, y);
  CHECK(withStage.has_value());
  CHECK(noStage.has_value());
  if (withStage && noStage) {
    CHECK(st == RxStage::Ok);
    CHECK(withStage->sig == ChirpSig::Css);
    CHECK(noStage->sig == ChirpSig::Css);
    CHECK(noStage->payloadOk);
    CHECK(noStage->payload == payload);
  }
}

TEST_CASE(rx_loopback_inverted_spectrum) {
  // Inversion is modeled by conjugating the channel output.
  auto payload = testPayload(60);
  TxFrameParams p;
  p.family = Family::Wide;
  p.sig = ChirpSig::Fast;
  p.mode = 9;
  p.payload = payload;
  auto frame = buildFrameBaseband(p);
  auto x = withPadding(std::move(frame), 3000, 6000);
  ChansimParams c = cleanChannel(20.0);
  c.cfoHz = 3.0;
  auto y = Chansim::run(c, x);
  for (auto& v : y) v = std::conj(v);
  auto r = receiveFrame(Family::Wide, y);
  CHECK(r.has_value());
  if (r) {
    CHECK(r->inverted);
    CHECK(r->payloadOk);
    CHECK(r->payload == payload);
  }
}

TEST_CASE(rx_loopback_awgn_midladder) {
  // M8 at floor+6 dB AWGN: must decode reliably.
  int ok = 0;
  for (uint32_t t = 0; t < 5; ++t) {
    ChansimParams c = cleanChannel(8.0);  // M8 floor +2 -> +6 margin
    c.seed = 10 + t;
    ok += runOne(Family::Wide, ChirpSig::Fast, 8, 150, c, uint8_t(t)) ? 1 : 0;
  }
  CHECK(ok >= 5);
}

TEST_CASE(rx_loopback_robust_awgn_near_floor) {
  // M4 robust at -6 dB(3k) (floor + 2.5): decode most trials.
  int ok = 0;
  for (uint32_t t = 0; t < 5; ++t) {
    ChansimParams c = cleanChannel(-6.0);
    c.seed = 20 + t;
    ok += runOne(Family::Wide, ChirpSig::Robust, 4, 28, c, uint8_t(t)) ? 1 : 0;
  }
  CHECK(ok >= 4);
}

TEST_CASE(rx_loopback_ccir_moderate) {
  // Fading channel at comfortable margin: M8 at +12 dB (floor +10).
  int ok = 0;
  for (uint32_t t = 0; t < 5; ++t) {
    ChansimParams c = ccirModerate();
    c.snr3kDb = 12.0;
    c.seed = 30 + t;
    ok += runOne(Family::Wide, ChirpSig::Fast, 8, 150, c, uint8_t(t)) ? 1 : 0;
  }
  CHECK(ok >= 4);
}

// CFO branch resolution (GAP_CLOSURE_PLAN.md 8.2). Fast frames (U-U
// preamble, no slope diversity) used to alias any |CFO| > 3.125 Hz onto a
// wrong 6.25 Hz branch: 100% header loss from 3.5 Hz on every family.
TEST_CASE(rx_cfo_branch_fast_all_families) {
  for (Family fam :
       {Family::Wide, Family::Mid, Family::Narrow, Family::Ultra}) {
    for (double cfo : {3.5, -3.5, 20.0, -20.0, 45.0, -45.0}) {
      ChansimParams c = cleanChannel(25.0);
      c.cfoHz = cfo;
      c.seed = 41;
      const bool ok8 = runOne(fam, ChirpSig::Fast, 8, 150, c);
      const bool ok11 = runOne(fam, ChirpSig::Fast, 11, 300, c);
      if (!ok8 || !ok11) {
        std::printf("fast %s cfo %+.1f: M8 %d M11 %d\n", plan(fam).name,
                    cfo, int(ok8), int(ok11));
      }
      CHECK(ok8);
      CHECK(ok11);
    }
  }
}

TEST_CASE(rx_cfo_branch_robust_offsets) {
  for (Family fam : {Family::Wide, Family::Narrow}) {
    for (double cfo : {20.0, -45.0}) {
      ChansimParams c = cleanChannel(15.0);
      c.cfoHz = cfo;
      c.seed = 43;
      CHECK(runOne(fam, ChirpSig::Robust, 4, 40, c));
    }
  }
}

// Two-path 2 ms, 1 Hz Doppler (CCIR Poor): when the paths swap dominance
// between up and down reps the chirp's coarse CFO is off by ~15 Hz on
// WIDE's sweep and the robust header failed ~45% at ANY SNR (an outage
// floor, previously misread as in-frame decorrelation). With the branch
// search it is a noise-limited link again.
TEST_CASE(rx_poor_wide_robust_header) {
  int ok = 0;
  const int n = 20;
  for (int t = 0; t < n; ++t) {
    ChansimParams c = ccirPoor();
    c.snr3kDb = 12.0;
    c.seed = 500 + uint64_t(t);
    ok += runOne(Family::Wide, ChirpSig::Robust, 4, 40, c, uint8_t(t)) ? 1 : 0;
  }
  std::printf("WIDE robust M4 on CCIR Poor @12 dB: %d/%d\n", ok, n);
  CHECK(ok >= 17);
}

// Weak EARLY path (GAP_CLOSURE_PLAN.md 8.3, R4): the FFT window anchors
// on the earliest tap with >= half the peak power, so a 2 ms-early path
// at -9 dB is not anchored on and sat ahead of the window and off the
// tracker's delay grid - an SNR-independent error floor on fading
// channels whenever the early path faded up after ZC time. Static
// version: early path at -9 dB, 24 samples (2 ms) ahead of the main one.
TEST_CASE(rx_weak_early_path_fast) {
  int ok = 0, total = 0;
  for (Family fam : {Family::Wide, Family::Mid}) {
    for (int mode : {8, 11}) {
      auto payload = testPayload(300, uint8_t(mode));
      TxFrameParams p;
      p.family = fam;
      p.sig = ChirpSig::Fast;
      p.mode = mode;
      p.frameType = 9;
      p.payload = payload;
      auto x = withPadding(buildFrameBaseband(p), 3000, 6000);
      const int d = 24;
      std::vector<cfloat> y(x.size(), cfloat(0, 0));
      for (size_t i = 0; i < x.size(); ++i) {
        y[i] = 0.35f * x[i] + (i >= size_t(d) ? x[i - size_t(d)] : cfloat(0, 0));
      }
      ChansimParams c = cleanChannel(30.0);
      auto z = Chansim::run(c, y);
      auto r = receiveFrame(fam, z);
      const bool good = r && r->payloadOk && r->payload == payload;
      if (!good) std::printf("weak early path: %s M%d failed\n", plan(fam).name, mode);
      ok += good ? 1 : 0;
      ++total;
    }
  }
  CHECK_EQ(ok, total);
}

namespace {

// Decoded frames and the mean SNR estimate through the modem's real
// converters (sim/radiochain.hpp audioPath): noise only inside the
// passband, as from a sound card.
int audioTrials(Family fam, int mode, double snr3k, int trials,
                double* estOut = nullptr) {
  const bool robust = mode <= 7;
  auto payload = testPayload(robust ? 60 : 300);
  TxFrameParams p;
  p.family = fam;
  p.sig = robust ? ChirpSig::Robust : ChirpSig::Fast;
  p.mode = mode;
  p.payload = payload;
  const auto x = withPadding(buildFrameBaseband(p), 2000, 2500);
  int ok = 0, n = 0;
  double est = 0.0;
  for (int t = 0; t < trials; ++t) {
    ChansimParams c = cleanChannel(snr3k);
    c.seed = 4000 + uint64_t(t) * 7919;
    auto r = receiveFrame(fam, audioPath(c, x));
    if (!r) continue;
    est += r->snrDb;
    ++n;
    if (r->payloadOk && r->payload == payload) ++ok;
  }
  if (estOut) *estOut = n ? est / n : -99.0;
  return ok;
}

}  // namespace

// The robust tier through the real converters. The tracker's process
// noise was scaled with a noise floor read from out-of-band bins, which
// the Downconverter has emptied: these points failed 24-53% of frames
// while the same SNR at complex baseband failed 2%.
TEST_CASE(rx_robust_tier_on_audio_path) {
  struct P { Family fam; int mode; double snr; };
  for (const P& p : {P{Family::Wide, 4, -10.0}, P{Family::Ultra, 4, -9.5},
                     P{Family::Wide, 5, -7.5}, P{Family::Wide, 6, -5.0}}) {
    const int ok = audioTrials(p.fam, p.mode, p.snr, 30);
    std::printf("audio path %s M%d @ %.1f dB: %d/30\n", plan(p.fam).name,
                p.mode, p.snr, ok);
    CHECK(ok >= 26);
  }
}

// The SNR estimate must not depend on what filtered the noise upstream.
TEST_CASE(rx_snr_estimate_same_on_audio_path) {
  for (int mode : {4, 6, 8}) {
    const double snr = floorDb(Family::Wide, mode) + 2.0;
    double audio = 0.0;
    audioTrials(Family::Wide, mode, snr, 10, &audio);
    TxFrameParams p;
    p.sig = mode <= 7 ? ChirpSig::Robust : ChirpSig::Fast;
    p.mode = mode;
    auto payload = testPayload(mode <= 7 ? 60 : 300);
    p.payload = payload;
    const auto x = withPadding(buildFrameBaseband(p), 2000, 2500);
    double direct = 0.0;
    int n = 0;
    for (int t = 0; t < 10; ++t) {
      ChansimParams c = cleanChannel(snr);
      c.seed = 4000 + uint64_t(t) * 7919;
      if (auto r = receiveFrame(Family::Wide, Chansim::run(c, x))) {
        direct += r->snrDb;
        ++n;
      }
    }
    direct /= std::max(n, 1);
    std::printf("M%d @ %.1f dB: est audio %.2f, baseband %.2f\n", mode, snr,
                audio, direct);
    CHECK_NEAR(audio, direct, 1.0);
  }
}

// Echoes up to the LONG CP's 6 ms. The tap grid ended 4.5 ms behind the
// first path: later echoes were not equalized (M10 failed even with LONG
// CP) and the delay spread read near zero, so CPMODE AUTO saw a benign
// channel. Either path may be the stronger one.
TEST_CASE(rx_long_echo_with_long_cp) {
  auto payload = testPayload(300);
  TxFrameParams p;
  p.sig = ChirpSig::Fast;
  p.mode = 10;
  p.cpMode = CpMode::Long;
  p.payload = payload;
  for (Family fam : {Family::Wide, Family::Mid}) {
    p.family = fam;
    const auto x = withPadding(buildFrameBaseband(p), 2000, 2500);
    for (float late : {0.9f, 1.2f}) {
      for (double ms : {4.8, 5.4, 6.0}) {
        const size_t d = size_t(std::lround(ms * 12.0));
        auto y = x;
        for (size_t i = 0; i < x.size(); ++i) {
          y[i] = 0.7f * (x[i] + (i >= d ? late * x[i - d] : cfloat(0, 0)));
        }
        int ok = 0;
        double spread = 0.0;
        for (int t = 0; t < 3; ++t) {
          ChansimParams c = cleanChannel(20.0);
          c.seed = 70 + uint64_t(t);
          auto r = receiveFrame(fam, Chansim::run(c, y));
          if (!r) continue;
          ok += r->payloadOk ? 1 : 0;
          spread += r->delaySpreadMs / 3.0;
        }
        if (ok != 3 || spread < 0.8 * ms) {
          std::printf("%s echo %.1f ms x%.1f: %d/3, spread %.2f\n",
                      plan(fam).name, ms, double(late), ok, spread);
        }
        CHECK_EQ(ok, 3);
        CHECK(spread > 0.8 * ms);
      }
    }
  }
}

// Beyond any CP the payload is lost, but the report must stay long.
TEST_CASE(rx_echo_beyond_cp_never_reads_short) {
  auto payload = testPayload(60);
  TxFrameParams p;
  p.sig = ChirpSig::Robust;
  p.mode = 6;
  p.payload = payload;
  const auto x = withPadding(buildFrameBaseband(p), 2000, 2500);
  for (double ms : {7.0, 9.0, 11.0}) {
    const size_t d = size_t(std::lround(ms * 12.0));
    auto y = x;
    for (size_t i = d; i < x.size(); ++i) y[i] = 0.7f * (x[i] + 0.9f * x[i - d]);
    auto r = receiveFrame(Family::Wide, Chansim::run(cleanChannel(20.0), y));
    CHECK(r.has_value());
    if (r) CHECK(r->delaySpreadMs > 0.8 * ms);
  }
}

// Input level must not matter (DSP.md "Input Level"). The tracker's
// numerical floors are absolute: 60 dB down, M13's estimate read ~10 dB
// low and the mode stopped climbing.
TEST_CASE(rx_snr_estimate_level_independent) {
  for (int mode : {4, 10, 13}) {
    const bool robust = mode <= 7;
    auto payload = testPayload(robust ? 60 : 300);
    TxFrameParams p;
    p.sig = robust ? ChirpSig::Robust : ChirpSig::Fast;
    p.mode = mode;
    p.payload = payload;
    auto y = Chansim::run(cleanChannel(floorDb(Family::Wide, mode) + 6.0),
                          withPadding(buildFrameBaseband(p), 2000, 2500));
    auto ref = receiveFrame(Family::Wide, y);
    CHECK(ref && ref->payloadOk);
    for (float lv : {1e-2f, 1e-3f, 1e-4f, 30.0f}) {
      auto z = y;
      for (auto& v : z) v *= lv;
      auto r = receiveFrame(Family::Wide, z);
      CHECK(r && r->payloadOk);
      if (ref && r) CHECK_NEAR(r->snrDb, ref->snrDb, 0.2);
    }
  }
}

TEST_CASE(rx_nonfinite_sample_does_not_lose_frame) {
  auto payload = testPayload(300);
  TxFrameParams p;
  p.sig = ChirpSig::Fast;
  p.mode = 8;
  p.payload = payload;
  const auto y = Chansim::run(cleanChannel(15.0),
                              withPadding(buildFrameBaseband(p), 3000, 6000));
  for (float bad : {std::numeric_limits<float>::infinity(),
                    std::numeric_limits<float>::quiet_NaN()}) {
    for (size_t at : {size_t(1000), size_t(5000), y.size() / 2}) {
      auto z = y;
      z[at] = cfloat(bad, bad);
      auto r = receiveFrame(Family::Wide, z);
      CHECK(r && r->payloadOk && r->payload == payload);
      if (r) CHECK(std::isfinite(r->snrDb));
    }
  }
}

SKYTEST_MAIN

// Extreme in-frame drift (OFDM counterpart of 8.8): the first-order FLL
// lags a linear drift by r * Tsym / gain, and at the robust gain the long
// robust frames lost their headers - NARROW M4 @ 1 Hz/s (40 s frame) 25%,
// MID M4 @ 2 Hz/s 82.5% at floor+6. The receiver re-walks a failed frame
// at the drift gain (receiver.cpp fllDriftGain).
TEST_CASE(rx_robust_extreme_drift) {
  struct Case {
    Family fam;
    double floorDb, drift;
  };
  int ok = 0, total = 0;
  for (const Case& k : {Case{Family::Narrow, -17.5, 1.0},
                        Case{Family::Mid, -15.0, 2.0}}) {
    for (double sign : {1.0, -1.0}) {
      for (uint64_t seed = 1; seed <= 4; ++seed) {
        ChansimParams c = cleanChannel(k.floorDb + 6.0);
        c.cfoDriftHzPerSec = sign * k.drift;
        c.seed = 70 + seed;
        ++total;
        if (runOne(k.fam, ChirpSig::Robust, 4, 60, c, uint8_t(seed))) ++ok;
      }
    }
  }
  std::printf("robust M4 extreme drift: %d/%d frames\n", ok, total);
  CHECK(ok >= total - 1);
}

// NARROW M4/M5 at +2 Hz/s (80 Hz inside a 40 s frame): the retry needs
// the drift ESTIMATE from the first walk's FLL trace - the first-order
// loop alone left 10-17.5% (bertool, 40 trials).
TEST_CASE(rx_narrow_drift_2hz_estimate) {
  int ok = 0, total = 0;
  for (int mode : {4, 5}) {
    const double floorDb = mode == 4 ? -17.5 : -16.0;  // kFloors AWGN
    for (uint64_t seed = 1; seed <= 12; ++seed) {
      ChansimParams c = cleanChannel(floorDb + 6.0);
      c.cfoDriftHzPerSec = 2.0;
      c.seed = 300 + seed * 7 + uint64_t(mode);
      ++total;
      if (runOne(Family::Narrow, ChirpSig::Robust, mode, 60, c,
                 uint8_t(seed + 40))) {
        ++ok;
      }
    }
  }
  std::printf("NARROW M4/M5 2 Hz/s: %d/%d frames\n", ok, total);
  CHECK(ok >= total - 1);
}

// DetectCache (receiver.hpp): the worker re-decodes one capture with ever
// longer windows from the same start, and the cache carries the preamble
// search across those calls. It must change only the cost: for every
// window length - including lengths that end mid-chunk, before the frame
// and after it - the cached result equals a fresh receiveFrame's.
TEST_CASE(rx_detect_cache_matches_fresh_scan) {
  for (Family fam : {Family::Wide, Family::Narrow}) {
    auto payload = testPayload(40);
    TxFrameParams p;
    p.family = fam;
    p.sig = ChirpSig::Fast;
    p.mode = 8;
    p.frameType = 9;
    p.payload = payload;
    // 3 s of noise ahead of the frame: many chunks scan before the hit.
    auto x = withPadding(buildFrameBaseband(p), size_t(3 * kFsBaseband), 6000);
    auto y = Chansim::run(cleanChannel(10.0), x);
    DetectCache cache;
    cache.bind(1234, fam);
    int same = 0, total = 0, decoded = 0;
    for (size_t n = 5000; n <= y.size(); n += 3777) {
      std::span<const cfloat> win(y.data(), n);
      RxStage s0 = RxStage::Ok, s1 = RxStage::Ok;
      auto r0 = receiveFrame(fam, win, &s0);
      auto r1 = receiveFrame(fam, win, &s1, nullptr, nullptr, false, &cache);
      bool eq = s0 == s1 && bool(r0) == bool(r1);
      if (eq && r0) {
        eq = r0->payloadOk == r1->payloadOk && r0->payload == r1->payload &&
             r0->header.mode == r1->header.mode;
        decoded += r0->payloadOk ? 1 : 0;
      }
      same += eq ? 1 : 0;
      ++total;
    }
    CHECK_EQ(same, total);
    CHECK(decoded > 0);  // the frame is in the later windows
    // Different audio under the same key is detected and rescanned.
    std::vector<cfloat> z(y.begin(), y.end());
    for (size_t i = 0; i < 16; ++i) z[i] += cfloat(1e-3f, 0.0f);
    auto rz = receiveFrame(fam, z, nullptr, nullptr, nullptr, false, &cache);
    auto rf = receiveFrame(fam, z);
    CHECK(bool(rz) == bool(rf));
  }
}
