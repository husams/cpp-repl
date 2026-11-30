#!/usr/bin/env python3
"""Long listings go through the pager at the prompt, and nowhere else."""
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import time

helpers = runpy.run_path(str(Path(__file__).with_name("pty_smoke.py")))
session, plain, check = (helpers[key] for key in ("session", "plain", "check"))
binary = os.path.abspath(sys.argv[1])

# The pty starts without a size; the wrapper gives it one before the REPL starts.
WRAPPER = '#!/bin/sh\nstty rows "${PTY_ROWS:-24}" cols 100\nexec "$PTY_REPL" "$@"\n'
# Shows only markers, so the terminal output tells a paged listing from a plain
# one, and keeps what it was given.
MARKING_PAGER = ('#!/bin/sh\necho PAGER-START\necho "=== PAGE ===" >> "$PAGER_CAPTURE"\n'
                 'cat >> "$PAGER_CAPTURE"\necho PAGER-END\n')
STRUCT = "struct Wide { " + " ".join(f"int field_{i};" for i in range(60)) + " };\r"
OVERVIEW = "%symbols"  # appears in the %help overview only


def write_script(path, text):
    path.write_text(text)
    path.chmod(0o755)


def pages(capture):
    if not capture.exists():
        return []
    return capture.read_text().split("=== PAGE ===\n")[1:]


