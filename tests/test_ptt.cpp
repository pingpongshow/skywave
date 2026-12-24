// PTT keying + TX watchdog (INTERFACES.md "PTT", DSP.md "TX Watchdog").
//
// These replace the coverage that lived in the old standalone TxArbiter,
// which duplicated logic the engine and worker actually run. Here the
// drivers are exercised directly, and the watchdog is exercised through
// the real ModemWorker with an injected clock.

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/constants.hpp"
#include "dsp/updown.hpp"
#include "phy/receiver.hpp"
#include "io/ptt.hpp"
#include "io/ring.hpp"
#include "skytest.hpp"
#ifdef SKW_HAVE_CRYPTO
#include "crypto/session.hpp"
#endif
#include "worker.hpp"

using namespace skw;

namespace {

// A one-shot loopback server standing in for a companion app's PTT server.
class PttServer {
 public:
  bool start(uint16_t port = 0) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return false;
    int one = 1;
    setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);  // 0 = ephemeral
    if (bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) < 0) return false;
    if (listen(fd_, 1) < 0) return false;
    socklen_t len = sizeof(a);
    getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &len);
    port_ = ntohs(a.sin_port);
    return true;
  }

  // Accepts one client and reads whatever arrives until `want` bytes or
  // the deadline passes.
  std::string readAll(size_t want, double timeoutSec) {
    if (client_ < 0) {
      const auto deadline =
          std::chrono::steady_clock::now() +
          std::chrono::milliseconds(int(timeoutSec * 1000));
      while (client_ < 0 && std::chrono::steady_clock::now() < deadline) {
        client_ = ::accept(fd_, nullptr, nullptr);
        if (client_ < 0) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
      }
      if (client_ < 0) return {};
      int fl = fcntl(client_, F_GETFL, 0);
      fcntl(client_, F_SETFL, fl | O_NONBLOCK);
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(int(timeoutSec * 1000));
    char buf[256];
    while (got_.size() < want &&
           std::chrono::steady_clock::now() < deadline) {
      ssize_t n = ::recv(client_, buf, sizeof(buf), 0);
      if (n > 0) {
        got_.append(buf, size_t(n));
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    return got_;
  }

  uint16_t port() const { return port_; }
  ~PttServer() {
    if (client_ >= 0) ::close(client_);
    if (fd_ >= 0) ::close(fd_);
  }

 private:
  int fd_ = -1;
  int client_ = -1;
  uint16_t port_ = 0;
  std::string got_;
};

}  // namespace

// NONE and VOX must be healthy no-ops: VOX keying IS the audio, so the
// modem's only job there is the lead/tail padding the burst carries.
TEST_CASE(ptt_none_and_vox_are_healthy_noops) {
  auto none = makePttDriver(PttMethod::None, "", 38400);
  CHECK(none != nullptr);
  CHECK(none->healthy());
  CHECK(none->key());
  CHECK(none->unkey());
  CHECK_EQ(std::string(none->name()), std::string("NONE"));

  auto vox = makePttDriver(PttMethod::Vox, "", 38400);
  CHECK(vox->healthy());
  CHECK(vox->key());
  CHECK_EQ(std::string(vox->name()), std::string("VOX"));
}

// A serial port that cannot be opened must not throw, must not crash, and
// must report itself unhealthy - the modem keeps running without keying
// rather than refusing to start.
TEST_CASE(ptt_serial_missing_device_degrades_cleanly) {
  auto rts = makePttDriver(PttMethod::Rts,
                           "/dev/nonexistent-skywave-ptt-test", 38400);
  CHECK(rts != nullptr);
  CHECK(!rts->healthy());
  CHECK(!rts->key());
  CHECK(!rts->lastError().empty());
  CHECK_EQ(std::string(rts->name()), std::string("RTS"));

  // An empty target is a configuration error, not a crash.
  auto dtr = makePttDriver(PttMethod::Dtr, "", 38400);
  CHECK(!dtr->healthy());
  CHECK_EQ(std::string(dtr->name()), std::string("DTR"));
}

// The TCP method must put exactly `KEY\n` / `UNKEY\n` on the wire.
TEST_CASE(ptt_tcp_sends_key_and_unkey) {
  PttServer server;
  CHECK(server.start());

  auto ptt = makePttDriver(PttMethod::Tcp,
                           "127.0.0.1:" + std::to_string(server.port()),
                           38400);
  CHECK(ptt->healthy());
  CHECK(ptt->key());
  CHECK(ptt->unkey());

  const std::string got = server.readAll(10, 2.0);
  CHECK_EQ(got, std::string("KEY\nUNKEY\n"));
}

// A PTT server that is not listening must degrade like the serial case.
TEST_CASE(ptt_tcp_unreachable_degrades_cleanly) {
  // Port 1 on loopback: privileged and nothing listens there.
  auto ptt = makePttDriver(PttMethod::Tcp, "127.0.0.1:1", 38400);
  CHECK(ptt != nullptr);
  // The connect is non-blocking, so the failure may surface at connect or
  // at the first send; either way the driver must never claim success
  // twice in a row on a dead endpoint.
  ptt->key();
  CHECK(!ptt->key());
  CHECK(!ptt->key());
  CHECK(!ptt->healthy());
  CHECK(!ptt->lastError().empty());
  CHECK_EQ(std::string(ptt->name()), std::string("TCP"));
}

// The watchdog runs in the worker, so it is tested there: TXTEST drives a
// continuous transmission, the injected clock walks past the limit, and
// the key must be released with the staged audio discarded.
TEST_CASE(tx_watchdog_force_releases_after_limit) {
  Config cfg;
  cfg.callsign = "W1AW";
  cfg.listen = false;
  cfg.pttMethod = PttMethod::Vox;  // healthy driver, no hardware needed
  cfg.txWatchdogSec = 2.0;         // far below any real setting
  cfg.cwId = false;

  FakeClock clock{1'000'000};
  SampleRing rxRing(kFsAudio), txRing(kFsAudio);
  ModemWorker worker(cfg, clock, rxRing, txRing);

  // TXTEST is IDLE-only and capped at 30 s; 20 s is comfortably past the
  // 2 s watchdog limit.
  CHECK_EQ(worker.control("TXTEST 20"), std::string("TXTEST 20"));

  bool everKeyed = false;
  bool watchdogFired = false;
  // Drain the TX ring like an audio device would, so the transmission
  // keeps flowing and the key stays asserted.
  std::vector<float> sink(4096);
  for (int i = 0; i < 4000 && !watchdogFired; ++i) {
    worker.runOnce();
    txRing.read(sink);
    if (worker.telemetry().ptt) everKeyed = true;
    clock.advanceSec(0.05);
    for (const auto& note : worker.takeNotifications()) {
      if (note.rfind("EVT:TX_WATCHDOG", 0) == 0) watchdogFired = true;
    }
  }

  CHECK(everKeyed);        // the burst actually keyed the transmitter
  CHECK(watchdogFired);    // and the watchdog cut it off
  CHECK(!worker.telemetry().ptt);  // key released
}

// The watchdog must never fire during ordinary operation: an idle modem
// makes no transmission at all, so nothing may key or trip.
TEST_CASE(tx_watchdog_quiet_when_idle) {
  Config cfg;
  cfg.callsign = "W1AW";
  cfg.listen = true;
  cfg.pttMethod = PttMethod::None;
  cfg.txWatchdogSec = 1.0;

  FakeClock clock{1'000'000};
  SampleRing rxRing(kFsAudio), txRing(kFsAudio);
  ModemWorker worker(cfg, clock, rxRing, txRing);

  for (int i = 0; i < 400; ++i) {
    worker.runOnce();
    clock.advanceSec(0.05);
  }
  for (const auto& note : worker.takeNotifications()) {
    CHECK(note.rfind("EVT:TX_WATCHDOG", 0) != 0);
  }
  CHECK(!worker.telemetry().ptt);
}

// PTT release vs output latency (2026-10, pre-on-air review): "TX done"
// used to mean "the TX ring is empty", but the samples the audio
// callback already took still sit in the driver/DAC buffer - 10-100+ ms
// on real hardware - and unkeying then cut the burst's last OFDM symbols
// off the air. With a reported output latency the key must stay down for
// that long (plus margin) past the last sample handed to the device; with
// none (virtual cables, file backends) release stays prompt.
namespace {
// Returns (PTT release time - last time the device took audio), seconds.
double releaseLagSec(double outputLatencySec) {
  Config cfg;
  cfg.callsign = "W1AW";
  cfg.listen = false;
  cfg.pttMethod = PttMethod::Vox;
  cfg.cwId = false;
  FakeClock clock{1'000'000};
  SampleRing rxRing(kFsAudio), txRing(kFsAudio);
  ModemWorker worker(cfg, clock, rxRing, txRing);
  worker.setOutputLatencySec(outputLatencySec);
  CHECK_EQ(worker.control("TXTEST 1"), std::string("TXTEST 1"));
  const double step = 0.005;
  std::vector<float> sink(size_t(kFsAudio * step));
  double t = 0.0, lastAudio = -1.0, released = -1.0;
  bool keyed = false;
  for (int i = 0; i < 2000 && released < 0.0; ++i) {
    worker.runOnce();
    if (txRing.read(sink) > 0) lastAudio = t;  // the "device" consumes
    const bool ptt = worker.telemetry().ptt;
    if (ptt) keyed = true;
    if (keyed && !ptt) released = t;
    clock.advanceSec(step);
    t += step;
  }
  CHECK(keyed);
  CHECK(released >= 0.0);
  return released - lastAudio;
}
}  // namespace

TEST_CASE(ptt_release_waits_for_output_latency) {
  const double lag80 = releaseLagSec(0.080);
  const double lag0 = releaseLagSec(0.0);
  std::printf("ptt release lag: latency 80 ms -> %.0f ms, 0 ms -> %.0f ms\n",
              lag80 * 1e3, lag0 * 1e3);
  CHECK(lag80 >= 0.080 + 0.010 - 0.0051);  // latency + margin (one step slack)
  CHECK(lag80 <= 0.080 + 0.010 + 0.0200);  // and not wildly late
  CHECK(lag0 <= 0.0151);                   // no latency: prompt as before
}

// TX level (ROADMAP "On-air tooling and plan"): a data-like burst goes out
// at kTxTargetRms with peaks inside full scale, and output_gain_db trims
// it ONCE (the device backend used to apply it a second time). Before the
// fix TXTEST left the worker at ~0.7 RMS with +9 dBFS peaks, which every
// real interface clips.
namespace {
struct TxLevel { double rms; double peak; };
TxLevel txtestLevel(double outputGainDb) {
  Config cfg;
  cfg.callsign = "W1AW";
  cfg.listen = false;
  cfg.pttMethod = PttMethod::Vox;
  cfg.cwId = false;
  cfg.outputGainDb = outputGainDb;
  FakeClock clock{1'000'000};
  SampleRing rxRing(kFsAudio), txRing(kFsAudio);
  ModemWorker worker(cfg, clock, rxRing, txRing);
  CHECK_EQ(worker.control("TXTEST 2"), std::string("TXTEST 2"));
  std::vector<float> sink(size_t(kFsAudio / 100)), all;
  for (int i = 0; i < 600; ++i) {
    worker.runOnce();
    const size_t n = txRing.read(sink);
    all.insert(all.end(), sink.begin(), sink.begin() + long(n));
    clock.advanceSec(0.01);
  }
  // RMS over the burst proper: skip the lead/tail silence and edges.
  double pow = 0.0, peak = 0.0;
  size_t cnt = 0;
  for (float v : all) {
    peak = std::max(peak, double(std::fabs(v)));
    if (std::fabs(v) > 1e-4f) { pow += double(v) * v; ++cnt; }
  }
  CHECK(cnt > size_t(kFsAudio));  // at least a second of signal
  return {std::sqrt(pow / double(std::max<size_t>(cnt, 1))), peak};
}
}  // namespace

TEST_CASE(tx_level_fits_full_scale_and_gain_applies_once) {
  const TxLevel l0 = txtestLevel(0.0);
  const TxLevel l6 = txtestLevel(-6.0);
  std::printf("tx level: 0 dB rms %.3f peak %.3f; -6 dB rms %.3f peak %.3f\n",
              l0.rms, l0.peak, l6.rms, l6.peak);
  CHECK(l0.peak <= 1.0);                      // never past full scale
  CHECK(l0.peak > 0.5);                       // ...but uses the range
  CHECK_NEAR(l0.rms, kTxTargetRms, 0.04);     // the documented level
  // -6 dB trim gives -6 dB, not -12 (one application of the gain).
  CHECK_NEAR(20.0 * std::log10(l6.rms / l0.rms), -6.0, 0.3);
}

// --- review fixes (C5, C7, C9) ------------------------------------------------

// C5: TXTEST OFF must actually stop the test transmission.
TEST_CASE(txtest_off_stops_transmitting) {
  Config cfg;
  cfg.callsign = "W1AW";
  cfg.listen = false;
  cfg.pttMethod = PttMethod::Vox;
  cfg.cwId = false;
  FakeClock clock{1'000'000};
  SampleRing rxRing(kFsAudio), txRing(kFsAudio);
  ModemWorker worker(cfg, clock, rxRing, txRing);
  CHECK_EQ(worker.control("TXTEST 20"), std::string("TXTEST 20"));
  std::vector<float> sink(4096);
  bool keyed = false;
  for (int i = 0; i < 40; ++i) {
    worker.runOnce();
    txRing.read(sink);
    keyed = keyed || worker.telemetry().ptt;
    clock.advanceSec(0.05);
  }
  CHECK(keyed);
  CHECK_EQ(worker.control("TXTEST OFF"), std::string("TXTEST OFF"));
  bool released = false;
  for (int i = 0; i < 40 && !released; ++i) {  // well under 20 s
    worker.runOnce();
    txRing.read(sink);
    released = !worker.telemetry().ptt;
    clock.advanceSec(0.05);
  }
  CHECK(released);
  // ...and it stays off.
  bool rekeyed = false;
  for (int i = 0; i < 100; ++i) {
    worker.runOnce();
    txRing.read(sink);
    rekeyed = rekeyed || worker.telemetry().ptt;
    clock.advanceSec(0.05);
  }
  CHECK(!rekeyed);
}

// C9 + C7: a release the driver refuses stays pending (telemetry keeps
// PTT on, the watchdog still sees it) instead of being forgotten, and a
// PTTMETHOD change takes effect immediately - replacing the broken driver.
TEST_CASE(failed_unkey_is_retried_and_watched) {
  Config cfg;
  cfg.callsign = "W1AW";
  cfg.listen = false;
  cfg.pttMethod = PttMethod::Rts;
  cfg.pttTarget = "/dev/nonexistent-skywave-ptt-test";
  cfg.txWatchdogSec = 2.0;
  cfg.cwId = false;
  FakeClock clock{1'000'000};
  SampleRing rxRing(kFsAudio), txRing(kFsAudio);
  ModemWorker worker(cfg, clock, rxRing, txRing);
  CHECK_EQ(worker.control("TXTEST 1"), std::string("TXTEST 1"));
  std::vector<float> sink(4096);
  bool watchdog = false;
  for (int i = 0; i < 200; ++i) {  // 10 s: burst over, release refused
    worker.runOnce();
    txRing.read(sink);
    clock.advanceSec(0.05);
    for (const auto& n : worker.takeNotifications()) {
      if (n.rfind("EVT:TX_WATCHDOG", 0) == 0) watchdog = true;
    }
  }
  CHECK(worker.telemetry().ptt);  // the rig may still be keyed: say so
  CHECK(watchdog);                // and the watchdog noticed
  CHECK_EQ(worker.control("PTTMETHOD VOX"), std::string("PTTMETHOD VOX"));
  worker.runOnce();
  CHECK(!worker.telemetry().ptt);  // new driver in place at once
}

// A vhf-fm modem built while another band is active (every process starts
// on HF; the ST2 world builds two workers) must still transmit a VHF
// signal its peers can decode. The converters used to keep the centre and
// passband of the band active at construction - HF's 1500 Hz, +-1.4 kHz -
// so a vhf-fm modem's bursts were garbage (ST2 VHF world, 2026-10-17).
TEST_CASE(vhf_worker_transmits_decodable_vhf) {
  setActiveBand(Band::Hf);
  Config cfg;
  cfg.callsign = "W1AW";
  cfg.listen = false;
  cfg.pttMethod = PttMethod::Vox;
  cfg.cwId = false;
  cfg.band = Band::VhfFm;
  FakeClock clock{1'000'000};
  SampleRing rxRing(kFsAudio), txRing(kFsAudio);
  ModemWorker worker(cfg, clock, rxRing, txRing);
  CHECK_EQ(worker.control("TXTEST 2"), std::string("TXTEST 2"));
  std::vector<float> sink(size_t(kFsAudio / 100)), all;
  for (int i = 0; i < 300; ++i) {
    worker.runOnce();
    const size_t n = txRing.read(sink);
    all.insert(all.end(), sink.begin(), sink.begin() + long(n));
    clock.advanceSec(0.01);
  }
  all.insert(all.end(), size_t(kFsAudio / 2), 0.0f);
  // The ring starts with the burst; receiveFrame needs lead-in to acquire.
  all.insert(all.begin(), size_t(kFsAudio / 5), 0.0f);
  CHECK_NEAR(centerHz(), 3600.0, 1e-9);  // the worker selected VHF
  Downconverter dn;
  std::vector<cfloat> bb;
  dn.process(all, bb);
  auto res = receiveFrame(Family::Wide, bb);
  CHECK(res.has_value());
  CHECK(res && res->payloadOk);
  setActiveBand(Band::Hf);
}

// --- transmit safety: sound-device loss, settings changes, retries -----------

namespace {
struct Rig {
  Config cfg;
  FakeClock clock{1'000'000};
  SampleRing rx{kFsAudio}, tx{kFsAudio * 5};
  std::unique_ptr<ModemWorker> w;
  std::vector<float> sink = std::vector<float>(size_t(kFsAudio / 20));
  std::vector<std::string> notes;
  size_t played = 0;   // non-silent samples the device took

  explicit Rig(PttMethod m = PttMethod::Vox, const std::string& target = "") {
    cfg.callsign = "W1AW";
    cfg.listen = false;
    cfg.pttMethod = m;
    cfg.pttTarget = target;
    cfg.cwId = false;
  }
  void start() { w = std::make_unique<ModemWorker>(cfg, clock, rx, tx); }
  // One 50 ms step; `device` = the sound device takes its samples.
  void step(bool device = true) {
    w->runOnce();
    if (device) {
      const size_t n = tx.read(sink);
      for (size_t i = 0; i < n; ++i) played += std::fabs(sink[i]) > 1e-4f;
    }
    clock.advanceSec(0.05);
    for (auto& n : w->takeNotifications()) notes.push_back(n);
  }
  void run(double sec, bool device = true) {
    for (int i = 0; i < int(sec / 0.05); ++i) step(device);
  }
  bool ptt() { return w->telemetry().ptt; }
  int count(const std::string& prefix) const {
    int n = 0;
    for (const auto& s : notes) n += s.rfind(prefix, 0) == 0;
    return n;
  }
};
}  // namespace

// The sound device disappears mid-transmission: the key must drop within
// about a second (it used to stay down until the 120 s watchdog), what was
// left must never be played, and the modem works again afterwards.
TEST_CASE(sound_device_loss_releases_ptt) {
  Rig r;
  r.start();
  CHECK_EQ(r.w->control("TXTEST 20"), std::string("TXTEST 20"));
  r.run(1.0);
  CHECK(r.ptt());
  r.run(1.5, /*device=*/false);
  CHECK(!r.ptt());
  CHECK_EQ(r.count("EVT:AUDIO LOST"), 1);
  r.run(30.0, false);  // still gone: stays released, says it once
  CHECK(!r.ptt());
  CHECK_EQ(r.count("EVT:AUDIO LOST"), 1);
  CHECK_EQ(r.count("EVT:AUDIO OK"), 0);
  r.played = 0;
  r.run(3.0);
  CHECK_EQ(r.count("EVT:AUDIO OK"), 1);
  CHECK_EQ(r.played, size_t(0));
  CHECK(!r.ptt());
  CHECK_EQ(r.w->control("TXTEST 1"), std::string("TXTEST 1"));
  r.run(8.0);  // whole frames: longer than the 1 s asked for
  CHECK(r.played > size_t(kFsAudio / 2));
  CHECK(!r.ptt());
}

// Reported by the stream's owner, it does not wait for the ring to stall.
TEST_CASE(reported_audio_loss_releases_at_once) {
  Rig r;
  r.start();
  r.w->control("TXTEST 20");
  r.run(1.0);
  CHECK(r.ptt());
  r.w->setAudioLost(true);
  r.step();
  CHECK(!r.ptt());
  CHECK(r.w->control("TXTEST 1") != std::string("TXTEST 1"));
  r.w->setAudioLost(false);
  r.run(1.0);
  CHECK_EQ(r.count("EVT:AUDIO OK"), 1);
}

// A device that simply has nothing to play is not a lost one.
TEST_CASE(idle_modem_reports_no_audio_loss) {
  Rig r;
  r.start();
  r.run(30.0, false);
  CHECK_EQ(r.count("EVT:AUDIO"), 0);
  r.w->control("TXTEST 2");
  r.run(4.0);
  CHECK_EQ(r.count("EVT:AUDIO"), 0);
  CHECK(r.played > size_t(kFsAudio));
}

namespace {
size_t cqLength(const char* midBurst) {
  Rig r;
  r.start();
  CHECK_EQ(r.w->control("CQ"), std::string("CQ"));
  bool dropped = false, was = false;
  for (int i = 0; i < 2400; ++i) {
    r.step();
    if (i == 10 && midBurst) {
      CHECK(r.ptt());
      CHECK(r.w->control(midBurst).rfind("ERROR", 0) != 0);
    }
    if (was && !r.ptt() && r.tx.readAvailable() > 0) dropped = true;
    was = r.ptt();
  }
  CHECK(!dropped);
  CHECK(!r.ptt());
  return r.played;
}
}  // namespace

// Changing a setting while a CQ is on air neither unkeys the radio nor
// cuts the burst.
TEST_CASE(setting_change_does_not_cut_a_burst) {
  const size_t whole = cqLength(nullptr);
  CHECK(whole > size_t(kFsAudio / 4));
  for (const char* cmd : {"MAXMODE M8", "FAMILY NARROW", "CWID ON", "HARQ CHASE"}) {
    // CWID ON adds its own ID after the burst.
    CHECK(cqLength(cmd) + 100 >= whole);
  }
}

// Data submitted before CONNECT survives a settings change.
TEST_CASE(setting_change_keeps_queued_data) {
  Rig r;
  r.start();
  const std::vector<uint8_t> msg(700, 'x');
  r.w->submitAppData(msg);
  r.run(1.0);
  const size_t before = r.w->txBufferBytes();
  CHECK(before >= msg.size());
  for (const char* cmd : {"MYCALL K6XYZ", "FAMILY MID", "MAXMODE M9"}) {
    CHECK(r.w->control(cmd).rfind("ERROR", 0) != 0);
    r.run(0.5);
    CHECK_EQ(r.w->txBufferBytes(), before);
  }
}

// CONNECT right after a setting changed during a CQ uses the new setting,
// once the CQ is over.
TEST_CASE(connect_waits_for_pending_settings) {
  Rig r;
  r.start();
  r.w->control("CQ");
  r.run(0.5);
  CHECK(r.w->control("MYCALL K6XYZ").rfind("ERROR", 0) != 0);
  CHECK_EQ(r.w->control("CONNECT N1MM"), std::string("CONNECT N1MM"));
  bool calling = false;
  for (int i = 0; i < 1200 && !calling; ++i) {
    r.step();
    calling = r.w->control("STATE") != std::string("STATE IDLE") &&
              r.w->control("STATE") != std::string("STATE LISTENING");
  }
  CHECK(calling);
  CHECK_EQ(r.w->control("ABORT"), std::string("ABORT"));
}

// ABORT silences the transmitter now, not when the burst has played out.
TEST_CASE(abort_stops_the_transmission) {
  Rig r;
  r.start();
  r.w->control("TXTEST 20");
  r.run(1.0);
  CHECK(r.ptt());
  r.w->control("ABORT");
  r.played = 0;
  r.run(0.3);
  CHECK(!r.ptt());
  CHECK_EQ(r.played, size_t(0));
  r.run(20.0);
  CHECK(!r.ptt());
}

// ABORT followed at once by a command that rebuilds the engine still
// reports that the call ended.
TEST_CASE(abort_then_setting_reports_the_end) {
  Rig r;
  r.start();
  r.w->control("CONNECT N1MM");
  r.run(0.5);
  CHECK(r.count("EVT:STATE") > 0);
  r.notes.clear();
  r.w->control("ABORT");
  CHECK(r.w->control("MYCALL K6XYZ").rfind("ERROR", 0) != 0);
  r.run(0.5);
  CHECK(r.count("EVT:STATE IDLE") + r.count("EVT:STATE LISTENING") == 1);
  CHECK_EQ(r.count("EVT:DISCONNECTED"), 1);
}

// A driver that has never keyed anything must not make the watchdog time a
// new burst from an old one.
TEST_CASE(dead_ptt_driver_does_not_cut_later_bursts) {
  Rig r(PttMethod::Rts, "/dev/nonexistent-skywave-ptt-test");
  r.cfg.txWatchdogSec = 10.0;
  r.start();
  r.w->control("TXTEST 1");
  r.run(5.0);
  const int before = r.count("EVT:TX_WATCHDOG");
  r.run(20.0);
  r.played = 0;
  r.w->control("TXTEST 3");
  r.run(6.0);
  CHECK(r.played > size_t(2.5 * kFsAudio));
  CHECK(r.count("EVT:TX_WATCHDOG") <= before + 1);
}

// stop() releases the rig itself: what follows on the way out can hang.
TEST_CASE(stopping_the_worker_unkeys) {
  PttServer server;
  CHECK(server.start());
  Config c;
  c.callsign = "W1AW";
  c.pttMethod = PttMethod::Tcp;
  c.pttTarget = "127.0.0.1:" + std::to_string(server.port());
  SteadyClock clock;
  SampleRing rx{size_t(kFsAudio)}, tx{size_t(kFsAudio)};
  ModemWorker w(c, clock, rx, tx);
  w.start();
  w.control("TXTEST 20");
  CHECK_EQ(server.readAll(4, 3.0), std::string("KEY\n"));
  w.stop();
  CHECK_EQ(server.readAll(10, 1.0), std::string("KEY\nUNKEY\n"));
  CHECK_EQ(tx.readAvailable(), size_t(0));
}

// A PTT server lost mid-burst: later bursts play, unkeyed, in full. They
// were timed from the lost burst and cut at their first sample.
TEST_CASE(ptt_server_lost_mid_burst_does_not_cut_later_bursts) {
  auto server = std::make_unique<PttServer>();
  CHECK(server->start());
  Rig r(PttMethod::Tcp, "127.0.0.1:" + std::to_string(server->port()));
  r.cfg.txWatchdogSec = 10.0;
  r.start();
  r.w->control("TXTEST 3");
  r.run(1.0);
  CHECK_EQ(server->readAll(4, 2.0), std::string("KEY\n"));
  server.reset();
  r.run(30.0);
  for (int i = 0; i < 2; ++i) {
    r.played = 0;
    r.w->control("TXTEST 3");
    r.run(20.0);
    CHECK(r.played > size_t(2.5 * kFsAudio));
  }
}

// A long broadcast is many bursts back to back: together they ran into
// the watchdog, which cut one of them and let the next key at once.
TEST_CASE(long_broadcast_does_not_trip_the_watchdog) {
  Rig r;
  r.start();
  CHECK_EQ(r.w->control("BCAST " + std::string(2 * 4096, 'a')),
           std::string("BCAST 4096"));
  int releases = 0;
  double longest = 0.0, keyed = 0.0;
  bool was = false;
  for (int i = 0; i < 8000; ++i) {
    r.step();
    const bool on = r.ptt();
    keyed = on ? keyed + 0.05 : 0.0;
    longest = std::max(longest, keyed);
    if (was && !on) ++releases;
    was = on;
  }
  CHECK_EQ(r.count("EVT:TX_WATCHDOG"), 0);
  CHECK(releases > 3);
  CHECK(longest < 60.0);
  CHECK(!was);
}

// `localhost` is ::1 first on many systems; a server on 127.0.0.1 only
// must still be found.
TEST_CASE(ptt_tcp_tries_every_address) {
  PttServer server;
  CHECK(server.start());
  auto ptt = makePttDriver(PttMethod::Tcp,
                           "localhost:" + std::to_string(server.port()), 0);
  bool ok = false;
  for (int i = 0; i < 20 && !ok; ++i) ok = ptt->key();
  CHECK(ok);
  CHECK_EQ(server.readAll(4, 2.0), std::string("KEY\n"));
}

// The server restarts between bursts: the next KEY must arrive.
TEST_CASE(ptt_tcp_key_survives_server_restart) {
  auto first = std::make_unique<PttServer>();
  CHECK(first->start());
  const uint16_t port = first->port();
  auto ptt = makePttDriver(PttMethod::Tcp,
                           "127.0.0.1:" + std::to_string(port), 0);
  CHECK(ptt->key());
  CHECK(ptt->unkey());
  CHECK_EQ(first->readAll(10, 2.0), std::string("KEY\nUNKEY\n"));
  first.reset();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  PttServer second;
  CHECK(second.start(port));
  bool ok = false;
  for (int i = 0; i < 5 && !ok; ++i) ok = ptt->key();
  CHECK(ok);
  CHECK_EQ(second.readAll(4, 2.0), std::string("KEY\n"));
}

#ifdef SKW_HAVE_CRYPTO
TEST_CASE(encryption_can_be_required) {
  Rig r;
  r.start();
  const std::string key(64, 'a');
  if (r.w->control("ENCRYPTION REQUIRE") == "ERROR:STATE") {  // no key yet
    CHECK_EQ(r.w->control("ENCRYPTKEY " + key), std::string("ENCRYPTKEY"));
  } else {
    CHECK(false);
  }
  if (!CryptoSession::available()) return;
  CHECK_EQ(r.w->control("ENCRYPTION REQUIRE"), std::string("ENCRYPTION REQUIRE"));
  CHECK(r.w->config().cryptoRequired);
  CHECK(r.w->control("SECURITY").find("REQUEST=REQUIRED") != std::string::npos);
  CHECK_EQ(r.w->control("ENCRYPTION ON"), std::string("ENCRYPTION ON"));
  CHECK(!r.w->config().cryptoRequired);
  CHECK_EQ(r.w->control("ENCRYPTION SOMETIMES"), std::string("ERROR:BADARG"));
}
#endif

SKYTEST_MAIN
