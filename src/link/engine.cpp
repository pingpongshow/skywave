#include "link/engine.hpp"

#include <array>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <utility>
#include <algorithm>

#include "core/log.hpp"
#include "dsp/morse.hpp"

namespace skw {

namespace {

FsmConfig fsmConfigFor(const HandshakePolicy& p) {
  // Airtime-derived handshake timings from the real PHY (PROTOCOL.md).
  // With the CSS tier enabled the timers must cover the SLOWER of the
  // two CALL transports - a deep-tier frame runs 10x the OFDM airtime.
  std::vector<uint8_t> callSized(48), startSized(24), discSized(16);
  auto air = [&](std::span<const uint8_t> body) {
    TxFrameParams tp;
    tp.family = p.family;
    tp.sig = ChirpSig::Calling;
    tp.mode = 4;
    tp.payload = body;
    double t = frameAirtimeSec(tp);
    if (p.cssEnable) {
      tp.sig = ChirpSig::Css;
      tp.mode = 0;
      t = std::max(t, frameAirtimeSec(tp));
    }
    return t;
  };
  FsmConfig c;
  c.timings.callSec = air(callSized);
  c.timings.callAckSec = air(callSized);
  c.timings.startSec = air(startSized);
  c.timings.startAckSec = air(startSized);
  c.timings.discSec = air(discSized);
  if (p.cssEnable) {
    // The CALL ladder alternates OFDM/CSS transports, halving the tries
    // each transport gets - and deep-tier frames near the fading floor
    // run ~50% one-shot FER by design (ARQ/retry territory). Double the
    // ladder so a deep connect keeps its odds.
    c.callAttempts = 8;
    c.startAttempts = 8;
  }
  c.jitterSeed = callsignHash24(p.ownCall);  // CALL-retry backoff jitter
  c.keepaliveEnabled = getenv("SKW_NO_KEEPALIVE") == nullptr;  // A/B knob
  return c;
}

// Chirp signature for a transmit mode: CSS modes announce themselves
// with the Css pattern (sync arbitration keys off the preamble alone);
// OFDM splits robust (M4-M7) vs fast.
ChirpSig sigForMode(int mode) {
  if (kModes[size_t(mode)].waveform == Waveform::Css) return ChirpSig::Css;
  return mode <= 7 ? ChirpSig::Robust : ChirpSig::Fast;
}

// In-session frame types: everything except the handshake (CALL ...
// RESUME_ACK) and connectionless traffic (CQ, BEACON, broadcasts).
bool isSessionFrame(LinkType t) {
  switch (t) {
    case LinkType::Call:
    case LinkType::CallAck:
    case LinkType::Start:
    case LinkType::StartAck:
    case LinkType::StartNak:
    case LinkType::ResumeReq:
    case LinkType::ResumeAck:
    case LinkType::Cq:
    case LinkType::Beacon:
    case LinkType::BcastData:
    case LinkType::BcastVoice:
      return false;
    default:
      return true;
  }
}

int macWindow(int mode) {
  // CSS modes run PURE PING-PONG (window 1): frame airtimes are tens
  // of seconds, and a second in-flight frame pushes the peer's ACK
  // past even a correctly-sized timeout (the transmitter is deaf while
  // keyed - the ACK cannot interleave).
  if (mode <= 3) return 1;
  if (mode <= 6) return 2;
  // M7-M9 carry TWO frames per burst container, so a window of 4 leaves
  // at most two frames of headroom - and with any in flight the
  // container ships short. MEASURED under a loaded queue (TURNSTAT,
  // real keyed airtime): at M8-M9 the container carried 1.0-1.5 of its
  // 2 frames and the turn was 27-52% keyed, against 65-76% and 2.5-3.2
  // of 4 frames at M10+ where the window is 16.
  //
  // Raising it to 8 was MEASURED and NOT adopted. The first measurement
  // (seed 13 "stalling" at t=741) was taken before the ST2 soaks were
  // deterministic and does not reproduce. RE-MEASURED 2026-10-14 on the
  // deterministic harness, 21 configurations (churn seeds 11-16 at 4 and
  // 64 KiB feeds, coupled, eight one-way floor points): no stall
  // anywhere, but 1.88 vs 1.92 MB in total (-2.2%) with large one-way
  // losses (CCIR Good 16 dB 70.6 -> 37.1 KB) - no throughput case for it.
  // The short containers turned out to be mostly lone RETRANSMITS;
  // pumpData now fills them without a deeper window.
  if (mode <= 9) return 4;
  // HF window above M9: 16 (was 8). TURNSTAT at M10-M13 showed ~2.4 KB
  // per round trip against a 3-8 KB RTT x rate product - window-
  // limited. Measured at 16: one-way half-duplex 86,016 -> 106,496 B /
  // 300 s, coupled two-way churn 91.2 -> 196.7 KB, every gate green.
  // The old caution that a deeper window would time out its own
  // head-of-line burst predated the measured-RTT timeout plus the
  // TX-queue delay term and did not reproduce. SKW_HF_WINDOW is the A/B.
  static const int kHfWindow = [] {
    const char* e = getenv("SKW_HF_WINDOW");
    return e ? atoi(e) : 16;
  }();
  if (mode >= 10 && activeBand() != Band::VhfFm) return kHfWindow;
  // M13+ window 16 on VHF-FM only: the top rungs there need >= 2 full
  // containers in flight to hide the ACK round trip (PROTOCOL.md MAC
  // profiles). On HF the ARQ timeout budgets one container of airtime,
  // so a deeper window would time out its own head-of-line burst.
  if (mode >= 13 && activeBand() == Band::VhfFm) return 16;
  return 8;
}

// CPMODE AUTO thresholds: smallest CP covering the measured spread with
// margin for sync slack (CP lengths 2/4/6 ms at baseband).
CpMode cpForSpread(double spreadMs) {
  if (spreadMs < 1.2) return CpMode::Short;
  if (spreadMs < 3.2) return CpMode::Medium;
  return CpMode::Long;
}

int framesPerBurst(int mode) {
  // Robust tier frames per burst: diagnostic A/B (SKW_ROBUST_FPB).
  // TURNSTAT at M5/M6: one frame per burst, each with its own ACK wait,
  // 5 frames in a 60-80 s turn.
  static const int kRobustFpb = [] {
    const char* e = getenv("SKW_ROBUST_FPB");
    return e ? atoi(e) : 1;
  }();
  if (mode <= 6) return kRobustFpb;
  if (mode <= 9) return 2;
  return 4;
}

// Resume window (PROTOCOL.md "Session Resume").
constexpr double kResumeWindowSec = 600.0;
// Turn-taking minimum hold (PROTOCOL.md "Turn-Taking"), in measured
// round trips: once the peer has asked for the turn, the ISS keeps it at
// least this long so every turn moves at least a window's worth of data
// before the handover cost is paid again, then hands over at the next
// window boundary. Two round trips = one full send-and-acknowledge
// cycle. The previous scheme held a fixed max(45 s, 3 x ARQ timeout)
// "quantum" sized to the store-and-forward world's inflated RTT.
// Measured with TURNSTAT at two round trips: the ISS used 7-40% of its
// own turn (M6 22%, M8 23%, M10 15-19%, M13 7%) - one window, its ACK
// wait, then the handover, whose cost is itself ~1 RTT. Four round
// trips amortise it (SKW_TURN_HOLD_RTTS is the A/B).
constexpr double kTurnMinHoldRtts = 4.0;
// Absolute floor on the hold: at the fast tier a round trip is ~3 s,
// so four of them is one burst and its ACK (TURNSTAT at M13: 15 s
// turns carrying 4.6 frames). SKW_TURN_HOLD_MIN_SEC is the A/B.
constexpr double kTurnMinHoldSec = 6.0;
// Probe "clean" threshold relative to the candidate rung's floor, in the
// calibrated (3 kHz-noise) SNR convention. Was ref + 1.0 read against an
// estimate ~4 dB optimistic on WIDE (constants.hpp kOfdmSnrCalDb), i.e.
// ref - 3.0 in table terms; kept at that measured operating point.
constexpr double kProbeCleanMarginDb = -3.0;

}  // namespace

LinkEngine::LinkEngine(EngineConfig cfg)
    : cfg_(std::move(cfg)),
      fsm_(fsmConfigFor(cfg_.policy)),
      arqTx_(2, cfg_.arqMaxRetries),
      arqRx_(8) {
  deepIdleSec_ =
      std::max(120.0, 10.0 * fsmConfigFor(cfg_.policy).timings.callSec);
  // CCA backoff jitter: per-station seed so two saturated stations
  // don't lock into synchronized proceed times.
  ccaRng_ = 0x9e3779b97f4a7c15ull;
  for (char c : cfg_.policy.ownCall) ccaRng_ = ccaRng_ * 131 + uint64_t(c);
  configuredFamily_ = cfg_.policy.family;
  rxFamily_ = cfg_.policy.family;
}

// Run this session on `f`. Everything in the engine reads
// cfg_.policy.family, so a single assignment moves TX framing, RX
// demodulation, masks, voice-codec selection and the channel-memory key
// together - which is why it must only happen BEFORE a session's objects
// are built, and be undone when the session ends.
void LinkEngine::adoptSessionFamily(Family f, double now) {
  (void)now;
  if (f == cfg_.policy.family) return;
  // Worth an operator-visible line: the session just moved to a
  // different bandwidth family, which changes the whole waveform. It is
  // also the first thing to check when a handshake half-completes - the
  // CALL ladder steps this on retries, and the two ends must agree.
  auto name = [](Family x) {
    switch (x) {
      case Family::Wide: return "WIDE";
      case Family::Mid: return "MID";
      case Family::Narrow: return "NARROW";
      case Family::Ultra: return "ULTRA";
    }
    return "?";
  };
  SKW_INFO("family: session adopts %s (was %s)", name(f),
           name(cfg_.policy.family));
  cfg_.policy.family = f;
}

// Pre-TX gate: true while DATA-class emission must hold. In session the
// turn-taking role, not the busy detector, arbitrates DATA (PROTOCOL.md
// "Turn-Taking"); what remains here is half-duplex physics. The busy
// flag is the worker's fused energy detector; without a worker feeding
// it (engine-level tests, bertool) it never engages.
bool LinkEngine::ccaDataGated(double now) {
  static const bool dbg = getenv("SKW_CCA_DEBUG") != nullptr;
  if (dbg) {
    fprintf(stderr, "%s cca t=%.1f busy=%d txq=%.2f wait=%.1f proceed=%.1f q=%zu inflight=%zu backlog=%zu\n",
            cfg_.policy.ownCall.c_str(), now, chanBusy_ ? 1 : 0, txQueueSec_,
            ccaWaitStart_, ccaProceedAt_, outQueue_.size(),
            arqTx_.inFlight(), protoTx_.backlogBytes());
  }
  // Half-duplex discipline: at most ONE data burst in the worker's TX
  // path. Stacking bursts into the 8 s ring kept the transmitter keyed
  // continuously, starved the receiver (a keyed radio is deaf), and
  // hid the channel from the busy detector.
  if (txQueueSec_ > 0.35) {
    txWasDraining_ = true;
    ccaReason_ = 1;
    return true;
  }
  // DATA exists only in session; nothing to arbitrate before it.
  if (fsm_.state() != FsmState::Connected) {
    txWasDraining_ = false;
    ccaReason_ = 0;
    return false;
  }
  // Occupancy sensing is deaf inside fades and while keyed - the
  // measured failure mode of every fading soak - so it plays no part in
  // arbitration. What remains physical: one burst in the TX path (above)
  // and the post-burst listen window sized to the measured round trip.
  if (txWasDraining_) {
    txWasDraining_ = false;
    // Feedback is owed after a FULL WINDOW (per 12-frame batch on the
    // VHF-FM deep pipe), not after every container: the window exists
    // to keep frames in flight across the round trip.
    const bool batchDue =
        (activeBand() == Band::VhfFm && mode_ >= 13)
            ? int(arqTx_.inFlight()) >= 12
            : !arqTx_.canSend();
    // Only a burst that CARRIED DATA owes a listen turn: it is the
    // frames just put in flight that the peer must answer. A control
    // burst (MODE_CHANGE retry, MASK_UPDATE, standalone ACK) owes
    // nothing, yet used to re-arm a full-srtt data yield every time it
    // aired - and with the window shrunk under a stale in-flight set
    // (`!canSend()` permanently true) the initiator's MODE_CHANGE
    // retries kept the data path in a listen turn almost continuously
    // (measured: zero data retransmitted across a 100 s stall).
    // A MODE_CHANGE owes a listen window too: the responder answers it
    // the moment it decodes it, and DATA keyed straight behind the
    // announcement is on the air exactly then (ST2 NARROW: the MODE_ACK
    // and the data burst destroyed each other, the initiator heard
    // nothing for 120 s and idled the session out). Held until the
    // MODE_ACK arrives, at most one robust control frame and slack.
    if (lastBurstModeChange_ && pendingMode_ >= 0) {
      TxFrameParams ctl;
      ctl.family = cfg_.policy.family;
      ctl.sig = sigForMode(kFirstMode);
      ctl.mode = kFirstMode;
      const std::vector<uint8_t> shape(24);
      ctl.payload = shape;
      modeReplyUntil_ = now + frameAirtimeSec(ctl) + 2.0;
    }
    if (batchDue && arqTx_.inFlight() > 0 && lastBurstHadData_) {
      // Sized to the peer's ACTUAL decode-and-reply latency (the RTT
      // estimate), not feedback airtime plus a pad: the measured one-way
      // latency in the ST2 world was a median 12.4 s, dominated by the
      // receiver's decode ladder. The turn ends early the moment
      // feedback arrives.
      yieldInFlight_ = arqTx_.inFlight();
      listenTurnStart_ = now;
      ccaProceedAt_ =
          now + (arqTx_.haveRtt() ? arqTx_.srttSec() : ackAirSec_ + 1.0);
    }
  }
  // HALF-DUPLEX PHYSICS, not arbitration: the ISS never keys over a
  // burst that is still airing. The busy detector arbitrates nothing
  // here, but "the peer is keyed, therefore deaf" is a physical fact
  // the schedule cannot repeal. Measured without this: the new ISS
  // keyed the instant it decoded TURN_GRANT while the REST of the
  // granting burst (the ACK and probe frames bundled behind it) was
  // still airing, so the peer never heard the confirming DATA; every
  // retransmit then landed the same way, the granter reclaimed, and
  // the link spent a minute with two senders. Frequent handovers
  // turned a rare collision into a systematic one. Same rule and same
  // runaway cap as the control-frame hold (30 x airScale_ outlasts
  // any legitimate peer burst, deep tier included); no post-clear
  // jitter - the ISS is the only sender, so it fires the instant the
  // channel clears.
  if (chanBusy_) {
    if (ccaWaitStart_ < 0.0) ccaWaitStart_ = now;
    if (now - ccaWaitStart_ < 30.0 * airScale_) {
      ccaReason_ = 6;
      return true;
    }
  } else {
    ccaWaitStart_ = -1.0;
  }
  if (turnRole_ != TurnRole::Iss) {
    ccaReason_ = 5;
    return true;
  }
  if (modeReplyUntil_ >= 0.0) {
    if (pendingMode_ >= 0 && now < modeReplyUntil_) {
      ccaReason_ = 7;
      return true;
    }
    modeReplyUntil_ = -1.0;  // MODE_ACK in, or the wait ran out
  }
  if (ccaProceedAt_ >= 0.0) {
    // FEEDBACK ENDS THE TURN. A turn sized to the round trip would
    // otherwise cost the full RTT even when the ACK came back promptly.
    // A drop in the in-flight count means the peer reported and
    // released frames; feedback that arrived WITHOUT releasing anything
    // (a NAK reporting a head-of-line hole) equally means the channel is
    // ours again and a retransmit is due.
    if ((yieldInFlight_ > 0 && arqTx_.inFlight() < yieldInFlight_) ||
        listenFeedbackArrived()) {
      yieldInFlight_ = 0;
      listenTurnStart_ = -1.0;
      ccaProceedAt_ = -1.0;
      ccaReason_ = 0;
      return false;
    }
    if (now < ccaProceedAt_) {
      ccaReason_ = 4;
      return true;
    }
    yieldInFlight_ = 0;
    ccaProceedAt_ = -1.0;
  }
  ccaReason_ = 0;
  return false;
}

// ---------------------------------------------------------- turn-taking
// Scheduled ISS/IRS turn-taking (PROTOCOL.md "Turn-Taking"). Occupancy
// sensing cannot arbitrate a half-duplex link: each end is deaf while
// keyed and deaf again inside a fade, so a busy-gate wedges in exactly
// the conditions that need arbitration most (measured: every fading
// soak stalled with the gate permanently engaged and only the
// starvation backstop trickling data). Every proven HF ARQ system -
// PACTOR, VARA, ARDOP, STANAG 5066 - schedules the channel instead:
// one station holds the sending role, the other answers in its listen
// windows, and an explicit handover swaps the roles.

bool LinkEngine::turnDataWaiting() const {
  if (!protoTx_.idle()) return true;
  if (arqTx_.inFlight() > 0) return true;  // unacked frames may need resend
  return hasQueuedData();
}

std::deque<LinkEngine::OutFrame>::iterator LinkEngine::firstQueuedData() {
  return std::find_if(outQueue_.begin(), outQueue_.end(),
                      [](const OutFrame& q) {
                        return q.env.type == LinkType::Data;
                      });
}

bool LinkEngine::hasQueuedData() const {
  return std::any_of(outQueue_.begin(), outQueue_.end(),
                     [](const OutFrame& q) {
                       return q.env.type == LinkType::Data;
                     });
}

double LinkEngine::nextJitter() {
  ccaRng_ ^= ccaRng_ >> 12;
  ccaRng_ ^= ccaRng_ << 25;
  ccaRng_ ^= ccaRng_ >> 27;
  return double(ccaRng_ % 1000) / 1000.0;
}

uint8_t LinkEngine::ackRxFlags() const {
  uint8_t f = 0;
  if (peerModeRequest_ >= 0) {
    f = uint8_t(kRxFlagModeReq | (uint8_t(peerModeRequest_) & kRxFlagModeMask));
  }
  if (turnSchedActive() && turnRole_ == TurnRole::Irs && turnDataWaiting()) {
    f |= kRxFlagBreakReq;
  }
  if (rxFailPending_) f |= kRxFlagRxFail;
  return f;
}

// Proto seal cap (PROTOCOL.md "Payload Pipeline"). The deep tier always
// bounds a stream message to ~8 frames. OFDM modes coalesce to the full
// 4 KiB while the link is clean - a flat cap measurably cost the VHF and
// ramp throughput gates - and drop to the same 8-frame bound once the
// link is LOSSY: a 4 KiB message is ~30 frames at M4, and one stuck
// head-of-line fragment then delivers zero app bytes no matter how many
// later fragments land (measured as floor/churn "stalling" with frames
// still flowing). Called on every mode change and whenever the lossy
// verdict flips.
void LinkEngine::applySealCap() {
  static const bool kLossyCap = getenv("SKW_NO_LOSSY_CAP") == nullptr;  // A/B
  const size_t bounded = std::max<size_t>(8 * dataBudget_, 192);
  // (An airtime bound - cap a message at what the link carries in N
  // seconds - was measured and rejected: delivery gaps under turn-taking
  // are floored by the turn cycle, and it cost up to 20% on a seed.)
  protoTx_.setSealCap(
      mode_ <= 3 || (kLossyCap && lossyCoalesce_) ? bounded : size_t(-1));
}

void LinkEngine::setTurnRole(TurnRole r, double now) {
  if (turnRole_ == r) return;
  static const bool dbg = getenv("SKW_TURN_DEBUG") != nullptr;
  if (dbg && turnRole_ == TurnRole::Iss) {
    // Utilisation of the turn just ended: what the handover cost buys.
    fprintf(stderr,
            "%s TURNSTAT t=%.1f dur=%.1f frames=%d bytes=%zu bursts=%d "
            "air=%.1f util=%.0f%% cfr=%d mode=%d srtt=%.1f\n",
            cfg_.policy.ownCall.c_str(), now, now - roleSince_, turnFrames_,
            turnBytes_, turnBursts_, turnAirSec_,
            now - roleSince_ > 0.0 ? 100.0 * turnAirSec_ / (now - roleSince_)
                                   : 0.0,
            turnContainerFrames_, mode_,
            arqTx_.haveRtt() ? arqTx_.srttSec() : -1.0);
  }
  turnFrames_ = 0;
  turnBytes_ = 0;
  turnBursts_ = 0;
  turnAirSec_ = 0.0;
  turnContainerFrames_ = 0;
  if (dbg) {
    fprintf(stderr, "%s TURN t=%.1f %s->%s dataWait=%d grantAwait=%d "
            "breakReq=%d lastRx=%.1f roleSince=%.1f\n",
            cfg_.policy.ownCall.c_str(), now,
            turnRole_ == TurnRole::Iss ? "ISS" : "IRS",
            r == TurnRole::Iss ? "ISS" : "IRS", turnDataWaiting() ? 1 : 0,
            grantAwaitingData_ ? 1 : 0, breakReqPending_ ? 1 : 0,
            lastDataRxAt_, roleSince_);
  }
  turnRole_ = r;
  roleSince_ = now;
  turnWorkSince_ = -1.0;    // the no-progress clock belongs to the turn too
  turnDrainSince_ = -1.0;   // a drain belongs to the turn that started it
  turnDrainRetx_ = false;
  dataQueuedSince_ = -1.0;  // the starvation clock re-arms fresh per role
  // A station without the sending role cannot retransmit, so its ACK
  // timers must not run (they would only burn retry budget and charge
  // the AMC with synthetic failures). Piggybacked ack_base from the new
  // sender's DATA keeps covering the in-flight frames meanwhile.
  arqTx_.setSuspended(turnSchedActive() && r == TurnRole::Irs, now);
}

void LinkEngine::queueTurnGrant() {
  // Grant transport mirrors ACK: at least as robust as forward traffic.
  queueControl(LinkType::TurnGrant, TurnGrantBody{turnEpoch_}.pack(),
               feedbackSig(), feedbackMode());
}

int LinkEngine::feedbackMode() const {
  return mode_ <= 3 ? mode_ : (mode_ <= 6 ? 4 : mode_);
}

ChirpSig LinkEngine::feedbackSig() const {
  if (kModes[size_t(mode_)].waveform == Waveform::Css) return ChirpSig::Css;
  return mode_ <= 6 ? ChirpSig::Robust : ChirpSig::Fast;
}

int LinkEngine::modeChangeTxMode(int from, int target) {
  return from <= 3 ? from : (target < from ? 4 : target);
}

// Grant/reclaim cadence: paced to the MEASURED round trip, not the ARQ
// retransmission timeout. The ARQ timeout carries the heavy-tail
// variance margin (srtt + 4*rttvar, up to 90 s) that keeps the sender
// from retransmitting into the decode tail - correct for data, but far
// too slow for a control handshake. A grant lost at a 59 s ARQ timeout
// left the link with two listeners for minutes (measured: churn stalled
// at t=621 with both ends reporting TURN=ISS after a grant series
// crossed under a mid-fade demotion).
double LinkEngine::turnHandoffSec() const {
  return std::max(6.0, arqTx_.haveRtt() ? 1.5 * arqTx_.srttSec() : 10.0);
}

void LinkEngine::grantTurn(double now) {
  ++turnEpoch_;
  queueTurnGrant();
  if (getenv("SKW_TURN_DEBUG")) {
    fprintf(stderr, "%s GRANT t=%.1f send epoch=%u inflight=%zu\n",
            cfg_.policy.ownCall.c_str(), now, unsigned(turnEpoch_),
            arqTx_.inFlight());
  }
  grantAwaitingData_ = true;
  grantTries_ = 1;
  grantRetryAt_ = now + turnHandoffSec();
  breakReqPending_ = false;
  setTurnRole(TurnRole::Irs, now);
}

// One handshake leg completed: record the round trip if it is
// plausible. Legs that needed an FSM retry are longer than the true
// turnaround, so the SMALLEST observed leg is the honest estimate.
void LinkEngine::noteHandshakeRtt(double now) {
  if (hsTxAt_ < 0.0) return;
  const double rtt = now - hsTxAt_;
  hsTxAt_ = -1.0;
  if (hsTxAmbiguous_) {
    hsTxAmbiguous_ = false;
    return;
  }
  if (rtt <= 0.0 || rtt > 300.0) return;
  hsRttSec_ = hsRttSec_ > 0.0 ? std::min(hsRttSec_, rtt) : rtt;
}

bool LinkEngine::idleClean() const {
  return outQueue_.empty() && protoTx_.idle() && heldForPeer_.empty() &&
         arqTx_.inFlight() == 0 && !ackPending_;
}

LinkEngine::TxCarryover LinkEngine::takeTxCarryover() {
  TxCarryover c;
  c.tx = std::move(protoTx_);
  protoTx_ = ProtoTx();
  c.paused = pausedForResume_;
  if (c.paused) c.peer = pipelinePeer_;
  return c;
}

void LinkEngine::adoptTxCarryover(TxCarryover c) {
  protoTx_ = std::move(c.tx);
  pausedForResume_ = c.paused;
  if (c.paused) pipelinePeer_ = c.peer;
}

void LinkEngine::connectTo(const std::string& call, double now) {
  remoteCall_ = call;
  isInitiator_ = true;
  callTxCount_ = 0;  // CALL transport ladder restarts (handshake-on-CSS)
  hsRttSec_ = 0.0;   // a new handshake measures its own channel
  hsTxAt_ = -1.0;
  hsTxAmbiguous_ = false;
  hsOnCss_ = false;
  resumeAttempted_ = false;
  lastRefusal_.reset();
#ifdef SKW_HAVE_CRYPTO
  startKexBlob_.clear();
#endif
  fsm_.cmdConnect(now);
  drainFsmActions(now);
}

void LinkEngine::disconnect(double now) {
  fsm_.cmdDisconnect(now);
  drainFsmActions(now);
}

void LinkEngine::sendData(std::span<const uint8_t> bytes) {
  if (pausedForResume_ && fsm_.state() != FsmState::Idle &&
      remoteCall_ != pipelinePeer_) {
    // Meant for the station being connected, while the pipeline still
    // holds another one's unsent data.
    heldForPeer_.insert(heldForPeer_.end(), bytes.begin(), bytes.end());
    return;
  }
  protoTx_.submit(bytes, lastNow_);
}

std::vector<uint8_t> LinkEngine::takeReceivedData() {
  auto out = protoRx_.takeBytes();
  // DELIVERY GRANULARITY (SKW_DELIV_DEBUG). Head-of-line assembly means
  // the app sees nothing until a whole coalesced message lands, so this
  // interval - not the frame rate - is what a stall watchdog observes.
  if (!out.empty()) {
    static const bool dbg = getenv("SKW_DELIV_DEBUG") != nullptr;
    if (dbg) {
      fprintf(stderr, "%s DELIV t=%.1f bytes=%zu gap=%.1f mode=%d\n",
              cfg_.policy.ownCall.c_str(), lastNow_, out.size(),
              lastDeliverAt_ < 0.0 ? -1.0 : lastNow_ - lastDeliverAt_, mode_);
    }
    lastDeliverAt_ = lastNow_;
  }
  return out;
}

std::vector<std::string> LinkEngine::takeEvents() {
  auto out = std::move(events_);
  events_.clear();
  return out;
}

bool LinkEngine::resumeUsable(double now) const {
  // (An encrypted session never resumes, so a resumed one is cleartext.)
  return resumeCtx_.valid && (cfg_.policy.caps & kCapResume) &&
         !cfg_.policy.requireEncryption &&
         resumeCtx_.remoteCall == remoteCall_ &&
         resumeCtx_.family == cfg_.policy.family &&
         (now - resumeCtx_.freshAt) < kResumeWindowSec;
}

// Deterministic hash entropy (time + callsigns + counter): adequate for
// link identification, NOT a cryptographic secret - the crypto layer
// authenticates sessions properly.
uint64_t LinkEngine::sessionHash(double now, uint64_t salt) {
  return skwHash(
      uint64_t(now * 1e6) ^ (uint64_t(callsignHash24(cfg_.policy.ownCall))
                             << 40) ^
      (uint64_t(callsignHash24(remoteCall_)) << 16) ^ ++tokenCtr_ ^ salt);
}

std::array<uint8_t, 8> LinkEngine::mintToken(double now) {
  const uint64_t h = sessionHash(now, 0);
  std::array<uint8_t, 8> t{};
  for (int i = 0; i < 8; ++i) t[size_t(i)] = uint8_t(h >> (8 * i));
  return t;
}

uint16_t LinkEngine::newSessionId(double now) {
  const uint64_t h = sessionHash(now, 0x5E55ull);
  const uint16_t id = uint16_t(h ^ (h >> 16) ^ (h >> 32) ^ (h >> 48));
  return id != 0 ? id : uint16_t(1);
}

void LinkEngine::confirmDeliveredMessages() {
  static const bool dbg = getenv("SKW_REPLAY_DEBUG") != nullptr;
  if (dbg && lastNow_ - replayDbgAt_ > 5.0) {
    replayDbgAt_ = lastNow_;
    const auto o = arqTx_.oldestInFlight();
    fprintf(stderr,
            "%s replay t=%.0f ends=%zu unconf=%zu/%zuB oldest=%d "
            "inflight=%zu\n",
            cfg_.policy.ownCall.c_str(), lastNow_, msgEndSeq_.size(),
            protoTx_.unconfirmedMessages(), protoTx_.unconfirmedBytes(),
            o ? int(*o) : -1, arqTx_.inFlight());
  }
  if (msgEndSeq_.empty()) return;

  // Everything strictly below the oldest still-pending sequence has been
  // acknowledged contiguously, which is exactly the prefix the peer's
  // ARQ delivered in order to its proto layer. Nothing pending at all
  // means everything sent is acknowledged.
  const auto oldest = arqTx_.oldestInFlight();
  size_t n = 0;
  while (!msgEndSeq_.empty()) {
    if (oldest && seqDiff(msgEndSeq_.front(), *oldest) >= 0) break;
    msgEndSeq_.pop_front();
    ++n;
  }
  if (n) protoTx_.confirmMessages(n);
}

void LinkEngine::replayPipelineForFreshPeer() {
  // The peer restarted: it has no assembly buffer and no delivered
  // prefix beyond the messages it fully acknowledged before it died.
  // Rewind to that boundary instead of dropping the pipeline, which is
  // what used to happen and cost the application every byte it had
  // handed us but we had not yet got acknowledged.
  const size_t replayed = protoTx_.unconfirmedBytes();
  protoTx_.replayUnconfirmed();
  msgEndSeq_.clear();
  if (replayed) {
    // AT-LEAST-ONCE, and the application is told so. A message is
    // unconfirmed when we have not seen its last frame acknowledged,
    // which does NOT mean the peer failed to deliver it: a peer that
    // dies between handing the message to its application and getting
    // its acknowledgement back to us is indistinguishable, from here,
    // from one that never received it. Replaying cannot LOSE data,
    // so the bytes go again and the size of the uncertainty is
    // published rather than hidden. An application that cares can
    // discard this many bytes from the front of what follows.
    events_.push_back("EVT:STREAM_REPLAY " + std::to_string(replayed));
  }
  protoRx_.abortMessage();
  // Still paused, still this peer's: only a session that comes up ends that.
}

// Data for a station that is no longer the peer is never delivered to
// another one, and never dropped without a word.
void LinkEngine::noteDiscard(size_t lost, const std::string& peer) {
  if (lost == 0) return;
  SKW_WARN("discarding ~%zu unsent bytes queued for %s", lost, peer.c_str());
  events_.push_back("EVT:STREAM_DISCARD " + std::to_string(lost));
}

void LinkEngine::discardPausedPipeline() {
  noteDiscard(protoTx_.unconfirmedBytes() + protoTx_.backlogBytes(),
              pausedForResume_ ? pipelinePeer_ : remoteCall_);
  protoTx_.reset();
  protoRx_.abortMessage();
  pausedForResume_ = false;
}

void LinkEngine::sendCq() {
  CqBody c;
  c.callsign = cfg_.policy.ownCall;
  queueControl(LinkType::Cq, c.pack(), ChirpSig::Calling, 4);
}

void LinkEngine::sendBeacon(double snrFloorDb) {
  BeaconBody b;
  b.callsign = cfg_.policy.ownCall;
  b.snrFloorPlus20 =
      uint8_t(std::clamp(snrFloorDb + 20.0, 0.0, 255.0));
  queueControl(LinkType::Beacon, b.pack(), ChirpSig::Calling, 4);
}

void LinkEngine::abortSession(double now) {
  resumeCtx_.valid = false;  // ABORT is operator intent: no resume
#ifdef SKW_HAVE_VOICE
  dropBroadcastVoice();  // at once: no tail
#endif
  if (fsm_.state() != FsmState::Idle && pausedForResume_) {
    discardPausedPipeline();
  }
  fsm_.cmdAbort(now);
  drainFsmActions(now);
  // Nothing already queued (a CALL retry, the rest of a broadcast) may go
  // out after the operator said stop.
  outQueue_.clear();
}

bool LinkEngine::setCpPolicy(const std::string& p, double now) {
  if (p == "AUTO") {
    cfg_.cpAuto = true;
    queuedCp_.reset();
    return true;
  }
  std::optional<CpMode> found;
  for (CpMode cp : {CpMode::Short, CpMode::Medium, CpMode::Long}) {
    if (p == cpModeName(cp)) found = cp;
  }
  if (!found) return false;
  const CpMode want = *found;
  cfg_.cpAuto = false;
  if (fsm_.state() == FsmState::Connected &&
      (want != cpMode_ || pendingMode_ >= 0)) {
    if (!isInitiator_) return false;  // v1: initiator owns mode control
    operatorModeChange(std::nullopt, want, now);
  } else {
    cpMode_ = want;
  }
  return true;
}

std::string LinkEngine::cpPolicy() const {
  if (cfg_.cpAuto) return "AUTO";
  return cpModeName(cpMode_);
}

double LinkEngine::remoteSnrDb() const { return remoteSnrDb_; }

double LinkEngine::retryRatio() const {
  return amc_ ? amc_->retryRatio() : 0.0;
}

#ifdef SKW_HAVE_VOICE
std::optional<VoicePlan> planVoiceStream(Family f, int mode, CpMode cp,
                                         std::optional<VoiceCodec> want,
                                         size_t sealBytes) {
  if (mode < 8 || mode >= kNumModes) {
    return std::nullopt;  // voice needs an unspread mode
  }
  auto shape = [&](VoiceCodec c, int codewords) {
    VoicePlan p;
    p.codec = c;
    const size_t bpf = size_t(voiceCodecBytesPerFrame(c));
    const double frameSec =
        double(voiceCodecSamplesPerFrame(c)) / kVoiceSampleRate;
    const size_t budget = dataPayloadBudget(mode, 1, codewords, sealBytes);
    size_t frames = std::min<size_t>(budget > 6 ? (budget - 6) / bpf : 0, 255);
    frames = std::min(frames, size_t(kVoiceUnitMaxSec / frameSec));
    p.unitBytes = 6 + frames * bpf;
    p.unitSpeechSec = double(frames) * frameSec;
    TxFrameParams tp;
    tp.family = f;
    tp.mode = mode;
    tp.sig = sigForMode(mode);
    tp.cpMode = cp;
    const std::vector<uint8_t> shape(p.unitBytes + kFrameOverhead +
                                     sealBytes);  // size only
    tp.payload = shape;
    p.airFrac = p.unitSpeechSec > 0 ? frameAirtimeSec(tp) / p.unitSpeechSec : 99.0;
    p.realTime = frames > 0 && p.airFrac <= kVoiceRealTimeFrac;
    return p;
  };
  const VoiceCodec ladder[4] = {VoiceCodec::C3200, VoiceCodec::C2400,
                                VoiceCodec::C1300, VoiceCodec::C700};
  for (VoiceCodec c : ladder) {
    if (want && uint8_t(c) > uint8_t(*want)) continue;  // never above the ask
    if (!clampVoiceCodec(f, mode, c) || *clampVoiceCodec(f, mode, c) != c) continue;
    for (int k = 1; k <= 4; ++k) {
      VoicePlan p = shape(c, k);
      if (p.realTime) return p;
    }
  }
  if (!want) return std::nullopt;  // AUTO: no codec keeps up here
  auto c = clampVoiceCodec(f, mode, *want);
  if (!c) return std::nullopt;
  VoicePlan p = shape(*c, 4);
  if (p.unitBytes <= 6) return std::nullopt;
  return p;  // operator's choice: honoured, flagged not real-time
}

bool LinkEngine::openVoice(std::optional<VoiceCodec> want, double now) {
  if (fsm_.state() != FsmState::Connected) return false;
  // The peer must have advertised voice: kCapVoice was defined and sent
  // by nobody and read by nothing, so a voice-less peer was asked to
  // open voice it could not play.
  if (!(sessionCaps_ & kCapVoice)) return false;
  if (bvOpen_) return false;  // one voice service at a time
  auto plan = planVoiceStream(cfg_.policy.family, mode_, cpMode_, want,
                              sealBytes());
  if (!plan) return false;  // mode cannot carry voice
  voiceCodecAuto_ = !want.has_value();
  voicePlan_ = *plan;
  voiceEnc_.setCodec(plan->codec);
  voiceFsm_.cmdOpen(plan->codec, now);
  drainVoiceActions(now);
  return true;
}

bool LinkEngine::openBroadcastVoice(std::optional<VoiceCodec> want, int mode,
                                    double now) {
  // A session's channel belongs to the session; broadcast is for an idle
  // station (VOICE.md).
  if (fsm_.state() != FsmState::Idle) return false;
  if (voiceFsm_.state() != VoiceState::Closed) return false;
  if (mode < kFirstMode || mode >= kNumModes) return false;
  auto plan = planVoiceStream(cfg_.policy.family, mode,
                              activeProfile().cpDefault, want);
  if (!plan) return false;  // the mode cannot carry voice
  voiceCodecAuto_ = !want.has_value();
  bvPlan_ = *plan;
  voiceEnc_.reset();
  voiceEnc_.setCodec(plan->codec);
  bvOpen_ = true;
  bvTalking_ = false;
  bvMode_ = mode;
  events_.push_back("EVT:VOICE OPEN");
  (void)now;
  return true;
}

void LinkEngine::closeVoice(double now) {
  if (bvOpen_) {
    if (bvTalking_) {
      emitVoiceUnits(/*flush=*/true);  // the tail
      events_.push_back("EVT:VOICE STOPPED");
    }
    bvOpen_ = false;
    bvTalking_ = false;
    voiceEnc_.reset();
    events_.push_back("EVT:VOICE CLOSED");
    return;
  }
  if (voiceFsm_.talking()) emitVoiceUnits(/*flush=*/true);  // the tail
  voiceFsm_.cmdClose(now);
  drainVoiceActions(now);
  jitter_.reset();
  voiceDec_.reset();
  voiceEnc_.reset();
  haveVoiceRxSeq_ = false;
}

// Without the tail: the channel is no longer ours to broadcast on.
void LinkEngine::dropBroadcastVoice() {
  if (!bvOpen_) return;
  if (bvTalking_) events_.push_back("EVT:VOICE STOPPED");
  bvOpen_ = false;
  bvTalking_ = false;
  voiceEnc_.reset();
  outQueue_.erase(std::remove_if(outQueue_.begin(), outQueue_.end(),
                                 [](const OutFrame& f) {
                                   return f.env.type == LinkType::BcastVoice;
                                 }),
                  outQueue_.end());
  events_.push_back("EVT:VOICE CLOSED");
}

void LinkEngine::dropSessionVoice(double now) {
  outQueue_.erase(
      std::remove_if(outQueue_.begin(), outQueue_.end(),
                     [](const OutFrame& f) {
                       switch (f.env.type) {
                         case LinkType::VoiceOpen:
                         case LinkType::VoiceOpenAck:
                         case LinkType::VoiceClose:
                         case LinkType::VoicePttReq:
                         case LinkType::VoicePttGrant:
                         case LinkType::VoicePttEnd:
                         case LinkType::VoiceData:
                           return true;
                         default:
                           return false;
                       }
                     }),
      outQueue_.end());
  haveVoiceRxSeq_ = false;
  if (voiceFsm_.state() == VoiceState::Closed) return;
  voiceFsm_.rxClose(now);
  drainVoiceActions(now);
  jitter_.reset();
  voiceDec_.reset();
  voiceEnc_.reset();
}

bool LinkEngine::setVoicePtt(bool on, double now) {
  if (bvOpen_) {
    // No grant to wait for: the operator keys a broadcast like a voice
    // transceiver.
    if (on && !bvTalking_) {
      voiceEnc_.discardPcm();
      bvTalking_ = true;
      events_.push_back("EVT:VOICE TALKING");
    } else if (!on && bvTalking_) {
      emitVoiceUnits(/*flush=*/true);
      bvTalking_ = false;
      voiceEnc_.discardPcm();
      events_.push_back("EVT:VOICE STOPPED");
    }
    return true;
  }
  if (voiceFsm_.state() == VoiceState::Closed) return false;
  if (on) {
    // A new spurt starts with what is said from now on - never stale
    // audio left over from before (the encoder kept it).
    voiceEnc_.discardPcm();
    voiceFsm_.cmdPttOn(now);
    drainVoiceActions(now);
    return true;
  }
  // Release: the partial unit at the end of the spurt used to be dropped
  // (up to ~3.7 s of C700 at M9). Send it, then PTT_END BEHIND it -
  // control frames otherwise jump ahead of voice and the peer would go
  // back to Open before the tail arrived.
  const bool wasTalking = voiceFsm_.talking();
  if (wasTalking) emitVoiceUnits(/*flush=*/true);
  voiceFsm_.cmdPttOff(now);
  drainVoiceActions(now);
  if (wasTalking) {
    auto end = std::find_if(outQueue_.begin(), outQueue_.end(),
                            [](const OutFrame& q) {
                              return q.env.type == LinkType::VoicePttEnd;
                            });
    if (end != outQueue_.end()) {
      OutFrame pttEnd = std::move(*end);
      outQueue_.erase(end);
      auto lastVoice = std::find_if(
          outQueue_.rbegin(), outQueue_.rend(), [](const OutFrame& q) {
            return q.env.type == LinkType::VoiceData;
          });
      outQueue_.insert(lastVoice.base(), std::move(pttEnd));
    }
  }
  voiceEnc_.discardPcm();
  return true;
}

void LinkEngine::pushVoicePcm(std::span<const int16_t> pcm) {
  // Only while a spurt is being requested or spoken: the app streams mic
  // audio continuously, and the encoder used to accumulate it all and
  // replay it at the next PTT.
  if (!voiceFsm_.capturing() && !bvTalking_) return;
  voiceEnc_.pushPcm(pcm);
}

std::vector<int16_t> LinkEngine::takeVoicePcm(size_t samples) {
  return jitter_.take(samples);
}

size_t LinkEngine::voiceTxQueued() const {
  return voiceEnc_.pendingSamples();
}

void LinkEngine::drainVoiceActions(double now) {
  while (auto a = voiceFsm_.nextAction()) {
    // Voice control frames are small and time-critical: they ride the
    // session mode (voice needs an unspread mode anyway).
    const ChirpSig sig = sigForMode(mode_);
    switch (*a) {
      case VoiceAction::SendOpen:
        queueControl(LinkType::VoiceOpen,
                     VoiceOpenBody{voiceFsm_.codec()}.pack(), sig, mode_);
        break;
      case VoiceAction::SendOpenAck:
        queueControl(LinkType::VoiceOpenAck,
                     VoiceOpenBody{voiceFsm_.codec()}.pack(), sig, mode_);
        break;
      case VoiceAction::SendClose:
        queueControl(LinkType::VoiceClose, {}, sig, mode_);
        break;
      case VoiceAction::SendPttReq:
        queueControl(LinkType::VoicePttReq, {}, sig, mode_);
        break;
      case VoiceAction::SendPttGrant:
        queueControl(LinkType::VoicePttGrant, {}, sig, mode_);
        break;
      case VoiceAction::SendPttEnd:
        queueControl(LinkType::VoicePttEnd, {}, sig, mode_);
        break;
      case VoiceAction::IndicateOpen:
        events_.push_back("EVT:VOICE OPEN");
        break;
      case VoiceAction::IndicateClosed:
        events_.push_back("EVT:VOICE CLOSED");
        break;
      case VoiceAction::IndicateTalking:
        events_.push_back("EVT:VOICE TALKING");
        break;
      case VoiceAction::IndicateStopped:
        events_.push_back("EVT:VOICE STOPPED");
        jitter_.endOfSpurt();  // the peer's last, short unit
        break;
    }
  }
  (void)now;
}

void LinkEngine::pumpVoice(double now) {
  // A broadcast receiver goes quiet when its sender does.
  if (bvRxActive_ && now - bvRxLastAt_ > kBcastVoiceIdleSec) {
    bvRxActive_ = false;
    jitter_.endOfSpurt();
    events_.push_back("EVT:VOICE BCAST END");
  }
  if (bvTalking_) {
    emitVoiceUnits(/*flush=*/false);
    return;
  }
  if (!voiceFsm_.talking()) return;
  if (fsm_.state() != FsmState::Connected) return;
  // AMC demoted below what the codec needs: step down at the next frame
  // boundary rather than dropping voice (VOICE.md).
  // The AMC moved the session: re-plan at the new mode (codec and unit
  // size), stepping the codec at the next frame boundary.
  {
    std::optional<VoiceCodec> want;
    if (!voiceCodecAuto_) want = voiceFsm_.codec();
    auto plan = planVoiceStream(cfg_.policy.family, mode_, cpMode_,
                                voiceCodecAuto_ ? std::nullopt : want,
                                sealBytes());
    if (!plan) {
      closeVoice(now);  // below the family's voice floor entirely
      return;
    }
    if (plan->codec != voiceFsm_.codec()) {
      voiceFsm_.setCodec(plan->codec);
      voiceEnc_.setCodec(plan->codec);
      events_.push_back(std::string("EVT:VOICE CODEC ") +
                        voiceCodecName(plan->codec));
    }
    voicePlan_ = *plan;
  }
  emitVoiceUnits(/*flush=*/false);
}

void LinkEngine::emitVoiceUnits(bool flush) {
  // Stream units back-to-back while the talkspurt holds the channel.
  // Voice preempts queued DATA but never control (queueControl pushes
  // control ahead of data already).
  // Broadcast: no session, no key, no ARQ floor - the sender's tag in
  // the session field and its own counter, at the broadcast mode.
  const bool bcast = bvOpen_;
  // Without a session there is no session id and no key: a unit sent then
  // would go out as anybody's, in cleartext.
  if (!bcast && fsm_.state() != FsmState::Connected) return;
  const int mode = bcast ? bvMode_ : mode_;
  const size_t budget = bcast ? bvPlan_.unitBytes : voicePlan_.unitBytes;
  while (auto unit = voiceEnc_.nextUnit(budget, flush)) {
    OutFrame f;
    f.body = unit->pack();
    if (bcast) {
      f.env.type = LinkType::BcastVoice;
      f.env.sessionId = bcastSenderTag();
      f.env.sequence = bvTxSeq_++;
      f.env.ackBase = 0;
    } else {
      f.env.type = LinkType::VoiceData;
      f.env.sessionId = sessionId_;
      f.env.sequence = voiceTxSeq_++;  // independent voice counter
      f.env.ackBase = arqRx_.ackBase();
#ifdef SKW_HAVE_CRYPTO
      if (cryptoOn_) {
        f.env.flags |= kFlagEncrypted;
        if (!sealPayload(f.env, f.body)) return;  // no key: never send
      }
#endif
    }
    f.sig = sigForMode(mode);
    f.mode = mode;
    // Ahead of DATA, behind control.
    outQueue_.insert(firstQueuedData(),
                     std::move(f));
  }
}
void LinkEngine::rxBroadcastVoice(const ParsedFrame& f, double now) {
  // A session owns the voice path; so does our own voice service.
  if (fsm_.state() != FsmState::Idle || bvOpen_ ||
      voiceFsm_.state() != VoiceState::Closed) {
    return;
  }
  auto vd = VoiceDataBody::parse(f.body);
  if (!vd || (f.env.flags & kFlagEncrypted)) return;
  const uint16_t tag = f.env.sessionId;
  if (!bvRxActive_ || (tag != bvRxTag_ && now - bvRxLastAt_ > kBcastVoiceIdleSec)) {
    // New broadcast (or the previous sender went quiet): start clean.
    jitter_.reset();
    voiceDec_.reset();
    bvRxActive_ = true;
    bvRxTag_ = tag;
    char ev[40];
    snprintf(ev, sizeof(ev), "EVT:VOICE BCAST %04X", unsigned(tag));
    events_.push_back(ev);
  } else if (tag != bvRxTag_) {
    return;  // another sender keyed over the one we follow
  } else {
    const int16_t gap = seqDiff(f.env.sequence, bvRxSeq_);
    if (gap > 1) {
      voiceDec_.onGap(std::min<int>(gap - 1, 16) * vd->frameCount);
    } else if (gap <= 0) {
      return;  // duplicate or reordered
    }
  }
  bvRxSeq_ = f.env.sequence;
  bvRxLastAt_ = now;
  voiceDec_.onVoiceData(*vd);
  jitter_.push(voiceDec_.takePcm());
}
#endif  // SKW_HAVE_VOICE

size_t LinkEngine::sealBytes() const {
#ifdef SKW_HAVE_CRYPTO
  if (cryptoOn_) return kGcmTagBytes;
#endif
  return 0;
}

size_t LinkEngine::controlTagBytes() const {
#ifdef SKW_HAVE_CRYPTO
  if (cryptoOn_) return kControlTagBytes;
#endif
  return 0;
}

#ifdef SKW_HAVE_CRYPTO
bool LinkEngine::cryptoAuth() const { return crypto_.established(); }
bool LinkEngine::cryptoActive() const { return cryptoOn_; }
uint16_t LinkEngine::cryptoEpoch() const {
  return cryptoOn_ ? crypto_.epoch() : 0;
}

KexContext LinkEngine::kexCtx() const {
  // Transcript inputs must be IDENTICAL on both sides, so name the roles
  // rather than "own/peer": the initiator is whoever sent CALL.
  KexContext c;
  c.initCall = isInitiator_ ? cfg_.policy.ownCall : lastCall_.srcCall;
  c.respCall = isInitiator_ ? remoteCall_ : cfg_.policy.ownCall;
  c.family = uint8_t(cfg_.policy.family);
  c.initCaps = isInitiator_ ? cfg_.policy.caps : lastCall_.caps;
  c.respCaps = isInitiator_ ? lastCallAck_.caps : cfg_.policy.caps;
  return c;
}

bool LinkEngine::rotateKeys(double now) {
  if (!cryptoOn_ || !isInitiator_ || fsm_.state() != FsmState::Connected) {
    return false;
  }
  if (pendingEpoch_ != 0) return false;  // one rotation in flight
  pendingEpoch_ = uint16_t(crypto_.epoch() + 1);
  crypto_.expectEpoch(pendingEpoch_);
  sendKeyUpdate(now);
  return true;
}

// Any authenticated frame of the new epoch is as good as the echo: only
// the responder can have produced it, and only after switching. Without
// that rule a lost echo left its new-epoch DATA unreadable here until the
// next re-announcement.
void LinkEngine::completeRotation(double now) {
  crypto_.setEpoch(pendingEpoch_);
  harq_.clear();  // what is repeated now is another codeword
  pendingEpoch_ = 0;
  keyUpdateSentAt_ = -1.0;
  epochRotateAt_ = now;
  sealedAtRotate_ = crypto_.framesSealed();
}

// KEY_UPDATE is a two-way exchange. We keep sealing under the current
// epoch until the responder ECHOES the update (it switches on receipt and
// can still open our old-epoch frames in its grace window); only then do
// we switch. Switching at the announcement made one lost KEY_UPDATE fatal:
// every later DATA frame failed authentication at the peer until the ARQ
// gave up on the session.
void LinkEngine::sendKeyUpdate(double now) {
  queueControl(LinkType::KeyUpdate,
               KeyUpdateBody{uint8_t(pendingEpoch_ & 0xFF)}.pack(),
               sigForMode(mode_), std::min(mode_, 8));
  keyUpdateSentAt_ = now;
}

// DATA payload sealing. AAD = the envelope's first 8 bytes, so any
// header tampering (type/flags/session/sequence) breaks authentication.
std::vector<uint8_t> LinkEngine::envelopeAad(const LinkEnvelope& env) {
  return {uint8_t(env.type),         env.flags,
          uint8_t(env.sessionId),    uint8_t(env.sessionId >> 8),
          uint8_t(env.sequence),     uint8_t(env.sequence >> 8),
          uint8_t(env.ackBase),      uint8_t(env.ackBase >> 8)};
}

bool LinkEngine::sealPayload(const LinkEnvelope& env,
                             std::vector<uint8_t>& body) {
  if (!cryptoOn_) return true;
  const auto aad = envelopeAad(env);
  const uint8_t stream = usesVoiceSequence(env.type) ? 1 : 0;
  const uint64_t seq =
      CryptoSession::extendSeq(txSeqHi_[stream], env.sequence);
  txSeqHi_[stream] = std::max(txSeqHi_[stream], seq);
  body = crypto_.seal(stream, seq, aad, body);
  return !body.empty();  // empty = no session key: never send
}

void LinkEngine::resetCryptoSequences() {
  // Only ever together with freshly derived session keys: a counter that
  // restarts under a live key would repeat nonces.
  txSeqHi_ = {};
  rxSeqHi_ = {};
  ctrlTxSeq_ = 0;
  sentData_.clear();
}

bool LinkEngine::sealControl(OutFrame& f) {
  if (!cryptoOn_ || f.sealed) return true;
  f.env.sequence = ++ctrlTxSeq_;
  const uint64_t seq =
      CryptoSession::extendSeq(txSeqHi_[2], f.env.sequence);
  txSeqHi_[2] = std::max(txSeqHi_[2], seq);
  const auto tag = crypto_.tagControl(seq, envelopeAad(f.env), f.body);
  if (tag.empty()) return false;
  f.body.insert(f.body.end(), tag.begin(), tag.end());
  f.sealed = true;
  return true;
}

std::optional<LinkEngine::Opened> LinkEngine::openSessionFrame(
    ParsedFrame& f) {
  using R = CryptoSession::OpenResult;
  const bool sealed = (f.env.flags & kFlagEncrypted) != 0;
  const bool payload =
      f.env.type == LinkType::Data || f.env.type == LinkType::VoiceData;
  // A cleartext payload in an encrypted session is a downgrade attempt; an
  // encrypted frame without session crypto is unreadable.
  if (sealed != (cryptoOn_ && payload)) return std::nullopt;
  Opened o;
  if (!cryptoOn_) return o;
  const auto aad = envelopeAad(f.env);
  const size_t stream =
      !payload ? 2 : (usesVoiceSequence(f.env.type) ? 1 : 0);
  const uint64_t seq =
      CryptoSession::extendSeq(rxSeqHi_[stream], f.env.sequence);
  R r;
  bool commit = true;
  if (payload) {
    // The ARQ is about to discard a DATA frame beyond its window. Marking
    // it as seen would make every later copy a replay - a hole that never
    // closes - so such a frame is only authenticated.
    commit = f.env.type != LinkType::Data ||
             (fsm_.state() == FsmState::Connected &&
              arqRx_.inWindow(f.env.sequence));
    std::vector<uint8_t> plain;
    r = crypto_.openFrame(uint8_t(stream), seq, aad, f.body, plain, commit);
    if (r == R::Ok) f.body = std::move(plain);
  } else {
    if (f.body.size() < kControlTagBytes) return std::nullopt;
    const size_t n = f.body.size() - kControlTagBytes;
    const std::span<const uint8_t> all(f.body);
    r = crypto_.checkControl(seq, aad, all.first(n), all.subspan(n));
    f.body.resize(n);
  }
  if (r == R::AuthFail) {
    ++framesFailed_;
    return std::nullopt;
  }
  if (r == R::Replay) {
    // An authentic DATA repeat means our ACK was lost: the sender must be
    // told again, or it retries until it gives the session up. Nothing
    // else may be processed twice.
    if (f.env.type != LinkType::Data) return std::nullopt;
    o.replay = true;
    return o;
  }
  if (commit) rxSeqHi_[stream] = std::max(rxSeqHi_[stream], seq);
  return o;
}
#endif  // SKW_HAVE_CRYPTO

bool LinkEngine::sendBroadcast(std::span<const uint8_t> bytes) {
  if (bytes.empty() || bytes.size() > kBcastMaxBytes) return false;
  const size_t count = (bytes.size() + kBcastMaxPayload - 1) /
                       kBcastMaxPayload;
  for (size_t i = 0; i < count; ++i) {
    BcastDataBody b;
    b.fragIndex = uint8_t(i);
    b.fragCount = uint8_t(count);
    const size_t off = i * kBcastMaxPayload;
    const size_t n = std::min(kBcastMaxPayload, bytes.size() - off);
    b.payload.assign(bytes.begin() + long(off),
                     bytes.begin() + long(off + n));
    // Stamp the SENDER, not a session: two stations broadcasting in the
    // same period used to collapse into one reassembly chain and corrupt
    // each other. The field is unused for connectionless frames, so a
    // receiver that ignores it behaves exactly as before.
    queueControl(LinkType::BcastData, b.pack(), ChirpSig::Calling, 4,
                 int32_t(bcastSenderTag()));
  }
  return true;
}

// 16-bit sender tag for connectionless broadcasts: the low half of the
// callsign hash. Collisions merely merge two chains, which is the old
// behaviour, so a short tag is safe here.
uint16_t LinkEngine::bcastSenderTag() const {
  return uint16_t(callsignHash24(cfg_.policy.ownCall) & 0xFFFF);
}

void LinkEngine::queueControl(LinkType t, std::vector<uint8_t> body,
                              ChirpSig sig, int mode,
                              int32_t sessionIdOverride) {
  OutFrame f;
  f.env.type = t;
  f.env.sessionId = sessionIdOverride >= 0
                        ? uint16_t(sessionIdOverride)
                        : sessionId_;
  f.env.sequence = 0;
  f.env.ackBase = arqRx_.ackBase();
  f.body = std::move(body);
  f.sig = sig;
  f.mode = mode;
  outQueue_.push_back(std::move(f));
}

void LinkEngine::commitSessionCaps(uint16_t caps) {
  sessionCaps_ = caps;
  protoTx_.setZstd((caps & kCapZstd) != 0);
}

// The clean START. Used by the FSM's SendStart and by the fallback after
// the peer refused our RESUME_REQ token - which is why the KEX lives
// here: a fallback START without it is refused by an encrypting peer.
void LinkEngine::queueStart(double now) {
  applyChanMemSeed(remoteCall_, now);
  StartBody s = makeStart(cfg_.policy, lastCallAck_, lastRxQuality_);
  commitSessionCaps(s.caps);
#ifdef SKW_HAVE_CRYPTO
  if (sessionCaps_ & kCapEncryption) {
    if (startKexBlob_.empty()) {
      crypto_.zeroize();
      cryptoOn_ = false;
      if (crypto_.setPsk(cfg_.psk)) {
        if (auto blob = crypto_.makeKexInit(kexCtx())) {
          startKexBlob_ = std::move(*blob);
        }
      }
    }
    s.kexPublic = startKexBlob_;
    if (s.kexPublic.empty()) {
      // Encryption negotiated but unavailable locally (no key, no AES):
      // refuse if it is required, else drop the bit - the session then
      // comes up announced as cleartext, never silently.
      if (cfg_.policy.requireEncryption) {
        refuseUnencrypted(now);
        return;
      }
      commitSessionCaps(uint16_t(sessionCaps_ & ~kCapEncryption));
      s.caps = sessionCaps_;
    }
  }
#endif
  startProposal_ = s.initialMode;
  queueControl(LinkType::Start, s.pack(), hsSig(), hsMode());
}

// requireEncryption: give up this connect before any user data moves.
void LinkEngine::refuseUnencrypted(double now) {
  SKW_WARN("session with %s refused: encryption is required and was not "
           "agreed", remoteCall_.c_str());
  lastRefusal_ = StartNakReason::EncryptionRequired;
  events_.push_back("EVT:CRYPTO REQUIRED");
  fsm_.cmdAbort(now, FsmDiscCause::StartNak);
}

void LinkEngine::adoptResume(uint16_t peerNextSeq,
                             const QualityMeasurement& q) {
  resuming_ = true;
  resumePeerNext_ = peerNextSeq;
  sessionMaxMode_ = resumeCtx_.maxMode;
  // Resume must NOT restore a mode the CURRENT channel cannot carry:
  // sessions that die because conditions collapsed would resume at the
  // stale fast mode, decode nothing, die, and loop forever (observed at
  // floor SNR: 3 resume cycles, 0 bytes in 20 min). Clamp by the quality
  // measured on this very exchange - the AMC re-coordinates upward later
  // if conditions allow. Transient asymmetry between the two ends is
  // fine: frames self-describe their mode and MODE_CHANGE re-coordinates.
  mode_ = std::min<int>(
      resumeCtx_.mode,
      initialModeFromQuality(cfg_.policy.family, q.snrDb, q.selectivity,
                             uint8_t(sessionMaxMode_),
                             (sessionCaps_ & kCapCssTier) != 0));
  cpMode_ = resumeCtx_.cp;
}

void LinkEngine::confirmRxMask(const CarrierMask& m) {
  rxMask_ = m;
  // The peer moves forward through what we sent it: anything older than
  // the confirmed mask is history, anything newer still open.
  auto it = std::find(unconfirmedMasks_.begin(), unconfirmedMasks_.end(), m);
  if (it != unconfirmedMasks_.end()) {
    unconfirmedMasks_.erase(unconfirmedMasks_.begin(), std::next(it));
  }
}

void LinkEngine::queueMaskUpdate(double now) {
  MaskUpdateBody mu;
  mu.epoch = uint8_t(pendingMaskEpoch_);
  std::copy(pendingRxMask_.bits.begin(), pendingRxMask_.bits.begin() + 9,
            mu.mask.begin());
  queueControl(LinkType::MaskUpdate, mu.pack(), sigForMode(mode_),
               std::min(mode_, 8));
  if (std::find(unconfirmedMasks_.begin(), unconfirmedMasks_.end(),
                pendingRxMask_) == unconfirmedMasks_.end()) {
    unconfirmedMasks_.push_back(pendingRxMask_);
    if (unconfirmedMasks_.size() > kMaxUnconfirmedMasks) {
      unconfirmedMasks_.erase(unconfirmedMasks_.begin());
    }
  }
  // Airtime-derived like every other timer: a fixed short interval
  // abandoned the exchange before the MASK_ACK could even ride back
  // behind a data container.
  maskRetryAt_ = now + arqTx_.timeoutSec();
}

// Robust transport ALWAYS: the keepalive is the liveness probe of last
// resort. Riding the fast session mode made a stranded fast-mode session
// totally deaf when the channel collapsed (nothing it sent OR needed to
// hear was decodable), forcing a 120 s idle-death + reconnect instead of
// a demotion. It carries our SNR report, as an ACK does: on a quiet link
// it is the only report the peer gets.
void LinkEngine::queueKeepalive() {
  queueControl(LinkType::Keepalive,
               KeepaliveBody{int8_t(std::clamp(reportSnrDb() * 2.0, -127.0,
                                               127.0))}
                   .pack(),
               mode_ <= 3 ? ChirpSig::Css : ChirpSig::Robust,
               mode_ <= 3 ? mode_ : 4);
}

void LinkEngine::drainFsmActions(double now) {
  while (auto a = fsm_.nextAction()) {
    switch (*a) {
      case FsmAction::SendCall: {
        // Alternate CALL transports when the CSS tier is enabled: OFDM
        // calling first, CSS M0 on the next attempt, and so on - a deep
        // link connects on the CSS attempts, a normal one on the first.
        hsOnCss_ = callOnCssForAttempt(cfg_.policy, callTxCount_);
        // Step DOWN the bandwidth ladder for the later attempts, from the
        // CONFIGURED family (not whatever the previous attempt adopted).
        // The responder scans one family below its own, so a narrower call
        // is still heard - the two halves only work together, which is why
        // this schedule sat unused since step 2.3.
        HandshakePolicy ladder = cfg_.policy;
        ladder.family = configuredFamily_;
        adoptSessionFamily(
            callFamilyForAttempt(ladder, callTxCount_,
                                 fsmConfigFor(cfg_.policy).callAttempts),
            now);
        ++callTxCount_;
        queueControl(LinkType::Call,
                     makeCall(cfg_.policy, remoteCall_).pack(), hsSig(),
                     hsMode());
        break;
      }
      case FsmAction::SendCallAck: {
        auto ack = respondToCall(cfg_.policy, lastCall_, lastRxQuality_);
        if (ack) {
          queueControl(LinkType::CallAck, ack->pack(), hsSig(), hsMode());
        }
        break;
      }
      case FsmAction::SendStart: {
        // The session id rides START's envelope; the responder adopts it
        // and every in-session frame must carry it (onFrame drops the
        // rest - another pair's ACK/DISC on the same channel used to be
        // acted on, since every session ran as id 0). Kept across START
        // retries; a resumed session keeps the id it had.
        if (resumeUsable(now) && resumeCtx_.sessionId != 0) {
          sessionId_ = resumeCtx_.sessionId;
        } else if (sessionId_ == 0) {
          sessionId_ = newSessionId(now);
        }
        if (resumeUsable(now)) {
          // Reconnect within the window: RESUME_REQ rides the START
          // slot; capability set and pipeline continue.
          sentResumeReq_ = true;
          resumeAttempted_ = true;
          commitSessionCaps(resumeCtx_.caps);
          ResumeReqBody rr;
          rr.token = resumeCtx_.token;
          rr.lastRxSeq = arqRx_.ackBase();
          queueControl(LinkType::ResumeReq, rr.pack(), hsSig(), hsMode());
          break;
        }
        sentResumeReq_ = false;
        queueStart(now);
        break;
      }
      case FsmAction::SendStartAck: {
        if (sendResumeAckInstead_) {
          sendResumeAckInstead_ = false;
          ResumeAckBody ra;
          ra.lastRxSeq = arqRx_.ackBase();  // resume path: state kept
          lastResumeAckBody_ = ra.pack();  // kept for a repeated request
          queueControl(LinkType::ResumeAck, lastResumeAckBody_, hsSig(),
                       hsMode());
          break;
        }
        // mode_ and sessionMaxMode_ were fixed in onFrame when START was
        // evaluated.
        StartAckBody sa;
        sa.finalMode = uint8_t(mode_);
        sa.maxMode = uint8_t(sessionMaxMode_);
#ifdef SKW_HAVE_CRYPTO
        sa.kexResponse = std::move(pendingKexResponse_);
        pendingKexResponse_.clear();
#endif
        if (sessionCaps_ & kCapResume) {
          // Mint the resume token here (PROTOCOL.md): both sides hold
          // it; either may initiate the resumed reconnect.
          sa.hasResumeToken = true;
          sa.resumeToken = mintToken(now);
          resumeCtx_.valid = true;
          resumeCtx_.token = sa.resumeToken;
          resumeCtx_.remoteCall = lastCall_.srcCall;
          resumeCtx_.family = cfg_.policy.family;
          resumeCtx_.caps = sessionCaps_;
          resumeCtx_.maxMode = sessionMaxMode_;
          resumeCtx_.freshAt = now;
          resumeCtx_.sessionId = sessionId_;
        }
        lastResumeAckBody_.clear();
        lastStartAckBody_ = sa.pack();  // kept for duplicate-START re-ack
        queueControl(LinkType::StartAck, lastStartAckBody_, hsSig(),
                     hsMode());
        break;
      }
      case FsmAction::SendStartNak:
        queueControl(LinkType::StartNak,
                     StartNakBody{pendingNakReason_}.pack(), hsSig(),
                     hsMode());
        break;
      case FsmAction::SendDisc: {
        // The reason tells the peer whether to keep the resume token: a
        // failure-mode drop (ARQ exhaustion, idle timeout) is resumable,
        // an operator disconnect is not. The FSM has already recorded an
        // idle timeout by the time this action drains.
#ifdef SKW_HAVE_VOICE
        dropSessionVoice(now);
#endif
        DiscReason why = DiscReason::Normal;
        if (faultDisc_) {
          why = DiscReason::RetryExhausted;
        } else if (fsm_.lastDiscCause() == FsmDiscCause::IdleTimeout) {
          why = DiscReason::IdleTimeout;
        }
        queueControl(LinkType::Disc, DiscBody{why}.pack(),
                     mode_ <= 3 ? ChirpSig::Css : ChirpSig::Robust,
                     mode_ <= 3 ? 0 : 4);
        break;
      }
      case FsmAction::SendDiscAck:
        queueControl(LinkType::DiscAck, {},
                     mode_ <= 3 ? ChirpSig::Css : ChirpSig::Robust,
                     mode_ <= 3 ? 0 : 4);
        break;
      case FsmAction::SendKeepalive:
        // The INITIATOR probes a quiet link; the responder answers (see
        // the Keepalive handler), which refreshes both idle clocks. A
        // responder probing as well keyed a CSS keepalive into the
        // initiator's 40 s deep-tier DATA frame - silence to it until the
        // frame decodes. Neither end probes while data is moving.
        if (!isInitiator_ || arqTx_.inFlight() > 0 || !outQueue_.empty() ||
            (lastDataRxAt_ > 0.0 &&
             now - lastDataRxAt_ < fsm_.idleDisconnectSec() / 2.0)) {
          break;
        }
        queueKeepalive();
        break;
      case FsmAction::IndicateConnected: {
        // Per-channel verdicts and per-session requests start fresh: the
        // last session's CP spread estimate, codeword targets, channel
        // character, advisor history, pending NAK and mode request
        // belonged to another channel (or peer).
        spreadEmaMs_ = 0.0;
        haveSpread_ = false;
        cpWantStreak_ = 0;
        cssCw_.target = 2;
        cssCw_.cleanRun = 0;
        robustCw_.restart();
        chanClass_.reset();
        advisor_.reset();
        advisorDue_ = false;
        lastCfoAssistAt_ = 0.0;
        rxFailPending_ = false;
        peerModeRequest_ = -1;
        peerModeAutoSends_ = 0;
        // TX-alignment bootstrap: center both signals in both passbands
        // before data traffic starts. (Since GAP_CLOSURE_PLAN 8.2 every
        // frame acquires within +-55 Hz, so this is filter hygiene, no
        // longer a decode precondition.) The initiator applies the peer's
        // CALL_ACK report in full; the responder uses reciprocity (if I
        // hear you +X high, you hear me X low) on its own measurement.
        // The responder measures the caller's CALL, sent before any
        // correction: by START the caller has already applied our
        // CALL_ACK report, and reciprocity on START under-corrected.
        txShiftHz_ = std::clamp(
            isInitiator_ ? -double(lastCallAck_.cfoHalfHz) * 0.5
                         : callRxCfoHz_,
            -kTxShiftMaxHz, kTxShiftMaxHz);
        harq_.clear();
        peerCfoAt_ = -1.0;
        lastAckTxAt_ = -1.0;
        probeGate_ = ProbeGate();
        maskDet_.emplace(cfg_.policy.family);
        txMask_ = CarrierMask();
        rxMask_ = CarrierMask();
        unconfirmedMasks_.clear();
        pendingMaskEpoch_ = -1;
        applySessionTimers();
        AmcConfig ac;
        ac.family = cfg_.policy.family;
        ac.maxMode = uint8_t(sessionMaxMode_);
        // CAP_CSS_TIER extends the AMC ladder into M0-M3.
        ac.minMode = (sessionCaps_ & kCapCssTier) ? 0 : uint8_t(kFirstMode);
        // Measurement overrides (diagnostic A/B, CONFIGURATION.md).
        if (const char* e = getenv("SKW_AMC_PROMOTE_MARGIN")) {
          ac.promoteMarginDb = ac.promoteMarginRobustDb = atof(e);
        }
        if (const char* e = getenv("SKW_AMC_PROMOTE_MARGIN_HIGH")) {
          ac.promoteMarginHighDb = atof(e);
        }
        if (const char* e = getenv("SKW_AMC_DEMOTE_MARGIN")) {
          ac.demoteMarginDb = ac.demoteMarginRobustDb = atof(e);
        }
        amc_.emplace(ac, uint8_t(mode_), 0.0);
        // Seed with the handshake measurement the initial mode was chosen
        // from (a robust-header frame, so it converged the tracker): the
        // first connected frames are fast-tier ACKs, too short to
        // measure, and an AMC with no sample would otherwise sit at
        // "effective -99 dB" until the first long DATA frame.
        if (lastRxQuality_.snrTrusted) amc_->onLocalSnr(lastRxQuality_.snrDb);
        pendingMode_ = -1;
        queuedMode_.reset();
        queuedCp_.reset();
        sessionUp_ = true;
#ifdef SKW_HAVE_VOICE
        // Broadcast voice is for an idle station. Left open it took the
        // microphone of the session - in cleartext, encrypted or not.
        dropBroadcastVoice();
#endif
        // A token of an earlier session names ARQ state that this one
        // replaces: resuming with it would join two sequence spaces.
        if (!(sessionCaps_ & kCapResume) ||
            resumeCtx_.sessionId != sessionId_) {
          resumeCtx_.valid = false;
        }
#ifdef SKW_HAVE_CRYPTO
        if ((cfg_.policy.caps & kCapEncryption) && !cryptoOn_) {
          // Encryption was asked for here and this session does not have
          // it. The capability bits that decided so are not authenticated.
          SKW_WARN("session with %s is NOT encrypted", remoteCall_.c_str());
          events_.push_back("EVT:CRYPTO CLEARTEXT");
        }
#endif
        lastCwAt_ = now;  // CW ID cadence restarts with the session
#ifdef SKW_HAVE_CRYPTO
        epochRotateAt_ = now;
        pendingEpoch_ = 0;
        keyUpdateSentAt_ = -1.0;
        sealedAtRotate_ = crypto_.framesSealed();
#endif
        if (resuming_) {
          // RESUME: sequence spaces continue - keep both ARQ engines,
          // drop what the peer confirmed, requeue the rest.
          arqTx_.resumeFrom(resumePeerNext_, now);
          updateArqTimeout();
          resumed_ = true;
          resuming_ = false;
          pausedForResume_ = false;
        } else {
          if (pausedForResume_) {
            // Same peer, fresh session: it restarted (or its resume
            // token expired), so re-send from the last message boundary
            // it acknowledged. A DIFFERENT peer must never be handed
            // the old one's queued data.
            if (remoteCall_ == pipelinePeer_) {
              replayPipelineForFreshPeer();
              pausedForResume_ = false;
            } else {
              discardPausedPipeline();
            }
          }
          resumed_ = false;
          const int w = macWindow(mode_);
          // Deep-tier sessions live at ~50% per-frame FER by design:
          // retry exhaustion there is normal operation, not a fault.
          const int retries = mode_ <= 3
                                  ? std::max(cfg_.arqMaxRetries, 20)
                                  : cfg_.arqMaxRetries;
          arqTx_ = ArqTx(w, retries);
          arqRx_ = ArqRx(w);
          // msgEndSeq_ holds ARQ SEQUENCE NUMBERS, so it is only
          // meaningful within one sequence space. A fresh session
          // restarts at 0; leaving stale entries would let the next
          // session's low sequences "pass" them and confirm - and
          // discard the replay copies of - messages that were never
          // acknowledged. Cleared exactly where the space is reset.
          // (The RESUMED branch above deliberately does not reset the
          // ARQ, and equally must not clear this.)
          msgEndSeq_.clear();
          sentData_.clear();
          // Carry the handshake's measured round trip into the fresh
          // ARQ state. Without it the estimator cannot bootstrap: the
          // first data frames time out before any ACK can return, every
          // one becomes a retransmission, and Karn's algorithm refuses
          // to sample an ambiguous round trip - so the timeout stays at
          // the airtime-only floor forever.
          arqTx_.seedRtt(hsRttSec_);
          updateArqTimeout();
        }
        pipelinePeer_ = remoteCall_;
        if (!heldForPeer_.empty()) {
          protoTx_.submit(heldForPeer_, now);
          heldForPeer_.clear();
        }
        break;
      }
      case FsmAction::IndicateDisconnected: {
        // TX alignment is per session: it was a correction toward THIS
        // peer's frequency. Carried into the next session it shifted the
        // next CALL, and both bootstraps then measured an already-shifted
        // frame (the responder under-corrected by the old shift - a
        // 45 Hz mistune left a permanent 22 Hz residual). Every signature
        // now acquires within +-55 Hz, so starting unshifted is safe.
        txShiftHz_ = 0.0;
#ifdef SKW_HAVE_VOICE
        dropSessionVoice(now);
#endif
        // Drop stale DATA, but keep queued control frames: the teardown
        // handshake's own DISC_ACK is queued in this same drain and must
        // still transmit.
        outQueue_.erase(
            std::remove_if(outQueue_.begin(), outQueue_.end(),
                           [](const OutFrame& f) {
                             return f.env.type == LinkType::Data ||
                                    f.env.type == LinkType::Ack;
                           }),
            outQueue_.end());
        // What is left still belongs to this session: it goes out on the
        // session's family (tick() is about to restore the configured one,
        // on which the peer would not hear its DISC_ACK) and under the
        // session's key, which is about to be wiped.
        for (auto& f : outQueue_) {
          if (!f.family) f.family = cfg_.policy.family;
#ifdef SKW_HAVE_CRYPTO
          if (isSessionFrame(f.env.type)) sealControl(f);
#endif
        }
        // A FAILURE-mode drop with a live resume token pauses the whole
        // pipeline (proto queues, ARQ state) for a resumed reconnect; a
        // clean/intentional disconnect ends the session for real.
        const auto cause = fsm_.lastDiscCause();
        const bool clean = !faultDisc_ &&
                           (cause == FsmDiscCause::LocalRequest ||
                            cause == FsmDiscCause::PeerRequest);
        faultDisc_ = false;
#ifdef SKW_HAVE_CRYPTO
        // Session keys are wiped at session end; the PSK lives in cfg_
        // and is re-installed at the next handshake. A crypto state
        // change also invalidates any resume context (SECURITY.md).
        if (cryptoOn_) {
          crypto_.zeroize();
          cryptoOn_ = false;
          pendingEpoch_ = 0;
          resumeCtx_.valid = false;
        }
#endif
        noteDiscard(heldForPeer_.size(), remoteCall_);  // connect failed
        heldForPeer_.clear();
        if (clean) resumeCtx_.valid = false;
        if (cfg_.cwId) cwPending_ = true;  // identify after the session
        if (!sessionUp_ && pausedForResume_) {
          // A connect attempt that never came up says nothing about the
          // session still paused behind it: its data stays, with or
          // without a token to resume by.
        } else if (resumeCtx_.valid && (sessionCaps_ & kCapResume)) {
          pausedForResume_ = true;
          resumeCtx_.mode = mode_;
          resumeCtx_.cp = cpMode_;
          resumeCtx_.freshAt = now;  // window runs from the drop
          resumeCtx_.sessionId = sessionId_;
        } else {
          discardPausedPipeline();
        }
        sessionUp_ = false;
        ackPending_ = false;
        sessionId_ = 0;  // the next fresh session draws a new one
        break;
      }
    }
  }
}

void LinkEngine::pumpData(double now) {
  {
    static const bool pd = getenv("SKW_PUMP_DEBUG") != nullptr;
    if (pd && now - pumpDbgLast_ > 5.0) {
      pumpDbgLast_ = now;
      fprintf(stderr,
              "%s pumpENTRY t=%.0f state=%d gated=%d busy=%d txq=%.2f "
              "failed=%d inflight=%zu/%d backlog=%zu q=%zu ackp=%d "
              "toSec=%.1f why=%d rtt=%.1f\n",
              cfg_.policy.ownCall.c_str(), now, int(fsm_.state()),
              ccaGatedNow_ ? 1 : 0, chanBusy_ ? 1 : 0, txQueueSec_,
              arqTx_.failed() ? 1 : 0, arqTx_.inFlight(),
              macWindow(mode_), protoTx_.backlogBytes(), outQueue_.size(),
              ackPending_ ? 1 : 0, arqTx_.timeoutSec(), ccaReason_,
              arqTx_.srttSec());
    }
  }
  if (fsm_.state() != FsmState::Connected) return;
  // Turn-taking: only the ISS pulls DATA (new or retransmit). The IRS's
  // data waits for TURN_GRANT; its escape hatch is the break request
  // riding its ACKs, not the starvation backstop.
  if (turnSchedActive() && turnRole_ != TurnRole::Iss) return;
  // While the TX gate holds, leave retransmits and new segments in the
  // ARQ/proto layers: frames pulled now would burn their ACK timers
  // sitting in the TX queue behind a busy channel. The anti-starvation
  // clock overrides here too - the emission-side override is useless
  // if the gate never lets a frame be PULLED in the first place
  // (observed: a station busy ACKing the peer's stream never once
  // pulled its own queued message).
  const bool forcePull =
      dataQueuedSince_ >= 0.0 &&
      now - dataQueuedSince_ > dataStarveTimeouts() * arqTx_.timeoutSec();
  if (ccaGatedNow_) {
    if (!forcePull) return;
    // Forced pull fetches exactly ONE airable burst: the emission-side
    // override fires it this same tick. Pulling more would park frames
    // behind the gate with their ACK timers running - each parked
    // frame then burned a retry per timeout cycle until a healthy
    // session tore itself down (observed as session death mid
    // transfer).
    for (const auto& q : outQueue_) {
      if (q.env.type == LinkType::Data) return;
    }
  }
  static const bool arqDbg = getenv("SKW_ARQ_DEBUG") != nullptr;
  // Retransmits first (TX-queue priority), then new segments - and they
  // share the burst container. One retransmit per pump call used to
  // ship alone: at M7-M9 (2-frame containers, window 4) most short
  // containers under two-way churn were a lone retransmit paying a
  // whole preamble (seed 11: 24 of 31). Every retransmit already due
  // is gathered, and a container still short is topped up with new
  // segments while the window allows - it fills the container without
  // keeping more frames unacknowledged, which is what a deeper window
  // did and what stalled churn seed 13 (macWindow).
  // Mid tier only: at M10+ (window 16 against 4-frame containers) the
  // window is not what leaves containers short, and the same fill there
  // cost the coupled churn soak 263 -> 156 KB.
  const bool retxFill = mode_ >= 7 && mode_ <= 9;
  const int slots = retxFill ? std::max(framesPerBurst(mode_), 1) : 1;
  int retxQueued = 0;
  int retxMode = -1;
  while (retxQueued < slots) {
    auto r = arqTx_.nextRetransmit(now);
    if (!r) break;
    if (arqDbg) {
      fprintf(stderr, "%s pumpData retx seq=%u rv=%d\n",
              cfg_.policy.ownCall.c_str(), r->seq, int(r->rv));
    }
    // A copy of this sequence may already be queued (aggressive timeout
    // requeues while the TX queue is still draining): let the queued
    // copy fly instead of stacking duplicates. Charging the retry and
    // re-arming the deadline BEFORE this check is deliberate - a
    // peek-first variant that skipped the charge left the timer armed,
    // blocked pumpData head-of-line on every tick, and starved new
    // segments outright (one-way goodput went to ZERO). The retry
    // budget stays honest via progress-resets in onAck.
    bool dup = false;
    for (const auto& q : outQueue_) {
      if (q.env.type == LinkType::Data && q.env.sequence == r->seq) {
        dup = true;
        break;
      }
    }
    if (dup) {
      if (!retxFill) return;
      continue;
    }
    OutFrame f;
    f.env.type = LinkType::Data;
    f.env.sessionId = sessionId_;
    f.env.sequence = r->seq;
    // Byte-identical to the first copy, whatever has moved since
    // (sentData_). The repeat is flagged outside the codewords.
    if (!stampData(f, r->payload)) return;
    // HARQ AUTO: IR when both peers advertise it - the retransmission
    // steps down to the same-constellation r1/2 mode (M9->M8, M11->M10)
    // and the receiver seeds systematic priors from the failed attempt.
    // Modes without an r1/2 rung (and r1/2 modes) stay put = chase.
    f.mode = harqIr() ? irStepDownMode(mode_) : mode_;
    f.sig = sigForMode(f.mode);
    f.retx = true;
    retxMode = f.mode;
    outQueue_.push_back(std::move(f));
    ++retxQueued;
  }
  // New segments only join a container of the SAME mode: an IR
  // step-down retransmit (M9 -> M8) airs on its own rung.
  if (retxQueued > 0 && (!retxFill || retxMode != mode_)) return;
  static const bool pumpDbg = getenv("SKW_PUMP_DEBUG") != nullptr;
  // Handover drain (turn-taking): retransmits above still flow, but no
  // NEW segment is pulled - the window empties so the turn changes hands
  // with nothing outstanding.
  if (turnSchedActive() && turnDrainSince_ >= 0.0) return;
  for (int k = retxQueued; k < framesPerBurst(mode_); ++k) {
    if (!arqTx_.canSend()) {
      if (pumpDbg) {
        fprintf(stderr, "%s pump t=%.0f BLOCKED canSend inflight=%zu\n",
                cfg_.policy.ownCall.c_str(), now, arqTx_.inFlight());
      }
      return;
    }
    auto seg = protoTx_.nextSegment(dataBudget_, now);
    if (!seg) {
      if (pumpDbg) {
        fprintf(stderr,
                "%s pump t=%.0f NOSEG budget=%zu backlog=%zu idle=%d\n",
                cfg_.policy.ownCall.c_str(), now, dataBudget_,
                protoTx_.backlogBytes(), protoTx_.idle() ? 1 : 0);
      }
      return;
    }
    std::vector<uint8_t> stored;
    stored.reserve(1 + seg->bytes.size());
    stored.push_back(seg->flags);
    stored.insert(stored.end(), seg->bytes.begin(), seg->bytes.end());
    const std::vector<uint8_t> first = stored;
    auto seq = arqTx_.send(std::move(stored), now);
    if (!seq) return;
    // Last fragment of a message: remember where it ends so the replay
    // copy can be released once the peer has acknowledged that far.
    if (!(seg->flags & kFlagMoreFragments)) msgEndSeq_.push_back(*seq);
    static const bool protoDbg = getenv("SKW_PROTO_DEBUG") != nullptr;
      if (protoDbg) {
      fprintf(stderr, "%s txDATA seq=%u flags=%02x len=%zu mode=%d\n",
              cfg_.policy.ownCall.c_str(), *seq, seg->flags,
              seg->bytes.size(), mode_);
    }
    OutFrame f;
    f.env.type = LinkType::Data;
    f.env.sessionId = sessionId_;
    f.env.sequence = *seq;
    // Forget what the window has left behind; whatever a wrapped counter
    // left under this very sequence is another frame.
    if (auto oldest = arqTx_.oldestInFlight()) {
      std::erase_if(sentData_, [&](const auto& e) {
        return seqDiff(e.first, *oldest) < 0;
      });
    }
    sentData_.erase(*seq);
    if (!stampData(f, first)) return;  // no key: never send
    f.sig = sigForMode(mode_);
    f.mode = mode_;
    outQueue_.push_back(std::move(f));
  }
}

// ARQ payloads are stored as [flags byte][wire segment], so every copy
// carries the flags the segment was cut with.
bool LinkEngine::stampData(OutFrame& f, std::span<const uint8_t> stored) {
  uint16_t epoch = 0;
#ifdef SKW_HAVE_CRYPTO
  if (cryptoOn_) epoch = crypto_.epoch();
#endif
  auto it = sentData_.find(f.env.sequence);
  if (it == sentData_.end() || it->second.epoch != epoch) {
    f.env.flags = stored.empty() ? 0 : stored[0];
    f.env.ackBase = arqRx_.ackBase();
    DataBody d;
    if (!stored.empty()) d.payload.assign(stored.begin() + 1, stored.end());
    f.body = d.pack();
#ifdef SKW_HAVE_CRYPTO
    if (cryptoOn_) {
      // Sealed once per epoch: a new key is a new nonce space.
      f.env.flags |= kFlagEncrypted;
      if (!sealPayload(f.env, f.body)) return false;
    }
#endif
    sentData_[f.env.sequence] = {epoch, f.env.ackBase, f.env.flags, f.body};
    return true;
  }
  f.env.flags = it->second.flags;
  f.env.ackBase = it->second.ackBase;
  f.body = it->second.body;
  return true;
}

AckBody LinkEngine::makeAckBody() const {
  return arqRx_.makeAck(
      int8_t(std::clamp(reportSnrDb() * 2.0, -127.0, 127.0)), ackRxFlags(),
      int8_t(std::clamp(reportCfoHz() / 0.5, -127.0, 127.0)));
}

LinkEngine::OutFrame LinkEngine::makeAckFrame() {
  OutFrame f;
  f.env.type = LinkType::Ack;
  f.env.sessionId = sessionId_;
  f.env.sequence = 0;
  f.env.ackBase = arqRx_.ackBase();
  f.body = makeAckBody().pack();
  // Feedback at least as robust as forward traffic (M4 for M4-M6;
  // CSS sessions ACK at the session's own CSS mode).
  f.sig = feedbackSig();
  f.mode = feedbackMode();
  return f;
}

bool LinkEngine::burstEndsWindow() const {
  // Mirrors ccaDataGated(): a full window always takes a listen turn,
  // even with retransmissions already queued behind this burst (after a
  // demotion shrinks the window below what is in flight, every burst
  // ends one). Otherwise the sender stops only when it runs dry.
  if (!arqTx_.canSend()) return true;
  for (const auto& q : outQueue_) {
    if (q.env.type == LinkType::Data) return false;  // more data follows
  }
  return protoTx_.backlogBytes() == 0;
}

std::vector<cfloat> LinkEngine::buildBurst(const OutFrame& f, bool poll) {
  const auto raw = packFrame(f.env, f.body);
  const uint8_t seqLow =
      uint8_t(f.phySeqLow >= 0 ? f.phySeqLow : f.env.sequence & 0xFF);
  return buildPhyBurst(raw, f.sig, f.mode, uint8_t(f.env.type), seqLow, poll,
                       f.retx, f.family);
}

std::vector<cfloat> LinkEngine::buildPhyBurst(std::span<const uint8_t> payload,
                                              ChirpSig sig, int mode,
                                              uint8_t frameType,
                                              uint8_t seqLow, bool poll,
                                              bool retx,
                                              std::optional<Family> family) {
  TxFrameParams tp;
  tp.poll = poll;
  tp.retx = retx;
  tp.family = family.value_or(cfg_.policy.family);
  tp.sig = sig;
  tp.mode = mode;
  // Waveform consistency guard: the mode decides the waveform, and the
  // preamble signature must match it - a mismatch produces a frame no
  // receiver can decode.
  if (kModes[size_t(tp.mode)].waveform == Waveform::Css) {
    tp.sig = ChirpSig::Css;
  } else if (tp.sig == ChirpSig::Css) {
    tp.sig = tp.mode <= 7 ? ChirpSig::Robust : ChirpSig::Fast;
  }
  tp.frameType = frameType;
  tp.seqLow = seqLow;
  tp.cpMode = cpMode_;
  tp.payload = payload;
  // Spread modes (M4-M7) skip masking: spreading already averages over
  // interference (LINK_ADAPTATION.md). Shared predicate with the receiver.
  if (modeUsesCarrierMask(mode) &&
      txMask_.maskedCount(tp.family) > 0) {
    tp.mask = &txMask_;
  }
  auto burst = buildFrameBaseband(tp);
  applyTxShift(burst);
  return burst;
}

void LinkEngine::applyTxShift(std::vector<cfloat>& burst) const {
  if (std::abs(txShiftHz_) < 1e-3) return;
  for (size_t i = 0; i < burst.size(); ++i) {
    const double ph = 2.0 * M_PI * txShiftHz_ * double(i) / kFsBaseband;
    burst[i] *= cfloat(float(std::cos(ph)), float(std::sin(ph)));
  }
}

void LinkEngine::updateArqTimeout() {
  // ACK timeout from real airtimes AT THE CURRENT MODE. Computing this
  // only at connect was a live bug: after demoting to a robust mode the
  // round trip exceeded the fast-mode timeout, MODE_CHANGE retry cycles
  // outran their own MODE_ACKs, and the committed modes diverged until
  // the session died.
  // Segment budget first: exact codeword fill for the on-air shape a
  // full data burst takes at this mode (solo frame, or an F-entry burst
  // container when aggregation applies).
  arqTx_.setWindow(macWindow(mode_));  // profile follows the mode
  const int fpb = framesPerBurst(mode_);
  // Codeword target: the top rungs (M13+) fill the 4095-byte PHY cap -
  // per-burst preamble/sync/header overhead is what caps VHF-FM
  // throughput, so bursts must be as long as the wire allows.
  // CSS frames carry 2 codewords (~66 B): the chirp preamble + sync +
  // duplicated header dominate a 1-codeword frame's airtime, and the
  // deep tier was delivering ~1 B/s of goodput on 25 B frames.
  // At the deep tier the chirp preamble + sync + duplicated header cost
  // tens of seconds REGARDLESS of payload, so goodput is decided almost
  // entirely by how many bytes ride behind one preamble. 2 codewords
  // measured 0.97 B/s at M1 - 7% of that mode's net rate.
  //
  // The reason it is not simply larger is fade exposure: a 4x longer
  // frame is 4x more likely to meet a fade it cannot survive, and a
  // deep-tier retransmission is enormously expensive. That trade depends
  // on the CHANNEL, which is exactly what the classifier measures - so
  // ask it instead of guessing a constant that must be wrong on one side
  // or the other.
  // The ROBUST TIER (M4-M7) faces the same trade for the same reason and
  // gets the same adaptive answer (constants.hpp kRobustCw*): its
  // preamble + ZC sync + header cost fixed seconds while one codeword
  // carries ~120 bytes, so a 1-codeword frame spends 49-85% of its
  // airtime on overhead and measured 17-24 B/s of goodput against 26-51
  // at 8 codewords. Grown on clean deliveries and halved on loss, so the
  // fade exposure of a longer frame is answered by the channel rather
  // than by a constant.
  const bool robustTier = mode_ >= kFirstMode && mode_ <= 7;
  int cwTarget = (mode_ >= 13 && activeBand() == Band::VhfFm)
                     ? 6 * fpb
                     : (mode_ <= 3 ? cssCw_.target
                        : robustTier ? robustCw_.target
                                     : 2) *
                           fpb;
  const size_t seal = sealBytes();
  dataBudget_ = dataPayloadBudget(mode_, fpb, cwTarget, seal);
  if (robustTier) {
    // Airtime bound: a frame is the unit of retransmission, of the ARQ
    // timer and of a turn's minimum hold, none of which the goodput
    // sweep can see. Shrink the target until the frame fits.
    auto frameAir = [&](size_t budget) {
      TxFrameParams probe;
      probe.family = cfg_.policy.family;
      probe.sig = sigForMode(mode_);
      probe.mode = mode_;
      probe.cpMode = cpMode_;
      std::vector<uint8_t> shape(static_cast<size_t>(fpb) *
                                 (budget + dataFrameOverhead(fpb, seal)));
      probe.payload = shape;
      return frameAirtimeSec(probe);
    };
    static const double kAirCap = [] {
      const char* e = getenv("SKW_ROBUST_AIR_CAP");  // diagnostic A/B
      return e ? atof(e) : kRobustFrameAirCapSec;
    }();
    while (cwTarget > fpb * kRobustCwMin && frameAir(dataBudget_) > kAirCap) {
      cwTarget = std::max(fpb * kRobustCwMin, cwTarget / 2);
      dataBudget_ = dataPayloadBudget(mode_, fpb, cwTarget, seal);
    }
  }
  std::vector<uint8_t> seg(
      static_cast<size_t>(fpb) * (dataBudget_ + dataFrameOverhead(fpb, seal)));
  TxFrameParams tp;
  tp.family = cfg_.policy.family;
  tp.sig = sigForMode(mode_);
  tp.mode = mode_;
  tp.cpMode = cpMode_;
  tp.payload = seg;
  std::vector<uint8_t> ackSized(kAckBodyBytes + kFrameOverhead +
                                controlTagBytes());
  TxFrameParams ta = tp;
  ta.payload = ackSized;
  // ACK transport (feedbackMode): session CSS mode below M4, M4 for the
  // OFDM robust tier, the session mode above.
  ta.mode = feedbackMode();
  ta.sig = sigForMode(ta.mode);
  // Batched-ACK modes wait up to a 4-burst batch before feedback. Under
  // turn-taking the IRS answers only the POLL burst that closes a window,
  // so the first frame's ACK comes back a whole window later: a one-burst
  // open-loop timeout fired mid-window and requeued every frame in flight
  // (MID floor soak 84 -> 31 KB over six seeds with the poll bit alone).
  const int windowBursts =
      std::max(1, (macWindow(mode_) + std::max(fpb, 1) - 1) / std::max(fpb, 1));
  const double batch = (activeBand() == Band::VhfFm && mode_ >= 13)
                           ? 4.0
                           : double(windowBursts);
  const double dataAir = frameAirtimeSec(tp);
  dataFrameAirSec_ = dataAir;
  applySealCap();
  ackAirSec_ = frameAirtimeSec(ta);
  arqTx_.setTimeout(batch * dataAir + ackAirSec_ + 3.0);

  // --- ONE airtime scale for every half-duplex handoff constant -------
  //
  // The MAC's wall-clock constants (post-TX listen window, fairness
  // yield, post-clear backoffs, control busy-hold cap) were all tuned
  // against OFDM bursts of a couple of seconds. A deep-tier CSS frame
  // runs 35-55 s, so at M0-M3 every one of them is effectively zero:
  // a 30 s control hold EXPIRES INSIDE the peer's single burst and then
  // keys straight over it, the 0.25-0.75 s fairness yield is noise, and
  // the "peer sent data recently" window is shorter than one frame so
  // fairness never engages at all. Measured consequence: 0.83 B/s at M1
  // against 32 B/s theoretical net, the channel consumed by control
  // exchanges keying each side deaf across the other's replies.
  //
  // The reference is the SAME FAMILY's slowest OFDM mode (M4), computed
  // here rather than hard-coded, because families differ by an order of
  // magnitude in airtime. Every OFDM mode is at or faster than that
  // reference, so it clamps to 1.0 and HF behaviour is bit-for-bit
  // unchanged; only the CSS tier scales.
  TxFrameParams ref = tp;
  ref.mode = 4;
  ref.sig = sigForMode(4);
  const double refAir = frameAirtimeSec(ref);
  airScale_ = refAir > 0.0
                  ? std::clamp(dataAir / refAir, 1.0, kAirtimeScaleMax)
                  : 1.0;
  // The flush must NOT fire between back-to-back containers of a
  // healthy stream - only when the sender actually went quiet.
  ackFlushSec_ = std::max(0.4, 1.6 * dataAir);
}

void LinkEngine::applyMode(int mode, CpMode cp, double now) {
  if (modeReqAt_ >= 0.0 && mode != mode_) {
    static const bool mcDbg = getenv("SKW_MODE_DEBUG") != nullptr;
    if (mcDbg) {
      fprintf(stderr, "%s MCLAT t=%.1f M%d->M%d commit=%.1f s (%s)\n",
              cfg_.policy.ownCall.c_str(), now, modeReqFrom_, mode,
              now - modeReqAt_, mode > modeReqFrom_ ? "up" : "down");
    }
    modeReqAt_ = -1.0;
  }
  // Entering the deep tier restarts frame-length adaptation at the
  // fade-safe minimum. Without this a session that had grown to 16
  // codewords on a good channel, climbed out to OFDM, and later demoted
  // back would resume at 16 against a channel that is now, by
  // definition, worse - a large frame is exactly the wrong opening bid
  // there.
  const bool wasCss = mode_ <= 3;
  const bool nowCss = mode <= 3;
  if (nowCss && !wasCss) cssCw_.restart();
  // Entering the robust tier from anywhere else: a frame length learned
  // at another tier says nothing here, and a demotion into M4-M7 means
  // the channel just got worse - start short and re-earn the length.
  const bool wasRobust = mode_ >= kFirstMode && mode_ <= 7;
  const bool nowRobust = mode >= kFirstMode && mode <= 7;
  if (nowRobust && !wasRobust) robustCw_.restart();
  mode_ = mode;
  cpMode_ = cp;
  // NOTE: queued DATA frames keep the mode they were built for. Re-
  // labelling them to the new mode was tried (2026-09-05) and regressed
  // the M3 fading ramp 0.84 -> 0.61: a frame's payload is sized to its
  // mode's exact codeword budget and burst geometry, and the ramp
  // changes mode constantly.
  // Deep-tier sessions survive routine multi-minute decode droughts
  // (only a DECODED frame refreshes the idle clock at ~50% frame FER);
  // OFDM sessions keep the tight 120 s hang detection.
  applySessionTimers();
  updateArqTimeout();
  if (amc_) amc_->onModeApplied(uint8_t(mode), now);
  // A responder's pin request is satisfied once the mode it asked for is
  // committed; leaving it set would re-ask on every ACK forever.
  if (!isInitiator_ && peerModeRequest_ >= 0 &&
      peerModeRequest_ != int(kRxModeAuto) && peerModeRequest_ == mode) {
    peerModeRequest_ = -1;
  }
}

// Tracking: each report moves the shift by -reported/2 (loop gain 0.5, so
// the two stations' loops, which see each other's corrections, converge
// without overshoot). Each station converges to the FULL offset of its
// own path. The former <=2 Hz-per-report slew made a 40 Hz retune take
// ~180 s to re-align, and the +-30 Hz clamp left a 45 Hz mistune with a
// permanent 15 Hz residual (GAP_CLOSURE_PLAN.md R3).
void LinkEngine::onCfoReport(double reportedHz) {
  txShiftHz_ =
      std::clamp(txShiftHz_ - reportedHz / 2.0, -kTxShiftMaxHz, kTxShiftMaxHz);
}

// Idle-disconnect and keepalive timers for the committed mode. A keepalive
// rides the robust transport (CSS on a CSS session): ~4.4 s of air on
// WIDE, ~20 s on NARROW, so every 20 s from both ends kept an idle WIDE
// channel ~40% busy. The interval is a third of the idle timeout (three
// chances before the peer gives up), at least three keepalive airtimes,
// and at most half the idle timeout (PROTOCOL.md).
void LinkEngine::applySessionTimers() {
  const bool css = kModes[size_t(mode_)].waveform == Waveform::Css;
  const double idle = css ? deepIdleSec_ : 120.0;
  fsm_.setIdleDisconnectSec(idle);
  // The longer of the keepalive itself and a full DATA frame at the
  // committed mode: a station receiving a 40 s deep-tier frame has heard
  // nothing for that long and must not read it as a quiet link.
  TxFrameParams ka;
  ka.family = cfg_.policy.family;
  ka.sig = mode_ <= 3 ? ChirpSig::Css : ChirpSig::Robust;
  ka.mode = mode_ <= 3 ? mode_ : 4;
  const std::vector<uint8_t> kaShape(kEnvelopeBytes + 8 +
                                     controlTagBytes());  // geometry: size only
  ka.payload = kaShape;
  TxFrameParams data;
  data.family = cfg_.policy.family;
  data.sig = sigForMode(mode_);
  data.mode = mode_;
  data.cpMode = cpMode_;
  const std::vector<uint8_t> dataShape(dataPayloadBudget(mode_, 1, 2) +
                                       dataFrameOverhead(1, sealBytes()));
  data.payload = dataShape;
  const double air = std::max(frameAirtimeSec(ka), frameAirtimeSec(data));
  fsm_.setKeepaliveSec(std::min(std::max(idle / 3.0, 3.0 * air), idle / 2.0));
}

void LinkEngine::requestModeChange(int target, CpMode cp, double now) {
  if (pendingMode_ >= 0 || (target == mode_ && cp == cpMode_)) return;
  // Commit latency instrumentation: a promotion is not worth anything
  // until the new mode is actually carrying data, and the ladder climbs
  // one rung per commit (LINK_ADAPTATION.md).
  modeReqAt_ = now;
  modeReqFrom_ = mode_;
  pendingMode_ = target;
  pendingCp_ = cp;
  ++modeEpoch_;
  modeChangeTries_ = 0;
  // DEMOTIONS ride the ROBUST transport (CSS mode for CSS-committed
  // sessions): riding min(target, mode_) deadlocked - a fast-mode
  // session whose channel collapsed below the fast floor could neither
  // send nor decode the very exchange that demotes it. PROMOTIONS ride
  // the TARGET mode (OFDM to OFDM): the AMC has already judged it
  // viable with margin, and a header-only frame that cannot cross at the
  // target says the data could not either - the missing MODE_ACK then
  // correctly holds the promotion (until MODE_ACK, or until the second
  // announcement, which rides the mode we are leaving, also goes
  // unanswered: see the retry in tick()). Riding the current
  // mode made every NARROW M7 -> M8 step two robust 20.7 s frames, and
  // the ST2 NARROW floor spent more airtime on mode control than DATA.
  const int txMode = modeChangeTxMode(mode_, target);
  queueControl(LinkType::ModeChange,
               ModeChangeBody{uint8_t(target), uint8_t(cp), modeEpoch_}
                   .pack(),
               sigForMode(txMode), txMode);
  // APPLY AT ANNOUNCE. The old scheme applied here only on MODE_ACK
  // while the responder applied on receipt, so a lost MODE_ACK left the
  // two ends one rung apart for the whole retry window (measured as
  // A at M7 against B at M6 through ~100 s of fading, with the
  // responder's feedback riding the wrong transport the whole time).
  // Now both ends move at the same event: we at the announcement, the
  // responder at the announcement OR at the first DATA frame it decodes
  // at the new mode - its PHY header states the mode, and the only
  // other legitimate reason a session DATA frame rides a mode other
  // than the committed one is an HARQ-IR step-down, which is a known
  // function of the committed mode (see the DATA handler). MODE_ACK
  // becomes a confirmation, not a gate.
  modeChangeFrom_ = mode_;
  // DEMOTIONS ONLY. A promotion rides a healthy channel by definition
  // and its MODE_ACK arrives; applying it at announce made the initiator
  // run ahead of the responder for one announcement's propagation - the
  // responder's ARQ window and ACK batching still at the old mode while
  // M14 containers arrived - measured as a one-time ~1 s transient that
  // took the VHF sustained gate from 25.5 to 24.0 kbps. The split this
  // exists to fix is the demotion under fading whose MODE_ACK is lost.
  //
  // Upward at the HF robust tier this was tried and MEASURED AND
  // REJECTED. The commit latency
  // of a promotion is the ladder's climb rate, since it takes one commit
  // per rung, and MCLAT (SKW_MODE_DEBUG, M3 ramp) put it at a median of
  // 17-23 s from M4-M7 against 5-12 s from M8+ - the robust tier's own
  // round trip, spent at the rung the AMC has already judged too slow.
  // Applying at announce takes it to 0.0 s, as demotions already are.
  // But it ANTI-SYNERGISES with robust-tier frame growth
  // (constants.hpp kRobustCw*), churn seeds 11 / 12:
  //                          growth off        growth on
  //   promote on ACK       32,336 / 65,662  37,006 / 73,028  <- default
  //   promote at announce  37,255 / 67,942  33,361 / 65,662
  // Either lever alone pays ~+14%; together they cancel. Both buy the
  // same thing - more payload per unit of robust-tier airtime - by
  // opposite means, one by lengthening the frames while the link is
  // there, the other by leaving sooner, and leaving sooner denies the
  // frame growth the clean deliveries it needs. Frame growth wins the
  // pair (seed 12 by 7%), so the ladder keeps waiting for MODE_ACK.
  if (getenv("SKW_MODE_DEBUG")) {
    fprintf(stderr, "%s ANNOUNCE t=%.1f M%d->M%d epoch=%u tx@M%d\n",
            cfg_.policy.ownCall.c_str(), now, mode_, target,
            unsigned(modeEpoch_), txMode);
  }
  if (target < mode_) applyMode(target, cp, now);
  // Arm the confirmation deadline from the NEW mode's timeout: a
  // demotion into the CSS tier armed it from the old fast-mode timeout
  // (~10 s) and re-announced inside its own first 30 s burst - measured
  // as 6 MODE_CHANGE bursts for one pin, each a robust-M4 frame ahead
  // of data, and deep-tier throughput at 11% of net against a 15% gate.
  modeChangeDeadline_ = now + arqTx_.timeoutSec();
}

void LinkEngine::operatorModeChange(std::optional<int> mode,
                                    std::optional<CpMode> cp, double now) {
  if (pendingMode_ >= 0) {
    if (mode) queuedMode_ = mode;
    if (cp) queuedCp_ = cp;
    return;  // tick() sends it once the exchange in flight is settled
  }
  requestModeChange(mode.value_or(mode_), cp.value_or(cpMode_), now);
}

bool LinkEngine::pinMode(int mode, double now) {
  if (fsm_.state() != FsmState::Connected || !amc_) return false;
  const int lowest = (sessionCaps_ & kCapCssTier) ? 0 : kFirstMode;
  // Never above the session cap: the lower of the two stations' max_mode.
  if (mode < lowest || mode > sessionMaxMode_ || mode >= kNumModes) {
    return false;
  }

  if (!isInitiator_) {
    // Ask, do not act: a responder that drove MODE_CHANGE itself would
    // be a second controller on the air. The request rides the next
    // ACK; amc_->pinned() turns true when the initiator commits the
    // MODE_CHANGE, so the operator sees the real state, not the wish.
    peerModeRequest_ = mode;
    // Feedback carries the request, so make sure some feedback is due -
    // on an otherwise idle link nothing would ever ask.
    ackPending_ = true;
    return true;
  }
  amc_->pin(uint8_t(mode), now);
  operatorModeChange(mode, std::nullopt, now);
  return true;
}

void LinkEngine::unpinMode() {
  if (!isInitiator_ && fsm_.state() == FsmState::Connected) {
    peerModeRequest_ = int(kRxModeAuto);   // ask the initiator to free it
    peerModeAutoSends_ = 0;
    ackPending_ = true;
    return;
  }
  if (amc_) amc_->unpin();
  queuedMode_.reset();
}

bool LinkEngine::modePinned() const { return amc_ && amc_->pinned(); }

// --- channel memory (3.5) ----------------------------------------------------

std::optional<ChanMemKey> LinkEngine::chanMemKey(
    const std::string& peer) const {
  if (!cfg_.chanMem || peer.empty() || cfg_.policy.ownCall.empty()) {
    return std::nullopt;
  }
  ChanMemKey k;
  k.localHash = callsignHash24(cfg_.policy.ownCall);
  k.remoteHash = callsignHash24(peer);
  k.freqBucketKhz = cfg_.freqBucketKhz;
  k.family = uint8_t(cfg_.policy.family);
  return k;
}

// Install the stored recommendation into the handshake policy. Called
// immediately before a handshake decision so the store's verdict clamps
// the quality-derived proposal on whichever side is deciding.
void LinkEngine::applyChanMemSeed(const std::string& peer, double now) {
  cfg_.policy.chanMemMode.reset();
  auto key = chanMemKey(peer);
  if (!key) return;
  cfg_.policy.chanMemMode =
      cfg_.chanMem->recommend(*key, now, cfg_.policy.maxMode);
}

// Fold what this session actually achieved back into the store. Recorded
// on teardown rather than continuously: mid-session samples during a
// handshake or a collapse would bias the EMA toward transients.
void LinkEngine::recordChanMem(double now) {
  auto key = chanMemKey(remoteCall_);
  if (!key) return;
  ChanMemStats s;
  s.stableMode = uint8_t(std::clamp(mode_, 0, 255));
  s.retryRatio = retryRatio();
  cfg_.chanMem->record(*key, s, now);
}

std::optional<std::vector<cfloat>> LinkEngine::tick(double now) {
  lastNow_ = now;
  // Session-end edge: the store learns from completed sessions only.
  // A call ladder that exhausted without connecting also hands the radio
  // back on the configured family.
  // (Not on the tick a session ends: the edge below records channel
  // memory first, keyed by the family the session actually ran on.)
  if (fsm_.state() == FsmState::Idle && !wasConnected_ &&
      cfg_.policy.family != configuredFamily_) {
    cfg_.policy.family = configuredFamily_;
  }
  const bool connectedNow = fsm_.state() == FsmState::Connected;
  if (!wasConnected_ && connectedNow) {
    // Turn-taking initial roles (PROTOCOL.md): the connect initiator is
    // the first ISS - it placed the call, so it is the end presumed to
    // have traffic. On resume the same rule applies to the resumed
    // connect, which naturally hands the first turn to whichever end
    // had reason to re-establish the link.
    turnRole_ = isInitiator_ ? TurnRole::Iss : TurnRole::Irs;
    roleSince_ = now;
    turnEpoch_ = 0;
    peerGrantEpoch_ = -1;
    breakReqPending_ = false;
    breakSentAt_ = -1.0;
    grantAwaitingData_ = false;
    arqTx_.setSuspended(turnSchedActive() && turnRole_ == TurnRole::Irs,
                        now);
  }
  if (wasConnected_ && !connectedNow) {
    recordChanMem(now);
    // A session that adopted a narrower family by answering a narrower
    // CALL hands the radio back on the operator's configured family - once
    // it is over: the DISC, and the answer to a peer already calling
    // again, still belong on the session's (else restored above, at Idle).
    if (fsm_.state() == FsmState::Idle) {
      cfg_.policy.family = configuredFamily_;
    }
    // Turn-taking state must not outlive the session (a paused-for-
    // resume pipeline still needs working ARQ timers next connect).
    arqTx_.setSuspended(false, now);
    grantAwaitingData_ = false;
    breakReqPending_ = false;
  }
  wasConnected_ = connectedNow;
  ccaGatedNow_ = ccaDataGated(now);  // one state advance per tick
  // Anti-starvation clock: measures how long DATA has been waiting to
  // AIR, resetting only when a data frame is actually emitted. The old
  // version measured continuous gate-hold time and reset on every
  // momentary clear tick - which control traffic then consumed - so a
  // queued container once sat 234 s without the backstop ever firing.
  const bool dataWaiting = arqTx_.peekRetransmit().has_value() ||
                           !protoTx_.idle() || hasQueuedData();
  if (dataWaiting) {
    if (dataQueuedSince_ < 0.0) dataQueuedSince_ = now;
  } else {
    dataQueuedSince_ = -1.0;
  }
  if (!chanBusy_ && ctrlWaitStart_ >= 0.0 &&
      now - ctrlWaitStart_ >= 0.0) {
    // Channel cleared while control was holding: the hold ends now;
    // the frame flies on this tick's emission pass.
    ctrlWaitStart_ = -1.0;
  }
  arqTx_.setExtraDelay(txQueueSec_);
  confirmDeliveredMessages();
  fsm_.tick(now);
  drainFsmActions(now);
  arqTx_.tick(now);
  // DEEP-TIER FRAME LENGTH. The chirp preamble + sync + duplicated
  // header cost tens of seconds regardless of payload, so goodput at the
  // CSS tier is decided almost entirely by how many bytes ride behind
  // one preamble - 2 codewords measured 0.97 B/s at M1, 7% of net. It is
  // not simply larger because a longer frame is proportionally more
  // likely to meet a fade it cannot survive, and a deep-tier
  // retransmission is enormously expensive.
  //
  // That trade is a property of the channel, so it is MEASURED rather
  // than modelled: grow after consecutive clean deliveries, halve on any
  // loss. The channel classifier cannot serve here - it needs a dozen
  // frames, which at deep-tier airtimes is many minutes.
  const int nto = arqTx_.takeTimeouts();
  if (nto > 0) {
    CwTarget* cw = mode_ <= 3 ? &cssCw_ : mode_ <= 7 ? &robustCw_ : nullptr;
    if (cw && cw->shrink()) updateArqTimeout();
  }
  if (nto > 0 && amc_) {
    // Unacknowledged bursts are failure evidence for adaptation: a mode
    // whose bursts never arrive must demote even though the receiver,
    // having heard nothing, reports nothing.
    //
    // But an ACK timeout does NOT prove the burst was lost. It equally
    // means the ACK was lost, or that the timeout was simply shorter
    // than the round trip. Charging up to EIGHT synthetic failures per
    // timeout swamped the AMC's 16-frame window - two timeouts filled
    // it outright and forced a demotion regardless of the channel.
    // That closed a doom loop: a stalled MAC looked like a collapsing
    // channel, AMC demoted, the deeper tier stalled harder. Measured in
    // the floor soak: a link whose peer was decoding fine (and had ACKed
    // 20 s earlier) demoted from the robust tier all the way into CSS,
    // where a window of 1 and 35-55 s frames made recovery impossible.
    //
    // So: the original weighting (2 x min(nto,4)) stands. HISTORY: a
    // progress-gated lighter charge was re-landed on the isolated
    // harness to break the floor doom loop (reverse-path ACK loss
    // charging the AMC into CSS), but it MEASURABLY regressed the M3
    // ramp gate (amc/genie ratio 0.74 vs 0.75, +1 drop) and gave no
    // floor benefit - floor is decode-latency-bound, not demotion-bound
    // (STATUS showed it sitting at CSS with the channel able to carry
    // M4, i.e. the frames were slow, not mis-moded). So the ROADMAP's
    // original caution holds: these charges are the only demotion
    // evidence a sender gets when the receiver, hearing nothing, reports
    // nothing, and weakening them costs AMC tracking. Reverted.
    for (int i = 0; i < std::min(nto, 4) * 2; ++i) {
      amc_->onFrameResult(false, false, now);
    }
  }
  if (arqTx_.failed() && fsm_.state() == FsmState::Connected) {
    faultDisc_ = true;  // dead link, not operator intent: resumable
    fsm_.cmdDisconnect(now, FsmDiscCause::LinkLost);
    drainFsmActions(now);
  }
  // Mode-change retry / expiry, then AMC evaluation.
  if (fsm_.state() == FsmState::Connected) {
    if (pendingMode_ >= 0 && now >= modeChangeDeadline_) {
      // One re-announcement, then stop: the responder applies on
      // receipt, so MODE_ACK is confirmation, and every retry is
      // robust-tier airtime taken from data.
      if (++modeChangeTries_ >= 2) {
        // CONVERGE rather than strand the link. The responder applies a
        // MODE_CHANGE on RECEIPT, so after the announcements it has
        // almost certainly moved; giving up here without moving made a
        // lost MODE_ACK split the two ends permanently (observed in the
        // floor soak as A on M4 against B on M1). Adopting the mode we
        // announced restores a single agreed mode in that case. If the
        // responder heard none of them, the forward path is dead and
        // the session is already failing on its own terms - the ARQ
        // retry budget tears it down and RESUME re-establishes a fresh
        // agreed mode.
        //
        // Verified by m2_mode_change_survives_lost_mode_ack, which
        // reproduces the split deterministically (a=10 against b=5).
        // Earlier attempts here were judged against churn soak
        // throughput, whose readings turned out to be confounded by
        // persistent channel memory - hence the dedicated test.
        applyMode(pendingMode_, pendingCp_, now);
        pendingMode_ = -1;
      } else {
        // Re-announce on the transport the ORIGINAL announcement used:
        // mode_ is already the new mode (applied at announce), so the
        // demotion/promotion test must run against the mode we left.
        // A demotion re-announces on the robust transport as before; a
        // promotion's re-announcement rides the mode we LEFT (its target
        // rung evidently did not get through).
        const int txMode = pendingMode_ < modeChangeFrom_
                               ? modeChangeTxMode(modeChangeFrom_, pendingMode_)
                               : modeChangeFrom_;
        queueControl(LinkType::ModeChange,
                     ModeChangeBody{uint8_t(pendingMode_),
                                    uint8_t(pendingCp_), modeEpoch_}
                         .pack(),
                     sigForMode(txMode), txMode);
        modeChangeDeadline_ = now + arqTx_.timeoutSec();
      }
    }
    if (pendingMode_ < 0 && (queuedMode_ || queuedCp_)) {
      const int target = queuedMode_.value_or(mode_);
      const CpMode cp = queuedCp_.value_or(cpMode_);
      // The exchange that just finished told the AMC the mode it applied;
      // a queued pin is the mode it must hold.
      if (queuedMode_ && amc_) amc_->pin(uint8_t(target), now);
      queuedMode_.reset();
      queuedCp_.reset();
      requestModeChange(target, cp, now);
    }
#ifdef SKW_HAVE_CRYPTO
    // Automatic rotation (SECURITY.md): every 2^20 frames or 4 hours -
    // frames sealed SINCE the last rotation (framesSealed() is a lifetime
    // count: comparing it raw rotated on every tick past 2^20).
    if (cryptoOn_ && isInitiator_) {
      if (pendingEpoch_ == 0 &&
          (now - epochRotateAt_ > 4.0 * 3600.0 ||
           crypto_.framesSealed() - sealedAtRotate_ >= (1u << 20))) {
        rotateKeys(now);
      } else if (pendingEpoch_ != 0 && keyUpdateSentAt_ >= 0.0 &&
                 now - keyUpdateSentAt_ >
                     std::max(30.0, 2.0 * arqTx_.timeoutSec())) {
        sendKeyUpdate(now);  // no echo yet: the update or its echo was lost
      }
    }
#endif
    probeGate_.tick(now);
    // Adaptive proto seal cap: bound message size once the retry ratio
    // says the link is lossy; restore full coalescing once it is clean
    // again. Hysteresis (enter > 0.15, leave < 0.05) so a single retry
    // does not flap the policy.
    {
      const double rr = retryRatio();
      const bool was = lossyCoalesce_;
      if (!lossyCoalesce_ && rr > 0.15) {
        lossyCoalesce_ = true;
      } else if (lossyCoalesce_ && rr < 0.05) {
        lossyCoalesce_ = false;
      }
      if (was != lossyCoalesce_) applySealCap();
    }
    // Carrier-mask exchange (per direction; either side may originate).
    if (maskDet_ && cfg_.maskingEnabled && (sessionCaps_ & kCapMasking) &&
        mode_ >= 8) {
      if (pendingMaskEpoch_ >= 0 && now >= maskRetryAt_) {
        if (++maskTries_ >= 4) {
          pendingMaskEpoch_ = -1;  // abandon this mask generation
          // Cooldown before proposing again: an abandoned exchange
          // means the reverse channel is in bad shape - immediately
          // re-proposing produced an endless MASK_UPDATE storm that
          // occupied the channel and starved data AND teardown
          // (observed under half-duplex loss).
          maskCooldownUntil_ = now + 60.0;
        } else {
          queueMaskUpdate(now);
        }
      }
      if (pendingMaskEpoch_ < 0 && now >= maskCooldownUntil_) {
        CarrierMask want = maskDet_->proposal(now);
        if (!(want == rxMask_) &&
            want.maskedCount(cfg_.policy.family) > 0) {
          advisor_.onMaskChange(now);  // churn evidence (mask domain)
          pendingRxMask_ = want;
          pendingMaskEpoch_ = (maskEpoch_ + 1) & 0x0F;
          maskEpoch_ = pendingMaskEpoch_;
          maskTries_ = 0;
          queueMaskUpdate(now);
        }
      }
    }
    if (amc_ && isInitiator_ && pendingMode_ < 0 && cfg_.cpAuto &&
        haveSpread_ && cpWant_ != cpMode_ && cpVerdictStable(now) &&
        now - lastCpChange_ > 30.0) {
      // CP correction outranks ladder moves: a CP too short for the
      // channel is a safety problem, and AMC churn (probe retries)
      // must not starve it.
      lastCpChange_ = now;
      requestModeChange(mode_, cpWant_, now);
    } else if (amc_ && isInitiator_ && pendingMode_ < 0) {
      // Advisor (LINK_ADAPTATION.md, 6.3): bounded + deterministic.
      // Shadow computes and logs only; assist applies single-step
      // influence when confidence clears the per-domain floor. Never
      // touches handshake mode selection or voice.
      if (advisor_.mode() != AdvisorMode::Off && advisorDue_) {
        advisorDue_ = false;
        const auto amcAdv = advisor_.adviseAmc(amc_->retryRatio());
        const auto cfoAdv = advisor_.adviseCfo(now);
        const auto maskAdv = advisor_.adviseMask(now);
        SKW_DEBUG(
            "advisor t=%.0f amc{bias=%d conf=%.2f} cfo{drift=%.2f "
            "conf=%.2f} mask{d=%.1f conf=%.2f}%s",
            now, amcAdv.stepBias, amcAdv.confidence, cfoAdv.driftHzPerMin,
            cfoAdv.confidence, maskAdv.thresholdDeltaDb, maskAdv.confidence,
            advisor_.mode() == AdvisorMode::Assist ? " (assist)" : "");
        if (advisor_.assistAmc(amcAdv) && amcAdv.stepBias != 0) {
          amc_->applyAdvisorBias(amcAdv.stepBias);
        }
        if (advisor_.assistCfo(cfoAdv) && lastCfoAssistAt_ > 0.0) {
          // Counteract measured oscillator drift between reports: one
          // bounded step per evaluation cadence, inside the existing
          // global TX-shift clamp.
          const double dtMin = (now - lastCfoAssistAt_) / 60.0;
          const double step =
              std::clamp(cfoAdv.driftHzPerMin * dtMin * 0.5, -0.5, 0.5);
          txShiftHz_ =
              std::clamp(txShiftHz_ - step, -kTxShiftMaxHz, kTxShiftMaxHz);
        }
        lastCfoAssistAt_ = now;
        if (advisor_.assistMask(maskAdv) && maskDet_) {
          maskDet_->setThresholdBiasDb(maskAdv.thresholdDeltaDb);
        }
      }
      auto d = amc_->evaluate(now);
      static const bool amcDbg = getenv("SKW_AMC_DEBUG") != nullptr;
      if (amcDbg) {
        fprintf(stderr,
                "%s amc t=%.0f mode=%d eff=%.1f retry=%.2f pilot=%.3f "
                "sel=%d class=%d fill=%d span=%.1f decision=%d->%d\n",
                cfg_.policy.ownCall.c_str(), now, mode_,
                amc_->effectiveSnrDb(now), amc_->retryRatio(),
                amc_->pilotStability(), int(amc_->selectivity()),
                int(amc_->channelClass()), amc_->windowFill(),
                amc_->windowSpanSec(now), int(d.kind), int(d.targetMode));
      }
      // Probe requirement: fragile high modes (gate config) and every
      // kFadingNA row (near-static-only - including CSS M2/M3 on the
      // wide-chip families).
      auto needsProbe = [&](int m) {
        return probeGate_.required(m) ||
               fadingFloorDb(cfg_.policy.family, m) >= 90.0;
      };
      auto launchProbe = [&](int target) {
        // The PROBE rides the CANDIDATE mode; its probeId also travels
        // in the PHY header seqLow so the peer can report a payload
        // decode failure.
        if (auto req = probeGate_.begin(target, now)) {
          for (int i = 0; i < req->count; ++i) {
            OutFrame f;
            f.env.type = LinkType::Probe;
            f.env.sessionId = sessionId_;
            f.env.sequence = req->probeId;
            f.env.ackBase = arqRx_.ackBase();
            f.phySeqLow = req->probeId;
            f.body = ProbeBody{req->probeId, uint8_t(req->mode)}.pack();
            f.sig = sigForMode(req->mode);
            f.mode = req->mode;
            outQueue_.push_back(std::move(f));
          }
        }
      };
      if (d.kind == AmcDecision::Kind::Promote &&
          needsProbe(d.targetMode) && !probeGate_.cleared(d.targetMode)) {
        launchProbe(d.targetMode);
      } else if (d.kind != AmcDecision::Kind::None) {
        if (d.kind == AmcDecision::Kind::Promote &&
            needsProbe(d.targetMode)) {
          probeGate_.consumeClearance();
        }
        requestModeChange(d.targetMode,
                          cfg_.cpAuto && cpVerdictStable(now) ? cpWant_
                                                              : cpMode_,
                          now);
      } else if (auto pw = amc_->probeWanted(now)) {
        // AMC is blocked ONLY on the clean-probe requirement (kFadingNA
        // rung): run the probe exchange it needs.
        if (!probeGate_.cleared(*pw) && !probeGate_.pending() &&
            !probeGate_.inCooldown()) {
          launchProbe(*pw);
        }
      }
    }
  }
  // --- Turn-taking scheduler (PROTOCOL.md "Turn-Taking") ----------------
  if (turnSchedActive()) {
    if (turnRole_ == TurnRole::Iss) {
      breakSentAt_ = -1.0;
      // Hand the turn over when the peer wants it: at once if we are out
      // of data, otherwise at the first window boundary after a short
      // round-trip-scaled minimum hold - continuous two-way load must
      // ALTERNATE, and every turn must pay for its handover with at
      // least one window of data.
      if (breakReqPending_ && !grantAwaitingData_) {
        // HANDOVER AT THE NEXT WINDOW BOUNDARY, after a short minimum
        // hold - PACTOR's changeover rule (finish the outstanding
        // exchange, then honour the break), not a fixed quantum. The
        // previous scheme held max(45 s, 3 x ARQ timeout) and, worse,
        // its "drained" test required the proto BACKLOG to be empty, so
        // under any continuous load the window-clear condition could
        // never be met and every handover waited out the full drain cap
        // (2 x ARQ timeout, 30-60 s). Measured on the corrected world as
        // turn-taking losing to legacy CCA 2.7:1 on a static-start
        // churn - handover overhead, not collisions, was the cost.
        static const double kHoldRtts = [] {
          const char* e = getenv("SKW_TURN_HOLD_RTTS");  // diagnostic A/B
          return e ? atof(e) : kTurnMinHoldRtts;
        }();
        static const double kHoldMinSec = [] {
          const char* e = getenv("SKW_TURN_HOLD_MIN_SEC");  // diagnostic A/B
          return e ? atof(e) : kTurnMinHoldSec;
        }();
        const double minHoldSec = std::max(
            kHoldMinSec,
            kHoldRtts * (arqTx_.haveRtt() ? arqTx_.srttSec() : 10.0));
        const bool queuedData = hasQueuedData();
        const bool haveBacklog = !protoTx_.idle() || queuedData;
        if (turnDrainSince_ < 0.0 &&
            (!haveBacklog || now - roleSince_ >= minHoldSec)) {
          turnDrainSince_ = now;  // stop pulling new segments; let it clear
        }
        if (turnDrainSince_ >= 0.0) {
          // The window is clear when nothing is in flight and nothing
          // already pulled is still waiting to air. Granting with
          // unacknowledged frames in flight strands them for the peer's
          // whole turn (the IRS cannot retransmit).
          const bool windowClear = arqTx_.inFlight() == 0 && !queuedData;
          // A window that will not clear is a LOST ACK (or a lost
          // frame): during a drain nothing new is pulled, so the ISS
          // would otherwise sit silent until that frame's ARQ timer -
          // 90 s at the robust tier. Measured: 110 s of dead air with
          // one frame in flight, gate open, backlog waiting, then the
          // drain cap at 2 x 90 s. Fast-retransmit the head-of-line
          // frame once after one handoff interval, RTT-paced.
          if (!windowClear && !turnDrainRetx_ &&
              now - turnDrainSince_ > turnHandoffSec()) {
            turnDrainRetx_ = true;
            if (auto s = arqTx_.oldestInFlight()) arqTx_.nakAt(*s, now);
          }
          // The cap is the deaf-peer backstop, paced to the measured
          // round trip like every other turn timer, not to the ARQ
          // timeout: stranding one frame for the peer's turn costs a
          // turn cycle, holding the turn for 180 s cost the whole
          // schedule. Two handoff intervals (>= 12 s). Three was tried
          // so the fast-retransmit's ACK could return first: it halved
          // the coupled churn (85.3 -> 41.8 KB, both retry rules) -
          // the extra interval of held turn costs more than the
          // occasional stranded frame. SKW_DRAIN_CAP_MULT is the A/B.
          static const double kDrainCapMult = [] {
            const char* e = getenv("SKW_DRAIN_CAP_MULT");  // diagnostic A/B
            return e ? atof(e) : 2.0;
          }();
          const bool capped =
              now - turnDrainSince_ >
              std::max(6.0 * kDrainCapMult, kDrainCapMult * turnHandoffSec());
          if (windowClear || capped) grantTurn(now);
        }
      } else {
        turnDrainSince_ = -1.0;  // request withdrawn / not pending
        turnDrainRetx_ = false;
      }
    } else if (turnDataWaiting()) {
      // IRS with data: the break request rides every ACK
      // (kRxFlagBreakReq); this arms a standalone one when the ISS has
      // gone idle and no ACK is otherwise due.
      if (breakSentAt_ < 0.0 || now - breakSentAt_ > turnHandoffSec()) {
        breakSentAt_ = now;
        ackPending_ = true;
      }
    }
    // Grant reliability: retry an unanswered TURN_GRANT at the RTT-paced
    // handoff cadence, then reclaim the sending role - a link must never
    // be left with two listeners because one short control frame faded.
    if (grantAwaitingData_ && now >= grantRetryAt_) {
      static const bool gdbg = getenv("SKW_TURN_DEBUG") != nullptr;
      if (grantTries_ < 3) {
        queueTurnGrant();
        ++grantTries_;
        grantRetryAt_ = now + turnHandoffSec();
        if (gdbg) {
          fprintf(stderr, "%s GRANT t=%.1f retry #%d epoch=%u\n",
                  cfg_.policy.ownCall.c_str(), now, grantTries_,
                  unsigned(turnEpoch_));
        }
      } else {
        if (gdbg) {
          fprintf(stderr, "%s GRANT t=%.1f RECLAIM after %d tries\n",
                  cfg_.policy.ownCall.c_str(), now, grantTries_);
        }
        grantAwaitingData_ = false;
        setTurnRole(TurnRole::Iss, now);
      }
    }
    // ROLE RECONCILIATION - the divergence backstop, and the hard
    // guarantee the whole scheme rests on. A handover rides ONE control
    // frame (TURN_GRANT / the break-request bit); under a fade both can
    // be lost, stranding the link with two listeners (measured in churn:
    // both ends IRS for ~100 s, past the progress watchdog). The
    // guarantee is the PACTOR-style master rule: the connect INITIATOR
    // is the default ISS, and it reclaims the channel FAST whenever it
    // holds data and is hearing nothing from the peer - bounding any
    // two-listener window to a couple of round trips. Crossing that with
    // the responder-yields-on-DATA rule (in the DATA handler) means the
    // only reachable divergence is brief two-sender contention, which
    // self-heals in one exchange; long two-listener deadlock cannot
    // persist. This reclaim fires EVEN with a grant of our own pending:
    // a lost grant is exactly when the slow grant-retry path would
    // otherwise strand us.
    const double reclaimSec = std::max(12.0, 2.0 * turnHandoffSec());
    if (!turnDataWaiting()) {
      turnWorkSince_ = -1.0;
    } else {
      if (turnWorkSince_ < 0.0) turnWorkSince_ = now;
      if (turnRole_ == TurnRole::Irs && isInitiator_ &&
          (lastDataRxAt_ <= 0.0 || now - lastDataRxAt_ > reclaimSec) &&
          now - roleSince_ > reclaimSec) {
        grantAwaitingData_ = false;
        setTurnRole(TurnRole::Iss, now);
      } else if (turnRole_ == TurnRole::Iss && !isInitiator_ &&
                 !grantAwaitingData_ &&
                 now - std::max(arqTx_.lastProgressAt(), turnWorkSince_) >
                     reclaimSec &&
                 now - roleSince_ > reclaimSec) {
        // Responder holding the sending role but delivering nothing:
        // relinquish so the initiator (master) can reclaim cleanly. Only
        // time with something to deliver counts: measured from the last
        // progress alone, any pause in the traffic read as failure and the
        // first new data gave the turn away to a station with none.
        setTurnRole(TurnRole::Irs, now);
      }
    }
  }
  // Under turn-taking the silence is measured from the last burst HEARD,
  // decoded or not: from the last DECODED one, a failed burst in the
  // middle of the sender's window ran the clock out while it was still
  // sending, and the ACK keyed over its next burst.
  const double quietSince = turnSchedActive()
                                ? std::max(lastDataRxAt_, lastPeerHeardAt_)
                                : lastDataRxAt_;
  if (!ackPending_ && dataSinceAck_ > 0 &&
      fsm_.state() == FsmState::Connected &&
      now - quietSince > ackFlushSec_) {
    ackPending_ = true;  // tail flush: batch closed by silence
    dataSinceAck_ = 0;
  }
  // PIGGYBACK FIRST on a bidirectional link. Standalone ACKs are control
  // frames and outrank DATA, so on a two-way link the side that is
  // BEHIND owes an ACK for every burst it receives and spends every
  // transmit opportunity acknowledging - while the side that is ahead
  // has little to acknowledge and keeps sending. That is positive
  // feedback, and it ends with one direction at zero: measured in the
  // churn soak as B->A 8500 bytes against A->B 0, both ends healthy at
  // M10 with RETRY 0.1 and FFAIL 0.
  //
  // Every frame's envelope already carries ack_base (PROTOCOL.md), and
  // receivers now consume it, so a DATA frame acknowledges by itself.
  // When we have data to send and no HOLES to report, let the data carry
  // the floor and skip the standalone ACK entirely. Gaps still demand a
  // real ACK - only the AckBody has the bitmap.
  static const bool kPiggyOff = getenv("SKW_NO_ACK_PIGGYBACK") != nullptr;
  // Under turn-taking an IRS may hold data it is not allowed to SEND, so
  // deferring its ACK onto that data would starve the peer of feedback
  // (and of the break request the ACK carries) for the whole turn.
  const bool piggyEligible =
      !turnSchedActive() || turnRole_ == TurnRole::Iss;
  if (!kPiggyOff && piggyEligible && ackPending_ &&
      fsm_.state() == FsmState::Connected &&
      arqRx_.gapBitmap() == 0 &&
      (!protoTx_.idle() || arqTx_.peekRetransmit().has_value() ||
       hasQueuedData())) {
    ackPending_ = false;   // the outgoing DATA envelope carries it
    if (ackDeferredAt_ < 0.0) ackDeferredAt_ = now;
  }
  // SAFETY on the above: the piggyback only actually happens if our data
  // AIRS. If it is stuck behind the CCA gate or a busy channel, the peer
  // would sit without feedback until its ARQ timeout - so a deferral
  // that has not been redeemed within the flush window re-arms a real
  // ACK. `ackDeferredAt_` clears whenever a DATA frame is emitted.
  if (ackDeferredAt_ >= 0.0 &&
      now - ackDeferredAt_ > ackFlushSec_ &&
      fsm_.state() == FsmState::Connected) {
    ackDeferredAt_ = -1.0;
    ackPending_ = true;
  }
  if (ackPending_ && fsm_.state() == FsmState::Connected) {
    ackPending_ = false;
    // At most one ACK in the queue, ahead of bulk DATA but behind other
    // control frames. Feedback priority matters: an ACK stuck behind a
    // retransmit backlog reports stale state and drives the peer into
    // dup storms (observed under two-way bulk). Absolute front is wrong
    // too: with data arriving every burst, a fresh front ACK per tick
    // starved MASK_UPDATE forever. The body is refreshed at transmit
    // time below, so an already-queued ACK just keeps its slot.
    const bool queued =
        std::any_of(outQueue_.begin(), outQueue_.end(),
                    [](const OutFrame& f) {
                      return f.env.type == LinkType::Ack;
                    });
    if (!queued) {
      outQueue_.insert(firstQueuedData(),
                       makeAckFrame());
    }
  }
  // REVERSE-PATH ALIGNMENT. CFO reports ride ACKs only, so in a one-way
  // flow the data sender never reports, and after a retune the peer's
  // transmissions stayed off by the whole step for the rest of the
  // session (cfo_st2 STEP=40: B heard A re-aligned within 20 s, A heard
  // B at +40 Hz to the end). When the peer's frames arrive off by
  // kCfoAckMinHz or more and no ACK has carried a report since we
  // measured it, send a standalone ACK: the existing wire format, which
  // the peer's ARQ already accepts from a data sender (two-way flows do
  // it all the time), and its loop does the rest at gain 1/2. Rate
  // limited, OFDM only (a deep-tier ACK costs tens of seconds of air),
  // never while an ACK is already queued. The piggyback rule above can
  // drop an ackPending_ ACK in favour of DATA, which carries no report,
  // so this one is queued directly. SKW_CFO_ACK=0 disables (A/B).
  static const bool kCfoAck = [] {
    const char* e = getenv("SKW_CFO_ACK");
    return !(e && e[0] == '0');
  }();
  if (kCfoAck && fsm_.state() == FsmState::Connected && mode_ >= 4 &&
      peerCfoAt_ > lastAckTxAt_ && std::abs(peerCfoHz_) >= kCfoAckMinHz &&
      (lastAckTxAt_ < 0.0 || now - lastAckTxAt_ >= kCfoAckIntervalSec) &&
      std::none_of(outQueue_.begin(), outQueue_.end(),
                   [](const OutFrame& f) {
                     return f.env.type == LinkType::Ack;
                   })) {
    static const bool cfoDbg = getenv("SKW_CFO_DEBUG") != nullptr;
    if (cfoDbg) {
      fprintf(stderr, "%s cfo-ack t=%.1f peerCfo=%+.1f\n",
              cfg_.policy.ownCall.c_str(), now, peerCfoHz_);
    }
    outQueue_.insert(firstQueuedData(),
                     makeAckFrame());
  }
#ifdef SKW_HAVE_VOICE
  voiceFsm_.tick(now);
  drainVoiceActions(now);
  pumpVoice(now);
#endif
  pumpData(now);
  // CW ID (PROTOCOL.md): pure audio-layer identification - after
  // disconnect, and every 10 min during long connected sessions. It is
  // the lowest-priority "burst": only an otherwise-idle transmitter
  // sends it.
  if (cfg_.cwId && fsm_.state() == FsmState::Connected &&
      now - lastCwAt_ > 600.0) {
    cwPending_ = true;
    lastCwAt_ = now;
  }
  if (outQueue_.empty()) {
    if (cwPending_) {
      cwPending_ = false;
      return renderMorseBaseband(cfg_.policy.ownCall, cfg_.cwWpm);
    }
    return std::nullopt;
  }
  // BOUNDED KEYING: never stage a new burst behind more than ~1 s of
  // un-aired audio (voice exempt). Control stacked freely here and a
  // DISC was observed queueing behind 7 s of staged control - every
  // frame in that pile keeps the transmitter keyed (deaf) and extends
  // the airtime the peer must wait out. One second admits a short
  // control tail behind a data burst; a robust-tier control frame
  // (3.5-7 s air) can never pile onto another.
  if (txQueueSec_ > 1.0 &&
      !usesVoiceSequence(outQueue_.front().env.type)) {
    return std::nullopt;
  }
  static const bool kEmitDbg = getenv("SKW_EMIT_DEBUG") != nullptr;
  if (kEmitDbg && !outQueue_.empty()) {
    fprintf(stderr,
            "%s EMIT t=%.1f front=%d q=%zu busy=%d gated=%d txq=%.2f "
            "ctrlWait=%.1f role=%s\n",
            cfg_.policy.ownCall.c_str(), now, int(outQueue_.front().env.type),
            outQueue_.size(), chanBusy_ ? 1 : 0, ccaGatedNow_ ? 1 : 0,
            txQueueSec_, ctrlWaitStart_,
            turnRole_ == TurnRole::Iss ? "ISS" : "IRS");
  }
  auto pick = outQueue_.begin();
  // Backstop: DATA waiting longer than 3 ARQ timeouts airs NOW -
  // overriding the CCA gate, control precedence, everything except
  // voice and the keying bound above. Without a hard override, a busy
  // channel plus a steady control stream can starve data indefinitely
  // while the ARQ concludes the peer is dead.
  bool forceData =
      (!turnSchedActive() || turnRole_ == TurnRole::Iss) &&
      dataQueuedSince_ >= 0.0 &&
      lastNow_ - dataQueuedSince_ > dataStarveTimeouts() * arqTx_.timeoutSec();
  if (forceData) {
    auto d = firstQueuedData();
    if (d != outQueue_.end()) {
      pick = d;
    } else {
      forceData = false;
    }
  }
  // Fair alternation: control frames insert AHEAD of data by design
  // (feedback priority), and emission is one burst per tick - so on a
  // busy shared channel the rare clear ticks were consumed ENTIRELY by
  // the control stream and a queued DATA frame starved for minutes
  // (observed: 200 s from queue to air for a 50-byte message). After
  // two consecutive control bursts with data waiting, data goes next.
  if (!forceData && ctrlRun_ >= 2 && !ccaGatedNow_) {
    auto d = firstQueuedData();
    if (d != outQueue_.end()) pick = d;
  }
  if (!forceData && pick->env.type == LinkType::Data && ccaGatedNow_) {
    // Data holds for the gate, but a control frame queued behind it
    // must not suffer priority inversion: emit the first non-DATA
    // frame instead, or nothing this tick.
    pick = std::find_if(outQueue_.begin(), outQueue_.end(),
                        [](const OutFrame& q) {
                          return q.env.type != LinkType::Data;
                        });
    if (pick == outQueue_.end()) return std::nullopt;
  }
  // Control feedback must not key over a burst still airing: the peer
  // is DEAF while transmitting, so an ACK sent into its transmission
  // is simply lost and the whole window burns an ARQ timeout. Hold
  // control while the channel is busy - short cap so feedback is never
  // starved, and NO jitter: feedback should fly the instant the
  // channel clears. Voice bypasses everything (real-time).
  if (pick->env.type != LinkType::Data && !usesVoiceSequence(pick->env.type) &&
      chanBusy_) {
    if (ctrlWaitStart_ < 0.0) ctrlWaitStart_ = now;
    // While connected the busy source is our own peer's burst: keying
    // over it is ALWAYS wasted (the peer is deaf while keyed) and
    // doubles on a shared channel. Hold for CLEAR with only a runaway
    // guard; outside a session keep the short courtesy cap.
    // The cap is a RUNAWAY GUARD, so it must outlast a legitimate peer
    // burst. At 30 s flat it expired INSIDE a 35-55 s deep-tier frame
    // and keyed over it every time - the same "proceed anyway" failure
    // that was fixed for OFDM, still live at the deep tier.
    const double cap = fsm_.state() == FsmState::Connected
                           ? 30.0 * airScale_
                           : 2.0 * airScale_;
    if (now - ctrlWaitStart_ < cap) return std::nullopt;
    ctrlJitterUntil_ = 0.0;  // cap expired: fire now, no jitter on top
  } else if (pick->env.type != LinkType::Data &&
             !usesVoiceSequence(pick->env.type) && ctrlWaitStart_ >= 0.0) {
    // Channel just cleared after a hold: fire after a SMALL random
    // jitter. Both ends often have feedback queued at a burst boundary
    // and firing "the instant the channel clears" made their control
    // frames race head-on (simultaneous TX on a shared channel).
    if (ctrlJitterUntil_ <= 0.0) {
      // Jitter spread must EXCEED the busy detector's latency
      // (~100-300 ms energy blocks + audio path), or both ends key
      // inside the window where neither can yet hear the other.
      ctrlJitterUntil_ = now + 0.10 + 0.50 * nextJitter();
    }
    if (now < ctrlJitterUntil_) return std::nullopt;
    // Jitter elapsed and the channel is STILL clear: transmit.
  }
  // Disarm on emission AND whenever the channel is clear - a stale
  // armed timestamp would make the cap look already-expired and let
  // the next control frame key over a live transmission.
  ctrlWaitStart_ = -1.0;
  ctrlJitterUntil_ = 0.0;
  if (pick->env.type == LinkType::Data) {
    ctrlRun_ = 0;
    dataQueuedSince_ = -1.0;  // the anti-starvation clock rearms fresh
  } else if (!usesVoiceSequence(pick->env.type)) {
    ++ctrlRun_;
  }
  // A burst's data-ness is latched from its FIRST frame: while the TX
  // path is draining, further picks are blocked by the keying bound, so
  // this is what the post-drain listen-turn decision sees.
  if (txQueueSec_ <= 0.35) {
    lastBurstHadData_ = pick->env.type == LinkType::Data;
    lastBurstModeChange_ = pick->env.type == LinkType::ModeChange;
    if (pick->env.type == LinkType::Data) {
      ++turnBursts_;
    }
  } else if (pick->env.type == LinkType::Data) {
    lastBurstHadData_ = true;
  }
  if (pick->env.type == LinkType::Data) {
    ++turnFrames_;
    turnBytes_ += pick->body.size();
  }
  OutFrame f = std::move(*pick);
  outQueue_.erase(pick);
  // Our own traffic is what keeps the PEER's idle clock fresh: no
  // keepalive while we are sending anything.
  if (fsm_.state() == FsmState::Connected) fsm_.txTraffic(now);
  // Handshake round-trip stopwatch: the four-frame connect exchange is
  // the only unambiguous latency measurement the link ever gets (no
  // retransmission ambiguity), and it measures exactly what the ARQ
  // timeout must cover - the peer's decode-and-reply turnaround.
  if (f.env.type == LinkType::Call || f.env.type == LinkType::CallAck ||
      f.env.type == LinkType::Start || f.env.type == LinkType::StartAck) {
    // Karn: a leg whose frame went out more than once is ambiguous (the
    // reply may answer the first copy), so it is not sampled - restamping
    // on every retry measured a too-short leg and seeded a too-small srtt.
    hsTxAmbiguous_ = hsTxAt_ >= 0.0;
    hsTxAt_ = now;
  }
  {
    static const bool frDbg = getenv("SKW_FRAME_DEBUG") != nullptr;
    if (frDbg) {
      fprintf(stderr, "%s TXFRM t=%.1f type=%d seq=%u busy=%d txq=%.2f\n",
              cfg_.policy.ownCall.c_str(), now, int(f.env.type),
              unsigned(f.env.sequence), chanBusy_ ? 1 : 0, txQueueSec_);
    }
  }
  if (f.env.type == LinkType::Ack && fsm_.state() == FsmState::Connected) {
    lastAckTxAt_ = now;
    // Refresh ACK feedback at transmit time - see the ackPending_ note.
    f.env.ackBase = arqRx_.ackBase();
    f.body = makeAckBody().pack();
    rxFailPending_ = false;  // the NAK rides THIS ACK; never repeat it
    if (peerModeRequest_ == int(kRxModeAuto) && ++peerModeAutoSends_ >= 3) {
      peerModeRequest_ = -1;
      peerModeAutoSends_ = 0;
    }
  }
  // A deferred ACK is redeemed only by an envelope that carries the CURRENT
  // floor; a resent frame repeats the one it first went out with.
  auto noteAckCarried = [&](const OutFrame& d) {
    if (d.env.ackBase == arqRx_.ackBase()) ackDeferredAt_ = -1.0;
  };
  // MAC burst container: pack consecutive DATA frames of the same
  // mode/signature into one PHY frame (one preamble/sync/header for the
  // whole burst). Control frames always travel solo.
  const int quota = framesPerBurst(f.mode);
  if (f.env.type == LinkType::Data && quota > 1 && !outQueue_.empty()) {
    std::vector<OutFrame> group;
    auto entryBytes = [](const OutFrame& d) {
      return 2 + kFrameOverhead + d.body.size();
    };
    size_t groupBytes = entryBytes(f);
    group.push_back(std::move(f));
    // Frames cut for another mode's budget can be larger than this one's
    // share of the PHY payload: the container closes early instead.
    while (int(group.size()) < quota && !outQueue_.empty() &&
           groupBytes + entryBytes(outQueue_.front()) <= kMaxPhyPayloadBytes &&
           outQueue_.front().env.type == LinkType::Data &&
           outQueue_.front().mode == group[0].mode &&
           outQueue_.front().sig == group[0].sig) {
      // Frames 2..N of a container never pass the pick site, so they
      // must be counted here or a container's turn looks like one
      // frame's worth of bytes (which is how the "~89 B/s per turn"
      // figure came about - it undercounted by the container fill).
      turnBytes_ += outQueue_.front().body.size();
      ++turnFrames_;
      groupBytes += entryBytes(outQueue_.front());
      group.push_back(std::move(outQueue_.front()));
      outQueue_.pop_front();
    }
    if (getenv("SKW_PROTO_DEBUG")) {
      fprintf(stderr, "%s emit group=%zu queue=%zu mode=%d poll=%d inflight=%zu/%d backlog=%zu\n",
              cfg_.policy.ownCall.c_str(), group.size(), outQueue_.size(),
              group[0].mode, int(burstEndsWindow()), arqTx_.inFlight(),
              macWindow(mode_), protoTx_.backlogBytes());
    }
    if (group.size() > 1) {
      std::vector<uint8_t> payload;
      for (auto& g : group) {
        // Containers are never combined (they repack), so a cleartext copy
        // may carry the current floor. A sealed one is bound to its own.
        if (!(g.env.flags & kFlagEncrypted)) g.env.ackBase = arqRx_.ackBase();
        noteAckCarried(g);
        auto raw = packFrame(g.env, g.body);
        const uint16_t prefix =
            uint16_t(raw.size() | (g.retx ? kContainerRetxBit : 0));
        payload.push_back(uint8_t(prefix & 0xFF));
        payload.push_back(uint8_t(prefix >> 8));
        payload.insert(payload.end(), raw.begin(), raw.end());
      }
      auto burst = buildPhyBurst(payload, group[0].sig, group[0].mode,
                                 kBurstContainerFrameType,
                                 uint8_t(group[0].env.sequence & 0xFF),
                                 burstEndsWindow());
      // Real keyed airtime of the burst actually sent, and the frames
      // it actually carried - a container is often short of
      // framesPerBurst when the backlog cannot fill it.
      turnAirSec_ += double(burst.size()) / kFsBaseband;
      turnContainerFrames_ += int(group.size());
      return burst;
    }
    f = std::move(group[0]);
  }
  if (f.env.type == LinkType::Data) noteAckCarried(f);
#ifdef SKW_HAVE_CRYPTO
  if (isSessionFrame(f.env.type) && f.env.type != LinkType::Data &&
      !usesVoiceSequence(f.env.type) && !sealControl(f)) {
    return std::nullopt;
  }
#endif
  auto solo = buildBurst(f, f.env.type == LinkType::Data && burstEndsWindow());
  static const bool soloDbg = getenv("SKW_PROTO_DEBUG") != nullptr;
  if (f.env.type == LinkType::Data && quota > 1 && soloDbg) {
    // Why a container shipped short (retransmit, window, handover).
    fprintf(stderr,
            "%s emit group=1 queue=%zu mode=%d retx=%d inflight=%zu/%d "
            "drain=%d qhead=%d backlog=%zu\n",
            cfg_.policy.ownCall.c_str(), outQueue_.size(), f.mode,
            int(f.retx), arqTx_.inFlight(), macWindow(mode_),
            int(turnDrainSince_ >= 0.0),
            outQueue_.empty() ? -1 : int(outQueue_.front().env.type),
            protoTx_.backlogBytes());
  }
  if (f.env.type == LinkType::Data) {
    turnAirSec_ += double(solo.size()) / kFsBaseband;
    turnContainerFrames_ += 1;
  }
  return solo;
}

DetectCache* LinkEngine::detCacheFor(uint64_t key, Family family) {
  DetCacheSlot* slot = nullptr;
  for (auto& s : detCaches_) {
    if (s.cache.key == key && s.cache.family == family) {
      slot = &s;
      break;
    }
  }
  if (!slot && detCaches_.size() < kDetCacheSlots) slot = &detCaches_.emplace_back();
  if (!slot) {
    slot = &*std::min_element(detCaches_.begin(), detCaches_.end(),
                              [](const DetCacheSlot& a, const DetCacheSlot& b) {
                                return a.lastUse < b.lastUse;
                              });
  }
  slot->lastUse = ++detCacheClock_;
  slot->cache.bind(key, family);
  return &slot->cache;
}

bool LinkEngine::rxBurst(std::span<const cfloat> samples, double now,
                         bool finalAttempt, double windowStartSec) {
  lastNow_ = now;
  RxStage stage;
  // Captures are re-decoded with growing windows from one start sample;
  // the detection caches carry the preamble search across those calls.
  const bool cacheable = windowStartSec >= 0.0;
  const uint64_t winKey =
      cacheable ? uint64_t(std::llround(windowStartSec * kFsBaseband)) : 0;
  auto res = receiveFrame(cfg_.policy.family, samples, &stage,
                          finalAttempt ? &harq_ : nullptr, &rxMask_,
                          wantConstellation_,
                          cacheable ? detCacheFor(winKey, cfg_.policy.family)
                                    : nullptr);

  // RECEIVER-SIDE FAMILY SCAN. A listener that only ever demodulates its
  // own family is DEAF to a caller that stepped down the bandwidth ladder
  // looking for margin - which made the handshake's family-fallback
  // schedule unlandable for three phases. While no session exists, a
  // failed decode is retried one family narrower.
  //
  // Cost is bounded deliberately: only when idle/listening/calling (a
  // connected session's family is fixed for its lifetime by design), only
  // when the primary family found nothing at all, and never with the HARQ
  // store or carrier mask attached - both are keyed to the primary
  // family's geometry.
  Family rxFamily = cfg_.policy.family;
  if (!res && cfg_.policy.familyFallback &&
      fsm_.state() != FsmState::Connected &&
      fsm_.state() != FsmState::Disconnecting) {
    const Family alt = narrowerFamily(cfg_.policy.family);
    if (alt != cfg_.policy.family) {
      RxStage altStage;
      auto altRes = receiveFrame(alt, samples, &altStage, nullptr, nullptr,
                                 false,
                                 cacheable ? detCacheFor(winKey, alt) : nullptr);
      if (altRes) {
        res = std::move(altRes);
        stage = altStage;
        rxFamily = alt;
      }
    }
  }
  // MASK_ACK LOST: the peer may already transmit with a mask we announced
  // and never saw confirmed (unconfirmedMasks_). Only a complete, failed
  // payload that a mask could explain pays for the extra attempts; HARQ is
  // left out, the first attempt already stored this reception.
  if (res && !res->payloadOk && finalAttempt && !unconfirmedMasks_.empty() &&
      fsm_.state() == FsmState::Connected &&
      modeUsesCarrierMask(int(res->header.mode))) {
    for (const CarrierMask& m : std::vector<CarrierMask>(unconfirmedMasks_)) {
      if (m == rxMask_) continue;
      RxStage st = RxStage::NoDetect;
      auto alt = receiveFrame(rxFamily, samples, &st, nullptr, &m,
                              wantConstellation_);
      if (!alt || !alt->payloadOk) continue;
      if (pendingMaskEpoch_ >= 0 && m == pendingRxMask_) {
        pendingMaskEpoch_ = -1;  // as good as the MASK_ACK
        maskCooldownUntil_ = now + 20.0;
      }
      confirmRxMask(m);
      res = std::move(alt);
      stage = st;
      harq_.dropFrame(res->header.frameType, res->header.seqLow);
      break;
    }
  }
  rxFamily_ = rxFamily;
  // Header-implied airtime for the worker's burst-end finalization. Reset
  // per call so a stale value from an earlier capture can never be
  // attributed to this one.
  lastRxAirtimeSec_ = 0.0;
  rxPoll_ = res && res->header.poll;
  if (res && fsm_.state() == FsmState::Connected) lastPeerHeardAt_ = now;
  if (res) {
    // The peer masks toward us exactly when it would mask its own TX:
    // same predicate, or the estimate is wrong for spread-mode frames.
    lastRxAirtimeSec_ = headerAirtimeSec(
        rxFamily, *res,
        fsm_.state() == FsmState::Connected &&
                modeUsesCarrierMask(int(res->header.mode))
            ? &rxMask_
            : nullptr);
  }
  // ONE BURST, TWO CAPTURES. The detector can open a second capture on a
  // burst it already has - measured: a fast-tier ACK also matched the
  // 12-rep CSS pattern at quality 0.04 a second earlier, and the
  // runner-up-signature retry decoded the ACK from that capture too. The
  // burst was then processed twice (SNR and CFO reports applied twice,
  // the classifier fed twice; a MODE_CHANGE followed the second copy).
  // Both decodes lock to the same sync point, so the same header and
  // payload at the same absolute position is that same burst: drop it.
  // A genuine repeat - even an identical ACK sent back to back - sits a
  // whole airtime later.
  if (res && res->payloadOk && windowStartSec >= 0.0 &&
      res->frameStartSample >= 0.0) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint8_t b) { h = (h ^ b) * 1099511628211ull; };
    mix(res->header.frameType);
    mix(res->header.mode);
    mix(res->header.seqLow);
    for (uint8_t b : res->payload) mix(b);
    const double at = windowStartSec + res->frameStartSample / kFsBaseband;
    if (h == lastRxDigest_ && std::abs(at - lastRxFrameAtSec_) < 0.05) {
      if (getenv("SKW_FRAME_DEBUG")) {
        fprintf(stderr, "%s RXDUP t=%.1f type=%d at=%.3f\n",
                cfg_.policy.ownCall.c_str(), now, int(res->header.frameType),
                at);
      }
      return true;  // already dispatched from the other capture
    }
    lastRxDigest_ = h;
    lastRxFrameAtSec_ = at;
  }
  if (res && !res->constellation.empty()) {
    lastConstellation_ = res->constellation;
    ++constellationSeq_;
  }
  if (res) lastRxWasCss_ = res->sig == ChirpSig::Css;
  // Channel evidence is about the path to our PEER: another station's CQ
  // or broadcast says nothing about it.
  const bool peerBurst = res && burstFromSessionPeer(*res);
  if (peerBurst && (res->payloadOk || finalAttempt) && maskDet_ &&
      fsm_.state() == FsmState::Connected && mode_ >= 8 &&
      !res->carrierSnrDb.empty()) {
    maskDet_->onSnapshot(res->carrierSnrDb, now);
  }
  // Only a DECODED frame's spread estimate feeds the CP verdict: on a
  // frame that failed, the tracker's tap state is whatever the noise
  // left it with, and it read 4.4-4.6 ms on a 1 ms CCIR-Moderate
  // channel (churn trace, M10/M12 frames marked ok=0). The peak-hold
  // then kept that reading and forced a LONG CP - a capacity loss on a
  // channel that needed none.
  if (peerBurst && res->payloadOk && fsm_.state() == FsmState::Connected) {
    // Peak-hold with slow decay: the CP must cover the WORST spread the
    // channel presents, and under Rayleigh fading the instantaneous tap
    // extent collapses whenever the far tap fades - a plain EMA (or any
    // averaged estimate) flickers and can never sustain a CP verdict.
    if (!haveSpread_) {
      spreadEmaMs_ = res->delaySpreadMs;
      haveSpread_ = true;
    } else {
      spreadEmaMs_ =
          std::max(double(res->delaySpreadMs), spreadEmaMs_ * 0.99);
    }
    // CP stability gate: a CP-only change needs the same verdict for a
    // sustained run of frames (spread estimates are noisy; churn starves
    // the link with MODE_CHANGE traffic).
    const CpMode want = cpForSpread(spreadEmaMs_);
    if (want != cpWant_ || cpWantSince_ < 0.0) cpWantSince_ = now;
    cpWantStreak_ = want == cpWant_ ? cpWantStreak_ + 1 : 1;
    cpWant_ = want;
    static const bool cpDbg = getenv("SKW_CP_DEBUG") != nullptr;
    if (cpDbg) {
      fprintf(stderr,
              "%s cp t=%.1f spread=%.2f ema=%.2f want=%d cur=%d streak=%d "
              "ok=%d mode=%d\n",
              cfg_.policy.ownCall.c_str(), now, res->delaySpreadMs,
              spreadEmaMs_, int(want), int(cpMode_), cpWantStreak_,
              res->payloadOk ? 1 : 0, int(res->header.mode));
    }
  }
  if (res) {
    if (res->payloadOk) {
      ++framesOk_;
    } else if (finalAttempt) {
      ++framesFailed_;
    }
  }
  // Channel-character evidence. Only FINAL attempts count as failures -
  // a truncated ladder try is not a channel verdict (the same rule the
  // AMC and mask detector use).
  if (peerBurst && fsm_.state() == FsmState::Connected &&
      (res->payloadOk || finalAttempt)) {
    chanClass_.onFrame(res->snrDb, res->delaySpreadMs, res->pilotStability,
                       res->payloadOk, cfg_.policy.family);
    static const bool clsDbg = getenv("SKW_CHANCLASS_DEBUG") != nullptr;
    if (clsDbg) {
      // Per-frame classifier input: what the Moderate statistic has to
      // be designed from (pilot excess per decoded frame, by mode).
      fprintf(stderr,
              "%s cls t=%.1f mode=%d snr=%.1f evm=%.1f spread=%.2f "
              "pilot=%.4f ok=%d conv=%d verdict=%d\n",
              cfg_.policy.ownCall.c_str(), now, int(res->header.mode),
              res->snrDb, res->evmSnrDb, res->delaySpreadMs,
              res->pilotStability, res->payloadOk ? 1 : 0,
              res->snrConverged ? 1 : 0, int(chanClass_.verdict()));
    }
    if (amc_) {
      amc_->setChannelClass(chanClass_.verdict());
      // The M11+ pilot-stability and M12+ selectivity gates have existed
      // since step 3.1 but nothing ever fed them - they were evaluating
      // their default 0 and could never fire.
      amc_->onQualityIndicators(res->selectivity, res->pilotStability);
    }
  }
  if (!res || !res->payloadOk) {
    if (amc_ && stage == RxStage::Ok && finalAttempt &&
        (peerBurst || fsm_.state() != FsmState::Connected)) {
      amc_->onFrameResult(false, false, now);
    }
    // EXPLICIT NAK (PACTOR's CS-NAK). A DATA-class burst whose PHY
    // header decoded but whose payload failed its FINAL attempt is a
    // burst the peer will otherwise only learn about from its own
    // retransmission timer. Answer it immediately: the next ACK carries
    // kRxFlagRxFail and our ack_base, and the sender resends that frame.
    // Header-less failures are not attributed (could be noise, could be
    // a third party) and probes have their own verdict below.
    static const bool kNak = getenv("SKW_NO_NAK") == nullptr;  // diagnostic A/B
    if (kNak && res && !res->payloadOk && finalAttempt &&
        fsm_.state() == FsmState::Connected &&
        (res->header.frameType == uint8_t(LinkType::Data) ||
         res->header.frameType == kBurstContainerFrameType)) {
      rxFailPending_ = true;
      // The peer is alive and keyed toward us even though this payload
      // failed: a session at a mode the channel has just outgrown must
      // not idle out before the AMC's demotion reaches the air (NARROW:
      // 120 s is ~6 data bursts plus a 20 s MODE_CHANGE).
      fsm_.rxTraffic(now);
      // Under turn-taking the sender's bursts run back to back: answering
      // a burst that did not poll keys over the next one (and the ISS,
      // keyed, never hears it). The fail flag waits for the poll burst
      // or the tail flush.
      if (rxPoll_) ackPending_ = true;
    }
    // A PROBE whose header decoded but payload failed still gets its
    // verdict: the probeId rides the PHY header's seqLow.
    if (res && !res->payloadOk && finalAttempt &&
        res->header.frameType == uint8_t(LinkType::Probe) &&
        fsm_.state() == FsmState::Connected) {
      queueControl(LinkType::ProbeAck,
                   ProbeAckBody{res->header.seqLow, kProbeFailed}.pack(),
                   sigForMode(mode_),
                   std::min(mode_, 8));
    }
    return false;
  }
  QualityMeasurement q;
  q.snrDb = res->snrDb;
  q.selectivity = res->selectivity;  // CALL_ACK reports it; M12+ gate
  q.cfoHz = res->cfoHz;
  // A frame too short to converge the tracker reports its seed, not a
  // measurement (RxFrameResult::snrConverged). Keyed on symbols walked,
  // not payload bytes: at M4 (spread 16) even a 20-byte frame spans
  // dozens of symbols, while a fast-tier ACK spans ~5.
  q.snrTrusted = res->snrConverged;
  if (res->header.frameType == kBurstContainerFrameType) {
    // Greedy container parse: [u16le len][link frame] entries; each
    // inner frame carries its own CRC and dispatches independently.
    size_t off = 0;
    const auto& pl = res->payload;
    while (off + 2 <= pl.size()) {
      const uint16_t prefix = uint16_t(pl[off] | (pl[off + 1] << 8));
      const size_t len = prefix & kContainerLenMask;
      off += 2;
      if (len == 0 || off + len > pl.size()) break;
      auto inner = parseFrame({pl.data() + off, len});
      off += len;
      if (inner) onFrame(*inner, q, now, (prefix & kContainerRetxBit) != 0);
    }
    return true;
  }
  auto parsed = parseFrame(res->payload);
  if (!parsed) return true;  // frame decoded; envelope just isn't ours
  onFrame(*parsed, q, now, res->header.retx);
  return true;
}

