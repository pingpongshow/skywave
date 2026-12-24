# Skywave Security Design

## Posture and Legal Note

Content encryption over amateur radio is prohibited in most jurisdictions.
Skywave therefore ships crypto as a **build-time option** (`ENABLE_CRYPTO`,
default `OFF`), disabled by default at runtime even when compiled in, and
intended for services where it is legal (MARS/SHARES-type services,
commercial/government HF, unlicensed experimentation over audio links).
Non-crypto builds compile out the subsystem entirely — no dead command
surface, no GUI controls.

## Model

- **PSK-rooted identity + ephemeral session keys.** Both stations hold a
  shared pre-provisioned secret (PSK). Each session performs an ephemeral
  X25519 exchange authenticated by the PSK, yielding forward secrecy: a
  captured PSK alone cannot decrypt recorded past sessions without the
  ephemeral private keys.
- AEAD: AES-256-GCM per link frame.
- Directional keys: independent TX/RX subkeys per direction.
- Epochs: in-session rekeying without teardown.

## Handshake Integration

Carried inside `START` / `START_ACK` ([PROTOCOL.md](PROTOCOL.md)) when both
peers advertise the encryption capability:

1. `START` carries initiator ephemeral public key `E_i` (32 B) and
   `auth_i = HMAC-SHA256(PSK, transcript_i)` (truncated 16 B)
2. `START_ACK` carries `E_r` and `auth_r` over the full transcript
3. both derive `ss = X25519(e, E_peer)`, then
   `K_master = HKDF-SHA256(ikm = ss, salt = PSK, info = "skw-v1" || transcript_hash)`
4. directional traffic keys:
   `K_i2r = HKDF(K_master, "i2r" || epoch)`, `K_r2i = HKDF(K_master, "r2i" || epoch)`

Transcript = both callsigns, family, capability bitmaps, both ephemeral
publics. Auth failure → `START_NAK(auth)`: once both ends have advertised
encryption, a session that cannot complete the exchange is refused, not
continued in cleartext.

**Cleartext fallback.** If the peer does *not* advertise encryption, the
session comes up unencrypted by default. The end that asked for encryption
emits `EVT:CRYPTO CLEARTEXT` (and a `WARN`) every time. Capability bits are
exchanged before any key exists, so an active attacker can strip the bit
from `CALL_ACK` and cause exactly this. The policy field
`ENCRYPTION REQUIRE` (`crypto.required`) closes it: either end then refuses any session that is
not encrypted — the caller before sending `START`, the responder with
`START_NAK(encryption required)` — with `EVT:CRYPTO REQUIRED` at the end
that refused, and no user data sent. It also refuses `RESUME`, which only
ever continues a cleartext session.

A `START` retry resends the first attempt's ephemeral public (the
responder re-acks a duplicate `START` with its stored `START_ACK`, which
answers that first public); a fresh key pair per retry made every retried
encrypted handshake fail.

`AUTH` state (reported by `SECURITY`) is true only when the HMAC exchange
verified — it is identity assurance, distinct from "encryption on".

## Frame Protection

Applied in the payload pipeline after compression, before segmentation:

- algorithm: AES-256-GCM
- **implicit nonces**: nonce = `nonce_base_dir XOR (stream:u8 || epoch:u16
  || seq:u48)` where `stream` is `0` for the ARQ/data space and `1` for the
  voice-stream space (the two sequence spaces are independent —
  [PROTOCOL.md](PROTOCOL.md) — so the stream id is required for nonce
  uniqueness; `2` numbers control frames, which use no nonce, below);
  `nonce_base_dir` derived per direction from HKDF; each 48-bit
  extended sequence is maintained by both sides from its 16-bit wire
  sequence + rollover tracking — **no nonce bytes on the wire**
- AAD: link envelope bytes 0–7 (type, flags, session, sequence) — header
  tampering breaks authentication
