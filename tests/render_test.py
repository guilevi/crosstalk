#!/usr/bin/env python3
"""Checks RENDER, which gives the SAPI voice in bottles its audio. Speaks one short line.

    tests/render_test.py [voice identifier ...]

Run with crosstalkd or Crosstalk.app listening. Any voices named are rendered
too. Puts the SAPI voice's settings back afterwards.
"""
import array
import base64
import os
import socket
import struct
import sys
import time

PORT = int(os.environ.get("CROSSTALK_PORT", "47655"))


class Client:
    def __init__(self, source):
        self.s = socket.create_connection(("127.0.0.1", PORT), timeout=30)
        self.f = self.s.makefile("rwb")
        self.cmd(f"SOURCE {source}")

    def cmd(self, line):
        self.f.write((line + "\n").encode())
        self.f.flush()
        reply = self.f.readline().decode().rstrip("\n")
        if not reply.startswith("OK"):
            raise RuntimeError(f"{line!r} -> {reply!r}")
        return reply[3:]


failed = False


def check(name, cond, note=""):
    global failed
    print(("PASS " if cond else "FAIL ") + name + (f"  ({note})" if note else ""))
    failed |= not cond


def render(c, text, rate=0, pitch=0):
    """(samples, seconds to first audio), or (None, None) if it failed."""
    t = time.time()
    c.cmd(f"RENDER {rate} {pitch} {base64.b64encode(text.encode()).decode()}")
    out, first = b"", None
    while True:
        n, = struct.unpack("<I", c.f.read(4))
        if n == 0xFFFFFFFF:
            return None, None
        if n == 0:
            return array.array("h", out), first
        first = first or time.time() - t
        out += c.f.read(n)


def peak(a):
    return max(map(abs, a), default=0)


c = Client("render_test")
hz = 22050
text = "Treasure chest, level one."
saved = {k: c.cmd(f"SAPI {k}") for k in ("LANGUAGE", "VOICE", "RATE", "VOLUME", "PITCH")}
main = [c.cmd(k) for k in ("VOICE", "RATE", "VOLUME", "PITCH")]
try:
    for k, v in (("RATE", 50), ("VOLUME", 100), ("PITCH", 50)):
        c.cmd(f"SAPI {k} {v}")
    a, first = render(c, text)
    check("renders audio", a and peak(a) > 1000, f"{len(a or []) / hz:.2f} s, first audio after {first or 0:.2f} s")
    b, _ = render(c, text, rate=8)
    check("faster is shorter", b and len(b) < len(a) * 0.8, f"{len(b) / hz:.2f} s")
    b, _ = render(c, text, rate=-8)
    check("slower is longer", b and len(b) > len(a) * 1.2, f"{len(b) / hz:.2f} s")
    c.cmd("SAPI VOLUME 25")
    b, _ = render(c, text)
    check("volume applies", b and peak(b) < peak(a) * 0.4, f"peak {peak(b)} against {peak(a)}")
    c.cmd("SAPI VOLUME 100")
    b, _ = render(c, "  ")
    check("blank text is no audio", b is not None and len(b) == 0)
    # Leaving mid-render must not hold up the next one.
    d = Client("render_test_leaver")
    d.f.write(b"RENDER -10 0 " + base64.b64encode(b"A very long line. " * 40) + b"\n")
    d.f.flush()
    d.f.readline()
    d.f.close()
    d.s.close()
    t = time.time()
    b, _ = render(c, text)
    check("a cancelled render frees the next", b and time.time() - t < 3, f"{time.time() - t:.2f} s")
    # A client that reads slowly, as one playing the audio live does, must not
    # hold up another.
    slow = Client("render_test_slow")
    slow.f.write(b"RENDER -10 0 " + base64.b64encode(b"A very long line. " * 40) + b"\n")
    slow.f.flush()
    slow.f.readline()
    t = time.time()
    b, _ = render(c, text)
    check("renders do not wait for each other", b and time.time() - t < 3, f"{time.time() - t:.2f} s")
    slow.f.close()
    slow.s.close()
    # The screen-reader queue and SAPI leave each other alone.
    line = base64.b64encode(b"Screen reader speech carries on.").decode()
    spoken = c.cmd(f"SPEAK 1 {line}")
    b, _ = render(c, text)
    check("renders while the screen reader speaks", b and abs(len(b) - len(a)) < hz / 10)
    check("without cutting it off", c.cmd(f"WAIT {spoken} 15000") == "done")
    d = Client("render_test_stop")
    c.f.write(b"RENDER 0 0 " + base64.b64encode(text.encode()) + b"\n")
    c.f.flush()
    c.f.readline()
    d.cmd("STOP")
    out = 0
    while (n := struct.unpack("<I", c.f.read(4))[0]) not in (0, 0xFFFFFFFF):
        out += len(c.f.read(n)) // 2
    check("stopping the screen reader leaves SAPI alone", n == 0 and abs(out - len(a)) < hz / 10)
    for v in sys.argv[1:]:
        c.cmd(f"SAPI VOICE {v}")
        b, first = render(c, text)
        check(f"voice {v}", b and peak(b) > 500, f"{len(b or []) / hz:.2f} s, first audio after {first or 0:.2f} s")
    check("screen-reader voice unchanged", main == [c.cmd(k) for k in ("VOICE", "RATE", "VOLUME", "PITCH")])
finally:
    for k in ("VOICE", "RATE", "VOLUME", "PITCH"):
        c.cmd(f"SAPI {k} {saved[k]}")
sys.exit(failed)
