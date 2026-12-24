# Skywave Signal Processing Design

## Scope

The sample-domain design: RX and TX chains, synchronization algorithms,
equalization, input levels, TX levels, and clear-channel assessment.
Waveform parameters are in [WAVEFORM.md](WAVEFORM.md).

## Sample Domain Overview

- external interface: `48 kHz` mono float32 (PortAudio), real passband
- internal PHY domain: complex baseband at `12 kHz`, produced by a −1500 Hz
  complex mixer followed by 2-stage polyphase decimation (×2 then ×2); the
  sharp stage-2 lowpass (at 24 kHz: pass ±1400 Hz, stop ±1650 Hz, 70 dB)
  simultaneously rejects the real input's negative-frequency image (whose
  modem content begins at −1687 Hz for ULTRA) and anti-aliases the final
  decimation. TX runs the mirror chain (2-stage interpolation with short
  image filters, mix +1500 Hz, take real part)
- rationale: 4× less work in every downstream block (FFT becomes 320-point
  at 12 kHz — implemented as the 1280-point equivalent grid: FFT size 320,
  spacing 37.5 Hz), and the complex domain simplifies CFO handling
- all DSP blocks are fixed-size, allocation-free, and process in hops of one
  OFDM symbol

## RX Chain

```text
audio in (48k real)
  -> level meter (telemetry only; the signal is not scaled)
  -> mix(-centerHz) + 2-stage decimate (x2,x2)  ->  12k complex baseband
  -> sync engine (chirp detector, per capture)
  -> CFO rotator (from sync + in-frame FLL)
  -> symbol FFT (320)
  -> pilot processor -> Kalman channel tracker (+ RTS smoothing)
  -> despreader (MRC over S copies, channel-weighted)
  -> soft demapper (max-log LLRs)
  -> deinterleave -> LDPC decode -> dewhiten
  -> link layer (CRC-32 per link frame)
```

### Input Level (no AGC, no DC block)

The RX chain has no AGC and no DC blocker, deliberately: every stage
after the converters is level-independent. Samples that are not audio
(NaN, infinity, absurdly large) are zeroed at the downconverter, the chirp
detector and the frame receiver: one of them would otherwise stay in the
detector's noise tracker for good. The chirp detector scores
NORMALIZED correlation against a tracked noise floor, the ZC stage and
the channel tracker estimate the complex channel gain (amplitude
included) and the noise from the signal itself - the tracker runs on bins
scaled to a unit-power channel, because its numerical floors are absolute
numbers - and LLRs scale with their ratio - so the input level does not matter within the converters'
range, and a gain loop could only add pumping inside a frame. A DC
offset lands at −centerHz in baseband (−1500 Hz on HF), outside every
family's carriers: the OFDM and CSS stages read only in-band bins, and
the converter and detector band filters attenuate it (for the widest
families it sits in their transition bands, so a gross DC offset still
costs detection margin there). The worker measures the input level per
chunk for telemetry only (the GUI meter and the `AUDIOLEVEL` control
query); the operator sets the radio's audio level, not the modem.

### Sync Engine

States: `SEARCH → COARSE → FINE → TRACK → (FLYWHEEL) → SEARCH`

