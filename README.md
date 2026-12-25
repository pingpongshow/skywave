# Skywave

Skywave is a half-duplex, connection-oriented software modem for amateur
radio data and voice. It runs on an ordinary computer with a soundcard
interface to a transceiver: HF SSB rigs (300-3000 Hz audio) and, with the
VHF-FM profile, FM rigs with a 9600-capable data port. Applications talk
to it over three localhost TCP ports.

**Status:** v1.3.1 (2026-12-24), for macOS, Linux and Windows
([notes](docs/releases/v1.3.1.md), [downloads](https://github.com/pingpongshow/skywave/releases)).
Every result below comes from simulation (Watterson HF channels, an FM radio emulator, and a
two-modem world running the real modem process), plus real-audio-device
tests of earlier versions. It has **not been confirmed on the air**: try it
into a dummy load first. Licensed under the GNU GPL v3 or
later ([License](#license)).

## What it does

- **One spread-OFDM waveform** for the whole adaptive mode ladder
  (`M4-M13`; `M14` 256QAM on VHF), with LDPC FEC, frequency-domain
  spreading for the robust modes, and chirp acquisition with a ZC
  fine-sync block.
- **CSS deep tier** (`M0-M3`) for links below the OFDM floor: connects and
  moves data at -13 dB SNR on CCIR Moderate.
- **Bandwidth families** (HF, centred on 1500 Hz):

  | Family | Occupied | Peak net rate | Notes |
  |---|---|---|---|
  | `WIDE` | 2.4 kHz | 9.1 kbps | default |
  | `MID` | 1 kHz | 3.8 kbps | |
  | `NARROW` | 500 Hz | 1.9 kbps | |
  | `ULTRA` | 2.7 kHz | 10.3 kbps | opt-in, for ~100-2900 Hz rig passbands |
  | `VHF` | 6.6 kHz | 25.5 kbps measured | `band = vhf-fm`, FM data port, centred on 3600 Hz |

- **Link layer:** CALL/START handshake on the most robust mode,
  selective-repeat ARQ with HARQ (chase and incremental redundancy),
  scheduled turn-taking with a poll bit, adaptive mode control with
  channel memory and probe-before-promote, carrier masking around
  interference, session resume, keepalives.
- **Services:** zstd compression, file transfer, beacons/CQ, CW ID,
  passive monitor of other stations' traffic.
- **Voice:** Codec2, mode-mapped to the link, PCM over the voice port.
- **Encryption (optional build):** X25519 key exchange, AES-256-GCM,
  epochs and key rotation.
- **GUI** (SDL2 + Dear ImGui): waterfall, constellation, mode ladder,
  settings. Headless operation is the default.

Radio control (CAT, frequency) belongs to a companion app; Skywave keys
PTT itself: VOX, serial RTS or DTR, or a TCP `KEY`/`UNKEY` bridge to the
app that owns the rig.
**Skywave Link** is that companion (chat, mail, files, BBS, APRS, voice,
QSY); it lives in its own repository, `skywave-link`.

## Download

Ready-built versions are on the
[releases page](https://github.com/pingpongshow/skywave/releases), all with
the GUI and voice:

| System | File |
|---|---|
| Windows 10 (1903) or later, 64-bit | `windows-x64` |
| Mac, Apple silicon, macOS 15 or later | `macos-arm64` |
| Linux PC, 64-bit, glibc 2.35 or later | `linux-x86_64` |
| Linux on 64-bit ARM (Raspberry Pi OS 64-bit) | `linux-arm64` |

Files ending in `-encryption` can also encrypt. Many countries forbid
encrypted transmissions on amateur frequencies: use it only where your
licence allows it. `README-FIRST.txt` in each download says how to start it.

## Build

Requirements: CMake 3.20+, a C++20 compiler, pkg-config, and

| Library | Needed for |
|---|---|
| PortAudio | audio I/O (required) |
| zstd | compression (required) |
| Codec2 | voice (`ENABLE_VOICE`, on by default; skipped if absent) |
| SDL2 + OpenGL | GUI (`ENABLE_GUI`, on by default; skipped if absent) |
| libsodium 1.0.19+ | encryption (`ENABLE_CRYPTO`, off by default) |

- macOS: `brew install cmake pkg-config portaudio zstd codec2 sdl2 libsodium`
- Debian/Ubuntu: `sudo apt install g++ cmake pkg-config portaudio19-dev libzstd-dev libcodec2-dev libsdl2-dev libsodium-dev`
- Windows: [MSYS2](https://www.msys2.org), in its UCRT64 terminal:
  `pacman -S mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,portaudio,zstd,codec2,SDL2}`

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j8
```

```bash
cmake -S . -B build-crypto -DENABLE_CRYPTO=ON
```

Encryption also needs a libsodium with AES-GCM. Homebrew's has it, and so do
Linux packages of 1.0.19 or later on Intel/AMD. For ARM Linux and for Windows,
build one with `packaging/libsodium.sh`.

Codec2 is LGPL-2.1: the default build links it dynamically. For a static
or single-file distribution, configure `-DENABLE_VOICE=OFF` or take on the
LGPL obligations ([THIRD_PARTY.md](THIRD_PARTY.md)).

## Run

```bash
./build/skywave --list-audio
./build/skywave --callsign N0CALL --audio-in "USB Audio CODEC" --audio-out "USB Audio CODEC" --config ~/.skywave/skywave.ini
./build/skywave --gui --callsign N0CALL
```

| Port | Default | Carries |
|---|---|---|
| data | 9100 | the session's byte stream (one client) |
| control | 9101 | line commands (`CONNECT`, `MODE`, `STATUS`, ...) and `EVT:` notifications |
| voice | 9102 | framed PCM16 voice (voice builds only) |

`--config` names an INI file that is loaded at start and saved on exit
(atomically, readable only by you, merged with any edits made to the file while the
modem ran). The full CLI, INI schema and environment knobs are in
[CONFIGURATION.md](docs/CONFIGURATION.md); the ports and command set in
[INTERFACES.md](docs/INTERFACES.md); drive-level calibration
(`TXTEST`, `AUDIOLEVEL`) in INTERFACES.md "TX Drive Calibration".

For VHF-FM, set `band = vhf-fm` in the INI, use the rig's 9600 data port,
and set its level so bursts peak at the rig's maximum deviation
([WAVEFORM.md](docs/WAVEFORM.md) "VHF-FM Band Profile").

## Test

```bash
cd build && ctest -j8
```

The test suite covers unit, PHY loopback, two-engine link,
conformance, docs-consistency, two-modem process-level (ST2) and real
audio-device tests (ST3: two duplex loopback devices, enabled with
`-DSKW_HARDWARE_TESTS=ON`; skipped otherwise).
Sanitizer builds: `-DENABLE_ASAN=ON`, `-DENABLE_UBSAN=ON`,
`-DENABLE_TSAN=ON`.

Long-running and measurement tools (not run by ctest):

| Tool | Purpose |
|---|---|
| `bertool` | FER sweeps per family and mode over the Watterson channel simulator |
| `fmsweep` | VHF FER vs carrier-to-noise ratio through the FM radio emulator |
| `soak_st2` | endurance scenarios (churn, floor, blackout) on two full modems; `SKW_ST2_BAND=vhf` for VHF through the FM radio |
| `fuzztool` | receiver fuzzing on corrupted captures |
| `onair_sounder` | on-air one-transmitter test tooling ([ONAIR_TEST_PLAN.md](docs/ONAIR_TEST_PLAN.md)) |

The test strategy and layers are in [TESTING.md](docs/TESTING.md);
measured results are under [docs/conformance/](docs/conformance/).

## Documentation

[docs/README.md](docs/README.md) indexes the full set: architecture,
waveform, protocol, link adaptation, DSP, interfaces, security, voice,
configuration, testing, release procedure, the execution roadmap, and the
per-release notes in [docs/releases/](docs/releases/).

## Known limitations

- **Simulation only so far.** On-air tests (HF and FM) are pending.
- **VHF `M14` needs a data port flat below 300 Hz.** On a port that rolls
  off at 300 Hz the modem tops out at `M13`.
- **Voice latency is seconds on HF** (4-7 s to first audio): every voice
  unit is its own frame with its own preamble. NARROW has no real-time
  voice, MID only from M12 ([VOICE.md](docs/VOICE.md)).
- **NARROW on a Moderate floor at 6 dB** connects on 4 of 6 seeds: its
  robust frames are ~20 s long.
- **Both ends of a link must run v1.3.0 or later.** It uses link protocol
  version 2 and does not connect to v1.2.7 or earlier.
- Echoes longer than 6 ms lose the payload, whatever the guard interval.

## License

Copyright (C) 2026 The Skywave authors.

This program is free software: you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation, either version 3 of the License, or (at your
option) any later version. It is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See [LICENSE](LICENSE)
for the full text (GPL-3.0-or-later).

Third-party components keep their own licenses, all compatible with
GPL-3.0 ([THIRD_PARTY.md](THIRD_PARTY.md)).
