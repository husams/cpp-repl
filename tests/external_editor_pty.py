#!/usr/bin/env python3
"""Verify %edit inherits a usable terminal, returns to the REPL and keeps a named file."""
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
if path.name == "kept.cpp":
    assert not path.exists() or "kept_pty" in path.read_text()
    code = "int kept_again = kept_pty() + 1;\\n" if path.exists() else "int kept_pty() {\\n  return prior_pty + 3;\\n}\\n"
else:
    assert path.suffix == ".cpp" and path.read_text() == ""
    code = "int edited_pty() {\\n  return prior_pty + 2;\\n}\\n"
print("EDITOR READY", flush=True)
assert input() == "save"
path.write_text(code)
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
            ("named", b"%edit kept.cpp\r"),
            ("named save", b"save\r", True),
            ("named value", b"kept_pty()\r", True),
            ("again", b"%edit kept.cpp\r"),
            ("again save", b"save\r", True),
            ("again value", b"kept_again\r", True),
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
    check("a named file is opened in the editor", "EDITOR READY" in plain(out["named"]))
    check("a new named file runs in the session", "(int) 43" in plain(out["named value"]))
    check("an existing named file is edited and run", "(int) 44" in plain(out["again value"]))
    kept = directory / "kept.cpp"
    check("the named file is kept",
          kept.exists() and kept.read_text() == "int kept_again = kept_pty() + 1;\n")
    check("REPL remains usable after editor exits", status == 0)
    if helpers["failures"]:
        for key, value in out.items():
            print(f"{key}: {plain(value)}")
sys.exit(bool(helpers["failures"]))
