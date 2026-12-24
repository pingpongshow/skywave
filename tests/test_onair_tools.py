#!/usr/bin/env python3
"""flexptt.py's keying logic and st3_killresume.py's stream check, with
fake radios on loopback sockets: no hardware, no real radio."""
import asyncio
import contextlib
import io
import os
import random
import signal
import socket
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, "..", "tools", "onair")]
sys.dont_write_bytecode = True
import flexptt  # noqa: E402
import st3_killresume as kr  # noqa: E402


class FakeRadio:
    """Backend whose failures are scripted; `tx` is the truth."""
    name = "fake"

    def __init__(self):
        self.tx = False
        self.fail_off = 0      # releases still to fail
        self.fail_on = False   # KEY obeyed, but the reply is lost
        self.delay = 0.0
        self.resets = 0

    async def reset(self):
        self.resets += 1

    async def set_tx(self, on):
        if self.delay:
            await asyncio.sleep(self.delay)
        if not on and self.fail_off:
            self.fail_off -= 1
            raise ConnectionError("lost")
        self.tx = on
        if on and self.fail_on:
            raise asyncio.TimeoutError()


async def bridge(radio, max_key=60.0):
    b = flexptt.Bridge(radio, max_key)
    b.RETRY_SEC = 0.05
    return b, asyncio.ensure_future(b.watchdog())


async def failed_release_is_retried():
    r = FakeRadio()
    b, wd = await bridge(r)
    b.holders.add(1)
    await b.update()
    assert r.tx and b.keyed
    r.fail_off = 2
    b.holders.clear()
    await b.update()
    assert r.tx and b.keyed, "a failed release was reported as released"
    b.holders.add(2)
    await b.update()
    await asyncio.sleep(1.2)
    assert not r.tx or b.holders, "never released"
    b.holders.clear()
    await b.update()
    assert not r.tx and not b.keyed
    wd.cancel()


async def lost_key_reply_releases():
    r = FakeRadio()
    r.fail_on = True
    b, wd = await bridge(r)
    b.holders.add(1)
    await b.update()
    assert not r.tx and not b.keyed
    wd.cancel()


async def unkey_during_key():
    r = FakeRadio()
    r.delay = 0.05
    b, wd = await bridge(r)
    b.holders.add(1)
    t = asyncio.ensure_future(b.update())
    await asyncio.sleep(0.01)
    b.holders.clear()
    await asyncio.gather(t, b.update())
    assert not r.tx and not b.keyed
    wd.cancel()


async def max_key_trips():
    r = FakeRadio()
    b, wd = await bridge(r, max_key=0.1)
    b.holders.add(1)
    await b.update()
    await asyncio.sleep(0.7)
    assert not r.tx and b.tripped
    b.holders.clear()
    await b.update()
    b.holders.add(2)  # at once: this KEY must not be swallowed
    await b.update()
    assert r.tx and not b.tripped
    b.holders.clear()
    await b.update()
    wd.cancel()


async def shutdown_is_honest():
    r = FakeRadio()
    b, wd = await bridge(r)
    b.holders.add(1)
    await b.update()
    wd.cancel()
    r.fail_off = 2
    assert await b.shutdown() is True and not r.tx
    r.tx, r.fail_off = True, 99
    assert await b.shutdown(attempts=2) is False


class FakeFlex:
    """SmartSDR API plus a rigctl CAT port."""

    def __init__(self):
        self.tx = False
        self.power = 0
        self.api = []
        self.rig_slow = 0.0
        self.rig_drop = False
        self.mute = False      # accept, but never greet

    async def start(self):
        self.s1 = await asyncio.start_server(self.on_api, "127.0.0.1", 0)
        self.s2 = await asyncio.start_server(self.on_rig, "127.0.0.1", 0)
        flexptt.FLEX_API_PORT = self.s1.sockets[0].getsockname()[1]
        return ("127.0.0.1", self.s2.sockets[0].getsockname()[1])

    def status(self):
        for w in self.api:
            w.write(f"S1|transmit rfpower={self.power}\n".encode())

    async def on_api(self, rd, wr):
        self.api.append(wr)
        if self.mute:
            await rd.read()
            wr.close()
            return
        wr.write(b"V1.4\nH123\n")
        while line := await rd.readline():
            seq, cmd = line.decode().strip()[1:].split("|", 1)
            if cmd.startswith("xmit"):
                self.tx = cmd.endswith("1")
            wr.write(f"R{seq}|0|\n".encode())
            if cmd.startswith("sub"):
                self.status()
        wr.close()

    async def on_rig(self, rd, wr):
        while line := await rd.readline():
            if self.rig_drop:
                break
            on = line.split()[1] != b"0"
            slow, self.rig_slow = self.rig_slow, 0.0
            await asyncio.sleep(slow)
            self.tx = on
            wr.write(b"RPRT 0\n")
        wr.close()