bool LinkEngine::fromSessionPeer(const ParsedFrame& f) const {
  if (fsm_.state() == FsmState::Idle) return true;
  switch (f.env.type) {
    case LinkType::Call: {
      auto c = CallBody::parse(f.body);
      return c && c->srcCall == remoteCall_ &&
             c->dstCall == cfg_.policy.ownCall;
    }
    case LinkType::Cq:
    case LinkType::Beacon:
    case LinkType::BcastData:
    case LinkType::BcastVoice:
      return false;
    case LinkType::CallAck:  // carries no address: gated by state
      return fsm_.state() == FsmState::Calling;
    case LinkType::Start:
    case LinkType::ResumeReq:
      if (fsm_.state() == FsmState::CallAnswered) return true;
      break;  // a repeat, once the session is up: its id must match
    default:
      break;
  }
  return f.env.sessionId == sessionId_;
}

bool LinkEngine::burstFromSessionPeer(const RxFrameResult& res) const {
  if (fsm_.state() == FsmState::Idle) return true;
  if (!res.payloadOk) {
    // No envelope to read: only the types a peer never sends in session.
    return res.header.frameType == kBurstContainerFrameType ||
           (isKnownLinkType(res.header.frameType) &&
            isSessionFrame(LinkType(res.header.frameType)));
  }
  std::span<const uint8_t> raw(res.payload);
  if (res.header.frameType == kBurstContainerFrameType) {
    if (raw.size() < 2) return false;
    const size_t len = size_t(raw[0] | (raw[1] << 8)) & kContainerLenMask;
    if (raw.size() < 2 + len) return false;
    raw = raw.subspan(2, len);
  }
  const auto f = parseFrame(raw);
  return f && fromSessionPeer(*f);
}