- `SEARCH`: continuous chirp matched filter at 12 kHz on a decimated
  correlation grid (HF every 4 samples; VHF every sample, because its
  ~6.6 kHz sweep's correlation peak is under 2 samples wide - see
  [WAVEFORM.md](WAVEFORM.md) VHF-FM); two correlators per family (up-chirp, down-chirp) give
  the signature bit; families are searched in parallel (3 families × 2
  polarities = 6 cheap correlators). An all-inverted signature pattern
  (e.g., down–down where only up–up is valid) indicates **sideband
  inversion** ([WAVEFORM.md](WAVEFORM.md)): the engine conjugates the
  baseband, re-runs the match, and proceeds normally with an
  `inverted-spectrum` telemetry flag set. Near the floor a slope slot can
  flip and a 4-rep signature reads as another one rep away (calling
  U-U-D-D a rep early matches three of CSS U-D-D-U's slots), so a 4-rep
  detection also carries the best reading of each other signature at its
  start or ±1 rep scoring ≥ 0.7 of the winner; the receiver tries those
  only when the winner's path finds no header. NARROW and MID CSS use a
  12-rep signature: patterns of different lengths compete on a
  length-normalized score, each start is judged against the noise floor
  snapshot at its 4-rep decision point (so 4-rep detection is unchanged
  by the longer horizon), and a long reading vetoes neighbours only when
  valid
- `COARSE`: correlation peak → timing ±1 ms; CFO from slope diversity plus
  inter-rep phase → <1 Hz. The matched filter integrates ±55 Hz for every
  signature. An LFM frequency offset masquerades as a timing shift
  (Δt = Δf·T/B); up-reps and down-reps shift in opposite directions, so
  the peak-time difference between slopes yields coarse CFO and the mean
  yields true timing; inter-rep correlation phase refines within its
  ambiguity (1/(gap·T): 6.25 Hz fast/calling/CSS, 3.125 Hz robust)
- `BRANCH` (since v1.2.0, GAP_CLOSURE_PLAN.md R1): the fine estimate's
  branch is NOT trusted. The up–up fast signature has no coarse estimate
  (any |CFO| > 3.1 Hz aliased), and two-path multipath biases the coarse
  estimate of the others by several branches (~15 Hz on WIDE at 2 ms - the
  whole WIDE/CCIR-Poor header outage). Every branch within ±55 Hz is
  scored by a local ZC fit (start corrected for the pattern's
  delay-Doppler bias), and the header decode arbitrates: best-scoring
  branch, then the detector's own, then the runner-up. (The ZC fit alone
  picks a wrong neighbour on ~25% of fast frames under CCIR Poor fading.)
- `FINE`: matched-filter ZC correlation (3 symbols fast, 6 robust; see
  WAVEFORM.md "Fine Sync Symbols") refines timing to ±2 samples @ 12 k and
  CFO via an ML fit over the per-symbol correlation phases. A fit residual
  > 3σ from the chirp prior drops the prior (wrong branch). The FFT window
  anchors on the earliest tap ≥ ½ peak power, backed off by the profile's
  multipath margin (HF 16 samples, VHF 2): a fading early path that is
  weak at ZC time re-emerges inside the window (R4)
- `TRACK`: a per-tap Gauss–Markov Kalman filter on a delay grid starting
  5 taps (HF) ahead of the window and reaching 4.7 ms behind it - 6.7 ms
  when the ZC block shows an echo that late - with process noise scaled to
  the frame-mean channel power (R5). That power comes from correlating
  each header pilot with the next symbol's neighbouring pilot (same
  channel, independent noise), not from subtracting an out-of-band noise
  floor: behind the downconverter the out-of-band bins are empty; the frame is buffered, so a fixed-interval RTS
  smoother runs over each walk and every symbol is equalized with
  past AND future pilots (R6). A first-order FLL on the symbol-to-symbol
  channel rotation (gain 0.2 fast, 0.1 robust) re-derotates
  phase-continuously, tracking in-frame LO drift ≥ 1 Hz/s (R2). Being
  first-order, it lags a linear drift by r·Tsym/gain, so a frame that
  fails is walked once more at gain 0.3 (drift retry), with the drift
  rate - the slope of the first walk's FLL frequency - pre-derotated as a
  quadratic phase: long robust frames hold 2 Hz/s on every family. (Documentation before v1.2.0 described
  a 2nd-order PLL here; it was never implemented.)
- `FLYWHEEL`: a symbol whose pilot innovation is far beyond what the
  filter expects (> 10× its predicted innovation power: an impulse or a
  collision) does not update the tracker - the state is held and the
  next symbol runs on prediction. There is no frame-loss declaration
  mid-frame; the LDPC decode decides

### Capture Window Ladder

A frame's length is not known until its self-describing header decodes,
so the receiver cannot know how much audio a detected preamble needs.
Each detection opens a **capture** at the preamble start, and the
capture's window grows along a fixed ladder of baseband seconds until
the engine accepts a frame:

`2.5 → 5 → 10 → 20 → 34 → 60 → 90`

The last rung exceeds the longest legal frame on air; the 60 and 90 s
rungs exist for the CSS deep tier, where a MID or NARROW `M0` handshake
frame runs 35–55 s. Two shortcuts retire a capture early:

- **Burst-end finalization**: a PHY header survives payload failure and
  states the burst's exact airtime, so once that much audio plus margin
  exists the capture runs its final attempt on exactly that window and
  retires. Without it, every rung past the burst's real end re-decodes
  the same samples plus more trailing noise.
- **Quiet try**: when the channel goes quiet between rungs, decode with
  exactly the audio that exists rather than waiting for the next rung.
- **One burst, two captures**: the detector can open a second capture
  on a burst it already has (measured: a fast-tier ACK also matched the
  12-rep CSS pattern at quality 0.04, ~1 s earlier, and the runner-up
  signature retry decoded it from there too). Both decodes lock to the
  same sync point (`RxFrameResult::frameStartSample`), so the engine
  drops a decode whose header and payload repeat the last dispatched
  burst at the same absolute position (within 50 ms); otherwise its SNR
  and CFO reports were applied twice. A genuine repeat - even an
  identical ACK sent back to back - sits a whole airtime later.
- **Header-complete try**: one attempt the moment the shortest frame the
  detected preamble can start (preamble + sync + header, no payload) is
  in hand. A robust-tier header on NARROW is 648 symbols (~19.8 s), so a
  control frame is nearly all header and its airtime is unknowable
  before its very end; the next rung (34 s) decoded every NARROW control
  frame ~13 s late. Header-only frames now decode ~0.7 s after the burst
  ends (the NARROW handshake went 137 → 86 s), and longer frames learn
  their airtime here for burst-end finalization.

Two bounds keep the ladder from consuming the receiver:

- **Decode budget**: two decode attempts per audio chunk (~30 ms).
  Draining a capture's whole ladder in one pass held the worker mutex
  for 20+ s and stalled the control port.
- **Backlog cap**: at most 8 open captures; a new detection evicts the
  oldest (`kMaxPendingRx`, a fixed constant). This bound is not an optimization. The
  history buffer must retain every open capture's start, so an unbounded
  backlog pins the full 94 s of history, and since each capture ends in
  a 90 s-window HARQ decode the receiver falls **behind real time** and
  goes deaf. Measured: after a dead peer's ~110 s of undecodable
  retransmission a station held 33–38 open captures, gained 1 s of audio
  per 1.2 s of wall clock, and heard but never decoded the peer's
  subsequent calls — it transmitted nothing at all until the backlog
  drained. A new preamble is worth more than a capture that has already
  failed several rungs, which is why the eviction takes the oldest.

### Channel Estimation and Equalization

- initial estimate: ZC block → per-carrier complex gain, least-squares
  fitted onto the tap grid below
- model: the channel is a set of taps on a delay grid (2× oversampled
  against the family's natural resolution), each tap a Gauss–Markov
  process; per-carrier H is the tap state's projection. A Kalman filter
  updates the taps from each symbol's scattered pilots (1/8 per symbol,
  full sweep every 8 symbols) - interpolation in frequency is implicit in
  the tap model, so it holds across masked carriers. The Doppler design
  is **class-dependent**: 1 Hz for robust headers and spread modes
  (`M4–M7`, CCIR Poor), 0.5 Hz for the fast tier (AMC-gated to slower
  channels)
- equalization: the despreader's maximum-ratio combining with the
  tracked H (below); LLR noise = measurement noise + the filter's
  posterior variance, so an uncertain estimate (mid-fade, sparse pilots)
  yields soft LLRs rather than confidently wrong ones
- outputs per-carrier SNR (from per-carrier pilot residuals) to: the
  selectivity index (AMC) and the carrier-mask detector
- **delay-spread estimate**: the span of the tracker's taps above five
  times the median tap power (their noise) and 10% of
  the strongest one drives `CPMODE AUTO`. An echo beyond the tap grid is
  taken from the ZC block's impulse response instead (measured to 13 ms),
  so a long echo is never reported as a short one. CP steps up when the spread exceeds
  80% of the current CP and steps down (via `MODE_CHANGE`) when it stays
  under 40% for 30 s. The link layer peak-holds the estimate (1%/frame
  decay) from **decoded** frames only — on a failed frame the tap state
  is whatever the noise left it with, and it read 4.4–4.6 ms on a 1 ms
  CCIR-Moderate channel, which the peak-hold then kept as a LONG-CP
  verdict — and acts on a verdict once 25 received frames agree, **or** 8
  agree and the verdict has held for a minute — the frame count alone was
  slowest exactly when it mattered (ISI forces the robust tier, where an
  exchange takes ~20 s; measured: streak 21 after 670 s with the transfer
  stalled at 0 bytes)