async def flex(use_rig):
    f = FakeFlex()
    rig = await f.start()
    be = flexptt.FlexBackend("127.0.0.1", 0, False, rig if use_rig else None)
    b, wd = await bridge(be)
    await be.connect()
    b.holders.add(1)
    await b.update()
    assert f.tx and b.keyed
    # Power raised while keyed.
    f.power = 50
    f.status()
    await asyncio.sleep(0.2)
    assert not f.tx and not b.keyed, "power guard"
    b.holders.clear()
    await b.update()
    f.power = 0
    f.status()
    await asyncio.sleep(0.1)
    b.holders.add(2)
    await b.update()
    assert f.tx
    # The status link dies while keyed.
    f.api[-1].close()
    await asyncio.sleep(0.3)
    assert not f.tx and not b.keyed, "status link lost while keyed"
    wd.cancel()
    f.s1.close()
    f.s2.close()


async def power_already_high():
    f = FakeFlex()
    f.power = 10
    await f.start()
    be = flexptt.FlexBackend("127.0.0.1", 0, False)
    b, wd = await bridge(be)
    await be.connect()
    b.holders.add(1)
    await b.update()
    assert not f.tx and not b.keyed
    wd.cancel()
    f.s1.close()
    f.s2.close()


async def band_status_is_not_the_power():
    f = FakeFlex()
    f.power = 100
    await f.start()
    be = flexptt.FlexBackend("127.0.0.1", 0, False)
    await be.connect()
    f.api[-1].write(b"S1|transmit band 9 band_name=WWV rfpower=0\n")
    await asyncio.sleep(0.1)
    assert be.rfpower == 100
    f.s1.close()
    f.s2.close()


async def kenwood(status, refuse):
    """`status`: the rig answers IF;. `refuse`: it rejects RX;."""
    rig = {"tx": False}

    async def on_rig(rd, wr):
        while cmd := await rd.read(3):
            if cmd == b"TX;":
                rig["tx"] = True
            elif cmd == b"RX;" and refuse:
                wr.write(b"?;")
            elif cmd == b"RX;":
                rig["tx"] = False
            elif cmd == b"IF;" and status:
                flag = b"1" if rig["tx"] else b"0"
                wr.write(b"IF" + b"0" * 26 + flag + b"0" * 8 + b";")
            elif cmd == b"IF;":
                wr.write(b"?;")
        wr.close()

    srv = await asyncio.start_server(on_rig, "127.0.0.1", 0)
    be = flexptt.KenwoodBackend(
        f"127.0.0.1:{srv.sockets[0].getsockname()[1]}")
    b, wd = await bridge(be)
    b.holders.add(1)
    await b.update()
    await asyncio.sleep(0.05)
    assert rig["tx"]
    b.holders.clear()
    await b.update()
    assert b.keyed == refuse and rig["tx"] == refuse
    wd.cancel()
    assert await b.shutdown(attempts=2) == (status and not refuse)
    srv.close()


# The real script as a process: signals, a dead stdout, a slow radio.
RUN = ("import sys; sys.dont_write_bytecode = True; "
       "sys.path.insert(0, sys.argv.pop(1)); import flexptt; "
       "flexptt.FLEX_API_PORT = int(sys.argv.pop(1)); sys.exit(flexptt.main())")