void LinkEngine::onFrame(const ParsedFrame& in, const QualityMeasurement& q,
                         double now, bool retx) {
  ParsedFrame f = in;
  static const bool frDbg = getenv("SKW_FRAME_DEBUG") != nullptr;
  if (frDbg) {
    fprintf(stderr, "%s RXFRM t=%.1f type=%d seq=%u\n",
            cfg_.policy.ownCall.c_str(), now, int(f.env.type),
            unsigned(f.env.sequence));
  }
  // SESSION FILTER. In-session frames count only inside our session and
  // only with its id: another pair's ACK, DISC or CFO report on the same
  // channel - or a stray frame while idle - used to be acted on (every
  // session ran as id 0, so the check matched everything). Pre-session
  // and connectionless frames pass: their handlers gate them.
  const bool sessionFrame = isSessionFrame(f.env.type);
  if (sessionFrame && ((fsm_.state() != FsmState::Connected &&
                        fsm_.state() != FsmState::Disconnecting) ||
                       f.env.sessionId != sessionId_)) {
    return;
  }
  bool replayedData = false;
#ifdef SKW_HAVE_CRYPTO
  // AUTHENTICATE FIRST. Everything below - the ack floor, the idle clock,
  // the TX frequency, every control handler - acts on this frame.
  if (sessionFrame) {
    const auto opened = openSessionFrame(f);
    if (!opened) return;
    replayedData = opened->replay;
    if (cryptoOn_ && pendingEpoch_ != 0 &&
        crypto_.lastRxEpoch() == pendingEpoch_) {
      completeRotation(now);
    }
  }
#else
  if (sessionFrame && (f.env.flags & kFlagEncrypted)) return;
#endif
  // Frames of other stations (CQ, broadcasts, someone else's handshake)
  // reach their handlers but say nothing about our peer: they used to move
  // the TX frequency, the SNR the ladder steers on, and the idle clock.
  const bool fromPeer = fromSessionPeer(f);
  // The peer's SNR report (ACK snrHalfDb) and the AMC read this: keep
  // the last MEASURED figure, not a short frame's seed guess.
  if (fromPeer && (q.snrTrusted || !haveTrustedRxQuality_)) {
    lastRxQuality_ = q;
    haveTrustedRxQuality_ = haveTrustedRxQuality_ || q.snrTrusted;
  }
  if (fromPeer && fsm_.state() == FsmState::Connected) {
    peerCfoHz_ = q.cfoHz;
    peerCfoAt_ = now;
  }
  const size_t inFlightBefore = arqTx_.inFlight();
  // Idle-disconnect liveness: refreshed by session traffic, and NOT by
  // pre-session CALL frames - a dead peer's reconnect attempts used to
  // keep the stale session alive forever (half of the reconnect
  // deadlock handled in the Call case below), and neither may a third
  // station's CQ or broadcast.
  if (fromPeer && f.env.type != LinkType::Call) fsm_.rxTraffic(now);

  // Piggybacked ack_base (PROTOCOL.md link envelope, bytes 6-7). Every
  // session frame carries the peer's cumulative receive floor; consuming
  // it releases delivered frames without waiting for a dedicated ACK,
  // which is the whole point of putting it in the envelope. It was
  // written on TX (and covered by the crypto AAD) but never read - so
  // every acknowledgement cost a separate frame.
  //
  // Only frames from THIS session may move our window: pre-session
  // handshake frames and connectionless broadcasts carry ack_base 0,
  // which would otherwise read as "everything below 0" - harmless by
  // luck today, but a trap the moment sequence numbers wrap.
  if (sessionFrame && fsm_.state() == FsmState::Connected) {
    arqTx_.onPiggybackAck(f.env.ackBase, now);
  }

  if (fromPeer) probeGate_.onFrameObserved();
  if (fromPeer && amc_ && fsm_.state() == FsmState::Connected) {
    if (q.snrTrusted) {
      amc_->onLocalSnr(q.snrDb);
      // One advisor sample and one evaluation per new measurement (see
      // Advisor::onSnr): the tick-rate feed starved the trend fit.
      advisor_.onSnr(amc_->effectiveSnrDb(now), now);
      advisorDue_ = true;
    }
    advisor_.onCfo(q.cfoHz, now);
  }
  switch (f.env.type) {
    case LinkType::Call: {
      auto call = CallBody::parse(f.body);
      if (!call || call->dstCall != cfg_.policy.ownCall) return;
      // Busy with another station: a CALL from a third party must not
      // touch the session it is not part of. Falling through used to
      // overwrite remoteCall_, drop our initiator role and even switch
      // the live session's family.
      if (fsm_.state() != FsmState::Idle && call->srcCall != remoteCall_) {
        return;
      }
      // A CALL this station will not answer (placeholder callsign, ULTRA
      // not enabled) stays silent BEFORE it touches the FSM: it used to
      // enter CallAnswered with no CALL_ACK queued, showing CONNECTING
      // and ignoring every other caller until the answer window expired.
      if (!respondToCall(cfg_.policy, *call, lastRxQuality_)) return;
      if ((fsm_.state() == FsmState::Connected ||
           fsm_.state() == FsmState::Disconnecting) &&
          call->srcCall == remoteCall_) {
        // The peer is calling FRESH while we still hold a session with
        // it: it lost that session (died at marginal SNR, rebooted,
        // operator abort). This is the session-level reconnect dedup
        // the FSM's rxCall comment always promised but nothing
        // implemented - without it the stale side IGNORED every
        // reconnect CALL while those same CALLs refreshed its idle
        // timer, keeping the dead session immortal and the link down
        // for good. Tear down as a FAULT drop (resumable: the peer may
        // present the token in its START) and answer as a fresh
        // responder.
        faultDisc_ = true;
        fsm_.cmdAbort(now, FsmDiscCause::LinkLost);
        drainFsmActions(now);
      }
      if (fsm_.state() == FsmState::Calling) {
        // Simultaneous-connect collision: both stations are calling each
        // other. Deterministic tie-break - the lexically GREATER callsign
        // yields and answers as responder; the other ignores the CALL
        // and keeps its initiator ladder running.
        if (call->srcCall != remoteCall_ ||
            cfg_.policy.ownCall <= call->srcCall) {
          return;
        }
      }
      if (fsm_.state() == FsmState::Idle) {
        hsRttSec_ = 0.0;  // a new handshake measures its own channel
        hsTxAt_ = -1.0;
        hsTxAmbiguous_ = false;
      }
      lastCall_ = *call;
      callRxCfoHz_ = q.cfoHz;  // the caller's UNCORRECTED frequency
      remoteCall_ = call->srcCall;
      isInitiator_ = false;
      hsOnCss_ = lastRxWasCss_;  // answer on the transport that reached us
      // Answer on the FAMILY that reached us too. The caller stepped down
      // the ladder because the wider family would not close; replying on
      // our own configured family would put the answer right back into
      // the channel that just failed. Restored on teardown.
      adoptSessionFamily(rxFamily_, now);
      fsm_.rxCall(now);
      break;
    }
    case LinkType::CallAck: {
      auto ack = CallAckBody::parse(f.body);
      // CALL_ACK carries no addressing: outside our own Calling state it
      // is another pair's handshake (it used to retune our TX by its CFO
      // report mid-session, and advance our FSM on someone else's ack).
      if (!ack || fsm_.state() != FsmState::Calling) return;
      noteHandshakeRtt(now);
      lastCallAck_ = *ack;
      if (cfg_.policy.requireEncryption &&
          !(cfg_.policy.caps & ack->caps & kCapEncryption)) {
        refuseUnencrypted(now);
        break;
      }
      onCfoReport(ack->cfoHalfHz * 0.5);
      fsm_.rxCallAck(now);
      break;
    }
    case LinkType::Start: {
      noteHandshakeRtt(now);  // responder: its CALL_ACK -> this START
      auto start = StartBody::parse(f.body);
      if (!start) return;
      if (fsm_.state() == FsmState::Connected && !isInitiator_ &&
          !lastStartAckBody_.empty() && f.env.sessionId == sessionId_) {
        // Duplicate START: our START_ACK was lost on the way back (near
        // the deep-tier floor every leg runs ~50%). Repeat the SAME ack
        // - never re-run session setup or the KEX.
        queueControl(LinkType::StartAck, lastStartAckBody_, hsSig(),
                     hsMode());
        return;
      }
      if (fsm_.state() != FsmState::CallAnswered) return;
      sessionId_ = f.env.sessionId;  // the initiator's choice (see SendStart)
      // The responder consults its own memory of this peer/channel too:
      // evaluateStart() takes the LOWER of the proposal and its own view.
      applyChanMemSeed(lastCall_.srcCall, now);
      auto r = evaluateStart(cfg_.policy, lastCall_, *start, q);
      bool ok = std::holds_alternative<StartAckBody>(r);
      if (!ok) pendingNakReason_ = std::get<StartNakBody>(r).reason;
      if (pendingNakReason_ == StartNakReason::EncryptionRequired && !ok) {
        SKW_WARN("session from %s refused: encryption is required and was "
                 "not agreed", lastCall_.srcCall.c_str());
        events_.push_back("EVT:CRYPTO REQUIRED");
      }
#ifdef SKW_HAVE_CRYPTO
      cryptoOn_ = false;
      pendingKexResponse_.clear();
      if (ok && (start->caps & kCapEncryption)) {
        // Encryption was negotiated: the KEX must succeed or the session
        // is refused (SECURITY.md - no silent cleartext fallback).
        crypto_.zeroize();
        bool kexOk = crypto_.setPsk(cfg_.psk) && !start->kexPublic.empty();
        if (kexOk) {
          isInitiator_ = false;
          if (auto blob = crypto_.acceptKexInit(kexCtx(), start->kexPublic)) {
            pendingKexResponse_ = std::move(*blob);
          } else {
            kexOk = false;  // transcript auth failed
          }
        }
        if (!kexOk) {
          // No PSK here, no KEX material, or the transcript did not
          // authenticate: refuse - never fall back to cleartext.
          ok = false;
          pendingNakReason_ = StartNakReason::AuthFailed;
        } else {
          cryptoOn_ = true;
          resetCryptoSequences();
        }
      }
#endif
      if (ok) {
        const auto& acc = std::get<StartAckBody>(r);
        mode_ = acc.finalMode;
        sessionMaxMode_ = acc.maxMode;
        commitSessionCaps(start->caps);
      }
      fsm_.rxStart(now, ok);
      break;
    }
    case LinkType::StartAck: {
      auto ack = StartAckBody::parse(f.body);
      // Only the answer to OUR outstanding START. A duplicate (the peer
      // re-acks a retried START) or a forged/overheard one arriving while
      // Connected used to re-run the KEX - resetting the epoch and the
      // nonce high-water - or, on a bad blob, switch crypto OFF and carry
      // on in cleartext; it also overwrote mode_ behind applyMode's back.
      if (!ack || fsm_.state() != FsmState::WaitStartAck ||
          f.env.sessionId != sessionId_) {
        return;
      }
      noteHandshakeRtt(now);
#ifdef SKW_HAVE_CRYPTO
      startKexBlob_.clear();  // this attempt's exchange is settled now
      if (sessionCaps_ & kCapEncryption) {
        if (ack->kexResponse.empty() ||
            !crypto_.acceptKexResponse(kexCtx(), ack->kexResponse)) {
          // Peer could not authenticate: tear down rather than continue
          // in cleartext.
          crypto_.zeroize();
          cryptoOn_ = false;
          fsm_.rxStartNak(now);
          return;
        }
        cryptoOn_ = true;
        resetCryptoSequences();
      }
#endif
      {
        // The responder may only LOWER what we proposed, and never below
        // the ladder this session has (M0-M3 need the CSS tier).
        const int lowest = (sessionCaps_ & kCapCssTier) ? 0 : kFirstMode;
        sessionMaxMode_ = std::max(
            lowest, std::min<int>(ack->maxMode, cfg_.policy.maxMode));
        mode_ = std::clamp<int>(
            ack->finalMode, lowest,
            std::max(lowest, std::min(startProposal_, sessionMaxMode_)));
      }
      if (ack->hasResumeToken && (sessionCaps_ & kCapResume)) {
        resumeCtx_.valid = true;
        resumeCtx_.token = ack->resumeToken;
        resumeCtx_.remoteCall = remoteCall_;
        resumeCtx_.family = cfg_.policy.family;
        resumeCtx_.caps = sessionCaps_;
        resumeCtx_.maxMode = sessionMaxMode_;
        resumeCtx_.freshAt = now;
        resumeCtx_.sessionId = sessionId_;
      }
      fsm_.rxStartAck(now);
      break;
    }
    case LinkType::StartNak: {
      auto nak = StartNakBody::parse(f.body);
      // Only a refusal of OUR outstanding START/RESUME_REQ. A late
      // duplicate NAK arriving after the session came up used to replay
      // the whole pipeline (duplicate messages), abort transfers and
      // queue a stray START.
      if (fsm_.state() != FsmState::WaitStartAck ||
          f.env.sessionId != sessionId_) {
        return;
      }
      // ResumeInvalid is NEVER fatal (frame.hpp, PROTOCOL.md): the peer
      // kept nothing to continue from, so fall back to a clean START on
      // this same call. It is an answer to us only if this connect
      // attempt sent a RESUME_REQ (resumeAttempted_ - NOT sentResumeReq_,
      // which a START retry clears: the NAK for a RESUME_REQ can arrive
      // after a retry has moved on, a control frame sitting 10-20 s in
      // the capture ladder, and treating it as a hard refusal was the
      // whole reconnect-after-peer-death failure). Anything else - a
      // ResumeInvalid with no RESUME_REQ of ours, or a repeat after the
      // fallback already went out - is ignored: acting on it replayed
      // the pipeline a second time and queued a stray START.
      if (nak && nak->reason == StartNakReason::ResumeInvalid) {
        if (!resumeAttempted_ || !resumeCtx_.valid) return;
        // The paused pipeline is dead - the peer kept nothing to
        // continue from.
        sentResumeReq_ = false;
        resumeCtx_.valid = false;
        replayPipelineForFreshPeer();
        queueStart(now);  // with the KEX when encryption is negotiated
        return;  // FSM stays in WaitStartAck for the real START_ACK
      }
      // A refused connect is one of the few failures an operator can
      // actually act on (wrong family, wrong band plan, a peer that
      // will not talk to us), so name it rather than leaving the
      // station to fall silently back to LISTENING.
      if (nak) {
        const char* why = "unknown";
        switch (nak->reason) {
          case StartNakReason::FamilyMismatch: why = "family mismatch"; break;
          case StartNakReason::VersionMismatch: why = "version mismatch"; break;
          case StartNakReason::CapabilityConflict:
            why = "capability conflict";
            break;
          case StartNakReason::AuthFailed: why = "authentication failed"; break;
          case StartNakReason::ResumeInvalid: why = "resume token invalid"; break;
          case StartNakReason::EncryptionRequired:
            why = "encryption required there";
            break;
        }
        SKW_WARN("peer refused our START: %s (reason %u)", why,
                 unsigned(nak->reason));
        lastRefusal_ = nak->reason;
      }
      fsm_.rxStartNak(now);
      break;
    }
    case LinkType::ResumeReq: {
      auto rr = ResumeReqBody::parse(f.body);
      if (!rr) return;
      if (fsm_.state() == FsmState::Connected && !isInitiator_ && resumed_ &&
          !lastResumeAckBody_.empty() && f.env.sessionId == sessionId_ &&
          rr->token == resumeCtx_.token) {
        // Repeated request: our RESUME_ACK was lost. Same answer, as for a
        // duplicate START.
        queueControl(LinkType::ResumeAck, lastResumeAckBody_, hsSig(),
                     hsMode());
        return;
      }
      if (fsm_.state() != FsmState::CallAnswered) return;
      sessionId_ = f.env.sessionId;  // a resume continues the session id
      const bool ok = resumeCtx_.valid && !cfg_.policy.requireEncryption &&
                      rr->token == resumeCtx_.token &&
                      lastCall_.srcCall == resumeCtx_.remoteCall &&
                      cfg_.policy.family == resumeCtx_.family &&
                      (now - resumeCtx_.freshAt) < kResumeWindowSec;
      if (!ok) {
        // Reject the token but stay ready: the peer falls back to a
        // clean START on this same call (PROTOCOL.md - never fatal).
        queueControl(LinkType::StartNak,
                     StartNakBody{StartNakReason::ResumeInvalid}.pack(),
                     hsSig(), hsMode());
        return;
      }
      sendResumeAckInstead_ = true;
      commitSessionCaps(resumeCtx_.caps);
      adoptResume(rr->lastRxSeq, q);
      fsm_.rxStart(now, true);  // emits ResumeAck via the StartAck slot
      break;
    }
    case LinkType::ResumeAck: {
      auto ra = ResumeAckBody::parse(f.body);
      if (!ra || !sentResumeReq_ ||
          fsm_.state() != FsmState::WaitStartAck ||
          f.env.sessionId != sessionId_) {
        return;
      }
      sentResumeReq_ = false;
      adoptResume(ra->lastRxSeq, q);
      fsm_.rxStartAck(now);
      break;
    }
    case LinkType::Data: {
      if (fsm_.state() != FsmState::Connected) return;
      auto d = replayedData ? std::optional<DataBody>(DataBody{})
                            : DataBody::parse(f.body);
      if (!d) return;
      // (Responder mode adoption from the DATA header was tried here
      // 2026-09-05 and removed: across a 900 s half-duplex churn soak with
      // ten mode changes it never fired once - apply-at-announce plus the
      // MODE_CHANGE-on-receipt path keep both ends in step - while it cost
      // the deep-tier throughput gate 19% -> 11% of net.)
      if (turnSchedActive()) {
        // A DATA frame proves the peer holds (or just took) the sending
        // role: an outstanding grant is confirmed, and a station that
        // STILL believes it is the ISS has diverged (a lost grant
        // series). Deterministic tie-break: the responder yields, the
        // initiator holds - the link converges to one sender either way.
        if (grantAwaitingData_ && getenv("SKW_TURN_DEBUG")) {
          fprintf(stderr, "%s GRANT t=%.1f CONFIRMED by peer DATA\n",
                  cfg_.policy.ownCall.c_str(), now);
        }
        grantAwaitingData_ = false;
        if (turnRole_ == TurnRole::Iss && !isInitiator_) {
          setTurnRole(TurnRole::Irs, now);
        }
      }
      // (AMC retry accounting happens after the ARQ accept below: a
      // retransmission that arrives as a DUPLICATE proves the original
      // got through, so it was the MAC's doing, not the channel's.)
      // Stash the proto flags with the payload so they survive the
      // out-of-order window and reach the proto layer in order.
      std::vector<uint8_t> stored;
      stored.reserve(1 + d->payload.size());
      stored.push_back(f.env.flags & kFlagMoreFragments);
      stored.insert(stored.end(), d->payload.begin(), d->payload.end());
      const uint16_t baseBefore = arqRx_.ackBase();
      const auto acc =
          replayedData ? ArqRx::Accept::Duplicate
                       : arqRx_.onData(f.env.sequence, std::move(stored));
      // Soft bits of this frame are spent, and any held under a sequence
      // that has only now come within the sender's reach belong to the
      // frame 256 before it (a spurious repeat that failed to decode).
      harq_.dropFrame(uint8_t(LinkType::Data), uint8_t(f.env.sequence));
      for (uint16_t s = baseBefore; s != arqRx_.ackBase(); ++s) {
        harq_.dropFrame(uint8_t(LinkType::Data), uint8_t(s + 1 + kArqSpan));
      }
      // A retransmission counts as channel evidence only when it is the
      // FIRST copy to arrive (the earlier copies were lost). A duplicate
      // means the original was received and the retransmit was
      // spurious - a frame stranded at a turn handover, or the drain's
      // fast-retransmit racing a late ACK. Turn-taking produces those
      // structurally; counted as retries they held the ratio at 0.2-0.5
      // and pinned the ladder at M6 for 300 s at a measured 10-12 dB,
      // above the 0.15 promotion gate (churn seed 11).
      if (amc_) {
        const bool duplicate = acc == decltype(acc)::Duplicate;
        amc_->onFrameResult(retx && !duplicate, true, now);
      }
      static const bool protoDbg = getenv("SKW_PROTO_DEBUG") != nullptr;
      if (protoDbg) {
        fprintf(stderr, "%s rxDATA seq=%u flags=%02x len=%zu acc=%d\n",
                cfg_.policy.ownCall.c_str(), f.env.sequence, f.env.flags,
                d->payload.size(), int(acc));
      }
      for (auto& p : arqRx_.takeDelivered()) {
        if (p.empty()) continue;
        protoRx_.onSegment(
            p[0], std::span<const uint8_t>(p.data() + 1, p.size() - 1));
      }
      // Feedback: only the POLL burst is answered. The ISS sends its
      // window back to back and listens after the burst that polls, so a
      // per-burst ACK lands on the next burst while the ISS is keyed and
      // deaf (ST2 NARROW Moderate: every ACK lost, the session torn down
      // by the idle clock). On the VHF-FM deep pipe the window is 16
      // frames, which also keeps the reverse channel from eating ~25% of
      // the airtime at the top rungs. A lost poll burst is covered by the
      // tail flush in tick() (dataSinceAck_) and by the sender's
      // retransmission timer.
      ++dataSinceAck_;
      lastDataRxAt_ = now;
      if (rxPoll_) {
        ackPending_ = true;
        dataSinceAck_ = 0;
      }
      break;
    }
    case LinkType::Ack: {
      auto a = AckBody::parse(f.body);
      if (!a) return;
      static const bool protoDbg = getenv("SKW_PROTO_DEBUG") != nullptr;
      if (protoDbg) {
        fprintf(stderr, "%s rxACK base=%u bitmap=%04x inflight=%zu\n",
                cfg_.policy.ownCall.c_str(), a->ackBase, a->gapBitmap,
                arqTx_.inFlight());
      }
      // Responder-side pin request (rx_flags). Only the initiator acts
      // on it, so there is still exactly one mode controller.
      if (isInitiator_ && amc_ && (a->rxFlags & kRxFlagModeReq)) {
        const uint8_t want = a->rxFlags & kRxFlagModeMask;
        if (want == kRxModeAuto) {
          if (amc_->pinned()) amc_->unpin();
          queuedMode_.reset();
        } else {
          const int lowest = (sessionCaps_ & kCapCssTier) ? 0 : kFirstMode;
          if (int(want) >= lowest && int(want) <= sessionMaxMode_ &&
              int(want) < kNumModes &&
              (!amc_->pinned() || amc_->mode() != want)) {
            amc_->pin(want, now);
            operatorModeChange(int(want), std::nullopt, now);
          }
        }
      }
      if (amc_) amc_->onRemoteSnr(a->snrHalfDb * 0.5, now);
      remoteSnrDb_ = a->snrHalfDb * 0.5;
      onCfoReport(a->cfoHalfHz * 0.5);
      lastFeedbackAt_ = now;  // ends the post-burst listen turn
      // Explicit NAK: the peer heard a DATA burst it could not decode.
      // Its ack_base is the frame it needs; resend it NOW rather than
      // after the retransmission timer (50-90 s under fading - the
      // per-frame cost that made the floor scenario deliver nothing).
      if (a->rxFlags & kRxFlagRxFail) {
        static const bool nakDbg = getenv("SKW_ARQ_DEBUG") != nullptr;
        const bool q = arqTx_.nakAt(a->ackBase, now);
        if (nakDbg) {
          fprintf(stderr, "%s rxNAK base=%u requeued=%d\n",
                  cfg_.policy.ownCall.c_str(), a->ackBase, q ? 1 : 0);
        }
        // A NAK IS demotion evidence. The sender's only failure signal
        // for its own bursts used to be the ACK timeout (charged to the
        // AMC in tick); a NAK arrives before the timer and re-arms it,
        // so without this the AMC never heard of a single lost burst -
        // measured on the static M3 ramp as one frame NAKed 22 times at
        // an unchanged mode until the retry budget tore the session
        // down. ONE charge per NAK: a NAK is one lost burst. The timeout
        // path charges two per timeout EVENT however many bursts were in
        // flight; a NAK arrives per burst, and on the 16-deep VHF-FM pipe
        // several bursts fail inside one RTO - two per NAK drew several
        // times the old demotion pressure for the same loss and knocked
        // M14 down mid-run (VHF sustained gate 24.0 vs 25.0 kbps). The
        // static M3 case that needed charging at all had 22 NAKs.
        if (amc_) amc_->onFrameResult(false, false, now);
      }
      // Turn-taking: mirror the peer's break request. Tracking the
      // LATEST ACK (set or clear) means a withdrawn request cannot
      // leave a stale grant pending.
      if (turnSchedActive()) {
        breakReqPending_ = (a->rxFlags & kRxFlagBreakReq) != 0;
        // Only a listener asks for the turn. If we are listening too, and
        // have not just granted it, there is no sender: the initiator
        // takes the role, and grants it at once when it has no data of its
        // own. (Its other reclaim rule needs data, so a responder that
        // yielded to an idle initiator waited until the session died.)
        if (breakReqPending_ && isInitiator_ &&
            turnRole_ == TurnRole::Irs && !grantAwaitingData_) {
          setTurnRole(TurnRole::Iss, now);
        }
      }
      arqTx_.onAck(*a, now);
      break;
    }
    case LinkType::ModeChange: {
      auto mc = ModeChangeBody::parse(f.body);
      if (!mc || fsm_.state() != FsmState::Connected) return;
      if (isInitiator_) return;  // only the initiator drives mode control
      // Above the session cap (our own max_mode is part of it): refuse,
      // unacknowledged. The initiator's AMC is capped by the same figure,
      // so this only stops a peer that ignores it.
      if (int(mc->targetMode) > sessionMaxMode_) return;
      // Nor below the ladder this session has (M0-M3 need the CSS tier).
      if (int(mc->targetMode) < kFirstMode && !(sessionCaps_ & kCapCssTier)) {
        return;
      }
      // Demote-echo on the ROBUST transport; promote-echo rides the
      // target, as the announcement did (OFDM to OFDM: a CSS session's
      // first step up still echoes at its own CSS mode).
      {
        const int ackMode = modeChangeTxMode(mode_, int(mc->targetMode));
        queueControl(LinkType::ModeAck, ModeAckBody{mc->epoch}.pack(),
                     sigForMode(ackMode), ackMode);
      }
      applyMode(mc->targetMode, CpMode(mc->cpMode), now);
      break;
    }
    case LinkType::ModeAck: {
      auto ma = ModeAckBody::parse(f.body);
      if (!ma || pendingMode_ < 0 || ma->epoch != modeEpoch_) return;
      applyMode(pendingMode_, pendingCp_, now);
      pendingMode_ = -1;
      break;
    }
    case LinkType::Disc: {
      auto d = DiscBody::parse(f.body);
      const bool fault = d && d->reason != DiscReason::Normal;
      if (fault) faultDisc_ = true;  // peer dropped us for cause: resumable
      fsm_.rxDisc(now, fault);
      break;
    }
    case LinkType::DiscAck:
      fsm_.rxDiscAck(now);
      break;
    case LinkType::Probe: {
      auto p = ProbeBody::parse(f.body);
      if (!p || fsm_.state() != FsmState::Connected) return;
      // Decoded at the candidate mode: clean when the margin holds,
      // marginal when it decoded right at the edge.
      const double floor = fadingFloorDb(cfg_.policy.family, p->probeMode);
      const double ref = floor < 90.0
                             ? floor
                             : floorDb(cfg_.policy.family, p->probeMode);
      // Same operating point as the AMC's promote margin (amc.hpp): the
      // probe is the AMC's admission test for a rung, so "clean" means
      // the rung is promotable, in the calibrated table convention.
      const uint8_t quality = q.snrDb >= ref + kProbeCleanMarginDb
                                  ? kProbeClean
                                  : kProbeMarginal;
      queueControl(LinkType::ProbeAck,
                   ProbeAckBody{p->probeId, quality}.pack(),
                   sigForMode(mode_), std::min(mode_, 8));
      break;
    }
    case LinkType::ProbeAck: {
      auto pa = ProbeAckBody::parse(f.body);
      if (!pa || !isInitiator_) return;
      const bool clearedNow =
          probeGate_.onProbeAck(pa->probeId, pa->decodedOk);
      if (amc_) amc_->onProbeResult(clearedNow, now);
      break;
    }
    case LinkType::MaskUpdate: {
      auto mu = MaskUpdateBody::parse(f.body);
      if (!mu || fsm_.state() != FsmState::Connected) return;
      // The peer's RX sees interference on these carriers: zero them in
      // OUR transmissions from now on, and confirm.
      CarrierMask proposed;  // wire mask covers the HF 72-carrier max
      std::copy(mu->mask.begin(), mu->mask.end(), proposed.bits.begin());
      // Never more than our own detector would ever propose: a peer mask
      // excluding most carriers (all-zero hung the TX symbol loops) is
      // refused, unacknowledged, and the current mask stays.
      if (proposed.maskedCount(cfg_.policy.family) >
          MaskDetectorConfig{}.maxMasked(plan(cfg_.policy.family).carriers())) {
        return;
      }
      txMask_ = proposed;
      static const bool maskDbg = getenv("SKW_MASK_DEBUG") != nullptr;
      if (maskDbg) {
        fprintf(stderr, "%s rxMASKUPD epoch=%d masked=%d\n",
                cfg_.policy.ownCall.c_str(), mu->epoch,
                txMask_.maskedCount(cfg_.policy.family));
      }
      queueControl(LinkType::MaskAck, MaskAckBody{mu->epoch}.pack(),
                   sigForMode(mode_),
                   std::min(mode_, 8));
      break;
    }
    case LinkType::MaskAck: {
      auto ma = MaskAckBody::parse(f.body);
      static const bool maskDbg = getenv("SKW_MASK_DEBUG") != nullptr;
      if (maskDbg) {
        fprintf(stderr, "%s rxMASKACK epoch=%d pending=%d\n",
                cfg_.policy.ownCall.c_str(), ma ? ma->epoch : -1,
                pendingMaskEpoch_);
      }
      if (!ma || pendingMaskEpoch_ < 0 ||
          ma->epoch != uint8_t(pendingMaskEpoch_)) {
        return;
      }
      confirmRxMask(pendingRxMask_);  // peer now zeroes these toward us
      pendingMaskEpoch_ = -1;
      maskCooldownUntil_ = lastNow_ + 20.0;  // space successive epochs
      break;
    }
    case LinkType::KeyUpdate: {
#ifdef SKW_HAVE_CRYPTO
      auto ku = KeyUpdateBody::parse(f.body);
      if (!ku || !cryptoOn_ || fsm_.state() != FsmState::Connected) return;
      if (isInitiator_) {
        // The responder's echo: it has switched, so we may too.
        if (pendingEpoch_ != 0 &&
            ku->newEpoch == uint8_t(pendingEpoch_ & 0xFF)) {
          completeRotation(now);
        }
        return;
      }
      // Responder. The wire carries the low byte; resolve it to the epoch
      // just above ours (255 -> 256 used to resolve to 0 and be refused).
      const uint16_t cur = crypto_.epoch();
      uint16_t want = uint16_t((cur & 0xFF00) | ku->newEpoch);
      if (want <= cur) want = uint16_t(want + 0x100);
      if (want == uint16_t(cur + 1)) {
        crypto_.setEpoch(want);
        harq_.clear();
      } else if (ku->newEpoch != uint8_t(cur & 0xFF)) {
        return;  // neither the next epoch nor a repeat of the current one
      }
      // Echo (also for a repeat: our earlier echo was lost).
      queueControl(LinkType::KeyUpdate, KeyUpdateBody{ku->newEpoch}.pack(),
                   sigForMode(mode_), std::min(mode_, 8));
#endif
      break;
    }
#ifdef SKW_HAVE_VOICE
    case LinkType::VoiceOpen: {
      auto vo = VoiceOpenBody::parse(f.body);
      if (!vo || fsm_.state() != FsmState::Connected) return;
      if (!(sessionCaps_ & kCapVoice) || bvOpen_) return;  // not negotiated
      // Accept at what our transport can carry (never above the peer's
      // proposal): the responder may only lower it.
      auto plan = planVoiceStream(cfg_.policy.family, mode_, cpMode_, vo->codec,
                                  sealBytes());
      if (!plan) return;  // cannot carry voice here: stay silent
      voicePlan_ = *plan;
      voiceEnc_.setCodec(plan->codec);
      voiceFsm_.rxOpen(plan->codec, now);
      drainVoiceActions(now);
      break;
    }
    case LinkType::VoiceOpenAck: {
      auto vo = VoiceOpenBody::parse(f.body);
      if (!vo) return;
      voiceEnc_.setCodec(vo->codec);
      voiceFsm_.rxOpenAck(vo->codec, now);
      drainVoiceActions(now);
      break;
    }
    case LinkType::VoiceClose:
      voiceFsm_.rxClose(now);
      drainVoiceActions(now);
      jitter_.reset();
      voiceDec_.reset();
      haveVoiceRxSeq_ = false;
      break;
    case LinkType::VoicePttReq:
      // Tie-break by callsign order so a simultaneous request never
      // leaves both stations believing they hold the channel.
      voiceFsm_.rxPttReq(now, cfg_.policy.ownCall < remoteCall_);
      drainVoiceActions(now);
      break;
    case LinkType::VoicePttGrant:
      voiceFsm_.rxPttGrant(now);
      drainVoiceActions(now);
      break;
    case LinkType::VoicePttEnd:
      voiceFsm_.rxPttEnd(now);
      drainVoiceActions(now);
      break;
    case LinkType::VoiceData: {
      if (fsm_.state() != FsmState::Connected) return;
      auto vd = VoiceDataBody::parse(f.body);
      if (!vd) return;
      // Gaps in the VOICE sequence space conceal; they are never NAKed.
      if (haveVoiceRxSeq_) {
        const int16_t gap = seqDiff(f.env.sequence, voiceRxSeq_);
        if (gap > 1) {
          // Bounded here as well as in onGap: a far-off sequence number
          // (from the air) must not ask for gigabytes of concealment.
          voiceDec_.onGap(std::min<int>(gap - 1, 16) * vd->frameCount);
        } else if (gap <= 0) {
          return;  // duplicate or reordered: voice has no retransmission
        }
      }
      voiceRxSeq_ = f.env.sequence;
      haveVoiceRxSeq_ = true;
      voiceDec_.onVoiceData(*vd);
      voiceFsm_.rxVoiceActivity(now);  // frees us if PTT_END is lost
      jitter_.push(voiceDec_.takePcm());
      break;
    }
    case LinkType::BcastVoice:
      rxBroadcastVoice(f, now);
      break;
#endif
    case LinkType::Keepalive: {
      // The peer's SNR report: on a quiet link (no DATA, so no ACKs) the
      // only view of the channel from its end the AMC gets.
      if (auto ka = KeepaliveBody::parse(f.body)) {
        remoteSnrDb_ = ka->snrHalfDb * 0.5;
        if (amc_) amc_->onRemoteSnr(remoteSnrDb_, now);
      }
      // rxTraffic already refreshed OUR idle timer. Answer if we have been
      // silent a while, so the sender's is refreshed too: on a quiet link
      // the station that hears keepalives would otherwise never send.
      if (fsm_.state() == FsmState::Connected &&
          now - fsm_.lastTxTime() >= fsm_.keepaliveSec() / 2.0 &&
          std::none_of(outQueue_.begin(), outQueue_.end(), [](const OutFrame& q) {
            return q.env.type == LinkType::Keepalive;
          })) {
        queueKeepalive();
      }
      break;
    }
    case LinkType::TurnGrant: {
      auto tg = TurnGrantBody::parse(f.body);
      if (!tg || !turnSchedActive()) return;
      if (int(tg->epoch) == peerGrantEpoch_) {
        break;  // retried grant already accepted; our DATA will confirm
      }
      peerGrantEpoch_ = tg->epoch;
      if (getenv("SKW_TURN_DEBUG")) {
        fprintf(stderr, "%s GRANT t=%.1f RECEIVED epoch=%u (was %s)\n",
                cfg_.policy.ownCall.c_str(), now, unsigned(tg->epoch),
                turnRole_ == TurnRole::Iss ? "ISS" : "IRS");
      }
      // The granting peer clearly has nothing to send right now; a
      // stale request from before its grant must not bounce the turn
      // straight back. An outstanding grant of our own is cancelled -
      // crossing grants (both ends yielding at once) must not keep
      // re-announcing a handover neither side wants.
      breakReqPending_ = false;
      grantAwaitingData_ = false;
      setTurnRole(TurnRole::Iss, now);
      break;
    }
    default:
      break;  // unknown-to-this-phase types are ignored, never fatal
  }

  // DEEP-TIER FRAME LENGTH, growth half. Measured across the WHOLE frame
  // rather than inside the ACK case: the envelope's piggybacked ack_base
  // releases frames before any dedicated ACK is parsed, so an ACK-only
  // hook saw no progress and never grew (observed: the target stayed at
  // 2 codewords and goodput stayed at 7% of net).
  if (arqTx_.inFlight() < inFlightBefore) {
    CwTarget* cw = mode_ <= 3 ? &cssCw_ : mode_ <= 7 ? &robustCw_ : nullptr;
    if (cw && cw->grow()) {
      updateArqTimeout();
      if (getenv("SKW_CSS_DEBUG")) {
        fprintf(stderr, "%s grow -> cw=%d budget=%zu\n",
                mode_ <= 3 ? "css" : "robust", cw->target, dataBudget_);
      }
    }
  }
  drainFsmActions(now);
}

}  // namespace skw