- per-frame overhead: **16 bytes** (tag only)
- replay: 128-frame sliding window per direction and stream; duplicates and
  out-of-window frames are never delivered (counted inside the crypto
  session for the tests; not reported on the control port). An
  **authentic** `DATA` repeat still draws an `ACK`: it means ours was lost,
  and dropping it silently made the sender retry until it gave the session
  up. An attacker replaying a recording gains one `ACK` transmission
- a `DATA` frame beyond the ARQ window is authenticated but **not** marked
  as seen, because the ARQ discards it and needs a later copy
- the tag is part of the frame budget: segments and voice units are cut 16
  bytes shorter so a burst keeps its codeword count
- **the epoch is a nonce field**, so a frame accepted through the
  rotation grace window must be opened with the previous epoch *number*
  as well as the previous key — swapping the key alone produces a wrong
  nonce and a silent authentication failure
- a retransmission resends the **original ciphertext** with the envelope
  fields it was authenticated under (`flags`, `ack_base`), byte-identical:
  re-sealing the same sequence (same nonce) over a plaintext whose `rv`
  and `ack_base` had moved was an AES-GCM nonce reuse (fixed 2026-10-16).
  Only after an epoch change is a frame re-sealed - a new key is a new
  nonce space. Cleartext sessions follow the same rule, for HARQ
- the 48-bit sequence extension keeps a **separate high-water mark per
  stream** (data, voice): the two counters are independent
- a cleartext `DATA` frame inside an encrypted session (and an encrypted
  frame with no session crypto) is dropped, not interpreted: there is no
  per-frame downgrade path

Encrypted frames set envelope flag bit 1. Handshake and broadcast frames
(`CALL`, `CQ`, `BEACON`, `BCAST_DATA`) are never encrypted; `DATA`,
`VOICE_DATA`, and file transfer always are once the session established
crypto.

### Control frames

In an encrypted session every in-session control frame (`ACK`,
`MODE_CHANGE`, `MASK_UPDATE`, `KEY_UPDATE`, `TURN_GRANT`, `KEEPALIVE`,
`PROBE`, `DISC`, voice control, and their replies) is authenticated. It
stays readable — a monitor still shows it — and carries an 8-byte MAC:

- `HMAC-SHA256(K_mac, 2 || epoch:u16 || seq:u48 || envelope[0..7] || body)`,
  truncated to 8 bytes; `K_mac_i2r = HKDF(K_master, "mir" || epoch)`,
  `K_mac_r2i = HKDF(K_master, "mri" || epoch)`, separate from the AEAD keys
- `seq` is a counter of its own, sent in the envelope sequence field, with
  its own 48-bit extension and 128-frame replay window
- a MAC rather than GCM: no nonce is spent, and at 8 bytes an `ACK` still
  fits the header codeword (a 16-byte tag would add a payload codeword to
  every `ACK`). A forger's chance is 2^-64 per transmitted frame
- authentication comes first: a frame that fails, repeats, or has no MAC is
  dropped before it can touch the ARQ, a timer, the TX frequency or the
  session state. A `DISC_ACK` that outlives the session is sealed before
  the keys are wiped

## Epochs and Rotation

- epoch starts at 1 per session; u16, monotonically increasing
- `KEYROTATE` (manual) or automatic rotation every 2^20 frames or 4 hours,
  whichever first
- rotation is a two-way exchange: the initiator sends
  `KEY_UPDATE(new_epoch & 0xFF)` and keeps sealing under the current epoch;
  the responder switches on receipt (it still opens the previous epoch in
  the grace window) and echoes the `KEY_UPDATE`; the initiator switches on
  the echo, and re-announces if no echo arrives within max(30 s, 2 ARQ
  timeouts). The responder resolves the low byte to the epoch just above
  its own (255 -> 256), and re-echoes a repeat of its current epoch. Both
  sides derive the new directional keys from `K_master` and the epoch
- `KEY_UPDATE` is authenticated like all control, so a forged or recorded
  one changes nothing. While its update is unanswered the initiator also
  accepts frames of the announced epoch, and the first such frame counts as
  the echo: only the responder can have made it, and only after switching