### Despreading

For spread factor `S`: the `S` copies (plus any leftover-cell copies,
M5–M7) are combined by maximum-ratio combining against the tracked
channel - `z = Σ conj(H_k p_k) y_k`, gain `a = Σ |H_k|²` - and passed to
the demapper as one symbol. Copy phases (known PRN `p_k`) are derotated
in the combining.

### Soft Demapper

- Gray-mapped QPSK/16QAM/64QAM/256QAM max-log-MAP LLRs from `z/a`,
  scaled by `a` over the tracker's LLR noise; float LLRs, clamped to ±30,
  go straight to the LDPC decoder
- equalized symbols feed the data-aided (EVM) SNR estimate and, on
  request, the GUI constellation view

## TX Chain

```text
link frame bytes (CRC-32 added by the link layer)
  -> whiten -> LDPC encode -> interleave -> map -> spread
  -> pilot insert -> IFFT (320) -> CP prepend
  -> preamble (2 ms raised-cosine edges per chirp rep) + ZC prepend
  -> soft clipper (PAPR ceiling: band profile, HF 8 dB)
  -> occupied-band FIR -> normalize to unit RMS     (frame builder)
  -> interpolate 1:4 + mix(+centerHz) -> real 48k
  -> fixed level scale (band txTargetRms, then output_gain_db)
  -> hard limit at full scale (warned) -> audio out
```

CSS frames (M0–M3) take the same path from the preamble on, minus the
PAPR clip (constant envelope); their payload carries a CRC-16 in the PHY.

### TX Frequency Pre-Compensation

The TX mixer applies the link-alignment shift from
[PROTOCOL.md](PROTOCOL.md) (half the peer-reported CFO — split correction —
slewed ≤ 2 Hz per step, clamped ±30 Hz per side) so both signals converge
to center without either station's audio spectrum leaving its own filter's
edge guards. The shift is a phase-ramp on the complex baseband before the
final mix — zero extra cost.

### TX Watchdog

A hard airtime cap protects the transmitter and the band against stuck
logic: any single continuous transmission exceeding `tx_watchdog_s`
(default 120 s, config `[modem]`) forces audio mute + PTT release + an
`EVT:TX_WATCHDOG <seconds>` notification. The cap must exceed the longest
legitimate burst (a `NARROW` robust handshake frame ~15 s, a deep-tier CSS
handshake 35–55 s, a long voice talkspurt) — it is a safety net, not a
scheduler.

Implemented in the modem worker, which owns keying: the timer starts when
PTT is asserted and is checked every audio chunk, so it fires whether the
stall is in the engine, the converters, or the audio device. On trip it
releases the key, discards the staged TX audio, and cancels any running
`TXTEST`.

### TX Level Normalization

Consistent loudness across frame types: the frame builder normalizes
every burst to unit RMS at baseband (chirp, ZC and OFDM segments are all
unit-RMS by construction), so one FIXED scale sets the output level - no
per-burst measurement or gain loop:

- passband RMS at `output_gain_db = 0`: the band profile's `txTargetRms`
  (HF 0.22 = −13.2 dBFS; peaks near −1 dBFS after the 8 dB PAPR ceiling.
  VHF-FM 0.17: its 11 dB ceiling for 256QAM needs the extra headroom)
- `output_gain_db` trims it; samples beyond full scale are hard-limited
  and logged (lower the trim)

## Interference Tools (design only - NOT IMPLEMENTED)

Neither tool below exists in the receiver; this section is the design
should one be needed (their old `[modem]` config keys are retired - see
CONFIGURATION.md). Carrier masking is the implemented in-band defense.

### Impulse Blanker

