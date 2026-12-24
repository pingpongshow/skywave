#include "worker.hpp"

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

#include <optional>
#include <utility>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "core/constants.hpp"
#include "core/strutil.hpp"
#include "sim/chansim.hpp"
#include "core/log.hpp"
#include "core/platform.hpp"
#include "link/frame.hpp"
#include "dsp/fft.hpp"
#include "phy/framer.hpp"

namespace skw {
namespace {

// Worker hop: ~one OFDM symbol of audio keeps latency bounded and gives
// the DSP a natural processing granule (fixed size; profile-agnostic).
constexpr size_t kChunkSamples = size_t(kFftAudio) + 192;
// Extra hold after the reported output latency before PTT release
// (driver-reported latency excludes some USB/DAC pipeline stages).
constexpr double kPttPlayoutMarginSec = 0.010;
// Interval between retries of a PTT release the driver refused.
constexpr double kPttUnkeyRetrySec = 0.25;
// Samples waiting this long in the TX ring with none taken: the sound
// device is gone (a callback period is a few milliseconds).
constexpr double kTxSinkDeadSec = 1.0;
// Back-to-back bursts (a long broadcast, broadcast voice) keep the key down
// between them. After this long the key is let go before the next one, so
// that burst after burst never adds up to a tripped watchdog: the longest
// single frame (~85 s) still fits under the 120 s default.
constexpr double kMaxKeyRunSec = 30.0;

// RX capture-window retry ladder (baseband seconds after the detected
// preamble start): the frame length is unknown until the self-describing
// header decodes, so the window grows until the engine takes the frame.
// The last rung exceeds the longest legal frame on air.
// The 60/90 s rungs exist for the CSS deep tier: a MID/NARROW M0
// handshake frame runs 35-55 s on air.
constexpr double kRxWindowSec[] = {2.5, 5.0, 10.0, 20.0, 34.0, 60.0, 90.0};
constexpr int kRxTries = 7;
constexpr double kRxPreMarginSec = 0.15;
// Trailing margin past the header-implied burst end before a failing
// capture is finalized (PTT tail, shuttle/driver jitter).
constexpr double kBurstEndMarginSec = 0.5;
constexpr double kRxHistorySec = 94.0;
// Cap on simultaneously open captures. MEASURED 2026-09-07 (kill/resume
// hammer, first run of a gate that had never been wired up): when a peer
// dies mid-session the survivor retransmits for ~110 s, and a station
// that cannot decode any of it - a freshly restarted peer, or any
// listener - opens one capture per detected preamble and retires none.
// The backlog reached 33-38 captures, the history buffer pinned at its
// full 94 s (every capture's start must be kept), and since each capture
// ends in a 90 s-window HARQ decode the receiver fell BEHIND REAL TIME:
// the front capture gained ~1 s of audio per 1.2 s of wall clock. The
// station was then deaf for minutes. The peer's subsequent CALLs were
// heard (block level showed signal) and never decoded, so the session
// could not be re-established at all.
//
// A newly detected preamble is worth strictly more than a capture that
// has already failed several rungs, so the oldest is dropped. Eight is
// far above any legitimate overlap - a real one is 1-3, and the CSS deep
// tier's 35-55 s frames still only ever have a couple open at once.
constexpr size_t kMaxPendingRx = 8;

// Channel memory is saved when a session ends, at most this often (and
// always at exit), so a crash loses at most a minute of learning.
constexpr double kChanMemSaveSec = 60.0;

// BEACON's SNR-floor byte (PROTOCOL.md: u8 = dB + 20). The modem has no
// calibrated SNR floor - its noise floor is a dBFS level, which says
// nothing about SNR - so it sends 0xFF, "unknown", instead of the old
// made-up mapping from dBFS. sendBeacon() adds 20 and clamps to 0..255.
constexpr double kBeaconSnrUnknownDb = 255.0 - 20.0;

// How long a busy period is presumed to be a station before the chirp
// detector's silence reclassifies it as noise. Must exceed the detector's
// decision lag (~2.0 s fast / ~3.3 s for a 4-rep calling signature, see
// the ROADMAP 1.6 deviation) or we would key over real preambles.
constexpr double kBusyClassifySec = 4.0;

// Quality bar for opening a capture window from the ALTERNATE family's
// detector. The primary detector's own threshold is tuned against its
// family's acquisition floor; a cross-family detection is a rarer event
// with more ways to be wrong, and each false one costs a real frame a
// decode attempt from the per-chunk budget.
constexpr float kAltFamilyMinQuality = 0.35f;

float levelDbfs(double energy, size_t n) {
  if (n == 0) return -120.0f;
  double rms = std::sqrt(energy / double(n));
  return rms > 1e-9 ? float(20.0 * std::log10(rms)) : -120.0f;
}

std::string fmt1(double v) {
  char b[32];
  snprintf(b, sizeof(b), "%.1f", v);
  return b;
}

// Control-port responses are canonical UPPERCASE (like MYCALL / MODE /
// CPMODE); core toString() stays lowercase for INI files and logs, which
// CONFIGURATION.md defines that way.
std::string upperStr(std::string s) { return toUpper(std::move(s)); }

#ifdef SKW_HAVE_VOICE
// INI voice.codec / VOICECODEC: nullopt = AUTO; false = not a codec.
bool parseVoiceCodecSel(const std::string& in, std::optional<VoiceCodec>& out) {
  const std::string c = toUpper(in);
  if (c == "AUTO") { out.reset(); return true; }
  if (c == "700C" || c == "700") { out = VoiceCodec::C700; return true; }
  if (c == "1300") { out = VoiceCodec::C1300; return true; }
  if (c == "2400") { out = VoiceCodec::C2400; return true; }
  if (c == "3200") { out = VoiceCodec::C3200; return true; }
  return false;
}
#endif

}  // namespace

ModemWorker::ModemWorker(const Config& cfg, Clock& clock, SampleRing& rxRing,
                         SampleRing& txRing)
    : cfg_(cfg), clock_(clock), rx_(rxRing), tx_(txRing) {
  chunk_.resize(kChunkSamples);
  ladderDbg_ = std::getenv("SKW_RXLADDER_DEBUG") != nullptr;
  listen_ = cfg_.listen;
#ifdef SKW_HAVE_VOICE
  // voice.codec was parsed from the INI and then ignored.
  if (!parseVoiceCodecSel(cfg_.voiceCodec, voiceCodecWant_)) voiceCodecWant_.reset();
#endif
  // Channel memory persists to the config directory (LINK_ADAPTATION.md).
  chanMemPath_ = defaultChanMemPath();
  if (!chanMemPath_.empty() && chanMem_.load(chanMemPath_)) {
    SKW_INFO("chanmem: %zu entries from %s", chanMem_.entries(),
             chanMemPath_.c_str());
  }
  rebuildEngine();
  rebuildPttLocked();
}

ModemWorker::~ModemWorker() {
  stop();
  saveChanMem();
}

// Busy-source discrimination for the LBT gate (DSP.md "Pre-TX CCA").
//
// `chanBusy_` is an honest energy meter and stays that way for STATUS and
// EVT:BUSY. But deferring to *energy* means a continuous in-band jammer
// reads as permanently occupied and starves a jammed-but-workable link -
// measured as 0 bytes delivered where the pre-LBT modem still passed
// traffic. What listen-before-talk actually needs to know is whether a
// STATION is on air, and a chirp preamble is exactly that evidence.
//
// The detector needs a couple of seconds to reach a verdict, so a fresh
// busy period is assumed to be a peer until that lag has passed: keying
// over a burst whose preamble we have not yet classified is the failure
// this whole mechanism exists to prevent.
bool ModemWorker::peerBusyLocked(double now) const {
  if (!chanBusy_) return false;
  if (busyIsPeer_) return true;
  if (busySince_ < 0.0) return true;  // busy but unclassified: defer
  return (now - busySince_) < kBusyClassifySec;
}

// The energy meter is deaf inside fades, and on the long NARROW/MID bursts
// that let the IRS key its ACK over the ISS's next burst: B decoded burst
// k, saw no energy, and keyed - while its own receiver had already caught
// burst k+1's preamble and was capturing it (measured on ST2 Moderate:
// every ACK lost, AMC blind for 55 s, the idle clock tearing the session
// down). A detected preamble is proof a station is keyed, for as long as
// one of its bursts lasts; the capture is erased the moment it decodes.
bool ModemWorker::captureAiringLocked() const {
  const double expected = engine_->expectedPeerBurstSec();
  const uint64_t histEnd = histBase_ + hist_.size();
  for (const auto& p : pendingRx_) {
    // The capture's own header, once decoded, states its exact airtime.
    const double burstSec = p.airtimeSec > 0.0 ? p.airtimeSec : expected;
    if (burstSec <= 0.0 || p.start > histEnd) continue;
    if (double(histEnd - p.start) / kFsBaseband < burstSec + kRxPreMarginSec) {
      return true;
    }
  }
  return false;
}

// RX spectrum for the GUI waterfall. Welch-style: a Hann-windowed FFT
// over a fixed block, magnitude-averaged into the telemetry bins. Rate
// limited to ~10 Hz - the GUI renders at frame rate and a spectrum per
// audio chunk would be pure waste in the worker's hot path.
void ModemWorker::updateSpectrumLocked(std::span<const cfloat> bb) {
  constexpr int kFftN = 2 * kSpectrumBins;  // real bins = N/2
  specAcc_.insert(specAcc_.end(), bb.begin(), bb.end());
  if (specAcc_.size() < size_t(kFftN)) return;

  const double now = nowSec();
  if (now - specLastAt_ < 0.1) {
    // Keep the buffer bounded while rate-limited.
    if (specAcc_.size() > size_t(4 * kFftN)) {
      specAcc_.erase(specAcc_.begin(),
                     specAcc_.end() - long(2 * kFftN));
    }
    return;
  }
  specLastAt_ = now;

  static const Fft fft(kFftN);
  std::vector<cfloat> in(kFftN), out(kFftN);
  const size_t base = specAcc_.size() - size_t(kFftN);
  for (int i = 0; i < kFftN; ++i) {
    // Hann window: without it a strong carrier smears across the whole
    // display and the waterfall shows nothing useful.
    const float w =
        0.5f * (1.0f - std::cos(2.0f * float(M_PI) * float(i) /
                                float(kFftN - 1)));
    in[size_t(i)] = specAcc_[base + size_t(i)] * w;
  }
  fft.forward(in.data(), out.data());
  specAcc_.clear();

  if (specAvg_.size() != size_t(kSpectrumBins)) {
    specAvg_.assign(size_t(kSpectrumBins), 0.0f);
  }
  // The baseband is complex and centred on the waveform centre, so bin 0
  // is DC and the display spans the positive half.
  for (int k = 0; k < kSpectrumBins; ++k) {
    const float mag = std::abs(out[size_t(k)]) / float(kFftN);
    specAvg_[size_t(k)] += 0.35f * (mag - specAvg_[size_t(k)]);
    working_.spectrumDbfs[k] =
        specAvg_[size_t(k)] > 1e-9f
            ? float(20.0 * std::log10(double(specAvg_[size_t(k)])))
            : -120.0f;
  }
  working_.spectrumSeq = ++specSeq_;
}

// Passive monitor pass over a capture window. Runs for BOTH decode paths
// (the burst-end fast path and the retry ladder) so third-party traffic is
// reported regardless of which one took the frame.
bool ModemWorker::runMonitorLocked(std::span<const cfloat> win, bool final,
                                   double* airtimeSec) {
  if (!monitorOn_ || !monitor_) return false;
  monitor_->setLocalConnected(engine_->state() == FsmState::Connected);
  auto ev = monitor_->rxBurst(win);
  if (ev && airtimeSec) *airtimeSec = ev->airtimeSec;
  if (ev && !ev->payloadOk && !final) ev.reset();
  // Broadcast chains complete inside the Monitor; drain them whether or
  // not this particular frame produced an event line.
  auto bcasts = monitor_->takeBroadcasts();
  if (!ev && bcasts.empty()) return false;

  std::lock_guard lock(bridgeMutex_);
  if (ev) {
    notes_.push_back(ev->monLine);
    if (!ev->binaryRecord.empty()) {
      monRecords_.push_back(ev->binaryRecord);
    }
  }
  // A reassembled CQ/BEACON/BCAST_DATA payload was being built by the
  // Monitor and then thrown away - nothing surfaced it on either port.
  // It now rides the control port as its own notification, which is the
  // only surface available while a session holds the data port.
  // Each entry carries the callsign its chain was attributed to, so
  // overlapping senders are reported separately rather than merged.
  for (const auto& [src, payload] : bcasts) {
    notes_.push_back(evtBroadcast(src, payload));
  }
  return true;
}

// --- channel memory ----------------------------------------------------------

std::string ModemWorker::defaultChanMemPath() {
  // SKW_CHANMEM_PATH overrides the location; set it empty (or to "-") to
  // run without persistence at all, which is what the tests do so a suite
  // run never writes to the operator's real store.
  if (const char* over = getenv("SKW_CHANMEM_PATH")) {
    const std::string p(over);
    return (p.empty() || p == "-") ? std::string{} : p;
  }
  const std::string home = homeDir();
  if (home.empty()) return {};
  const std::string dir = home + "/.skywave";
  // Best-effort: a missing directory simply means no persistence.
#ifdef _WIN32
  ::_mkdir(dir.c_str());
#else
  ::mkdir(dir.c_str(), 0700);
#endif
  return dir + "/chanmem.bin";
}

// Written on teardown and, so a crash cannot lose a day of learning, at
// most every kChanMemSaveSec while sessions are ending.
void ModemWorker::saveChanMem() {
  if (chanMemPath_.empty() || chanMem_.entries() == 0) return;
  if (!chanMem_.save(chanMemPath_)) {
    SKW_WARN("chanmem: cannot write %s", chanMemPath_.c_str());
  }
}

// Runs after the engine's tick in each pass: the engine records a session
// into the store on its session-end edge, which can be the tick AFTER the
// worker saw the state leave CONNECTED, so the flag set by
// updateStateEventsLocked() is only acted on from the next pass.
void ModemWorker::maybeSaveChanMemLocked(double now) {
  if (!chanMemDirty_ || now - chanMemSavedAt_ < kChanMemSaveSec) return;
  chanMemDirty_ = false;
  chanMemSavedAt_ = now;
  saveChanMem();
}

// --- physical keying ---------------------------------------------------------

void ModemWorker::pttKeyLocked(double now) {
  if (pttKeyed_) return;
  pttKeyed_ = true;
  // With a release still failing the rig may never actually have unkeyed:
  // the watchdog keeps timing from the original key-up. That needs a
  // driver that DID key: one that never worked (missing port, no server)
  // carried the first burst's time for ever, and every burst more than
  // tx_watchdog_s later was cut short.
  if (!pttUnkeyPending_ || !pttRigKeyed_) {
    pttKeyedAt_ = now;
    txWatchdogTripped_ = false;
  }
  pttUnkeyPending_ = false;
  pttKeyFailed_ = false;
  pttKeyRetryAt_ = now;
  pttAssertLocked();
  working_.ptt = true;
}

void ModemWorker::pttAssertLocked() {
  if (!ptt_) return;
  if (ptt_->key()) {
    if (pttKeyFailed_) SKW_INFO("ptt: %s keyed on retry", ptt_->name());
    pttKeyFailed_ = false;
    pttRigKeyed_ = true;
    return;
  }
  if (!pttKeyFailed_) {
    SKW_WARN("ptt: %s key failed: %s (retrying)", ptt_->name(),
             ptt_->lastError().c_str());
  }
  pttKeyFailed_ = true;
  // The driver is gone, and a release it still owes cannot be told from
  // this end. The burst goes out unkeyed, timed from its own start: timed
  // from the lost one, every later burst was cut at its first sample.
  if (pttRigKeyed_) {
    pttRigKeyed_ = false;
    pttKeyedAt_ = nowSec();
    txWatchdogTripped_ = false;
  }
}

void ModemWorker::pttUnkeyLocked() {
  txDrainedAt_ = -1.0;
  if (!pttKeyed_ && !pttUnkeyPending_) return;
  pttKeyed_ = false;
  // A failed release is the dangerous direction: the rig may still be
  // transmitting. It used to be logged once and forgotten; now it stays
  // pending, is retried (pttRetryUnkeyLocked) and the watchdog keeps
  // counting, and telemetry reports PTT on until it really releases.
  if (ptt_ && !ptt_->unkey()) {
    if (!pttUnkeyPending_) {
      SKW_WARN("ptt: %s unkey failed: %s (retrying)", ptt_->name(),
               ptt_->lastError().c_str());
    }
    pttUnkeyPending_ = true;
  } else {
    if (pttUnkeyPending_) SKW_INFO("ptt: release succeeded on retry");
    pttUnkeyPending_ = false;
    pttRigKeyed_ = false;
  }
  working_.ptt = pttUnkeyPending_;
}

void ModemWorker::pttRetryUnkeyLocked(double now) {
  // A key() that failed is retried too, or a PTT server that restarted
  // between bursts cost the whole next burst.
  if (pttKeyed_ && pttKeyFailed_ &&
      now - pttKeyRetryAt_ >= kPttUnkeyRetrySec) {
    pttKeyRetryAt_ = now;
    pttAssertLocked();
  }
  if (!pttUnkeyPending_ || pttKeyed_) return;
  if (now - pttUnkeyRetryAt_ < kPttUnkeyRetrySec) return;
  pttUnkeyRetryAt_ = now;
  pttUnkeyLocked();
}

void ModemWorker::rebuildPttLocked() {
  // Swapping drivers mid-burst would strand the rig keyed (or cut the
  // burst): only when nothing is on air or staged. Otherwise deferred to
  // processChunk, which retries once the transmitter is quiet.
  if (pttKeyed_ || txPendingOff_ < txPending_.size()) {
    pttRebuildPending_ = true;
    return;
  }
  pttRebuildPending_ = false;
  // A release still failing does NOT block the swap - a broken driver is
  // exactly what the operator is replacing. The old driver's destructor
  // makes a last release attempt; the new one starts from unkeyed.
  if (pttUnkeyPending_) {
    SKW_WARN("ptt: replacing %s driver with its release still failing",
             ptt_ ? ptt_->name() : "?");
    pttUnkeyPending_ = false;
    working_.ptt = false;
  }
  pttRigKeyed_ = false;
  ptt_.reset();
  ptt_ = makePttDriver(cfg_.pttMethod, cfg_.pttTarget, cfg_.pttBaud,
                       cfg_.pttOtherLine);
  if (cfg_.pttMethod != PttMethod::None && !ptt_->healthy()) {
    SKW_WARN("ptt: %s unavailable (%s) - transmitting without keying",
             ptt_->name(), ptt_->lastError().c_str());
  }
}

// TX watchdog (DSP.md / INTERFACES.md): a transmission that outlives
// modem.tx_watchdog_s force-releases the key and discards whatever audio is
// still staged. This is a safety net against a wedged modem holding a
// transmitter down, not a tuning knob - tripping it is always a bug, so it
// is loud and it surfaces on the control port.
void ModemWorker::pttWatchdogLocked(double now) {
  if ((!pttKeyed_ && !pttUnkeyPending_) || cfg_.txWatchdogSec <= 0.0) return;
  if (now - pttKeyedAt_ < cfg_.txWatchdogSec) return;
  if (!pttKeyed_) {
    // Already released by the modem, but the driver keeps refusing: the
    // rig may be transmitting dead air. Say so once, loudly; the retry
    // loop keeps trying to release.
    if (!txWatchdogTripped_) {
      txWatchdogTripped_ = true;
      SKW_ERROR("TX WATCHDOG: PTT release failing for %.1f s (%s)",
                now - pttKeyedAt_, ptt_ ? ptt_->lastError().c_str() : "");
      std::lock_guard lock(bridgeMutex_);
      notes_.push_back(evtTxWatchdog(now - pttKeyedAt_));
    }
    return;
  }

  SKW_ERROR("TX WATCHDOG: keyed %.1f s (limit %.1f s) - forcing unkey",
            now - pttKeyedAt_, cfg_.txWatchdogSec);
  txWatchdogTripped_ = true;
  pttUnkeyLocked();
  cutTxLocked();
  txTestUntil_ = 0.0;
  {
    std::lock_guard lock(bridgeMutex_);
    notes_.push_back(evtTxWatchdog(now - pttKeyedAt_));
  }
}

// Everything staged or already in the TX ring: never played.
void ModemWorker::cutTxLocked() {
  txPending_.clear();
  txPendingOff_ = 0;
  txTestBurst_ = false;
  tx_.discardWritten();
}

// PTT is released when the TX ring drains - so a sound device that stopped
// (USB codec unplugged, driver stalled) held the transmitter keyed until
// the watchdog, 120 s by default, and the modem stayed mute afterwards
// without a word. A device takes samples every few milliseconds: samples
// that wait kTxSinkDeadSec without one being taken have no device. Times
// are read here, not passed in: a pass can spend seconds decoding.
void ModemWorker::checkTxSinkLocked() {
  const double now = nowSec();
  const size_t pos = tx_.consumerPos();
  const bool moved = pos != txSinkPos_;
  const bool lost = audioLost_.load();
  if (moved || (tx_.readAvailable() == 0 && !txSinkDead_)) {
    txSinkPos_ = pos;
    txSinkAt_ = now;
  }
  if (txSinkDead_) {
    if (moved && !lost) {
      txSinkDead_ = false;
      SKW_INFO("tx: sound device is running again");
      std::lock_guard lock(bridgeMutex_);
      notes_.push_back("EVT:AUDIO OK");
    } else if (tx_.readAvailable() == 0 && tx_.writeAvailable() > 0) {
      // One silent sample for a revived device to take.
      const float probe = 0.0f;
      tx_.write({&probe, 1});
    }
    return;
  }
  if (!lost && now - txSinkAt_ < kTxSinkDeadSec) return;
  txSinkDead_ = true;
  SKW_ERROR("tx: sound device stopped%s", pttKeyed_ ? " - releasing PTT" : "");
  pttUnkeyLocked();
  cutTxLocked();
  txTestUntil_ = 0.0;
  std::lock_guard lock(bridgeMutex_);
  notes_.push_back("EVT:AUDIO LOST");
}

// What a rebuild would destroy: frames queued for the air (the rest of a
// broadcast), an owed CW ID, the session-end bookkeeping, and a state
// change nobody has been told about yet. Audio already staged is not at
// risk - it no longer belongs to the engine.
bool ModemWorker::rebuildSafeLocked() const {
  return engine_->state() == FsmState::Idle && lastState_ == FsmState::Idle &&
         engine_->airClean();
}

void ModemWorker::requestRebuildLocked() {
  engineRebuildPending_ = true;
  if (rebuildSafeLocked()) rebuildEngine();
}

bool ModemWorker::settingsInForceLocked() {
  if (engineRebuildPending_ && rebuildSafeLocked()) rebuildEngine();
  return !engineRebuildPending_;
}

void ModemWorker::rebuildEngine() {
  // Data the application already gave us, and anything the old engine has
  // delivered, outlive the engine.
  std::optional<LinkEngine::TxCarryover> carry;
  if (engine_) {
    drainEngineOutputsLocked();
    carry = engine_->takeTxCarryover();
  }
  // Numerology profile FIRST: every DSP object constructed below reads
  // the active band's family plans and center.
  setActiveBand(cfg_.band);
  const BandProfile& prof = activeProfile();
  EngineConfig ec;
  ec.policy.ownCall = cfg_.callsign;
  ec.policy.family = cfg_.family;
  ec.policy.maxMode = uint8_t(cfg_.maxMode);
  uint16_t caps = kCapZstd;
  if (cfg_.resume) caps |= kCapResume;
  if (cfg_.carrierMasking && prof.masking) caps |= kCapMasking;
  if (cfg_.harq == HarqMode::Ir) caps |= kCapHarqIr;
#ifdef SKW_HAVE_VOICE
  caps |= kCapVoice;  // the peer may open voice only if we advertise it
#endif
  const bool css = cfg_.cssTier && prof.cssTier;
  if (css) caps |= kCapCssTier;
  ec.policy.cssEnable = css;
  ec.policy.ultraEnable = cfg_.ultraEnable;
  // modem.family_fallback drives both halves of the narrower-family
  // fallback: the caller's late CALL attempts and the engine's decode
  // scan here, plus the worker's second chirp detector (below). It used
  // to gate only the detector, leaving the engine's halves always on.
  ec.policy.familyFallback = cfg_.familyFallback;
  ec.policy.caps = caps;
  ec.arqMaxRetries = cfg_.maxRetries;
  // `CHANMEM OFF` withholds the pointer, which disables seeding AND
  // recording - a stored flag that only gated the seed would keep
  // polluting the store while claiming to be off.
  ec.chanMem = cfg_.channelMemory ? &chanMem_ : nullptr;
  ec.freqBucketKhz = freqBucketKhz_;
  ec.maskingEnabled = cfg_.carrierMasking && prof.masking;
  ec.cpAuto = cfg_.cpMode < 0;
  ec.cwId = cfg_.cwId;
  ec.cwWpm = cfg_.cwWpm;
  // In every build: a modem that cannot encrypt then refuses all sessions
  // instead of quietly running the first one in the clear.
  ec.policy.requireEncryption = cfg_.cryptoRequired;
#ifdef SKW_HAVE_CRYPTO
  // Encryption is advertised only with a usable PSK and hardware AES.
  // (Config load and ENCRYPTKEY both validate the hex; a bad value is no
  // key, never a garbage one.)
  if (auto psk = hexDecode(cfg_.cryptoPsk); psk && psk->size() == kPskBytes) {
    ec.psk = std::move(*psk);
  }
  if ((cfg_.cryptoEnabled || cfg_.cryptoRequired) && ec.psk.size() == kPskBytes &&
      CryptoSession::available()) {
    ec.policy.caps |= kCapEncryption;
  }
#endif
  if (ec.policy.requireEncryption && !(ec.policy.caps & kCapEncryption)) {
    SKW_WARN("crypto.required is set but encryption is not available here "
             "(no key, or no support): every session will be refused");
  }
  engine_.emplace(std::move(ec));
  if (carry) engine_->adoptTxCarryover(std::move(*carry));
  // The constellation tap costs a divide per symbol and an allocation
  // per frame, so it is paid for only when something renders it.
  engine_->setWantConstellation(cfg_.guiEnabled);
  if (cfg_.cpMode >= 0) {
    engine_->setCpPolicy(toString(CpMode(std::clamp(cfg_.cpMode, 0, 2))),
                         nowSec());
  }
  monitor_.emplace(cfg_.family);
  // The PTT driver is left alone: a burst may be on air (CQ, beacon,
  // broadcast and TXTEST all run while the FSM is idle), and releasing
  // here cut it off. PTT settings rebuild the driver themselves (pttSet).
  engineRebuildPending_ = false;  // whatever was deferred is applied now
  det_ = ChirpDetector(cfg_.family);
  detAlt_.reset();
  if (cfg_.familyFallback) {
    const Family alt = narrowerFamily(cfg_.family);
    if (alt != cfg_.family) detAlt_.emplace(alt);
  }
  detsAlt_.clear();
  // The converters' NCO centre and filter passbands come from the band
  // profile active when they are BUILT. As members they were built before
  // the setActiveBand() above, so a vhf-fm modem kept HF's 1500 Hz centre
  // and +-1.4 kHz passband: VHF never left or entered the modem intact
  // (found by the ST2 VHF world, 2026-10-17). Rebuild them for the band.
  down_ = Downconverter();
  up_ = Upconverter();
  hist_.clear();
  histBase_ = 0;
  pendingRx_.clear();
  lastState_ = FsmState::Idle;
  lastMode_ = -1;
}

void ModemWorker::start() {
  if (running_.exchange(true)) return;
  thread_ = std::thread(&ModemWorker::threadMain, this);
}

void ModemWorker::stop() {
  if (!running_.exchange(false)) return;
  if (thread_.joinable()) thread_.join();
  // Unkey now. What follows on the way out (closing the sound device above
  // all) can hang, and nothing else releases the rig until the destructor.
  std::lock_guard lock(modemMutex_);
  cutTxLocked();
  pttUnkeyLocked();
  for (int i = 0; i < 4 && pttUnkeyPending_; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    pttUnkeyLocked();
  }
  if (pttUnkeyPending_) {
    SKW_ERROR("ptt: exiting without a confirmed release: CHECK THE RADIO");
  }
}

Config ModemWorker::config() const {
  std::lock_guard lock(modemMutex_);
  return cfg_;
}

std::string ModemWorker::control(const std::string& line) {
  return handleControlLine(line, *this);
}

// Seqlock. The fences are what make it correct: an acquire LOAD of the
// second version read does not stop the payload copy from being
// reordered after it, nor does a release RMW stop the writer's payload
// stores from moving above the "-> odd" bump - either way a reader could
// accept a torn snapshot. The reader's acquire fence orders the copy
// before the re-check; the writer's release fence orders the odd bump
// before the payload stores.
Telemetry ModemWorker::telemetry() const {
  Telemetry snap;
  uint32_t v0, v1;
  do {
    v0 = telemetryVersion_.load(std::memory_order_acquire);
    snap = telemetry_;
    std::atomic_thread_fence(std::memory_order_acquire);
    v1 = telemetryVersion_.load(std::memory_order_relaxed);
  } while (v0 != v1 || (v0 & 1u));
  return snap;
}

void ModemWorker::publishTelemetry() {
  const uint32_t v = telemetryVersion_.load(std::memory_order_relaxed);
  telemetryVersion_.store(v + 1, std::memory_order_relaxed);  // -> odd
  std::atomic_thread_fence(std::memory_order_release);
  telemetry_ = working_;
  telemetryVersion_.store(v + 2, std::memory_order_release);  // -> even
}

// --- data / notification bridges ---------------------------------------------

void ModemWorker::submitAppData(std::span<const uint8_t> bytes) {
  std::lock_guard lock(bridgeMutex_);
  appIn_.insert(appIn_.end(), bytes.begin(), bytes.end());
  txBacklogPub_.fetch_add(bytes.size(), std::memory_order_relaxed);
}

// Worker side of the bridges (modemMutex_ held): queued app data and mic
// PCM into the engine, decoded PCM out.
void ModemWorker::exchangeBridgesLocked() {
  std::vector<uint8_t> data;
  std::vector<int16_t> mic;
  {
    std::lock_guard lock(bridgeMutex_);
    data.swap(appIn_);
    mic.swap(voiceIn_);
  }
  if (!data.empty()) engine_->sendData(data);
#ifdef SKW_HAVE_VOICE
  if (!mic.empty()) engine_->pushVoicePcm(mic);
  auto out = engine_->takeVoicePcm(size_t(kFsAudio));
  if (!out.empty()) {
    std::lock_guard lock(bridgeMutex_);
    voiceOut_.insert(voiceOut_.end(), out.begin(), out.end());
    // Bounded like the jitter buffer: a voice client that stopped reading
    // must not grow this without limit (keep the newest).
    constexpr size_t kMax = size_t(kFsAudio) / 6 * 12;  // ~12 s at 8 kHz
    while (voiceOut_.size() > kMax) voiceOut_.pop_front();
  }
#endif
  size_t pending;
  {
    std::lock_guard lock(bridgeMutex_);
    pending = appIn_.size();
  }
  txBacklogPub_.store(engine_->txBacklog() + pending, std::memory_order_relaxed);
}

WorkerStatus ModemWorker::status() const {
  std::lock_guard lock(statusMutex_);
  return status_;
}

void ModemWorker::publishStatusLocked(double now) {
  if (lastStatusPubSec_ >= 0.0 && now - lastStatusPubSec_ < 0.25) return;
  lastStatusPubSec_ = now;
  WorkerStatus st;
  st.state = stateNameLocked();
  st.call = cfg_.callsign;
  st.family = familyNameLocked();
  st.mode = modeNameLocked();
  st.status = statusFieldsLocked(false);
  st.freqInfo = freqInfoLocked();
  st.audioLevel = audioLevelLocked();
  st.netBps = engine_->netBps();
  st.audioLost = txSinkDead_ || audioLost_.load();
  st.maxMode = cfg_.maxMode;
  st.cpMode = cfg_.cpMode;
  st.monitor = monitorOn_;
  st.cwId = cfg_.cwId;
  st.ultra = cfg_.ultraEnable;
  st.encrypt = cfg_.cryptoEnabled || cfg_.cryptoRequired;
  st.encryptRequire = cfg_.cryptoRequired;
  st.pttMethod = upperStr(toString(cfg_.pttMethod));
  st.pttPort = cfg_.pttTarget;
  st.pttLeadMs = cfg_.pttLeadMs;
  st.pttTailMs = cfg_.pttTailMs;
  std::lock_guard lock(statusMutex_);
  status_ = std::move(st);
}

std::vector<uint8_t> ModemWorker::takeAppData() {
  std::lock_guard lock(bridgeMutex_);
  auto out = std::move(appRx_);
  appRx_.clear();
  return out;
}

std::vector<std::string> ModemWorker::takeNotifications() {
  std::lock_guard lock(bridgeMutex_);
  auto out = std::move(notes_);
  notes_.clear();
  return out;
}

std::vector<std::vector<uint8_t>> ModemWorker::takeMonitorRecords() {
  std::lock_guard lock(bridgeMutex_);
  auto out = std::move(monRecords_);
  monRecords_.clear();
  return out;
}

// --- processing ----------------------------------------------------------------

// INGEST BEFORE DECODE. A long-window decode attempt costs seconds of CPU
// (measured 2-7 s for 20-60 s windows on a loaded host) and the audio
// callback keeps writing into the RX ring meanwhile. Reading ONE chunk per
// pass and then decoding again let the ring fill and OVERRUN - the audio
// callback dropped samples silently and whatever frame was on air was
// destroyed (the ST3 kill/resume stall: ~100-195 s of audio lost per
// station). So every pass first drains the ring through the cheap path
// (downconvert, metering, detector) and only then spends the decode
// budget. Audio is never shed; under sustained decode overload the
// capture backlog cap sheds the OLDEST captures instead.
void ModemWorker::pumpRxLocked(double now) {
  if (!ingestChunkLocked(now)) return;
  for (int k = 0; k < 512 && rx_.readAvailable() >= kChunkSamples; ++k) {
    if (!ingestChunkLocked(now)) break;
  }
  decodePendingLocked(now);
}

// Every receive attempt runs synchronously in the worker: its wall time
// delays this station's next action (ACK, turn handover) one-for-one,
// and summed over the capture ladder it is the RX CPU budget a slower
// host must fit in real time. Counted per attempt; reported in
// telemetry and at shutdown.
bool ModemWorker::timedRxBurst(std::span<const cfloat> win, double now,
                               bool final, double windowStartSec) {
  const auto t0 = std::chrono::steady_clock::now();
  const bool ok = engine_->rxBurst(win, now, final, windowStartSec);
  const uint64_t us = uint64_t(std::chrono::duration_cast<
                                   std::chrono::microseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count());
  ++rxDecodeCalls_;
  rxDecodeUsTotal_ += us;
  rxDecodeUsMax_ = std::max(rxDecodeUsMax_, us);
  return ok;
}

bool ModemWorker::ingestChunkLocked(double now) {
  // 48 kHz audio -> baseband, metering + channel power on the way.
  size_t got = rx_.read(chunk_);
  if (got == 0) return false;
  rxTotal_ += got;
  if (const uint64_t drops = rx_.dropped(); drops != rxDropsReported_ &&
                                           now - rxDropWarnAt_ >= 5.0) {
    SKW_WARN("rx audio overrun: %llu samples dropped (%.1f s total) - "
             "worker behind real time",
             (unsigned long long)(drops - rxDropsReported_),
             double(drops) / kFsAudio);
    rxDropsReported_ = drops;
    rxDropWarnAt_ = now;
  }
  double e = 0.0;
  for (size_t i = 0; i < got; ++i) e += double(chunk_[i]) * chunk_[i];
  rxLevel_ = levelDbfs(e, got);

  std::vector<cfloat> bb;
  down_.process({chunk_.data(), got}, bb);
  if (bb.empty()) return true;

  // Noise/CCA blocks (~100 ms of baseband).
  for (auto& v : bb) {
    powAcc_ += double(v.real()) * v.real() + double(v.imag()) * v.imag();
    if (++powN_ >= size_t(kFsBaseband / 10)) {
      blockDbfs_ = levelDbfs(powAcc_, powN_);
      powAcc_ = 0.0;
      powN_ = 0;
      // Noise floor = MINIMUM block level over a 15 s window (longer
      // than any legal burst, so a transmission cannot pull the floor
      // up mid-burst; a >15 s continuous interferer becomes the new
      // floor, which is exactly what LBT should adapt to). The old
      // ratchet (fast down / +0.02 dB per block up) started at
      // -120 dBFS and needed ~3 MINUTES to climb to a real ambient
      // floor - during which EVERY block read "busy" and the whole
      // LBT/CCA machinery ran on cap-expiries instead of real channel
      // state (the root of the pinned-busy pathologies and the long
      // handshake turn gaps observed live).
      floorBlocks_.push_back(blockDbfs_);
      if (floorBlocks_.size() > 150) floorBlocks_.pop_front();
      floorDbfs_ =
          *std::min_element(floorBlocks_.begin(), floorBlocks_.end());
      const bool wasBusy = chanBusy_;
      chanBusy_ = blockDbfs_ > floorDbfs_ + 6.0f;
      if (chanBusy_ && !wasBusy) {
        busySince_ = now;      // start of a new busy period
        busyIsPeer_ = false;   // nothing has claimed it yet
      } else if (!chanBusy_) {
        busySince_ = -1.0;
        busyIsPeer_ = false;
      }
    }
  }

  updateSpectrumLocked(bb);

  hist_.insert(hist_.end(), bb.begin(), bb.end());
  dets_.clear();
  det_.process(bb, dets_);
  // Second acquisition path, active only while no session exists.
  //
  // Alternate-family detections are ADDITIVE to the decode budget, so a
  // false one costs a real frame its capture attempt. Two guards keep
  // that cheap: the primary family wins outright when it detected
  // anything in this chunk, and the alternate must clear a higher
  // quality bar than the primary's own threshold before it opens a
  // window.
  if (detAlt_ && dets_.empty() &&
      engine_->state() != FsmState::Connected &&
      engine_->state() != FsmState::Disconnecting) {
    detsAlt_.clear();
    detAlt_->process(bb, detsAlt_);
    for (const auto& d : detsAlt_) {
      if (d.quality >= kAltFamilyMinQuality) dets_.push_back(d);
    }
  } else if (detAlt_) {
    // Keep the detector's internal history coherent without acting on it,
    // so it is warm the moment the session ends.
    detsAlt_.clear();
    detAlt_->process(bb, detsAlt_);
  }
  for (const auto& d : dets_) {
    const double margin = kRxPreMarginSec * kFsBaseband;
    const double s = std::max(0.0, d.startSample - margin);
    // Bounded backlog: see kMaxPendingRx. Dropping the OLDEST keeps the
    // freshest evidence and, because the history trim below must retain
    // every open capture's start, also bounds hist_.
    while (pendingRx_.size() >= kMaxPendingRx) {
      pendingRx_.pop_front();
      ++rxCapturesDropped_;
    }
    PendingRx cap{uint64_t(s), 0};
    if (d.sig != ChirpSig::Css) {
      TxFrameParams shortest;
      shortest.family = d.family;
      shortest.sig = d.sig;
      shortest.mode = d.sig == ChirpSig::Robust ? kFirstMode : 8;
      cap.minAirSec = double(computeGeometry(shortest).totalSamples) / kFsBaseband;
    }
    pendingRx_.push_back(cap);
    ++rxCapturesOpened_;
    // A chirp preamble proves this busy period is a STATION, not noise.
    // The claim is sticky for the whole busy period and is dropped the
    // moment the channel clears, so one stray classification cannot mark
    // a jammer as a peer indefinitely.
    busyIsPeer_ = true;
  }

  return true;
}

void ModemWorker::decodePendingLocked(double now) {
  // Grow each pending capture along the retry ladder until the engine
  // takes the frame (or the ladder ends and the monitor gets one look).
  const uint64_t histEnd = histBase_ + hist_.size();
  // Decode-attempt budget PER CALL: long-window attempts (up to 90 s of
  // audio through the full receiver) run under the modem mutex, and
  // draining a capture's whole ladder - or several captures - in one
  // pass stalled the control port for 20+ s during retransmission
  // churn. Two attempts per chunk bounds the hold time; pending
  // captures simply continue next round (~30 ms later in real time).
  int decodeBudget = 2;
  for (auto it = pendingRx_.begin(); it != pendingRx_.end();) {
    bool done = false;
    // BURST-END attempt: the ladder's window sizes are coarse
    // (2.5/5/10/20... s), so a burst slightly longer than one window
    // used to sit UNDECODED until the next window's worth of audio
    // accumulated - 4+ s of dead air after the burst already ended,
    // observed live as 5-10 s turn-taking gaps on MID/NARROW (whose
    // handshake bursts outgrow the 5 s window; WIDE's fit). When the
    // channel just went QUIET, decode NOW with exactly the audio that
    // exists - once per quiet period per capture.
    if (ladderDbg_ && now - ladderDbgAt_ > 1.0) {
      ladderDbgAt_ = now;
      fprintf(stderr,
              "%s ladder t=%.1f busy=%d blk=%.1f floor=%.1f tries=%d "
              "haveSec=%.1f pend=%zu histSec=%.1f\n",
              cfg_.callsign.c_str(), now, chanBusy_ ? 1 : 0,
              double(blockDbfs_), double(floorDbfs_), it->tries,
              double(histEnd - it->start) / kFsBaseband, pendingRx_.size(),
              double(hist_.size()) / kFsBaseband);
      if (rxCapturesDropped_ != lastDroppedDbg_) {
        fprintf(stderr, "%s capture-backlog dropped=%llu\n",
                cfg_.callsign.c_str(),
                (unsigned long long)rxCapturesDropped_);
        lastDroppedDbg_ = rxCapturesDropped_;
      }
    }
    // BURST-END FINALIZATION - runs FIRST, ahead of the quiet-try and the
    // rungs, so a capture whose burst is provably in hand retires before
    // anything else spends the per-chunk decode budget on it. Every rung
    // past the burst's actual end re-decodes the SAME samples plus more
    // trailing noise: a marginal frame that failed with the whole burst
    // in hand fails identically at 10/20/34/60/90 s, and only the LAST
    // rung runs HARQ combining, counts FFAIL, feeds the AMC - and (now)
    // answers the peer with a NAK. That climb cost 30-90 s per failing
    // frame and was the measured floor of one-way throughput under
    // fading. The PHY header survives payload failure and states the
    // burst's exact airtime, so once that much audio (plus pre-roll and
    // tail margin) exists, run the final attempt on exactly that window
    // and retire the capture. Header-less captures (noise, or a burst
    // too deep to sync) keep the ladder.
    // SANITY: the header's 12-bit length admits 4095 bytes - ~1000 s of
    // implied airtime at the CSS deep tier, from a genuinely long frame
    // or a header whose CRC-16 passed falsely at -6 dB. A span beyond
    // the ladder's own 90 s envelope never drives finalization; such a
    // capture keeps the ordinary ladder and retires at the 90 s rung.
    if (!done && it->airtimeSec > 0.0 &&
        it->airtimeSec <= kRxWindowSec[kRxTries - 1] && it->tries < kRxTries &&
        decodeBudget > 0) {
      const uint64_t span = uint64_t(
          (it->airtimeSec + kRxPreMarginSec + kBurstEndMarginSec) *
          kFsBaseband);
      if (histEnd >= it->start + span) {
        const uint64_t w0 = std::max(it->start, histBase_);
        const uint64_t w1 = std::min(histEnd, it->start + span);
        std::span<const cfloat> win(hist_.data() + size_t(w0 - histBase_),
                                    size_t(w1 - w0));
        const bool engineEligible =
            listen_ || engine_->state() != FsmState::Idle;
        if (ladderDbg_) {
          fprintf(stderr, "%s burst-end-final t=%.1f air=%.1f tries=%d\n",
                  cfg_.callsign.c_str(), now, it->airtimeSec, it->tries);
        }
        --decodeBudget;
        if (engineEligible) timedRxBurst(win, now, /*final=*/true, double(w0) / kFsBaseband);
        runMonitorLocked(win);
        done = true;
      }
    }
    // HEADER-COMPLETE attempt: a robust header on NARROW is 648 symbols
    // (~19.8 s), so a control frame is nearly all header and its header -
    // the only source of the burst's airtime - completes at the burst's
    // very end. The quiet-try before that point cannot learn it, and the
    // next rung (34 s) decoded every NARROW control frame ~13 s late
    // (ST2: ~70 s per MODE_CHANGE exchange). One attempt the moment the
    // shortest frame this preamble can start is in hand: header-only
    // frames decode there, longer ones learn their airtime.
    if (!done && decodeBudget > 0 && !it->minAirTried && it->minAirSec > 0.0 &&
        it->airtimeSec <= 0.0 && it->tries < kRxTries) {
      const uint64_t span = uint64_t(
          (it->minAirSec + kRxPreMarginSec + kBurstEndMarginSec) * kFsBaseband);
      if (histEnd >= it->start + span) {
        it->minAirTried = true;
        const uint64_t w0 = std::max(it->start, histBase_);
        std::span<const cfloat> win(hist_.data() + size_t(w0 - histBase_),
                                    size_t(it->start + span - w0));
        const bool engineEligible =
            listen_ || engine_->state() != FsmState::Idle;
        --decodeBudget;
        double air = 0.0;
        if (engineEligible ? timedRxBurst(win, now, false, double(w0) / kFsBaseband)
                           : runMonitorLocked(win, /*final=*/false, &air)) {
          if (engineEligible) runMonitorLocked(win);
          done = true;
        } else {
          it->airtimeSec = std::max(
              it->airtimeSec,
              engineEligible ? engine_->lastRxBurstAirtimeSec() : air);
        }
      }
    }
    if (!done && decodeBudget > 0 && it->tries < kRxTries && !chanBusy_ &&
        it->quietTriedTries != it->tries && histEnd > it->start) {
      const uint64_t have = histEnd - it->start;
      const uint64_t nextNeed =
          uint64_t(kRxWindowSec[it->tries] * kFsBaseband);
      // Only worthwhile between ladder rungs: enough audio that the
      // PREVIOUS rung failed (or 1.5 s minimum), but short of the next.
      const double prevSec = it->tries > 0 ? kRxWindowSec[it->tries - 1]
                                           : 1.5;
      if (have < nextNeed && have > uint64_t(prevSec * kFsBaseband)) {
        it->quietTriedTries = it->tries;
        if (ladderDbg_) {
          fprintf(stderr, "%s quiet-try t=%.1f haveSec=%.1f tries=%d\n",
                  cfg_.callsign.c_str(), now,
                  double(have) / kFsBaseband, it->tries);
        }
        const uint64_t w0 = std::max(it->start, histBase_);
        std::span<const cfloat> win(hist_.data() + size_t(w0 - histBase_),
                                    size_t(histEnd - w0));
        const bool engineEligible =
            listen_ || engine_->state() != FsmState::Idle;
        --decodeBudget;
        if (engineEligible && timedRxBurst(win, now, false, double(w0) / kFsBaseband)) {
          // The burst-end fast path used to return without ever running
          // the monitor, so every frame it caught was invisible to
          // MONITOR clients.
          runMonitorLocked(win);
          done = true;
        } else if (!engineEligible) {
          // Monitor-only station (not listening, no session): the
          // monitor IS the decoder, so it gets the quiet-channel look.
          // A header-only decode means the burst is still arriving; its
          // airtime arms the burst-end finalization above.
          double air = 0.0;
          if (runMonitorLocked(win, /*final=*/false, &air)) {
            done = true;
          } else if (air > 0.0) {
            it->airtimeSec = std::max(it->airtimeSec, air);
          }
        } else {
          it->airtimeSec =
              std::max(it->airtimeSec, engine_->lastRxBurstAirtimeSec());
        }
      }
    }
    while (!done && it->tries < kRxTries && decodeBudget > 0) {
      const uint64_t need =
          it->start + uint64_t(kRxWindowSec[it->tries] * kFsBaseband);
      if (histEnd < need) break;  // wait for more audio
      const uint64_t w0 = std::max(it->start, histBase_);
      std::span<const cfloat> win(hist_.data() + size_t(w0 - histBase_),
                                  size_t(std::min(need, histEnd) - w0));
      const bool engineEligible =
          listen_ || engine_->state() != FsmState::Idle;
      // Not listening and idle, the engine never decodes a capture, so
      // its airtime is never learned and burst-end finalization never
      // fires: the monitor's only look used to be the LAST rung, ~90 s
      // after the frame (bench 2026-10-12). Monitor-only, every rung is
      // the monitor's, and the first decode retires the capture.
      const bool monitorOnly = !engineEligible;
      const bool lastRung = it->tries == kRxTries - 1;
      double monAir = 0.0;
      const bool decoded =
          engineEligible
              ? timedRxBurst(win, now, lastRung, double(w0) / kFsBaseband)
              : runMonitorLocked(win, /*final=*/lastRung, &monAir);
      --decodeBudget;
      ++it->tries;
      if (decoded || it->tries >= kRxTries) {
        if (!monitorOnly) runMonitorLocked(win);
        done = true;
        break;
      }
      if (monitorOnly && monAir > 0.0) {
        it->airtimeSec = std::max(it->airtimeSec, monAir);
        break;  // burst-end finalization takes it from here
      }
      if (engineEligible) {
        it->airtimeSec =
            std::max(it->airtimeSec, engine_->lastRxBurstAirtimeSec());
      }
    }
    it = done ? pendingRx_.erase(it) : ++it;
  }

  // Trim history: keep what open captures still need, bounded.
  uint64_t keepFrom =
      histEnd > uint64_t(kRxHistorySec * kFsBaseband)
          ? histEnd - uint64_t(kRxHistorySec * kFsBaseband)
          : 0;
  for (const auto& p : pendingRx_) keepFrom = std::min(keepFrom, p.start);
  if (keepFrom > histBase_) {
    hist_.erase(hist_.begin(), hist_.begin() + long(keepFrom - histBase_));
    histBase_ = keepFrom;
  }
}

// SKW_TX_IMPAIR (TESTING.md, hardware impairment runs): apply the
// Watterson channel simulator to our OWN transmit baseband before the
// sound device, so REAL audio paths (ST3 virtual cables, real rigs on a
// bench) carry controlled-impairment signal with real device timing.
// Format: "preset=awgn|good|moderate|poor,snr=<dB>,cfo=<Hz>,ppm=<f>,
//          dropms=<ms>,dropevery=<sec>"  (all keys optional)
namespace {
struct TxImpair {
  bool on = false;
  ChansimParams base;
  double dropMs = 0.0, dropEvery = 0.0;
};
TxImpair parseTxImpair() {
  TxImpair t;
  const char* e = getenv("SKW_TX_IMPAIR");
  if (!e || !*e) return t;
  t.on = true;
  t.base = ChansimParams{};
  t.base.fading = false;
  t.base.snr3kDb = 99.0;
  std::string spec(e);
  size_t pos = 0;
  while (pos < spec.size()) {
    size_t end = spec.find(',', pos);
    if (end == std::string::npos) end = spec.size();
    std::string kv = spec.substr(pos, end - pos);
    pos = end + 1;
    size_t eq = kv.find('=');
    if (eq == std::string::npos) continue;
    std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
    if (k == "preset") {
      if (v == "good") t.base = ccirGood();
      else if (v == "moderate") t.base = ccirModerate();
      else if (v == "poor") t.base = ccirPoor();
      else { t.base = ChansimParams{}; t.base.fading = false; }
      t.base.snr3kDb = 99.0;
    } else if (k == "snr") t.base.snr3kDb = std::atof(v.c_str());
    else if (k == "cfo") t.base.cfoHz = std::atof(v.c_str());
    else if (k == "ppm") t.base.clockPpm = std::atof(v.c_str());
    else if (k == "dropms") t.dropMs = std::atof(v.c_str());
    else if (k == "dropevery") t.dropEvery = std::atof(v.c_str());
  }
  return t;
}
}  // namespace

void ModemWorker::pumpTxLocked(double now) {
  checkTxSinkLocked();
  // New burst from the engine (only once the previous one fully left).
  if (txPendingOff_ >= txPending_.size()) {
    txPending_.clear();
    txPendingOff_ = 0;
    const bool breathe =
        pttKeyed_ && now - pttKeyedAt_ >
                         std::min(kMaxKeyRunSec, cfg_.txWatchdogSec / 4.0);
    std::optional<std::vector<cfloat>> burst;
    if (!breathe) burst = engine_->tick(now);
    if (!burst && !breathe && txTestUntil_ > now &&
        engine_->state() == FsmState::Idle) {
      // TXTEST: representative OFDM calibration frame (M8, MEDIUM CP).
      std::vector<uint8_t> dummy(200);
      for (size_t i = 0; i < dummy.size(); ++i) dummy[i] = uint8_t(i * 73);
      TxFrameParams tp;
      tp.family = cfg_.family;
      tp.sig = ChirpSig::Fast;
      tp.mode = 8;
      tp.cpMode = CpMode::Medium;
      tp.frameType = 61;  // unassigned type; receivers ignore it
      tp.payload = dummy;
      burst = buildFrameBaseband(tp);
      txTestBurst_ = true;
    } else if (burst) {
      txTestBurst_ = false;
    }
    // No sound device: the engine keeps its timers, nothing is keyed.
    if (txSinkDead_) burst.reset();
    if (burst) {
      static const bool txDbg = getenv("SKW_TX_DEBUG") != nullptr;
      if (txDbg) {
        fprintf(stderr, "%s TXBURST t=%.1f n=%zu (%.2fs)\n",
                cfg_.callsign.c_str(), now, burst->size(),
                double(burst->size()) / kFsBaseband);
      }
      // PTT lead/tail: silence padding the rig's keying swallows.
      const size_t lead = size_t(cfg_.pttLeadMs) * kFsBaseband / 1000;
      const size_t tail = size_t(cfg_.pttTailMs) * kFsBaseband / 1000;
      std::vector<cfloat> padded(lead, cfloat(0, 0));
      padded.insert(padded.end(), burst->begin(), burst->end());
      padded.insert(padded.end(), tail, cfloat(0, 0));
      static const TxImpair txImpair = parseTxImpair();
      if (txImpair.on) {
        ChansimParams p = txImpair.base;
        // SNR references THIS burst's measured power, so `snr=` means
        // what it says regardless of PAPR normalization.
        double pow = 0.0;
        for (const auto& v : padded) {
          pow += double(v.real()) * v.real() + double(v.imag()) * v.imag();
        }
        p.refSignalPower = pow / double(padded.size());
        p.seed = 0x5eed + (++txImpairSeq_) * 7919;
        padded = Chansim::run(p, padded);
        if (txImpair.dropEvery > 0.0 && txImpair.dropMs > 0.0 &&
            now - lastTxDropAt_ >= txImpair.dropEvery) {
          lastTxDropAt_ = now;
          const size_t n =
              std::min(padded.size(),
                       size_t(txImpair.dropMs * 1e-3 * kFsBaseband));
          const size_t at = padded.size() > n
                                ? (txImpairSeq_ * 2654435761u) %
                                      (padded.size() - n)
                                : 0;
          std::fill(padded.begin() + long(at),
                    padded.begin() + long(at + n), cfloat(0, 0));
        }
      }
      std::vector<float> audio;
      up_.process(padded, audio);
      // TX level: fixed scale to the band's txTargetRms, then the operator trim.
      // Applied HERE only (the device backend used to apply
      // output_gain_db a second time), so --record WAVs carry the level
      // the radio gets. The upconverter's real output of a unit-RMS
      // baseband burst has RMS 1/sqrt(2).
      const float g = float(activeProfile().txTargetRms * std::sqrt(2.0) *
                            std::pow(10.0, cfg_.outputGainDb / 20.0));
      size_t clipped = 0;
      for (auto& v : audio) {
        v *= g;
        if (std::fabs(v) > 1.0f) {
          v = v > 0.0f ? 1.0f : -1.0f;
          ++clipped;
        }
      }
      if (clipped > 0 && now - lastClipWarnAt_ > 10.0) {
        lastClipWarnAt_ = now;
        SKW_WARN("tx: %zu samples clipped at full scale - lower "
                 "output_gain_db (now %.1f dB)",
                 clipped, cfg_.outputGainDb);
      }
      txPending_ = std::move(audio);
      txPendingOff_ = 0;
    }
  }
  // Drain staged audio into the ring as space frees up.
  if (txPendingOff_ < txPending_.size()) {
    txDrainedAt_ = -1.0;  // more audio: not draining any more
    // Key BEFORE the first sample enters the ring. An empty ring means the
    // audio callback starts consuming within one callback period, so the
    // burst's own lead-silence padding is what actually covers the rig's
    // keying latency - which is exactly what ptt_lead_ms is specified to do.
    if (!pttKeyed_) pttKeyLocked(now);
    const size_t n = std::min(tx_.writeAvailable(),
                              txPending_.size() - txPendingOff_);
    if (n > 0) {
      if (tx_.readAvailable() == 0) {  // the device's time starts now
        txSinkPos_ = tx_.consumerPos();
        txSinkAt_ = nowSec();
      }
      std::span<const float> out(txPending_.data() + txPendingOff_, n);
      tx_.write(out);
      txTotal_ += n;
      double e = 0.0;
      for (float v : out) e += double(v) * v;
      txLevel_ = levelDbfs(e, n);
      txPendingOff_ += n;
    }
  } else {
    txLevel_ = -120.0f;
    // Everything staged has been handed to the ring; release the key only
    // once the ring has drained AND the driver has played what the audio
    // callback already took from it. An empty ring means the samples sit
    // in the PortAudio/driver output buffer - 10-20 ms on macOS, 20-100+
    // ms on Windows and USB codecs - and unkeying then cut the burst's
    // last OFDM symbols off the air (virtual cables have ~0 latency, so
    // no test saw it; the failure class that sank the RIA modem on air).
    if (pttKeyed_ && tx_.readAvailable() == 0) {
      // Read the clock AFTER seeing the ring empty. `now` predates this
      // pass's decode, which can outlast the drain itself: the decode
      // time then counted as playout and the key dropped early.
      const double drainedNow = nowSec();
      if (txDrainedAt_ < 0.0) txDrainedAt_ = drainedNow;
      // The margin covers pipeline stages a real driver's latency figure
      // omits; with no reported latency (file backends, the simulated
      // test worlds) there is no device pipeline and none is added.
      const double lat = outLatencySec_.load();
      if (drainedNow - txDrainedAt_ >= (lat > 0.0 ? lat + kPttPlayoutMarginSec : 0.0)) {
        pttUnkeyLocked();
        txDrainedAt_ = -1.0;
      }
    }
  }
  pttWatchdogLocked(now);
}

void ModemWorker::drainEngineOutputsLocked() {
  auto data = engine_->takeReceivedData();
  auto evts = engine_->takeEvents();
  if (!data.empty() || !evts.empty()) {
    std::lock_guard lock(bridgeMutex_);
    appRx_.insert(appRx_.end(), data.begin(), data.end());
    for (auto& e : evts) notes_.push_back(std::move(e));
  }
}

void ModemWorker::updateStateEventsLocked() {
  const FsmState st = engine_->state();
  if (st != lastState_) {
    const bool wasConnected = lastState_ == FsmState::Connected;
    // Leaving an in-progress handshake for Idle is a failed ATTEMPT.
    const bool wasAttempting =
        st == FsmState::Idle && (lastState_ == FsmState::Calling ||
                                 lastState_ == FsmState::WaitStartAck ||
                                 lastState_ == FsmState::CallAnswered);
    lastState_ = st;
    // The engine records the session into channel memory on its
    // session-end edge; persist it (rate limited) from the next pass.
    if (wasConnected && cfg_.channelMemory) chanMemDirty_ = true;
    std::lock_guard lock(bridgeMutex_);
    notes_.push_back(evtState(stateNameLocked()));
    if (st == FsmState::Connected) {
      notes_.push_back(evtConnected(engine_->remoteCall(), familyNameLocked(),
                                    engine_->sessionMode()));
    }
    // A FAILED CONNECTION ATTEMPT used to report NOTHING. The event was
    // gated on having reached Connected, so a station that called, was
    // answered, and then fell back to LISTENING told the application
    // only that its state had changed - no cause, no distinction
    // between "nobody answered", "the peer refused" and "the peer never
    // acknowledged my START". That hole is why the kill/resume
    // reconnect failure had to be chased through per-frame RX traces.
    // Attempts now report too, with a cause specific enough to act on.
    if (wasConnected || wasAttempting) {
      const auto cause = engine_->lastDiscCause();
      const char* reason = "LINK";
      switch (cause) {
        case FsmDiscCause::LocalRequest:
        case FsmDiscCause::PeerRequest:
          reason = "NORMAL";
          break;
        case FsmDiscCause::CallRetriesExhausted:
          reason = wasConnected ? "LINK" : "NO_ANSWER";
          break;
        case FsmDiscCause::StartRetriesExhausted:
          reason = wasConnected ? "LINK" : "NO_START_ACK";
          break;
        case FsmDiscCause::StartNak:
          reason = wasConnected ? "LINK"
                   : engine_->lastRefusal() ==
                           StartNakReason::EncryptionRequired
                       ? "ENCRYPTION_REQUIRED"
                       : "REFUSED";
          break;
        case FsmDiscCause::IdleTimeout:
          reason = wasConnected ? "LINK" : "TIMEOUT";
          break;
        default:
          break;
      }
      notes_.push_back(evtDisconnected(reason));
    }
  }
  // Operator pinned a mode before the session existed: apply it now.
  if (st == FsmState::Connected && cfg_.mode >= 4 &&
      !engine_->modePinned()) {
    engine_->pinMode(cfg_.mode, nowSec());
  }
  const int mode = engine_->sessionMode();
  if (st == FsmState::Connected && mode != lastMode_) {
    lastMode_ = mode;
    std::lock_guard lock(bridgeMutex_);
    notes_.push_back(evtMode(mode, engine_->netBps()));
  }
  if (chanBusy_ != lastBusyEvt_) {
    lastBusyEvt_ = chanBusy_;
    std::lock_guard lock(bridgeMutex_);
    notes_.push_back(evtBusy(chanBusy_));
  }

  // EVT:SNR (INTERFACES.md). Rate-limited by CHANGE, not by clock: a
  // 1 dB step is the smallest move worth a UI update, and a quiet link
  // then costs nothing. Without this a client can only learn link quality
  // by polling STATUS.
  if (st == FsmState::Connected) {
    const double local = engine_->lastRxSnrDb();
    const double remote = engine_->remoteSnrDb();
    const bool remoteValid = remote > -98.0;
    if (std::abs(local - lastSnrEvt_) >= 1.0 ||
        (remoteValid && std::abs(remote - lastRemoteSnrEvt_) >= 1.0)) {
      lastSnrEvt_ = local;
      lastRemoteSnrEvt_ = remoteValid ? remote : lastRemoteSnrEvt_;
      std::lock_guard lock(bridgeMutex_);
      notes_.push_back(evtSnr(local, remote, remoteValid));
    }
  } else {
    lastSnrEvt_ = -999.0;
    lastRemoteSnrEvt_ = -999.0;
  }

  // EVT:CFO_WARN (INTERFACES.md): the TX alignment shift has run past the
  // +-40 Hz envelope, which means the dial itself needs retuning - the
  // link still works (acquisition reaches +-55 Hz, the shift clamps at
  // +-50) but has little margin left. (Before 2026-10 the shift clamped
  // at +-30 Hz, so this warning could never fire.) Edge-triggered with 5 Hz of
  // hysteresis so a value parked at the clamp does not spam the client.
  {
    const double shift = std::abs(engine_->txShiftHz());
    if (!cfoWarned_ && shift >= 40.0) {
      cfoWarned_ = true;
      std::lock_guard lock(bridgeMutex_);
      notes_.push_back(evtCfoWarn(engine_->txShiftHz()));
    } else if (cfoWarned_ && shift < 35.0) {
      cfoWarned_ = false;
    }
  }
}

size_t ModemWorker::processChunk() {
  std::lock_guard lock(modemMutex_);
  const double now = nowSec();
  exchangeBridgesLocked();
  const size_t availBefore = rx_.readAvailable();
  pumpRxLocked(now);
  engine_->setChannelBusy(peerBusyLocked(now) ||  // Pre-TX CCA gate input
                          captureAiringLocked());
  engine_->setTxQueueSec(
      (double(txPending_.size() - txPendingOff_) + double(tx_.readAvailable())) /
      double(kFsAudio));
  pumpTxLocked(nowSec());  // not `now`: the decode above can take seconds
  maybeSaveChanMemLocked(now);  // before the state check: see there
  pttRetryUnkeyLocked(now);
  drainEngineOutputsLocked();
  updateStateEventsLocked();
  applyDeferredLocked(now);
  exchangeBridgesLocked();  // decoded voice out, backlog after this pass
  publishStatusLocked(now);

  working_.rxSamplesTotal = rxTotal_;
  working_.rxCapturesOpened = rxCapturesOpened_;
  working_.rxCapturesDropped = rxCapturesDropped_;
  working_.rxDecodeCalls = rxDecodeCalls_;
  working_.rxDecodeUsTotal = rxDecodeUsTotal_;
  working_.rxDecodeUsMax = rxDecodeUsMax_;
  working_.txSamplesTotal = txTotal_;
  working_.rxLevelDbfs = rxLevel_;
  working_.txLevelDbfs = txLevel_;
  working_.noiseFloorDbfs = floorDbfs_;
  working_.busy = chanBusy_;
  working_.ptt = pttKeyed_ || pttUnkeyPending_;
  // GUI instrument taps.
  if (engine_->constellationSeq() != working_.constellationSeq) {
    working_.constellationSeq = engine_->constellationSeq();
    const auto& pts = engine_->lastConstellation();
    // Take the MOST RECENT points: the tail of a frame is the freshest
    // view of the channel, and the head can still be settling.
    const size_t n = std::min<size_t>(pts.size(), kConstellationPts);
    working_.constellationN = uint16_t(n);
    for (size_t i = 0; i < n; ++i) {
      const auto& z = pts[pts.size() - n + i];
      working_.constellationI[i] = z.real();
      working_.constellationQ[i] = z.imag();
    }
  }
  {
    const auto& m = engine_->rxMask();
    working_.maskCarriers = uint16_t(plan(cfg_.family).carriers());
    for (size_t i = 0; i < sizeof(working_.maskBits); ++i) {
      working_.maskBits[i] = m.bits[i];
    }
  }
  working_.mode = uint8_t(engine_->sessionMode());
  working_.txActive = pttKeyed_ || txPendingOff_ < txPending_.size();
  publishTelemetry();
  return std::min(availBefore, kChunkSamples) +
         (txPendingOff_ < txPending_.size() ? 1 : 0);
}

// Settings accepted while they could not be applied (a session up, a
// burst on air) take effect here once it is safe, instead of waiting for
// some unrelated command to rebuild the engine.
void ModemWorker::applyDeferredLocked(double now) {
  const bool txQuiet = !pttKeyed_ && txPendingOff_ >= txPending_.size() &&
                       tx_.readAvailable() == 0;
  if (pttRebuildPending_ && txQuiet) rebuildPttLocked();
  if (engineRebuildPending_ && rebuildSafeLocked()) {
    SKW_INFO("worker: applying deferred settings");
    rebuildEngine();
  }
  if (!pendingCall_.empty() && engine_->state() != FsmState::Idle) {
    // Somebody else's call came in first. Kept, ours would be placed when
    // that session ends, minutes later and unasked.
    SKW_WARN("connect to %s dropped: another session came first",
             pendingCall_.c_str());
    {
      std::lock_guard lock(bridgeMutex_);
      notes_.push_back("EVT:CONNECT_DROPPED " + pendingCall_);
    }
    pendingCall_.clear();
  }
  if (!pendingCall_.empty() && !engineRebuildPending_) {
    if (engine_->state() == FsmState::Idle && !txBlockedLocked()) {
      engine_->connectTo(pendingCall_, now);
    }
    pendingCall_.clear();
  }
}

size_t ModemWorker::runOnce() { return processChunk(); }

void ModemWorker::threadMain() {
  SKW_INFO("worker: started");
  while (running_.load(std::memory_order_relaxed)) {
    const size_t processed = processChunk();
    if (processed == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } else {
      // Fairness gap: under continuous audio this loop re-acquires the
      // modem mutex back-to-back and pthread mutexes are NOT fair - the
      // GUI/control threads starved for SECONDS (beachball) while the
      // detector ran chunk after chunk. One millisecond costs ~3% of
      // the 30.7 ms real-time chunk budget and guarantees waiters a
      // window.
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  SKW_INFO("worker: stopped");
}

// --- ControlBackend ------------------------------------------------------------

std::string ModemWorker::fsmStateNameLocked(FsmState st) {
  switch (st) {
    case FsmState::Idle: return "IDLE";
    case FsmState::Calling: return "CALLING";
    case FsmState::WaitStartAck:
    case FsmState::CallAnswered: return "CONNECTING";
    case FsmState::Connected: return "CONNECTED";
    case FsmState::Disconnecting: return "DISCONNECTING";
  }
  return "IDLE";
}

std::string ModemWorker::stateNameLocked() const {
  const FsmState st = engine_->state();
  return st == FsmState::Idle && listen_ ? "LISTENING" : fsmStateNameLocked(st);
}

std::string ModemWorker::familyNameLocked() const {
  return upperStr(toString(cfg_.family));
}

// An operator pin (MODE Mx) is reported as soon as it is set - while idle
// it applies from the next session; a pin the engine holds otherwise (the
// peer's request) reports the session mode; AUTO shows the mode in use.
std::string ModemWorker::modeNameLocked() const {
  const int m = engine_->sessionMode();
  if (cfg_.mode >= kFirstMode) return "M" + std::to_string(cfg_.mode);
  if (engine_->modePinned()) return "M" + std::to_string(m);
  return "AUTO(M" + std::to_string(m) + ")";
}

std::string ModemWorker::freqInfoLocked() const {
  return "CENTER=" + fmt1(centerHz()) + " SHIFT=" + fmt1(engine_->txShiftHz()) +
         " CFO=" + fmt1(engine_->lastRxCfoHz());
}

std::string ModemWorker::audioLevelLocked() const {
  return "RX=" + fmt1(rxLevel_) + " TX=" + fmt1(txLevel_);
}

std::string ModemWorker::myCall() {
  std::lock_guard lock(modemMutex_);
  return cfg_.callsign;
}

bool ModemWorker::setMyCall(const std::string& call) {
  std::lock_guard lock(modemMutex_);
  if (engine_->state() != FsmState::Idle) return false;
  auto v = validateCallsign(call);
  if (!v) return false;
  cfg_.callsign = *v;
  requestRebuildLocked();
  return true;
}

bool ModemWorker::connectTo(const std::string& call) {
  std::lock_guard lock(modemMutex_);
  if (txBlockedLocked() || engine_->state() != FsmState::Idle) return false;
  if (!validateCallsign(call)) return false;
  if (!settingsInForceLocked()) {
    pendingCall_ = call;  // placed by applyDeferredLocked
    return true;
  }
  engine_->connectTo(call, nowSec());
  return true;
}

bool ModemWorker::disconnect() {
  std::lock_guard lock(modemMutex_);
  const bool waiting = !pendingCall_.empty();
  pendingCall_.clear();
  if (engine_->state() == FsmState::Idle) return waiting;
  engine_->disconnect(nowSec());
  return true;
}

void ModemWorker::abortSession() {
  std::lock_guard lock(modemMutex_);
  pendingCall_.clear();
  engine_->abortSession(nowSec());
  // The operator's stop button: whatever is on air ends now, not when the
  // staged burst (up to ~55 s in the deep tier) has played out. PTT then
  // follows by the normal release path.
  txTestUntil_ = 0.0;
  cutTxLocked();
  std::lock_guard bridge(bridgeMutex_);
  voiceIn_.clear();
}

void ModemWorker::setListen(bool on) {
  std::lock_guard lock(modemMutex_);
  listen_ = on;
  cfg_.listen = on;  // persisted like every other control-port setting
}

bool ModemWorker::listening() {
  std::lock_guard lock(modemMutex_);
  return listen_;
}

std::string ModemWorker::fsmState() {
  std::lock_guard lock(modemMutex_);
  return stateNameLocked();
}

bool ModemWorker::busy() {
  std::lock_guard lock(modemMutex_);
  return chanBusy_;
}

size_t ModemWorker::txBufferBytes() {
  // Published by the worker (plus data still queued for it): the main
  // loop asks on every pass and must not wait out a decode for it.
  return txBacklogPub_.load(std::memory_order_relaxed);
}

std::string ModemWorker::family() {
  std::lock_guard lock(modemMutex_);
  return familyNameLocked();
}

bool ModemWorker::setFamily(const std::string& fam) {
  std::lock_guard lock(modemMutex_);
  if (engine_->state() != FsmState::Idle) return false;
  auto f = familyFromString(fam);
  if (!f) return false;
  if (*f == Family::Ultra && !cfg_.ultraEnable) return false;
  cfg_.family = *f;
  requestRebuildLocked();
  return true;
}

int ModemWorker::maxMode() {
  std::lock_guard lock(modemMutex_);
  return cfg_.maxMode;
}

bool ModemWorker::setMaxMode(int mode) {
  std::lock_guard lock(modemMutex_);
  if (mode < kFirstMode || mode > bandMaxMode(cfg_.band)) return false;
  cfg_.maxMode = mode;
  // A live session keeps its negotiated ceiling; the new one applies as
  // soon as the engine is idle again.
  requestRebuildLocked();
  return true;
}

void ModemWorker::setMonitor(bool on) {
  std::lock_guard lock(modemMutex_);
  monitorOn_ = on;
}

bool ModemWorker::monitoring() {
  std::lock_guard lock(modemMutex_);
  return monitorOn_;
}

bool ModemWorker::txTest(double seconds) {
  std::lock_guard lock(modemMutex_);
  if (txBlockedLocked() || engine_->state() != FsmState::Idle) return false;
  txTestUntil_ = nowSec() + seconds;
  return true;
}

void ModemWorker::txTestStop() {
  std::lock_guard lock(modemMutex_);
  txTestUntil_ = 0.0;
  // Cut the calibration frame already staged too; the ring drains and the
  // normal release path unkeys. Engine traffic is never touched.
  if (txTestBurst_) {
    txPending_.clear();
    txPendingOff_ = 0;
    txTestBurst_ = false;
  }
}

std::string ModemWorker::version() { return SKW_VERSION; }

bool ModemWorker::cq() {
  std::lock_guard lock(modemMutex_);
  if (txBlockedLocked() || engine_->state() != FsmState::Idle) return false;
  if (!settingsInForceLocked()) return false;
  engine_->sendCq();
  // CQ implies listening for answers - the same (persisted) switch as
  // LISTEN ON, so STATUS, the GUI and the saved config all agree.
  listen_ = true;
  cfg_.listen = true;
  return true;
}

bool ModemWorker::beacon() {
  std::lock_guard lock(modemMutex_);
  if (txBlockedLocked() || engine_->state() != FsmState::Idle) return false;
  if (!settingsInForceLocked()) return false;
  engine_->sendBeacon(kBeaconSnrUnknownDb);
  return true;
}

bool ModemWorker::bcast(const std::vector<uint8_t>& payload) {
  std::lock_guard lock(modemMutex_);
  if (txBlockedLocked()) return false;
  if (engine_->state() == FsmState::Idle && !settingsInForceLocked()) {
    return false;
  }
  return engine_->sendBroadcast(payload);
}

bool ModemWorker::cwId() {
  std::lock_guard lock(modemMutex_);
  return cfg_.cwId;
}

void ModemWorker::setCwId(bool on) {
  std::lock_guard lock(modemMutex_);
  cfg_.cwId = on;
  requestRebuildLocked();  // mid-session: applied once idle
}

std::string ModemWorker::modeStr() {
  std::lock_guard lock(modemMutex_);
  return modeNameLocked();
}

bool ModemWorker::setMode(const std::string& m) {
  std::lock_guard lock(modemMutex_);
  if (m == "AUTO") {
    cfg_.mode = -1;
    engine_->unpinMode();
    return true;
  }
  if (m.size() < 2 || m.size() > 3 || m[0] != 'M' ||
      !std::isdigit(static_cast<unsigned char>(m[1])) ||
      (m.size() == 3 && !std::isdigit(static_cast<unsigned char>(m[2])))) {
    return false;
  }
  const int want = atoi(m.c_str() + 1);
  // One of the band's OFDM modes - the same range MAXMODE and the INI use.
  if (want < kFirstMode || want > bandMaxMode(cfg_.band)) return false;
  if (engine_->state() == FsmState::Connected &&
      !engine_->pinMode(want, nowSec())) {
    return false;  // above the session's cap: nothing changes
  }
  cfg_.mode = want;
  return true;  // applied when the next session connects
}

std::string ModemWorker::cpModeStr() {
  std::lock_guard lock(modemMutex_);
  return engine_->cpPolicy();
}

bool ModemWorker::setCpMode(const std::string& m) {
  std::lock_guard lock(modemMutex_);
  if (!engine_->setCpPolicy(m, nowSec())) return false;
  if (m == "AUTO") {
    cfg_.cpMode = -1;
  } else if (auto cp = cpModeFromString(m)) {
    cfg_.cpMode = int(*cp);
  }
  return true;
}

std::string ModemWorker::harqStr() {
  std::lock_guard lock(modemMutex_);
  return upperStr(toString(cfg_.harq));
}

bool ModemWorker::setHarq(const std::string& m) {
  std::lock_guard lock(modemMutex_);
  if (engine_->state() != FsmState::Idle) return false;  // caps renegotiate
  auto h = harqModeFromString(m);
  if (!h) return false;
  cfg_.harq = *h;
  requestRebuildLocked();
  return true;
}

std::optional<bool> ModemWorker::feature(const std::string& name) {
  std::lock_guard lock(modemMutex_);
  if (name == "CHANMEM") return cfg_.channelMemory;
  if (name == "ULTRA") return cfg_.ultraEnable;
  // Probe-before-promote is a fixed part of the AMC (there is no engine
  // switch for it): reported as ON, and OFF is refused below rather than
  // stored and silently ignored.
  if (name == "PROBE") return true;
  if (name == "MASKING") return cfg_.carrierMasking;
  if (name == "RESUME") return cfg_.resume;
  return std::nullopt;
}

bool ModemWorker::setFeature(const std::string& name, bool on) {
  std::lock_guard lock(modemMutex_);
  if (engine_->state() != FsmState::Idle) return false;
  if (name == "CHANMEM") {
    cfg_.channelMemory = on;
  } else if (name == "ULTRA") {
    // GUI/control-port gate for the ULTRA family (config
    // modem.ultra_enable). Without this the FAMILY ULTRA command was
    // simply refused with no way to enable it at runtime. Not OFF while
    // ULTRA is the family: that saved family=ultra with ultra_enable=false.
    if (!on && cfg_.family == Family::Ultra) return false;
    cfg_.ultraEnable = on;
  } else if (name == "PROBE") {
    return on;  // always on; nothing to rebuild
  } else if (name == "MASKING") {
    cfg_.carrierMasking = on;
  } else if (name == "RESUME") {
    cfg_.resume = on;
  } else {
    return false;
  }
  requestRebuildLocked();
  return true;
}

std::string ModemWorker::statusFieldsLocked(bool json) {
  const bool conn = engine_->state() == FsmState::Connected;
  const std::string remote =
      conn && !engine_->remoteCall().empty() ? engine_->remoteCall() : "-";
  const double rsnr = engine_->remoteSnrDb();
  struct KV {
    const char* k;
    std::string v;
    bool quoted;
  };
  const uint16_t caps = engine_->sessionCaps();
  std::vector<KV> kv = {
      {"STATE", stateNameLocked(), true},
      {"CALL", cfg_.callsign, true},
      {"REMOTE", remote, true},
      {"FAMILY", familyNameLocked(), true},
      {"MODE", modeNameLocked(), true},
      {"NET", fmt1(engine_->netBps()), false},
      {"SNR", fmt1(engine_->lastRxSnrDb()), false},
      {"RSNR", rsnr <= -98.0 ? std::string("-") : fmt1(rsnr),
       rsnr <= -98.0},
      {"CFO", fmt1(engine_->txShiftHz()), false},
      {"RETRY", fmt1(engine_->retryRatio()), false},
      {"BUSY", chanBusy_ ? "1" : "0", false},
      {"LISTEN", listen_ ? "1" : "0", false},
      {"COMPRESS", (caps & kCapZstd) ? "1" : "0", false},
#ifdef SKW_HAVE_CRYPTO
      {"CRYPTO", engine_->cryptoActive() ? "1" : "0", false},
      {"EPOCH", std::to_string(engine_->cryptoEpoch()), false},
#else
      {"CRYPTO", "0", false},  // build without ENABLE_CRYPTO
      {"EPOCH", "0", false},
#endif
      {"RESUME", (caps & kCapResume) ? "1" : "0", false},
      {"MASK", std::to_string(engine_->rxMaskedCount()), false},
#ifdef SKW_HAVE_VOICE
      {"VOICE", engine_->voiceState() == VoiceState::Closed
                    ? (engine_->broadcastVoiceRx() ? "bcastrx" : "off")
                    : (engine_->voiceState() == VoiceState::Talking ? "talking"
                                                                    : "open"),
       true},
#else
      {"VOICE", "off", true},
#endif
      {"TXBUF", std::to_string(engine_->txBacklog()), false},
      {"FOK", std::to_string(engine_->framesOk()), false},
      {"FFAIL", std::to_string(engine_->framesFailed()), false},
      {"TURN",
       !engine_->turnSchedActive() ? "-"
       : engine_->turnIss()        ? "ISS"
                                   : "IRS",
       true},
      {"AUDIO", txSinkDead_ || audioLost_.load() ? "LOST" : "OK", true},
  };
  std::string out;
  if (json) {
    out = "{";
    for (size_t i = 0; i < kv.size(); ++i) {
      out += "\"" + toLower(kv[i].k) + "\":";
      out += kv[i].quoted ? "\"" + kv[i].v + "\"" : kv[i].v;
      if (i + 1 < kv.size()) out += ",";
    }
    out += "}";
  } else {
    for (size_t i = 0; i < kv.size(); ++i) {
      if (i) out += " ";
      out += std::string(kv[i].k) + "=" + kv[i].v;
    }
  }
  return out;
}

std::string ModemWorker::statusLine() {
  std::lock_guard lock(modemMutex_);
  return statusFieldsLocked(false);
}

std::string ModemWorker::statusJson() {
  std::lock_guard lock(modemMutex_);
  return statusFieldsLocked(true);
}

std::string ModemWorker::noiseFloor() {
  std::lock_guard lock(modemMutex_);
  return fmt1(floorDbfs_) + " BUSY=" + (chanBusy_ ? "1" : "0");
}

std::string ModemWorker::audioLevel() {
  std::lock_guard lock(modemMutex_);
  return audioLevelLocked();
}

// `FREQINFO <hz>`: the dial frequency the companion app is tuned to. It
// keys channel memory into 1 kHz buckets so the store distinguishes a peer
// worked on 40 m from the same peer on 20 m. 0 clears it.
bool ModemWorker::setDialFreqHz(double hz) {
  if (hz < 0.0 || hz > 3e10 || !std::isfinite(hz)) return false;
  std::lock_guard lock(modemMutex_);
  freqBucketKhz_ = hz > 0.0 ? int32_t(hz / 1000.0) : -1;
  engine_->setFreqBucketKhz(freqBucketKhz_);
  return true;
}

std::string ModemWorker::freqInfo() {
  std::lock_guard lock(modemMutex_);
  return freqInfoLocked();
}

std::string ModemWorker::pttGet(const std::string& key) {
  std::lock_guard lock(modemMutex_);
  // Canonical UPPERCASE on the wire like every other response; core
  // toString() stays lowercase for INI files (CONFIGURATION.md). The
  // same split was fixed for FAMILY at the M5 gate and missed here.
  if (key == "METHOD") return upperStr(toString(cfg_.pttMethod));
  if (key == "PORT") return cfg_.pttTarget.empty() ? "-" : cfg_.pttTarget;
  if (key == "BAUD") return std::to_string(cfg_.pttBaud);
  if (key == "LEAD") return std::to_string(cfg_.pttLeadMs);
  if (key == "TAIL") return std::to_string(cfg_.pttTailMs);
  return "-";
}

bool ModemWorker::cryptoSupported() {
#ifdef SKW_HAVE_CRYPTO
  return CryptoSession::available();
#else
  return false;
#endif
}

std::string ModemWorker::securityLine() {
#ifdef SKW_HAVE_CRYPTO
  std::lock_guard lock(modemMutex_);
  // AUTH/ENCRYPT/EPOCH describe the live session; PSK and REQUEST what
  // the next session will use (without them, ENCRYPTION ON looked as if
  // it had done nothing until a session came up).
  return std::string("AUTH=") + (engine_->cryptoAuth() ? "ON" : "OFF") +
         " ENCRYPT=" + (engine_->cryptoActive() ? "ON" : "OFF") +
         " EPOCH=" + std::to_string(engine_->cryptoEpoch()) +
         " PSK=" + (cfg_.cryptoPsk.size() == kPskBytes * 2 ? "SET" : "NONE") +
         " REQUEST=" + (cfg_.cryptoRequired  ? "REQUIRED"
                       : cfg_.cryptoEnabled ? "ON"
                                            : "OFF");
#else
  return "";
#endif
}

bool ModemWorker::setEncryption(bool on, bool require) {
#ifdef SKW_HAVE_CRYPTO
  std::lock_guard lock(modemMutex_);
  // Rejected while a session exists, and ON requires an installed PSK
  // plus AES-NI (SECURITY.md).
  if (engine_->state() != FsmState::Idle) return false;
  if (on && (cfg_.cryptoPsk.size() != kPskBytes * 2 ||
             !CryptoSession::available())) {
    return false;
  }
  cfg_.cryptoEnabled = on;
  cfg_.cryptoRequired = on && require;
  requestRebuildLocked();
  return true;
#else
  (void)on;
  (void)require;
  return false;
#endif
}

bool ModemWorker::setPsk(const std::string& hex) {
#ifdef SKW_HAVE_CRYPTO
  std::lock_guard lock(modemMutex_);
  if (engine_->state() != FsmState::Idle) return false;
  if (hex.size() != kPskBytes * 2 || !hexDecode(hex)) return false;
  cfg_.cryptoPsk = hex;
  requestRebuildLocked();
  return true;
#else
  (void)hex;
  return false;
#endif
}

bool ModemWorker::keyRotate() {
#ifdef SKW_HAVE_CRYPTO
  std::lock_guard lock(modemMutex_);
  return engine_->rotateKeys(nowSec());
#else
  return false;
#endif
}

#ifdef SKW_HAVE_VOICE
const char* ModemWorker::voiceModeNameLocked() const {
  switch (voiceMode_) {
    case VoiceMode::Connected: return "CONNECTED";
    case VoiceMode::Broadcast: return "BROADCAST";
    default: return "OFF";
  }
}
#endif

bool ModemWorker::voiceSupported() {
#ifdef SKW_HAVE_VOICE
  return true;
#else
  return false;
#endif
}

#ifdef SKW_HAVE_VOICE
namespace {
const char* voiceStateName(VoiceState s) {
  switch (s) {
    case VoiceState::Closed: return "CLOSED";
    case VoiceState::Opening: return "OPENING";
    case VoiceState::Open: return "OPEN";
    case VoiceState::Requesting: return "REQUESTING";
    case VoiceState::Talking: return "TALKING";
    default: return "RECEIVING";
  }
}
}  // namespace
#endif

std::string ModemWorker::voiceModeStr() {
#ifdef SKW_HAVE_VOICE
  std::lock_guard lock(modemMutex_);
  return voiceModeNameLocked();
#else
  return "OFF";
#endif
}

bool ModemWorker::setVoiceMode(const std::string& m) {
#ifdef SKW_HAVE_VOICE
  std::lock_guard lock(modemMutex_);
  if (m == "OFF") {
    voiceMode_ = VoiceMode::Off;
    engine_->closeVoice(nowSec());
    return true;
  }
  if (m == "CONNECTED") {
    voiceMode_ = VoiceMode::Connected;
    return true;
  }
  if (m == "BROADCAST") {
    voiceMode_ = VoiceMode::Broadcast;
    return true;
  }
  return false;
#else
  (void)m;
  return false;
#endif
}

std::string ModemWorker::voiceCodecStr() {
#ifdef SKW_HAVE_VOICE
  std::lock_guard lock(modemMutex_);
  const std::string active = voiceCodecName(engine_->voiceCodec());
  return voiceCodecWant_ ? active : "AUTO(" + active + ")";
#else
  return "AUTO";
#endif
}

bool ModemWorker::setVoiceCodec(const std::string& c) {
#ifdef SKW_HAVE_VOICE
  std::lock_guard lock(modemMutex_);
  if (!parseVoiceCodecSel(c, voiceCodecWant_)) return false;
  // A runtime change, saved on exit like the rest.
  cfg_.voiceCodec =
      voiceCodecWant_ ? toLower(voiceCodecName(*voiceCodecWant_)) : "auto";
  return true;
#else
  (void)c;
  return false;
#endif
}

bool ModemWorker::voiceStart() {
#ifdef SKW_HAVE_VOICE
  std::lock_guard lock(modemMutex_);
  if (txBlockedLocked() || voiceMode_ == VoiceMode::Off) return false;
  if (engine_->state() == FsmState::Idle && !settingsInForceLocked()) {
    return false;
  }
  if (voiceMode_ == VoiceMode::Broadcast) {
    // voice.broadcast_mode (was read from the INI and never used); auto =
    // the most robust mode that carries a codec in this family.
    int mode = cfg_.voiceBroadcastMode;
    if (mode < 0) {
      for (int m = 8; m < kNumModes; ++m) {
        if (planVoiceStream(cfg_.family, m, activeProfile().cpDefault, std::nullopt)) {
          mode = m;
          break;
        }
      }
    }
    return mode >= 0 && engine_->openBroadcastVoice(voiceCodecWant_, mode, nowSec());
  }
  return engine_->openVoice(voiceCodecWant_, nowSec());
#else
  return false;
#endif
}

bool ModemWorker::voiceStop() {
#ifdef SKW_HAVE_VOICE
  std::lock_guard lock(modemMutex_);
  engine_->closeVoice(nowSec());
  return true;
#else
  return false;
#endif
}

bool ModemWorker::voicePtt(bool on) {
#ifdef SKW_HAVE_VOICE
  std::lock_guard lock(modemMutex_);
  if (on && txBlockedLocked()) return false;
  return engine_->setVoicePtt(on, nowSec());
#else
  (void)on;
  return false;
#endif
}

std::string ModemWorker::voiceStatusLine() {
#ifdef SKW_HAVE_VOICE
  std::lock_guard lock(modemMutex_);
  const VoiceState st = engine_->voiceState();
  const std::string active = voiceCodecName(engine_->voiceCodec());
  const std::string codec = voiceCodecWant_ ? active : "AUTO(" + active + ")";
  return std::string("MODE=") + voiceModeNameLocked() + " CODEC=" + codec +
         " STATE=" + voiceStateName(st) +
         " PTT=" + (st == VoiceState::Talking ||
                            st == VoiceState::Requesting
                        ? "ON"
                        : "OFF") +
         " GRANTED=" + (st == VoiceState::Talking ? "ON" : "OFF") +
         " TXQ=" + std::to_string(engine_->voiceTxQueued()) +
         " RXQ=" + std::to_string(engine_->voiceRxDepthMs() * 8) +
         " TRANSPORT=M" + std::to_string(engine_->broadcastVoiceOpen()
                                             ? engine_->broadcastVoiceMode()
                                             : engine_->sessionMode()) +
         (engine_->broadcastVoiceRx() ? " BCASTRX=ON" : "") +
         // Real-time plan (VOICE.md): unit length, and whether the unit's
         // airtime stays inside the speech it carries.
         (st == VoiceState::Closed
              ? std::string()
              : " UNIT=" + fmt1(engine_->voicePlanActive().unitSpeechSec) +
                    "s RT=" + (engine_->voicePlanActive().realTime ? "YES" : "NO"));
#else
  return "";
#endif
}

// Voice port bridges (main loop, every pass): queued for / taken from the
// worker, never under modemMutex_.
void ModemWorker::submitVoicePcm(std::span<const int16_t> pcm) {
#ifdef SKW_HAVE_VOICE
  std::lock_guard lock(bridgeMutex_);
  voiceIn_.insert(voiceIn_.end(), pcm.begin(), pcm.end());
  constexpr size_t kMax = 30 * 8000;  // the encoder's own backlog cap
  if (voiceIn_.size() > kMax) {
    voiceIn_.erase(voiceIn_.begin(), voiceIn_.begin() + long(voiceIn_.size() - kMax));
  }
#else
  (void)pcm;
#endif
}

std::vector<int16_t> ModemWorker::takeVoicePcm(size_t samples) {
#ifdef SKW_HAVE_VOICE
  std::lock_guard lock(bridgeMutex_);
  const size_t n = std::min(samples, voiceOut_.size());
  std::vector<int16_t> out(voiceOut_.begin(), voiceOut_.begin() + long(n));
  voiceOut_.erase(voiceOut_.begin(), voiceOut_.begin() + long(n));
  return out;
#else
  (void)samples;
  return {};
#endif
}

bool ModemWorker::pttSet(const std::string& key, const std::string& val) {
  std::lock_guard lock(modemMutex_);
  // Driver settings take effect now (or, mid-burst, the moment the
  // transmitter is quiet): they used to be stored and only picked up by
  // some unrelated engine rebuild.
  if (key == "METHOD") {
    auto m = pttMethodFromString(val);
    if (!m) return false;
    cfg_.pttMethod = *m;
    rebuildPttLocked();
    return true;
  }
  if (key == "PORT") {
    cfg_.pttTarget = val;
    rebuildPttLocked();
    return true;
  }
  int n = 0;
  if (!parseInteger(val, n)) return false;
  if (key == "BAUD") {
    if (n <= 0) return false;
    cfg_.pttBaud = n;
    rebuildPttLocked();
    return true;
  }
  if (key == "LEAD" || key == "TAIL") {
    if (n < 0 || n > kPttPadMaxMs) return false;
    (key == "LEAD" ? cfg_.pttLeadMs : cfg_.pttTailMs) = n;
    return true;
  }
  return false;
}

}  // namespace skw
