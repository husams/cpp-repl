#!/usr/bin/env python3
"""Ctrl+C while user code runs returns to the prompt; at the prompt it still cancels the line."""
import os
from pathlib import Path
import runpy
import sys
import tempfile

helpers = runpy.run_path(str(Path(__file__).with_name("pty_smoke.py")))
session, plain, check = (helpers[key] for key in ("session", "plain", "check"))
binary = os.path.abspath(sys.argv[1])
CTRL_C = b"\x03"

with tempfile.TemporaryDirectory() as cwd:
    out, status = session(binary, cwd, [
        ("define", b"int keep = 41;\r", True),
        ("idle_text", b"half a line"),
        ("idle_interrupt", CTRL_C, True),
        ("after_idle", b"keep + 1\r", True),
        ("spin", b"while (true) {}\r"),
        ("spin_interrupt", CTRL_C, True),
        ("after_spin", b"keep + 1\r", True),
        ("again", b"for (;;) {}\r"),
        ("again_interrupt", CTRL_C, True),
        ("after_again", b"keep + 2\r", True),
        ("include", b"#include <unistd.h>\r", True),
        ("sleeping", b"sleep(60);\r"),
        ("sleep_interrupt", CTRL_C, True),
        ("after_sleep", b"keep + 3\r", True),
        ("thread_include", b"#include <thread>\r", True),
        ("worker", b"std::thread w([] { for (;;) {} });\r", True),
        ("join", b"w.join();\r"),
        ("join_interrupt", CTRL_C, True),
        ("after_join", b"keep + 4\r", True),
        ("try_loop", b"%try for (;;) {}\r"),
        ("try_interrupt", CTRL_C, True),
        ("after_try", b"keep + 5\r", True),
        ("quit", b"%quit\r"),
    ])
    check("Ctrl+C at the prompt still drops the line and keeps the session",
          "(int) 42" in plain(out["after_idle"]) and "execution" not in plain(out["idle_interrupt"]))
    check("Ctrl+C stops while (true) and reports it",
          "execution interrupted by Ctrl+C" in plain(out["spin_interrupt"]))
    check("session keeps working after the interrupt", "(int) 42" in plain(out["after_spin"]))
    check("a second interrupt works as well",
          "execution interrupted by Ctrl+C" in plain(out["again_interrupt"]) and
          "(int) 43" in plain(out["after_again"]))
    check("Ctrl+C interrupts a blocking sleep",
          "execution interrupted by Ctrl+C" in plain(out["sleep_interrupt"]) and
          "(int) 44" in plain(out["after_sleep"]))
    check("Ctrl+C reaches the session thread while it waits for a worker",
          "execution interrupted by Ctrl+C" in plain(out["join_interrupt"]) and
          "(int) 45" in plain(out["after_join"]))
    check("Ctrl+C stops a %try child and the session goes on",
          "execution interrupted by Ctrl+C" in plain(out["try_interrupt"]) and
          "(int) 46" in plain(out["after_try"]))
    check("session ends normally", status == 0)
    if helpers["failures"]:
        for key, value in out.items():
            print(f"{key}: {plain(value)}")
sys.exit(bool(helpers["failures"]))
