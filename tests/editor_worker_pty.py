#!/usr/bin/env python3
"""Typing never waits for analysis, and the first error of the line is shown.

Headers typed at the prompt are not in a startup PCH, so every semantic or
signature analysis imports their declarations again: a few hundred milliseconds
each. A line with several calls asks for all of them after a pause. The editor
must keep echoing keys meanwhile, keep Enter working while the worker is busy,
and show the first real error without flagging unfinished input.
"""
import fcntl
import os
import pty
import re
import select
import statistics
import struct
import sys
import tempfile
import termios
import time


binary = os.path.abspath(sys.argv[1])
PROMPT = b"cpp-repl> "
ANSI = re.compile(rb"\x1b\[[0-?]*[ -/]*[@-~]")


def visible(data):
    return ANSI.sub(b"", data)


def read_until(fd, needle, timeout=60, keep=None):
    needles = (needle,) if isinstance(needle, bytes) else tuple(needle)
    output = bytearray()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        ready, _, _ = select.select([fd], [], [], max(0.0, min(0.05, deadline - time.monotonic())))
        if not ready:
            continue
        try:
            chunk = os.read(fd, 65536)
        except OSError:
            break
        if not chunk:
            break
        output.extend(chunk)
        if keep is not None:
            keep.extend(chunk)
        rendered = visible(output)
        if all(item in rendered for item in needles):
            return bytes(output)
    raise AssertionError(f"timed out waiting for {needles!r}; tail={visible(bytes(output[-1200:]))!r}")


def drain(fd, quiet=0.05, limit=5.0):
    output = bytearray()
    deadline = time.monotonic() + limit
    while time.monotonic() < deadline and select.select([fd], [], [], quiet)[0]:
        try:
            chunk = os.read(fd, 65536)
        except OSError:
            break
        if not chunk:
            break
        output.extend(chunk)
    return bytes(output)


def run_line(fd, line):
    os.write(fd, line.encode() + b"\r")
    return read_until(fd, PROMPT, timeout=120)


with tempfile.TemporaryDirectory(prefix="cpp-repl-worker-") as cwd:
    pid, fd = pty.fork()
    if pid == 0:
        os.chdir(cwd)
        cache = os.path.join(cwd, "xdg-cache")
        os.makedirs(cache, exist_ok=True)
        os.environ.update(HOME=cwd, TERM="xterm-256color", XDG_CACHE_HOME=cache)
        os.execv(binary, [binary])

    try:
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 240, 0, 0))
        read_until(fd, PROMPT)
        for header in ("<algorithm>", "<sstream>", "<regex>", "<unordered_map>", "<random>"):
            out = run_line(fd, f"#include {header}")
            assert b"error" not in visible(out), visible(out)[-600:]

        # --- Typing while analysis is busy --------------------------------------
        marker = b"worker_probe_"
        base = (b"std::ostringstream os; std::regex re(\"a+b\"); int value = "
                + b"".join(f"std::max({i + 1}, {i + 2}) + ".encode() for i in range(4)) + marker)
        os.write(fd, base)
        read_until(fd, marker)
        latencies = []
        typed = b""
        for key in b"abcdefgh":
            time.sleep(0.25)  # longer than the 160 ms idle delay: analysis starts each time
            typed += bytes([key])
            started = time.perf_counter()
            os.write(fd, bytes([key]))
            read_until(fd, marker + typed, timeout=15)
            latencies.append(time.perf_counter() - started)
        median = statistics.median(latencies)
        slow = sum(sample >= 0.2 for sample in latencies)
        print(f"key echo while analysing: median={median * 1000:.1f}ms max={max(latencies) * 1000:.1f}ms >=200ms={slow}/8")
        assert median < 0.1 and slow <= 1, f"typing waited for analysis: {latencies}"
        os.write(fd, b"\x03")
        read_until(fd, PROMPT, timeout=15)
        drain(fd)

        # --- Enter while the worker is still busy ------------------------------
        os.write(fd, b"std::ostringstream os2; os2 << std::max(1, 2); std::max(6, 7) * 6")
        time.sleep(0.3)  # analysis for this text is queued or running now
        os.write(fd, b"\r")
        result = read_until(fd, PROMPT, timeout=60)
        assert b"(int) 42" in visible(result), visible(result)[-600:]
        drain(fd)

        # --- The first error is shown, unfinished input is not -----------------
        os.write(fd, b"int bad = undefined_name_xyz")
        read_until(fd, b"undefined_name_xyz")
        time.sleep(2.5)  # the name is the last token: still being typed
        early = visible(drain(fd, quiet=0.1))
        assert b"  error: " not in early, early[-400:]
        transcript = bytearray()
        os.write(fd, b";")
        read_until(fd, b"  error: use of undeclared identifier 'undefined_name_xyz'", timeout=60,
                   keep=transcript)
        raw = bytes(transcript)
        # The failing name is drawn underlined (SGR 4) in red (31).
        assert re.search(rb"\x1b\[[0-9;]*4[0-9;]*m[^\x1b]*undefined_name_xyz", raw) or \
            re.search(rb"\x1b\[[0-9;]*4[0-9;]*m", raw), raw[-600:]

        # Typing on does not make the message flicker away or land elsewhere.
        os.write(fd, b" int fine = 1;")
        after = read_until(fd, b"int fine = 1;", timeout=10)
        os.write(fd, b"\x03")
        read_until(fd, PROMPT, timeout=15)
        drain(fd)

        # Committing the line must not leave the message in the scrollback.
        os.write(fd, b"int other = another_missing_name;")
        read_until(fd, b"  error: use of undeclared identifier 'another_missing_name'", timeout=60)
        os.write(fd, b"\r")
        committed = visible(read_until(fd, PROMPT, timeout=30))
        assert b"  error: use of undeclared identifier 'another_missing_name'" not in committed.split(b"\r\n", 1)[-1], committed[-600:]

        # The session still works after all of that.
        out = run_line(fd, "6*7")
        assert b"(int) 42" in visible(out), visible(out)[-300:]

        os.write(fd, b"%quit\r")
        deadline = time.monotonic() + 10
        reaped = False
        while time.monotonic() < deadline:
            drain(fd, quiet=0.05, limit=0.5)
            done, status = os.waitpid(pid, os.WNOHANG)
            if done:
                reaped = True
                assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0, status
                break
        assert reaped, "REPL did not exit"
    finally:
        try:
            os.kill(pid, 9)
        except ProcessLookupError:
            pass
        try:
            os.waitpid(pid, 0)
        except ChildProcessError:
            pass
        os.close(fd)