- detector: sample magnitude > 6 × sliding MAD estimate over 20 ms window
- action: replace impulse span (≤ 1 ms) with linear interpolation; longer
  events are left alone (blanking long spans hurts more than it helps)
- effective against lightning static and ignition-type QRN

### Adaptive Multi-Notch

- up to 6 IIR biquad notches, Q 25–70, tracked from a 0.5 s averaged
  spectrum; tones ≥ 10 dB above local median for ≥ 1 s get a notch
- protected zones: active carriers of the current session's family are
  depth-limited (max 6 dB cut) so the notch bank cannot eat the modem's own
  band; out-of-family tones may be cut to 40 dB
- update cadence 100 ms; notch changes are slewed to avoid clicks

Carrier masking ([LINK_ADAPTATION.md](LINK_ADAPTATION.md)) is the preferred
in-band defense; the notch bank would mainly protect sync from strong
out-of-band/in-passband carriers.

## Channel Activity and CCA

### Busy Detector

Fused indication, exported as `BUSY`:

- RMS gate: band-limited (300–2700 Hz) short-time RMS > threshold
  (default −38 dBFS) with 50 ms window
- spectral gate: 0.5 s FFT average flags coherent occupancy (peak/median
  > 8 dB within the family band)
- either gate trips busy; 1 s hold after both clear

### Noise Floor Estimator

Per-family-band median spectrum tracker (10 s memory) reporting:

- noise floor dBFS, recent peak dBFS, occupied-bandwidth estimate
- surfaces via `NOISEFLOOR` on the control port and telemetry

### Pre-TX CCA Gate

Implemented INSIDE the link engine (`LinkEngine::setChannelBusy` +
`ccaDataGated`): the worker feeds the fused energy detector's verdict
each chunk, and the engine holds DATA-class emissions (new segments AND
retransmissions, which otherwise burn ACK timers parked in the TX
queue) while the channel is busy.

- DATA bursts blocked while busy, up to a 5 s fairness cap, then one
  burst proceeds anyway (HF politeness, not CSMA perfection)
- on channel-clear after a defer: 50-300 ms randomized backoff (seeded
  per callsign) so the two ends of a saturated bidirectional link
  interleave instead of keying together the instant the other stops -
  without this, two-way bulk collapses into a mutual retransmission
  storm (zero delivered payload at +25 dB; found by the ST2 soak)
- bypasses: everything that is not `DATA` - ACK/handshake/mode/mask/
  probe/disconnect control, voice frames, broadcast/beacon/CW - short,
  reactive, naturally gap-timed; a gated DATA frame never blocks a
  control frame queued behind it (no priority inversion)
- engine-level tests and bertool never feed the busy flag: the gate is
  inert there by construction
- **a capture still airing counts as busy**: a detected preamble proves a
  station is keyed for as long as its burst lasts - the capture's own
  header airtime once decoded, else the burst the role expects (DATA at
  the IRS, feedback at the ISS); the capture is retired the moment it
  decodes. The energy meter alone is deaf inside fades and on NARROW
  (a long burst lifts the min-tracked floor until the signal sits ~4 dB
  above it, under the 6 dB threshold), which let the IRS key its ACK
  over the ISS's next burst

## CW ID Renderer

- straight-key Morse at config WPM (default 20), 800 Hz tone, −6 dB
  relative to modem RMS budget, 5 ms raised-cosine edges on every element
  (a quarter dit when that is shorter)
- queued as a lowest-priority TX burst; never interrupts a frame

## Numerical Conventions

- internal sample type: `float` (32-bit); accumulators `double` where drift
  matters (NCOs, energy estimators)
- FFT: in-tree mixed-radix (factors 2/3/5), 320 = 2^6·5 at the 12 kHz
  domain. KissFFT was planned and never vendored - our sizes are smooth
  and the CPU budget is trivial; verified against a naive
  double-precision DFT to <2e-6 relative error (ROADMAP deviation 1.1).
  Skywave vendors no DSP code.
- all buffers symbol-aligned; symbol hop = 320 + CP/4 samples at 12 kHz
  (CP samples divide by 4 exactly: 96/192/288 → 24/48/72)
- fixed seeds for all PRN sequences (whitener, spreading phases, pilot
  phases) — defined constants in one header, shared TX/RX
