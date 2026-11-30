#!/usr/bin/env python3
"""%edit input is recorded in the session, is restored after a crash, and is refused by --json."""
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

helpers = runpy.run_path(str(Path(__file__).with_name("pty_smoke.py")))
session, plain, check = (helpers[key] for key in ("session", "plain", "check"))
binary = os.path.abspath(sys.argv[1])
CRASH = 'extern "C" int getpid(); extern "C" int kill(int, int); kill(getpid(), 9);'

with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    editor = root / "editor.sh"
    editor.write_text("#!/bin/sh\nprintf 'int from_editor = 41;\\nint from_editor_next() { return from_editor + 1; }\\n' > \"$1\"\n")
    editor.chmod(0o755)
    os.environ["EDITOR"] = str(editor)
    work = root / "work"
    work.mkdir()

    out, status = session(binary, str(work), [
        ("edit", b"%edit\r", True),
        ("value", b"from_editor_next()\r", True),
        ("history", b"%history\r", True),
        ("save", b"%save saved.repl\r", True),
        ("crash", (CRASH + "\r").encode()),
    ])
    check("the edited input runs", "(int) 42" in plain(out["value"]))
    check("%history lists the edited input", "int from_editor = 41;" in plain(out["history"]))
    check("%save writes it", "int from_editor = 41;" in (work / "saved.repl").read_text())

    out, status = session(binary, str(work), [
        ("restored", b"%restore-session\r", True),
        ("value", b"from_editor_next()\r", True),
        ("quit", b"%quit\r"),
    ])
    check("a crashed session is restored with the edited input", "(int) 42" in plain(out["value"]))

    environment = dict(os.environ, HOME=str(root))
    result = subprocess.run([binary, "--json", "-e", "%edit"], env=environment, cwd=work,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
    text = result.stdout.decode("utf8", "replace")
    check("--json refuses %edit", "not available with --json" in text and '"ok":false' in text)
    check("--json did not run the editor's text", "from_editor" not in text)

sys.exit(bool(helpers["failures"]))