- the frame-count trigger counts frames sealed **since the last
  rotation**
- max tolerated epoch skew: 1 (grace window only)

## Key Material Handling

- `ENCRYPTKEY <hex>` loads a 32-byte PSK as exactly 64 hex digits; it is
  saved in the INI (`[crypto] psk`), which the modem writes atomically
  with mode `0600` ([CONFIGURATION.md](CONFIGURATION.md)). An INI `psk`
  that is not 64 hex digits loads as **no key** with a `WARN` (the value
  is never logged) — it used to be decoded leniently into a garbage key
- `ENCRYPTION ON` requires PSK present **and hardware AES** (the
  AES-NI runtime check); both commands rejected while
  `CALLING`/`CONNECTING`/`CONNECTED`
- if encryption is negotiated but the exchange cannot complete (no PSK,
  auth failure, missing kex material), the session is **refused** —
  `START_NAK` on the responder side, teardown on the initiator side.
  This includes a peer public key the X25519 step rejects (low-order
  point): the exchange fails, and `seal()` refuses outright when no
  session key is established. The ephemeral secret is wiped once the
  keys are derived, and `START_ACK` is honoured only while awaiting it,
  so a replayed `START_ACK` cannot re-run the exchange mid-session.
  Session end zeroizes the keys, which also invalidates any resume
  context (a crypto state change is a resume invalidator)
- zeroization: session keys, `K_master` and the crypto session's binary
  copy of the PSK are wiped (`sodium_memzero`) at session end and when the
  session object is destroyed. The hex PSK itself stays in the running
  configuration for the life of the process (it is what the INI saves)
- library: libsodium for X25519/HKDF primitives and constant-time helpers;
  AES-256-GCM via libsodium (`crypto_aead_aes256gcm`, hardware-accelerated)
  with a runtime check and graceful refusal on CPUs without AES-NI

## Runtime Surface

| Surface | Behavior |
|---|---|
| `SECURITY` | `SECURITY AUTH=<ON\|OFF> ENCRYPT=<ON\|OFF> EPOCH=<n> PSK=<SET\|NONE> REQUEST=<ON\|OFF\|REQUIRED>` (AUTH/ENCRYPT/EPOCH: the live session; PSK/REQUEST: what the next session uses) |
| `ENCRYPTION ON\|OFF\|REQUIRE` | request/withdraw encryption for future connects; `REQUIRE` also refuses a session without it |
| `ENCRYPTKEY <hex>` | install PSK |
| `KEYROTATE` | manual epoch bump on live encrypted session |
| INI `[crypto]` | `enabled`, `required`, `psk` |
| GUI | Settings, Security tab; without crypto support every action there answers "not supported" |

## Threat Model Notes (Explicit Non-Goals)

- no protection against RF traffic analysis (frame sizes/timing visible)
- no anonymity: callsigns are cleartext by design (and by regulation)
- PSK compromise allows active MITM of *future* sessions (auth is
  PSK-rooted); PFS protects past traffic only
- **handshake frames are not authenticated** beyond the KEX itself. Without
  `ENCRYPTION REQUIRE` (`crypto.required`) a stripped capability bit yields a cleartext session
  (announced, see above). A forged `CALL_ACK`, `START_NAK` or `CALL` can make
  a connect attempt fail, and a forged `CALL` under the peer's callsign can
  drop a live session: denial of service, which jamming achieves as well
- **the PHY header is not authenticated**: mode, length, `poll` and `retx`
  can be forged. A burst with a forged header and a broken payload can draw
  a NAK, count as a lost frame in the mode ladder, and keep the idle clock
  running; it cannot deliver or acknowledge anything
- broadcasts (`CQ`, `BEACON`, `BCAST_DATA`, `BCAST_VOICE`) are neither
  encrypted nor authenticated
- no multi-party/group keying in v1; one PSK per station pair