async def until(cond, sec=10.0):
    for _ in range(int(sec / 0.05)):
        if cond():
            return True
        await asyncio.sleep(0.05)
    return cond()


async def process(case):
    f = FakeFlex()
    rig = await f.start()
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    rd, wr = os.pipe()
    p = await asyncio.create_subprocess_exec(
        sys.executable, "-c", RUN, os.path.dirname(flexptt.__file__),
        str(flexptt.FLEX_API_PORT), "--radio", "127.0.0.1", "--rigctl",
        f"127.0.0.1:{rig[1]}", "--port", str(port), "--max-key",
        "1.5" if case == "watchdog" else "60", stdout=wr,
        stderr=asyncio.subprocess.DEVNULL)
    os.close(wr)
    try:
        for _ in range(200):
            try:
                _, client = await asyncio.open_connection("127.0.0.1", port)
                break
            except OSError:
                await asyncio.sleep(0.05)
        if case == "slow_greeting":
            # The status link drops, and its replacement never greets.
            f.mute = True
            f.api[-1].close()
            await asyncio.sleep(0.3)
            client.write(b"KEY\n")
            await asyncio.sleep(5.5)
            client.write(b"UNKEY\n")
            f.mute = False
            await asyncio.sleep(0.5)
        client.write(b"KEY\n")
        assert await until(lambda: f.tx), f"{case}: never keyed"
        if case == "slow_greeting":
            return
        if case in ("watchdog", "retry"):
            os.close(rd)  # `| tee log` died
            rd = -1
        if case == "watchdog":
            assert await until(lambda: not f.tx), "watchdog died with stdout"
            return
        f.rig_drop = case == "retry"
        p.send_signal(signal.SIGINT if case == "retry"
                      else getattr(signal, case))
        if case == "retry":
            await asyncio.sleep(1.0)
            f.rig_drop = False
        await asyncio.wait_for(p.wait(), 15)
        assert not f.tx, f"{case}: left the radio keyed"
        assert p.returncode in (0, 120), (case, p.returncode)
    finally:
        if p.returncode is None:
            p.kill()
            await p.wait()
        if rd >= 0:
            os.close(rd)
        f.s1.close()
        f.s2.close()


def stream_check():
    p = kr.make_payload(24 * 1024)
    assert len({p[i:i + 64] for i in range(len(p) - 64)}) == len(p) - 64
    n = len(p)
    assert kr.walk(p, p) == (n, 0, False)
    assert kr.walk(p[:9000] + p[8000:], p) == (n, 1000, False)
    for lost in (1, 251, 2008, 4096):
        assert kr.walk(p[:9000] + p[9000 + lost:], p)[2], f"lost {lost}"
        # Lose N and replay N: the byte count is right, the stream is not.
        s = p[:9000] + p[9000 + lost:15000] + p[15000 - lost:]
        assert len(s) == n and kr.walk(s, p)[2]
    rng = random.Random(1)
    for _ in range(300):
        a = rng.randrange(100, n - 200)
        back = rng.randrange(16, min(a, 4096) + 1) if a > 16 else 16
        got = p[:a] + p[a - back:]
        assert kr.walk(got, p) == (n, back, False), (a, back)


def main():
    tests = [failed_release_is_retried, lost_key_reply_releases,
             unkey_during_key, max_key_trips, shutdown_is_honest,
             power_already_high, band_status_is_not_the_power]
    out = io.StringIO()
    try:
        with contextlib.redirect_stdout(out):
            stream_check()
            for t in tests:
                asyncio.run(asyncio.wait_for(t(), 20))
            for rig in (False, True):
                asyncio.run(asyncio.wait_for(flex(rig), 20))
            for status, refuse in ((True, False), (True, True),
                                   (False, False)):
                asyncio.run(asyncio.wait_for(kenwood(status, refuse), 20))
            for c in ("SIGHUP", "SIGTERM", "SIGINT", "SIGQUIT", "watchdog",
                      "retry", "slow_greeting"):
                asyncio.run(asyncio.wait_for(process(c), 40))
    except BaseException:
        print(out.getvalue())
        raise
    print("onair tools OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