with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    wrapper = root / "repl-sized"
    write_script(wrapper, WRAPPER)
    pager = root / "pager.sh"
    write_script(pager, MARKING_PAGER)
    os.environ.update(PTY_REPL=binary, PAGER=str(pager))
    os.environ.pop("NO_COLOR", None)

    def run(name, steps, rows=24):
        cwd = root / name
        cwd.mkdir()
        os.environ["PTY_ROWS"] = str(rows)
        os.environ["PAGER_CAPTURE"] = str(cwd / "captured.txt")
        outputs, status = session(str(wrapper), str(cwd), steps)
        return outputs, status, cwd

    (root / "listing.repl").write_text("%help\n")

    # --- paged, not paged, off, scripts, resizing -------------------------------
    out, status, cwd = run("main", [
        ("long", b"%help\r", True),
        ("short", b"%help set\r", True),
        ("failed", b"%help no_such_command\r", True),
        ("sourced", f"%source {root / 'listing.repl'}\r".encode(), True),
        ("value", b"1 + 1\r", True),
        ("off", b"%set pager = off\r", True),
        ("off_long", b"%help\r", True),
        ("off_query", b"$pager\r", True),
        ("bad", b"%set pager = on\r", True),
        ("bad_query", b"$pager\r", True),
        ("auto", b"%set pager = auto\r", True),
        ("auto_query", b"$pager\r", True),
        ("auto_long", b"%help\r", True),
        ("resize", b"! stty rows 6 < /dev/tty\r", True),
        ("small_screen", b"%help set\r", True),
        ("quit", b"%quit\r"),
    ])
    shown = pages(cwd / "captured.txt")
    check("a listing longer than the screen goes to the pager",
          "PAGER-START" in plain(out["long"]) and "PAGER-END" in plain(out["long"]))
    check("the pager receives the whole listing and the terminal does not",
          len(shown) >= 1 and OVERVIEW in shown[0] and OVERVIEW not in plain(out["long"]))
    check("a listing that fits is printed as usual",
          "usage: %set" in plain(out["short"]) and "PAGER-START" not in plain(out["short"]))
    check("an error is printed, not paged",
          "no help for" in plain(out["failed"]) and "PAGER-START" not in plain(out["failed"]))
    check("a sourced script prints its listing as usual",
          OVERVIEW in plain(out["sourced"]) and "PAGER-START" not in plain(out["sourced"]))
    check("values are never paged", "(int) 2" in plain(out["value"]) and "PAGER" not in plain(out["value"]))
    check("%set pager = off prints long listings directly",
          "pager = off" in plain(out["off"]) and "PAGER-START" not in plain(out["off_long"]) and
          OVERVIEW in plain(out["off_long"]))
    check("$pager reports the setting",
          "pager = off" in plain(out["off_query"]) and "pager = auto" in plain(out["auto_query"]))
    check("pager accepts only auto and off",
          "expected auto or off" in plain(out["bad"]) and "pager = off" in plain(out["bad_query"]))
    check("auto pages again", "PAGER-START" in plain(out["auto_long"]))
    check("the terminal height is read when the command runs",
          "PAGER-START" in plain(out["small_screen"]) and "usage: %set" not in plain(out["small_screen"]))
    check("the session ends normally", status == 0)
    if helpers["failures"]:
        for key, value in out.items():
            print(f"{key}: {plain(value)[:400]}")

    # --- colours reach the pager ----------------------------------------------
    out, status, cwd = run("colours", [
        ("define", STRUCT.encode(), True),
        ("fields", b"%fields Wide\r", True),
        ("quit", b"%quit\r"),
    ])
    received = "".join(pages(cwd / "captured.txt"))
    check("colours are kept in what the pager receives", "\x1b[" in received and "field_59" in received)

    # --- pipes, -e, --json and scripts never page ------------------------------
    (root / "pipes").mkdir()
    environment = dict(os.environ, HOME=str(root / "pipes"))
    for label, arguments, stdin in [
        ("piped input", [], b"%help\n%quit\n"),
        ("-e", ["-e", "%help"], b""),
        ("--json", ["--json", "-e", "%help"], b""),
        ("script argument", [str(root / "listing.repl")], b""),
    ]:
        result = subprocess.run([binary, *arguments], input=stdin, env=environment, cwd=root / "pipes",
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
        text = result.stdout.decode("utf8", "replace")
        check(f"{label}: never paged", "PAGER-START" not in text and OVERVIEW in text)

    # --- a pager that quits early, and Ctrl+C in a pager -----------------------
    write_script(pager, "#!/bin/sh\nhead -n 2 > /dev/null\n")
    out, status, cwd = run("early", [
        ("huge", b"%symbols all max all\r", True),
        ("after", b"1 + 2\r", True),
        ("again", b"%help\r", True),
        ("still", b"3 + 4\r", True),
        ("quit", b"%quit\r"),
    ])
    check("quitting the pager early on a huge listing does not end the session",
          "(int) 3" in plain(out["after"]) and "(int) 7" in plain(out["still"]) and status == 0)
    write_script(pager, "#!/bin/sh\nsleep 20\n")
    started = time.time()
    out, status, cwd = run("interrupt", [
        ("page", b"%help\r"),
        ("ctrl_c", b"\x03", True),
        ("after", b"5 + 6\r", True),
        ("spin", b"volatile bool spin_forever = true; while (spin_forever) {}\r"),
        ("spin_interrupt", b"\x03", True),
        ("again", b"6 + 7\r", True),
        ("quit", b"%quit\r"),
    ])
    check("Ctrl+C inside the pager ends the pager, not cpp-repl",
          "(int) 11" in plain(out["after"]) and status == 0 and time.time() - started < 19)
    check("Ctrl+C still interrupts running code after a paged listing",
          "execution interrupted by Ctrl+C" in plain(out["spin_interrupt"]) and "(int) 13" in plain(out["again"]))

    # --- no pager available ---------------------------------------------------
    for label, value in [("missing", str(root / "no-such-pager")), ("empty", "")]:
        os.environ["PAGER"] = value
        out, status, cwd = run(f"pager-{label}", [
            ("long", b"%help\r", True),
            ("next", b"7 + 8\r", True),
            ("quit", b"%quit\r"),
        ])
        text = plain(out["long"])
        check(f"{label} PAGER: plain output, no noise",
              OVERVIEW in text and "not found" not in text and "sh:" not in text and
              "error" not in text and "(int) 15" in plain(out["next"]))

    # --- the default pager (less) and the terminal state ----------------------
    if shutil.which("less"):
        os.environ.pop("PAGER")
        out, status, cwd = run("less", [
            ("long", b"%help\r"),
            ("quit_pager", b"q", True),
            ("mode", b"! stty -a < /dev/tty > mode.txt\r", True),
            ("next", b"9 + 9\r", True),
            ("quit", b"%quit\r"),
        ])
        mode = (cwd / "mode.txt").read_text()
        check("less shows the start of the listing", "%lib" in plain(out["long"]))
        check("quitting less returns to a prompt that works", "(int) 18" in plain(out["next"]))
        check("the terminal is back in line mode", re.search(r"(?<![-\w])icanon", mode) is not None)
        check("the session ends normally after less", status == 0)

sys.exit(bool(helpers["failures"]))
