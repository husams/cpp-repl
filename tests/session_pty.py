#!/usr/bin/env python3
"""Command line, history location, session journal and restore, %reset."""
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

helpers = runpy.run_path(str(Path(__file__).with_name("pty_smoke.py")))
session, plain, check = (helpers[key] for key in ("session", "plain", "check"))
binary = os.path.abspath(sys.argv[1])
STATE = Path(".local/state/cpp-repl")
# The execution guard recovers abort(), SEGV and the like, so a session only
# dies from a signal it cannot catch.
CRASH = 'extern "C" int getpid(); extern "C" int kill(int, int); kill(getpid(), 9);'


def run(args, cwd, home, stdin=b"", timeout=120):
    env = {key: value for key, value in os.environ.items() if key != "XDG_STATE_HOME"}
    env["HOME"] = str(home)
    result = subprocess.run([binary, *args], cwd=cwd, env=env, input=stdin,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    return result.returncode, result.stdout.decode("utf8", "replace")


def journals(home):
    return sorted((Path(home) / STATE / "sessions").glob("*/current.journal"))


with tempfile.TemporaryDirectory() as root:
    root = Path(root)

    # --- command line -------------------------------------------------------
    work = root / "cli"
    (work / "inc").mkdir(parents=True)
    (work / "inc" / "foo.h").write_text("#define FOO 7\n")
    (work / "s.repl").write_text("int from_script = 20;\nfrom_script + 1\n")
    (work / ".cpp-repl").mkdir()
    (work / ".cpp-repl" / "10-start.repl").write_text("int from_startup = 5;\n")
    home = root / "cli-home"
    home.mkdir()

    status, text = run(["--help"], work, home)
    check("--help prints cpp-repl's own usage", status == 0 and text.startswith("Usage: cpp-repl [options]")
          and "OVERVIEW" not in text)
    status, text = run(["--version"], work, home)
    check("--version names cpp-repl and LLVM", status == 0 and text.startswith("cpp-repl ") and "LLVM" in text
          and "clang version" not in text)
    status, text = run(["s.repl"], work, home)
    check("a script argument runs and exits", status == 0 and "(int) 21" in text and "ready>" not in text)
    status, text = run(["-I", "inc", "-DX=3", "-e", '#include "foo.h"', "-e", "FOO + X"], work, home)
    check("-I dir and -D keep reaching the compiler beside -e",
          status == 0 and "(int) 10" in text)
    status, text = run(["-e", "int a = 2;", "-e", "a * 21", "-e", "undefined_name", "-e", "a"], work, home)
    check("-e stops at the first failure with status 1", status == 1 and "(int) 42" in text
          and text.count("(int) 2") == 0)
    status, text = run(["-e", "from_startup"], work, home)
    check("startup files run for -e", status == 0 and "(int) 5" in text)
    status, text = run(["--no-startup", "-e", "from_startup"], work, home)
    check("--no-startup skips the startup files", status == 1)
    status, text = run(["main.cpp"], work, home)
    check("a stray argument is a usage error", status == 2 and "unexpected argument: main.cpp" in text)
    status, text = run(["--", "s.repl"], work, home)
    check("-- passes everything to the compiler", status == 1 and "expected compiler flags, found: s.repl" in text)
    status, text = run(["-std=c++20"], work, home, stdin=b"__cplusplus\n%history\n")
    check("piped input still works with compiler flags only", "(long) 202002" in text)

    status, text = run(["--json", "-e", "int jv = 6;", "-e", "jv * 7", "-e", "no_such_name"], work, home)
    events = [json.loads(line) for line in text.splitlines() if line.startswith("{")]
    lines = [item for item in events if "index" in item]
    check("--json prints one object per input and exits 1 after a failure",
          status == 1 and [item.get("index") for item in lines] == [1, 2, 3]
          and [item.get("ok") for item in lines] == [True, True, False]
          and lines[1]["stdout"] == "(int) 42\n" and "undeclared identifier" in lines[2]["stderr"]
          and events[0].get("event") == "startup" and "from_startup" not in events[0]["stderr"])
    status, text = run(["--json"], work, home, stdin=b'int pv = 2;\nprintf("out\\n");\n#include <cstdio>\npv\n')
    events = [json.loads(line) for line in text.splitlines() if line.startswith("{")]
    lines = [item for item in events if "index" in item]
    check("--json reads piped inputs and keeps each one's output apart",
          len(lines) == 4 and lines[3]["stdout"] == "(int) 2\n" and lines[0]["stdout"] == "")

    # --- a piped run leaves no state behind ----------------------------------
    quiet = root / "quiet"
    quiet.mkdir()
    quiet_home = root / "quiet-home"
    quiet_home.mkdir()
    status, text = run([], quiet, quiet_home, stdin=b"int q = 1;\n%history\n%hlep\n")
    check("%history works for piped input", "   1  int q = 1;" in text)
    check("an unknown command gets a suggestion", "did you mean '%help'?" in text)
    check("piped runs write no history and no journal",
          not (quiet / ".replxx_history").exists() and not any(quiet_home.rglob("*")) and
          not any(quiet.iterdir()))

    # --- crash, journal and restore -------------------------------------------
    crash = root / "crash"
    crash.mkdir()
    out, status = session(binary, str(crash), [
        ("base", b"int base = 40;\r", True),
        ("function", b"int add2(int x) { return x + 2; }\r", True),
        ("query", b"%libs\r", True),
        ("crash", CRASH.encode() + b"\r"),
    ])
    check("an uncatchable SIGKILL ends the session by a signal", status != 0 and os.WIFSIGNALED(status))
    files = journals(crash)
    check("the live journal survives the crash", len(files) == 1)
    live = files[0].read_text() if files else ""
    check("both finished inputs are journaled", "Rc int base = 40;\nD ok\n" in live
          and "Rc int add2(int x) { return x + 2; }\nD ok\n" in live)
    check("a query command is not journaled", "%libs" not in live)
    check("the running input is the unfinished last record", live.endswith("Rc " + CRASH + "\n"))

    out, status = session(binary, str(crash), [
        ("restore", b"%restore-session\r", True),
        ("value", b"add2(base)\r", True),
        ("history", b"%history\r", True),
        ("save", b"%save saved.repl\r", True),
        ("again", b"%restore-session\r", True),
        ("quit", b"%quit\r"),
    ])
    start = plain(out["start"])
    check("the next start says how to restore", "ended unexpectedly" in start and "%restore-session" in start
          and "2 inputs recorded" in start)
    restored = plain(out["restore"])
    check("restore replays the finished inputs", "restored 2 inputs" in restored)
    check("restore names the input that killed the session",
          "skipped the input that was running when the session ended: " + CRASH in restored)
    check("restored state is usable", "(int) 42" in plain(out["value"]))
    history = plain(out["history"])
    check("replayed inputs are journaled again", "int base = 40;" in history and "int add2" in history
          and "kill(" not in history)
    check("%save writes the accepted inputs as a script",
          (crash / "saved.repl").read_text() ==
          "int base = 40;\nint add2(int x) { return x + 2; }\nadd2(base)\n")
    check("a second restore finds nothing", "no interrupted session" in plain(out["again"]))
    check("a clean quit leaves nothing to restore",
          status == 0 and not journals(crash) and
          not list((crash / STATE / "sessions").glob("*/interrupted.journal")))

    out, status = session(binary, str(crash), [("quit", b"%quit\r")])
    check("a clean session is not offered a restore", "unexpectedly" not in plain(out["start"]))

    # --restore at start-up
    out, status = session(binary, str(crash), [
        ("base", b"int base = 40;\r", True),
        ("crash", CRASH.encode() + b"\r"),
    ])
    out, status = session(binary, str(crash), [
        ("value", b"base\r", True),
        ("quit", b"%quit\r"),
    ], args=("--restore",))
    check("--restore replays before the first prompt", "restored 1 inputs" in plain(out["start"])
          and "(int) 40" in plain(out["value"]))

    # --- history location ---------------------------------------------------------
    check("history lives under XDG_STATE_HOME's default, not the working directory",
          (crash / STATE / "history").is_file() and not (crash / ".replxx_history").exists())
    check("the history file is private",
          ((crash / STATE / "history").stat().st_mode & 0o077) == 0
          and ((crash / STATE).stat().st_mode & 0o077) == 0)

    legacy = root / "legacy"
    legacy.mkdir()
    (legacy / ".replxx_history").write_text("int legacy_marker = 11;\n")
    out, status = session(binary, str(legacy), [
        ("up", b"\x1b[A\r", True),
        ("quit", b"%quit\r"),
    ])
    check("the old ./.replxx_history is read once", "(int)" not in plain(out["up"]) and
          "legacy_marker" in plain(out["up"]))
    check("it is migrated into the new location and left alone",
          "legacy_marker" in (legacy / STATE / "history").read_text() and
          (legacy / ".replxx_history").read_text() == "int legacy_marker = 11;\n")

    project = root / "project"
    (project / ".cpp-repl").mkdir(parents=True)
    (project / "sub").mkdir()
    project_home = root / "project-home"
    project_home.mkdir()
    out, status = session(binary, str(project / "sub"), [
        ("def", b"int project_var = 1;\r", True),
        ("quit", b"%quit\r"),
    ], home=str(project_home))
    check("a project's .cpp-repl directory holds the history",
          "project_var" in (project / ".cpp-repl" / "history").read_text() and
          not (project_home / STATE / "history").exists())

    sized = root / "sized"
    sized.mkdir()
    out, status = session(binary, str(sized), [
        ("one", b"int h1 = 1;\r", True),
        ("two", b"int h2 = 2;\r", True),
        ("three", b"int h3 = 3;\r", True),
        ("quit", b"%quit\r"),
    ], args=("--history-size", "2"))
    saved = (sized / STATE / "history").read_text()
    check("--history-size bounds the saved history (the last entry is %quit itself)",
          "h3" in saved and "h2" not in saved and "h1" not in saved)

    # --- %reset --------------------------------------------------------------------
    reset = root / "reset"
    reset.mkdir()
    out, status = session(binary, str(reset), [
        ("define", b"int keep_me = 1;\r", True),
        ("check", b"keep_me\r", True),
        ("reset", b"%reset\r", True),
        ("gone", b"keep_me\r", True),
        ("history", b"%history\r", True),
        ("quit", b"%quit\r"),
    ])
    check("%reset restarts with an empty session",
          "(int) 1" in plain(out["check"]) and "Type %help for commands" in plain(out["reset"])
          and "undeclared identifier 'keep_me'" in plain(out["gone"]))
    check("the new session has an empty record", "no accepted inputs" in plain(out["history"]))
    check("a reset is not an interrupted session", status == 0 and
          "unexpectedly" not in plain(out["reset"]))

    # --- undo in a live session ----------------------------------------------------
    undo = root / "undo"
    undo.mkdir()
    out, status = session(binary, str(undo), [
        ("a", b"int a = 1;\r", True),
        ("f", b"int f() { return 7; }\r", True),
        ("undo", b"%undo\r", True),
        ("gone", b"f()\r", True),
        ("keep", b"a\r", True),
        ("quit", b"%quit\r"),
    ])
    check("%undo removes the last declaration", "undone: int f() { return 7; }" in plain(out["undo"])
          and "undeclared identifier 'f'" in plain(out["gone"]) and "(int) 1" in plain(out["keep"]))
    check("the session exits cleanly after %undo", status == 0)

if helpers["failures"]:
    sys.exit(1)
