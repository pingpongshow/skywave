# Floors through the 48 kHz converters (2026-12-24)

`bertool` with real white audio noise and the modem's own up- and
downconverter in every trial. Earlier campaigns fed the receiver complex
baseband noise across the whole 12 kHz.

- `awgn_*_M4..M7`: 200 trials per 0.5 dB. Every table entry re-derives.
- `awgncss_*`: CSS M0-M3 full frames (`--css-frames`), 100 trials per 0.5 dB.
- `awgnchk_*`: M8-M13 at floor +1 / +3 dB, 200 trials.
- `moderate_*`, `poor_*`: M4-M7 at their fading floors +1 / +3, 200 trials.
- `awgnvhf_*`: VHF-FM M4-M14, 200 trials per 0.5 dB.
- `recheck/`: entries near the line, 400 trials with fresh seeds
  (`--seed 777001`). `narrow_M11_old*` is the previous receiver.
- `before/`: the previous receiver on the same audio path (HF 100 trials,
  VHF 200).

One table change: NARROW M1 -18.0 -> -18.5 (12.2% FER there, 500 trials).
ULTRA M0 reads 14.0% one step below its entry (500 trials), too close to the
15% line to move it.
