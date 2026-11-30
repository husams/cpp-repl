#!/usr/bin/env python3
"""%set history_size changes the live line history and what is saved."""
import os
from pathlib import Path
import runpy
import sys
import tempfile

helpers = runpy.run_path(str(Path(__file__).with_name("pty_smoke.py")))
session, plain, check = (helpers[key] for key in ("session", "plain", "check"))
binary = os.path.abspath(sys.argv[1])
HISTORY = Path(".local/state/cpp-repl/history")

with tempfile.TemporaryDirectory() as root:
    root = Path(root)

    shrink = root / "shrink"
    shrink.mkdir()
    out, status = session(binary, str(shrink), [
        ("query", b"$history_size\r", True),
        ("one", b"int hist_one = 1;\r", True),
        ("two", b"int hist_two = 2;\r", True),
        ("three", b"int hist_three = 3;\r", True),
        ("bad", b"%set history_size = lots\r", True),
        ("negative", b"%set history_size = -1\r", True),
        ("still", b"$history_size\r", True),
        ("shrink", b"%set history_size = 2\r", True),
        ("after", b"$history_size\r", True),
        ("four", b"int hist_four = 4;\r", True),
        ("quit", b"%quit\r"),
    ])
    saved = (shrink / HISTORY).read_text()
    check("the default size is 1000", "history_size = 1000" in plain(out["query"]))
    check("invalid sizes are rejected and change nothing",
          "expected a number of lines" in plain(out["bad"]) and "expected a number of lines" in plain(out["negative"])
          and "history_size = 1000" in plain(out["still"]))
    check("%set history_size answers with the new value", "history_size = 2" in plain(out["after"]))
    check("the live history keeps only the newest lines and the saved file follows",
          "hist_four" in saved and "%quit" in saved and "hist_one" not in saved and
          "hist_two" not in saved and "hist_three" not in saved)
    check("the session ends normally", status == 0)

    # The size given on the command line is the starting value of the option.
    flag = root / "flag"
    flag.mkdir()
    out, status = session(binary, str(flag), [
        ("query", b"$history_size\r", True),
        ("grow", b"%set history_size = 50\r", True),
        ("one", b"int grown_one = 1;\r", True),
        ("two", b"int grown_two = 2;\r", True),
        ("three", b"int grown_three = 3;\r", True),
        ("quit", b"%quit\r"),
    ], args=("--history-size", "2"))
    saved = (flag / HISTORY).read_text()
    check("--history-size is the starting value", "history_size = 2" in plain(out["query"]))
    check("a larger size takes effect at once", all(f"grown_{n}" in saved for n in ("one", "two", "three")))

    # Zero keeps none: nothing is written, and the old file is left alone.
    zero = root / "zero"
    zero.mkdir()
    session(binary, str(zero), [("one", b"int zero_first = 1;\r", True), ("quit", b"%quit\r")])
    before = (zero / HISTORY).read_text()
    out, status = session(binary, str(zero), [
        ("none", b"%set history_size = 0\r", True),
        ("two", b"int zero_second = 2;\r", True),
        ("quit", b"%quit\r"),
    ])
    check("history_size = 0 writes no history and keeps the saved file",
          (zero / HISTORY).read_text() == before and "zero_second" not in before and status == 0)

sys.exit(bool(helpers["failures"]))
