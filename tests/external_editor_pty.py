#!/usr/bin/env python3
"""Verify %edit inherits a usable terminal and returns to the REPL."""
import os
from pathlib import Path
import runpy
import shlex
import sys
import tempfile

helpers = runpy.run_path(str(Path(__file__).with_name("pty_smoke.py")))
session, plain, check = (helpers[key] for key in ("session", "plain", "check"))
binary = os.path.abspath(sys.argv[1])
with tempfile.TemporaryDirectory() as cwd:
    directory = Path(cwd)
    temporary = directory / "temp ' files"
    temporary.mkdir()
    editor = directory / "fake editor.py"
    editor.write_text('''import os
from pathlib import Path
import sys
import termios
assert sys.argv[1] == "--wait"
assert os.isatty(0) and os.isatty(1)
assert termios.tcgetattr(0)[3] & termios.ICANON
path = Path(sys.argv[2])
assert path.suffix == ".cpp" and path.read_text() == ""
print("EDITOR READY", flush=True)
assert input() == "save"
path.write_text("int edited_pty() {\\n  return prior_pty + 2;\\n}\\n")
''')
    saved = {name: os.environ.get(name) for name in ("EDITOR", "TMP")}
    try:
        os.environ["TMP"] = str(temporary)
        os.environ["EDITOR"] = f"{shlex.quote(sys.executable)} {shlex.quote(str(editor))} --wait"
        out, status = session(binary, cwd, [
            ("prior", b"int prior_pty = 40;\r", True),
            ("editor", b"%edit\r"),
            ("save", b"save\r", True),
            ("value", b"edited_pty()\r", True),
            ("quit", b"%quit\r"),
        ])
    finally:
        for name, value in saved.items():
            if value is None:
                os.environ.pop(name, None)
            else:
                os.environ[name] = value
    check("editor inherits a cooked terminal", "EDITOR READY" in plain(out["editor"]))
    check("saved multiline code uses the existing session", "(int) 42" in plain(out["value"]))
    check("temporary file is deleted", not list(temporary.iterdir()))
    check("REPL remains usable after editor exits", status == 0)
    if helpers["failures"]:
        for key, value in out.items():
            print(f"{key}: {plain(value)}")
sys.exit(bool(helpers["failures"]))
