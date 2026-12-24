#!/usr/bin/env python3
"""Skywave TCP PTT server for FlexRadio 6000/8000 (docs/ONAIR_TEST_PLAN.md).

Speaks the modem's PTT protocol on the client side (INTERFACES.md,
`PTTMETHOD TCP`: one `KEY\\n` / `UNKEY\\n` per line) and keys the radio
through the SmartSDR network API (TCP 4992, `C<seq>|xmit 1`). It runs
alongside SmartSDR for Mac: the API accepts several clients, and this one
only ever sends `xmit`. TX audio still comes from SmartSDR's DAX TX
device - select DAX as the transmit source in SmartSDR first.

KEYING PATH MATTERS. A Flex takes transmit audio from the client that
keys it: `xmit 1` from this bridge's own API connection keys the radio
with NO audio (it owns no DAX TX stream), so DIGU radiates nothing
(observed 2026-10-12: keyed, zero output). With a GUI client running
(AetherSDR, SmartSDR), key THROUGH it: --rigctl 127.0.0.1:4532 sends
hamlib `T 1`/`T 0` to the client's CAT port, so the transmission carries
the client's DAX TX audio. The Flex API connection stays open for the
power guard (status only).

Clients: the modem (`PTTMETHOD TCP`, `PTTPORT 127.0.0.1:4600`) and
`onair_sounder play --ptt 127.0.0.1:4600`. (Not 4532: that is hamlib's
rigctld port, which AetherSDR itself listens on.) The radio stays keyed while
ANY client holds a key; a client that disconnects releases its key.

Safety:
- POWER GUARD: the bridge subscribes to the radio's transmit status and
  refuses to key unless it reports `rfpower` <= --max-rfpower (default 0,
  the radio's lowest setting). --set-min-power sets rfpower=0 on connect.
- a watchdog unkeys the radio after --max-key seconds of continuous
  transmission;
- every exit path (Ctrl-C, SIGTERM, a closed terminal, a lost client)
  releases the radio (kill -9 and a power cut cannot: the radio's own
  transmit timeout is the last resort);
- a release counts only once the radio's side has accepted it. Until then
  it is retried, nobody can key, and exiting without it says so and
  returns status 1.
--kenwood has NO power guard (set the power on the rig), and confirms a
release by asking for the rig's status (`IF;`); with a rig that does not
answer that, exiting reports the release as unconfirmed.

Usage:
  tools/onair/flexptt.py --discover
  tools/onair/flexptt.py --radio 192.0.2.182 --rigctl 127.0.0.1:4532
  tools/onair/flexptt.py --kenwood 127.0.0.1:4533   # generic Kenwood TCP CAT
  tools/onair/flexptt.py --dry-run                  # log only, key nothing
"""
import argparse
import asyncio
import contextlib
import os
import re
import signal
import socket
import sys
import time

FLEX_API_PORT = 4992


def log(msg):
    """Never raises: a closed terminal or a dead `| tee` must not stop the
    code that releases the radio."""
    try:
        print(time.strftime("%H:%M:%S ") + msg, flush=True)
    except (OSError, ValueError):
        with contextlib.suppress(OSError, ValueError):
            sys.stdout = open(os.devnull, "w")


def discover(timeout):
    """Listen for FlexRadio VITA-49 discovery broadcasts on UDP 4992."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    if hasattr(socket, "SO_REUSEPORT"):
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    s.bind(("", FLEX_API_PORT))
    s.settimeout(0.5)
    found = {}
    end = time.time() + timeout
    while time.time() < end:
        try:
            data, _ = s.recvfrom(4096)
        except socket.timeout:
            continue
        text = data.decode("ascii", "replace")
        fields = dict(re.findall(r"(\w+)=(\S+)", text))
        if "ip" in fields:
            found[fields["ip"]] = fields
    s.close()
    return found


class FlexBackend:
    """SmartSDR API client: connect, read the V/H banner, send xmit."""

    name = "flex"

    def __init__(self, host, max_rfpower, set_min_power, rigctl=None,
                 rig_ptt="1"):
        self.host = host
        self.rig_ptt = rig_ptt        # hamlib T arg: 1 PTT, 2 mic, 3 data
        self.rigctl = rigctl          # (host, port) of the GUI client's CAT
        self.rig_reader = self.rig_writer = None
        self.reader = self.writer = None
        self.seq = 0
        self.max_rfpower = max_rfpower
        self.set_min_power = set_min_power
        self.rfpower = None   # from `transmit` status; None = not yet known
        self.status = asyncio.Event()
        self.on_power_violation = None  # set by the Bridge: force RX
        self.replies = {}  # command sequence -> Future of its result code

    async def connect(self, for_release=False):
        self.rfpower = None  # whatever the last connection said is stale
        reader, writer = await asyncio.wait_for(
            asyncio.open_connection(self.host, FLEX_API_PORT), 5)
        banner = []
        # The radio greets with "V<version>" then "H<handle>". Until it has,
        # this is not a connection: one kept without its reader task would
        # never be replaced.
        try:
            while len(banner) < 2:
                line = await asyncio.wait_for(reader.readline(), 5)
                if not line:
                    raise ConnectionError("radio closed the API connection")
                line = line.decode("ascii", "replace").strip()
                if line[:1] in ("V", "H"):
                    banner.append(line)
        except BaseException:
            writer.close()
            raise
        self.reader, self.writer = reader, writer
        log(f"flex: connected to {self.host} ({' '.join(banner)})")
        asyncio.ensure_future(self._drain(self.reader, self.writer))
        self.status.clear()
        if self.set_min_power:
            await self._cmd("transmit set rfpower=0")
        await self._cmd("sub tx all")
        if for_release:
            return  # the release must not wait for a status report
        try:
            await asyncio.wait_for(self.status.wait(), 5)
        except asyncio.TimeoutError:
            log("flex: no transmit status yet - keying stays refused until "
                "rfpower is known")
        if self.rfpower is not None:
            log(f"flex: rfpower={self.rfpower} "
                f"(keying allowed only at <= {self.max_rfpower})")

    async def _cmd(self, text, confirm=False):
        self.seq += 1
        seq = self.seq
        if confirm:
            self.replies[seq] = asyncio.get_running_loop().create_future()
        try:
            self.writer.write(f"C{seq}|{text}\n".encode())
            await self.writer.drain()
            if confirm:
                code = await asyncio.wait_for(self.replies[seq], 3)
                if code != 0:
                    raise ConnectionError(f"'{text}' refused (0x{code:X})")
        finally:
            self.replies.pop(seq, None)

    async def _drain(self, reader, writer):
        # Replies to our commands, and the transmit status.
        try:
            while True:
                line = await reader.readline()
                if not line:
                    break
                line = line.decode("ascii", "replace").strip()
                # `transmit band N ...` lines carry the STORED power of each
                # band, not the power in use.
                if "|transmit " in line and "|transmit band " not in line:
                    p = re.search(r"\brfpower=(\d+)", line)
                    if p:
                        new = int(p.group(1))
                        if new != self.rfpower and self.rfpower is not None:
                            log(f"flex: rfpower changed to {new}")
                        self.rfpower = new
                        self.status.set()
                        # Power raised WHILE keyed (a GUI profile load,
                        # a slider): drop the key at once.
                        if new > self.max_rfpower and self.on_power_violation:
                            asyncio.ensure_future(self.on_power_violation(new))
                m = re.match(r"R(\d+)\|([0-9A-Fa-f]+)\|?(.*)", line)
                if m:
                    waiter = self.replies.get(int(m.group(1)))
                    if waiter is not None and not waiter.done():
                        waiter.set_result(int(m.group(2), 16))
                if m and int(m.group(2), 16) != 0:
                    log(f"flex: command {m.group(1)} FAILED "
                        f"(error 0x{m.group(2)}) {m.group(3)}")
        except (OSError, ValueError):  # ValueError: an over-long line
            pass
        log("flex: API connection closed")
        writer.close()
        if self.writer is not writer:
            return  # already replaced by a newer connection
        self.writer = None
        for waiter in self.replies.values():
            if not waiter.done():
                waiter.set_exception(ConnectionError("API connection closed"))
        # Without the status feed the power guard is blind.
        self.rfpower = None
        if self.on_power_violation:
            await self.on_power_violation(None)

    async def reset(self):
        """Drop the keying connection: after a failure its replies can no
        longer be matched to commands (a late one would be read as the
        answer to the next)."""
        if self.rigctl:
            w, self.rig_reader, self.rig_writer = self.rig_writer, None, None
        else:
            w, self.writer = self.writer, None
        if w is not None:
            w.close()

    async def set_tx(self, on):
        # Releasing through the CAT port needs no API connection: it must
        # work when the status link is the thing that failed.
        if self.writer is None and (on or not self.rigctl):
            await self.connect(for_release=not on)
        if on and (self.rfpower is None or self.rfpower > self.max_rfpower):
            raise PermissionError(
                f"power guard: rfpower={self.rfpower}, limit "
                f"{self.max_rfpower} - lower RF power in SmartSDR (or "
                "restart with --set-min-power)")
        if self.rigctl:
            await self._rig_ptt(on)
        else:
            await self._cmd(f"xmit {1 if on else 0}", confirm=True)

    async def _rig_ptt(self, on):
        if self.rig_writer is None:
            self.rig_reader, self.rig_writer = await asyncio.wait_for(
                asyncio.open_connection(*self.rigctl), 5)
            log(f"rigctl: keying through {self.rigctl[0]}:{self.rigctl[1]}")
        self.rig_writer.write(f"T {self.rig_ptt if on else 0}\n".encode())
        await self.rig_writer.drain()
        reply = await asyncio.wait_for(self.rig_reader.readline(), 3)
        if not reply.startswith(b"RPRT 0"):
            raise ConnectionError(f"rigctl T {self.rig_ptt if on else 0}: "
                                  f"{reply.decode(errors='replace').strip()}")


class KenwoodBackend:
    """Generic Kenwood-style TCP CAT (`TX;` / `RX;`)."""

    name = "kenwood"

    def __init__(self, target):
        host, _, port = target.rpartition(":")
        self.host, self.port = host or "127.0.0.1", int(port)
        self.reader = self.writer = None
        self.confirmed = True  # the last release was seen in the rig's status

    async def connect(self):
        self.reader, self.writer = await asyncio.wait_for(
            asyncio.open_connection(self.host, self.port), 5)
        log(f"kenwood: connected to {self.host}:{self.port}")

    async def reset(self):
        w, self.reader, self.writer = self.writer, None, None
        if w is not None:
            w.close()

    async def set_tx(self, on):
        if self.reader is not None:
            # Discard whatever the rig said; b"" means it hung up, which a
            # write alone would not notice.
            try:
                if await asyncio.wait_for(self.reader.read(4096), 0.02) == b"":
                    await self.reset()
            except asyncio.TimeoutError:
                pass
        if self.writer is None:
            await self.connect()
        self.writer.write(b"TX;" if on else b"RX;")
        await self.writer.drain()
        if not on:
            self.confirmed = await self._released()
            if not self.confirmed:
                log("kenwood: the rig does not report its TX state; "
                    "release NOT confirmed")

    async def _released(self):
        """After RX;: True once the rig's status says receive, False if it
        gives no status. Raises if it refuses or stays in transmit."""
        buf = await self._read(0.1)
        if re.search(rb"[?EO];", buf):
            raise ConnectionError(f"rig refused RX; ({buf.decode('ascii', 'replace')})")
        seen = False
        for _ in range(5):
            self.writer.write(b"IF;")
            await self.writer.drain()
            # IF + 35 characters + ';'; the TX flag is the 29th character.
            m = re.search(rb"IF[^;]{26}([01])[^;]*;", await self._read(0.3, b";"))
            if m:
                seen = True
                if m.group(1) == b"0":
                    return True
                await asyncio.sleep(0.1)
        if seen:
            raise ConnectionError("rig still reports transmit after RX;")
        return False

    async def _read(self, sec, until=None):
        buf = b""
        end = time.monotonic() + sec
        while (left := end - time.monotonic()) > 0:
            try:
                got = await asyncio.wait_for(self.reader.read(4096), left)
            except asyncio.TimeoutError:
                break
            if not got:
                raise ConnectionError("rig closed the connection")
            buf += got
            if until and buf.endswith(until):
                break
        return buf


class DryBackend:
    name = "dry-run"

    async def connect(self):
        log("dry-run: no radio, keying is logged only")

    async def set_tx(self, on):
        pass

    async def reset(self):
        pass


class Bridge:
    RETRY_SEC = 0.5

    def __init__(self, backend, max_key):
        self.backend = backend
        self.max_key = max_key
        self.holders = set()  # clients currently holding a key
        # True from the moment a KEY is sent until a release is CONFIRMED:
        # the radio may be transmitting.
        self.keyed = False
        self.keyed_at = 0.0
        self.lock = asyncio.Lock()
        self.tripped = False
        self.stopping = False
        self.release_failed = False  # retried by the watchdog
        self.retry_at = 0.0
        if isinstance(backend, FlexBackend):
            backend.on_power_violation = self.power_violation

    async def power_violation(self, rfpower):
        if self.keyed or self.lock.locked():
            why = ("status link lost" if rfpower is None
                   else f"rfpower rose to {rfpower}")
            log(f"POWER GUARD: {why} while keyed - "
                "forcing RX; clients must UNKEY before keying again")
            self.tripped = True
            await self.update()

    async def update(self):
        """Bring the radio to the wanted state. Holders and trips can change
        while a command is in flight, so look again after each one."""
        async with self.lock:
            while True:
                if self.tripped and not self.holders and not self.keyed:
                    self.tripped = False  # everyone has let go
                want = (bool(self.holders) and not self.tripped
                        and not self.release_failed and not self.stopping)
                if want == self.keyed:
                    return
                if not await self._apply(want):
                    return

    async def _apply(self, want):
        if want:
            self.keyed_at = time.monotonic()
        try:
            await self.backend.set_tx(want)
        except PermissionError as e:
            log(f"REFUSED KEY: {e}")
            return False
        except Exception as e:  # any failure leaves the radio's state unknown
            log(f"{self.backend.name}: {'KEY' if want else 'UNKEY'} "
                f"failed: {e or type(e).__name__}")
            await self.backend.reset()
            if want:
                # A KEY that timed out may still have been obeyed.
                self.keyed = True
                self.tripped = True
                return True  # release it now
            if not self.release_failed:
                log("RADIO MAY STILL BE TRANSMITTING - retrying the release")
            self.release_failed = True
            self.retry_at = time.monotonic() + self.RETRY_SEC
            return False
        self.keyed = want
        if want:
            log(f"TX  ({len(self.holders)} holder(s))")
        else:
            self.release_failed = False
            log(f"RX  (keyed {time.monotonic() - self.keyed_at:.1f} s)")
        return True

    async def watchdog(self):
        while True:
            await asyncio.sleep(0.25)
            if self.release_failed:
                if time.monotonic() >= self.retry_at:
                    await self.update()
            elif (self.keyed and not self.tripped
                  and time.monotonic() - self.keyed_at > self.max_key):
                log(f"WATCHDOG: keyed > {self.max_key:.0f} s, forcing RX; "
                    "clients must UNKEY before keying again")
                self.tripped = True
                await self.update()

    async def client(self, reader, writer):
        peer = writer.get_extra_info("peername")
        tag = f"{peer[0]}:{peer[1]}" if peer else "client"
        log(f"client {tag} connected")
        cid = object()
        try:
            while True:
                line = await reader.readline()
                if not line:
                    break
                cmd = line.decode("ascii", "replace").strip().upper()
                if cmd == "KEY":
                    self.holders.add(cid)
                elif cmd == "UNKEY":
                    self.holders.discard(cid)
                elif cmd:
                    log(f"client {tag}: ignoring '{cmd}'")
                    continue
                await self.update()
        except (OSError, ValueError):
            pass
        finally:
            self.holders.discard(cid)
            await self.update()
            log(f"client {tag} disconnected")
            writer.close()

    async def shutdown(self, attempts=10):
        """Release the radio. False: it could not be confirmed."""
        self.stopping = True  # clients still attached cannot key again
        self.holders.clear()
        # Belt and braces: released even if we believe it already is.
        async with self.lock:
            # A command cut off by the exit may still be answered; that
            # answer must not pass for the release's.
            await self.backend.reset()
            self.keyed = True
            self.keyed_at = self.keyed_at or time.monotonic()
            for n in range(attempts):
                if n:
                    await asyncio.sleep(self.RETRY_SEC)
                if await self._apply(False):
                    return getattr(self.backend, "confirmed", True)
        return False


async def main_async(args):
    if args.dry_run:
        backend = DryBackend()
    elif args.kenwood:
        backend = KenwoodBackend(args.kenwood)
    else:
        rig = None
        if args.rigctl:
            h, _, prt = args.rigctl.rpartition(":")
            rig = (h or "127.0.0.1", int(prt))
        backend = FlexBackend(args.radio, args.max_rfpower,
                              args.set_min_power, rig, args.rigctl_ptt)
    await backend.connect()
    bridge = Bridge(backend, args.max_key)
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGQUIT, signal.SIGHUP):
        # Under nohup SIGHUP is ignored: leave it so.
        if sig != signal.SIGHUP or signal.getsignal(sig) != signal.SIG_IGN:
            loop.add_signal_handler(sig, stop.set)
    server = await asyncio.start_server(bridge.client, args.listen, args.port)
    log(f"PTT server on {args.listen}:{args.port} "
        f"(watchdog {args.max_key:.0f} s); Ctrl-C to stop")
    wd = asyncio.ensure_future(bridge.watchdog())
    # Without its watchdog the bridge must not go on keying.
    wd.add_done_callback(lambda _: stop.set())
    await stop.wait()
    if wd.done():
        log("watchdog stopped unexpectedly: releasing and exiting")
    wd.cancel()
    server.close()
    if await bridge.shutdown():
        log("stopped (radio unkeyed)")
        return 0
    log("stopped, but the radio did NOT confirm the release: "
        "CHECK THAT IT IS NOT TRANSMITTING")
    return 1


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--radio", help="FlexRadio IP address (SmartSDR API)")
    ap.add_argument("--rigctl", metavar="HOST:PORT",
                    help="with --radio: key through the GUI client's hamlib "
                         "CAT port (AetherSDR: 127.0.0.1:4532) so the "
                         "transmission carries its DAX TX audio")
    ap.add_argument("--rigctl-ptt", default="1", choices=["1", "2", "3"],
                    help="hamlib PTT type for --rigctl: 1 PTT, 2 mic, "
                         "3 data (DAX)")
    ap.add_argument("--kenwood", metavar="HOST:PORT",
                    help="key through a Kenwood-style TCP CAT port instead")
    ap.add_argument("--dry-run", action="store_true",
                    help="log KEY/UNKEY without touching a radio")
    ap.add_argument("--discover", action="store_true",
                    help="list FlexRadios broadcasting on the LAN and exit")
    ap.add_argument("--max-rfpower", type=int, default=0,
                    help="refuse to key above this RF power setting "
                         "(0-100; default 0 = the radio's lowest)")
    ap.add_argument("--set-min-power", action="store_true",
                    help="set the radio's RF power to 0 on connect")
    ap.add_argument("--listen", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=4600,
                    help="PTT server port (point the modem's PTTPORT here)")
    ap.add_argument("--max-key", type=float, default=45.0,
                    help="watchdog: longest continuous TX, seconds (default "
                         "45; slow CSS modes send longer frames, see "
                         "tools/onair/README.md)")
    args = ap.parse_args()
    if args.discover:
        radios = discover(3.0)
        if not radios:
            print("no FlexRadio discovery broadcasts heard in 3 s")
            return 1
        for ip, f in radios.items():
            print(f"{ip}  model={f.get('model', '?')} "
                  f"nickname={f.get('nickname', '?')} "
                  f"serial={f.get('serial', '?')} "
                  f"version={f.get('version', '?')}")
        return 0
    if not (args.radio or args.kenwood or args.dry_run):
        ap.error("one of --radio, --kenwood, --dry-run is required "
                 "(find the radio with --discover)")
    try:
        return asyncio.run(main_async(args))
    except (OSError, asyncio.TimeoutError, ConnectionError) as e:
        print(f"flexptt: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
