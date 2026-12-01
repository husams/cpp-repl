#!/usr/bin/env python3
"""Cursor placement on continuation lines and lambda arguments in the real editor.

The terminal is a fixed 80x24 pseudo-terminal. Everything the editor writes is
replayed through a small screen model, so the checks look at where the cursor
really ends up rather than at one particular escape sequence.
"""
import fcntl
import os
from pathlib import Path
import pty
import re
import runpy
import select
import signal
import struct
import sys
import tempfile
import termios
import time

helpers = runpy.run_path(str(Path(__file__).with_name("pty_smoke.py")))
plain, check, PROMPT = (helpers[key] for key in ("plain", "check", "PROMPT"))
binary = os.path.abspath(sys.argv[1])

ROWS, COLUMNS = 24, 80
PROMPT_WIDTH = len("cpp-repl> ")
INDENT = 2
CSI = re.compile(r"\x1b\[([0-9;?<=>]*)([ -/]*)([@-~])")


class Screen:
    """Cursor, wrapping and scrolling of an xterm-like terminal."""

    def __init__(self, data):
        self.rows = [[" "] * COLUMNS for _ in range(ROWS)]
        self.row = 0
        self.col = 0
        self.wrap_pending = False
        self.feed(data.decode("utf8", "replace"))

    def feed(self, text):
        i = 0
        while i < len(text):
            ch = text[i]
            if ch == "\x1b":
                match = CSI.match(text, i)
                if match:
                    self.csi(match.group(1), match.group(3))
                    i = match.end()
                else:
                    i += 2
                continue
            i += 1
            if ch == "\r":
                self.col = 0
                self.wrap_pending = False
            elif ch == "\n":
                self.line_feed()
            elif ch == "\b":
                self.col = max(self.col - 1, 0)
                self.wrap_pending = False
            elif ch == "\t":
                self.col = min((self.col // 8 + 1) * 8, COLUMNS - 1)
            elif ch >= " ":
                self.put(ch)

    def line_feed(self):
        if self.row == ROWS - 1:
            self.rows.pop(0)
            self.rows.append([" "] * COLUMNS)
        else:
            self.row += 1

    def put(self, ch):
        if self.wrap_pending:
            self.col = 0
            self.line_feed()
            self.wrap_pending = False
        self.rows[self.row][self.col] = ch
        if self.col == COLUMNS - 1:
            self.wrap_pending = True
        else:
            self.col += 1

    def csi(self, params, final):
        if params[:1] in ("?", "<", "=", ">"):
            return
        numbers = [int(p) if p else 0 for p in params.split(";")] if params else []

        def arg(index, default=1):
            return numbers[index] if index < len(numbers) and numbers[index] else default

        self.wrap_pending = False
        if final == "G":
            self.col = min(arg(0) - 1, COLUMNS - 1)
        elif final == "A":
            self.row = max(self.row - arg(0), 0)
        elif final == "B":
            self.row = min(self.row + arg(0), ROWS - 1)
        elif final == "C":
            self.col = min(self.col + arg(0), COLUMNS - 1)
        elif final == "D":
            self.col = max(self.col - arg(0), 0)
        elif final == "H" or final == "f":
            self.row = min(arg(0) - 1, ROWS - 1)
            self.col = min(arg(1) - 1, COLUMNS - 1)
        elif final == "J":
            mode = numbers[0] if numbers else 0
            if mode == 0:
                self.rows[self.row][self.col:] = [" "] * (COLUMNS - self.col)
                for row in range(self.row + 1, ROWS):
                    self.rows[row] = [" "] * COLUMNS
            elif mode in (2, 3):
                self.rows = [[" "] * COLUMNS for _ in range(ROWS)]
        elif final == "K":
            mode = numbers[0] if numbers else 0
            if mode == 0:
                self.rows[self.row][self.col:] = [" "] * (COLUMNS - self.col)
            elif mode == 1:
                self.rows[self.row][:self.col + 1] = [" "] * (self.col + 1)
            else:
                self.rows[self.row] = [" "] * COLUMNS
        # Colors (m) and every other sequence do not move the cursor.

    def text(self, row):
        return "".join(self.rows[row]).rstrip()

    def before_cursor(self):
        return "".join(self.rows[self.row][:self.col])

    def logical_line(self, marker):
        """The last screen row holding `marker`, with the rows it wraps onto."""
        rows = [row for row in range(ROWS) if marker in self.text(row)]
        if not rows:
            return ""
        first = rows[-1]
        last = max(first, self.row)
        return "".join(self.text(row) for row in range(first, last + 1))


class Terminal:
    def __init__(self, cwd):
        pid, fd = pty.fork()
        if pid == 0:
            os.chdir(cwd)
            os.environ["TERM"] = "xterm-256color"
            os.environ["HOME"] = cwd
            os.environ.pop("XDG_STATE_HOME", None)
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLUMNS, 0, 0))
            os.execv(binary, [binary])
        self.pid = pid
        self.fd = fd
        self.output = bytearray()

    def pump(self, quiet):
        """Reads until the terminal has been silent for `quiet` seconds."""
        while select.select([self.fd], [], [], quiet)[0]:
            try:
                data = os.read(self.fd, 65536)
            except OSError:
                return
            if not data:
                return
            self.output += data

    def settle(self, quiet=0.7):
        self.pump(quiet)

    def wait_for(self, predicate, timeout=30.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            self.pump(0.1)
            if predicate():
                return True
        return predicate()

    def type(self, text, delay=0.03):
        """One key at a time, as a person types: the editor inserts closers itself."""
        for byte in text.encode():
            os.write(self.fd, bytes([byte]))
            self.pump(delay)

    def key(self, keys):
        os.write(self.fd, keys)
        self.pump(0.1)

    def screen(self):
        return Screen(bytes(self.output))

    def submit(self, text, timeout=60.0):
        """Types `text`, presses Enter and waits for the next prompt."""
        mark = len(self.output)
        os.write(self.fd, text.encode() + b"\r")
        self.wait_for(lambda: PROMPT in bytes(self.output[mark:]), timeout)
        self.settle(0.6)
        return plain(bytes(self.output[mark:]))

    def cancel(self):
        self.key(b"\x03")
        self.settle(0.4)

    def clear(self):
        self.submit("%clear")

    def close(self):
        done, status = os.waitpid(self.pid, os.WNOHANG)
        if done == 0:
            os.kill(self.pid, signal.SIGKILL)
            os.waitpid(self.pid, 0)
            status = -1
        return status


def fail_report(terminal):
    screen = terminal.screen()
    print("--- screen at failure ---")
    for row in range(ROWS):
        print(f"{row:2}|{screen.text(row)}")
    print(f"cursor row={screen.row} col={screen.col}")


with tempfile.TemporaryDirectory() as cwd:
    terminal = Terminal(cwd)
    terminal.wait_for(lambda: PROMPT in bytes(terminal.output))
    terminal.settle(0.5)
    terminal.submit("int add(int a, int b) { return a + b; }")
    terminal.submit("template <typename T, typename F> T apply(T value, F func) "
                    "{ return func(value); }")

    # --- Cursor on continuation lines -------------------------------------
    terminal.clear()
    terminal.type("int g() {")
    terminal.key(b"\r")
    terminal.settle(0.7)
    screen = terminal.screen()
    indent = PROMPT_WIDTH + INDENT
    check("the cursor sits right after the auto-indent of a continuation line",
          screen.col == indent and screen.before_cursor() == " " * indent)
    terminal.type("return 1;")
    terminal.settle(0.7)
    screen = terminal.screen()
    check("typing on a continuation line keeps the cursor after the text",
          screen.before_cursor() == " " * indent + "return 1;" and
          screen.col == indent + len("return 1;"))
    terminal.cancel()

    terminal.clear()
    terminal.type("int g2() {")
    terminal.key(b"\r")
    terminal.settle(0.5)
    terminal.type("int r = add(1, 2);")
    terminal.wait_for(lambda: "a: 1" in terminal.screen().logical_line("int r = add"), 10)
    terminal.settle(0.7)
    screen = terminal.screen()
    visible = screen.text(screen.row)
    check("the continuation line shows the gray parameter labels",
          "int r = add(" in visible and "a: 1" in visible and "b: 2" in visible)
    check("the cursor sits after the visible text, labels included",
          screen.col == len(visible) and visible.endswith(";"))
    terminal.cancel()

    # --- A lambda is an argument, not a call --------------------------------
    # A declaration, because the interpreter cannot instantiate `apply` for a
    # lambda in a bare expression statement (with or without this change).
    terminal.clear()
    terminal.type("int k = apply(5, [](int x) { return x * 2; });")
    terminal.wait_for(lambda: "value: 5" in terminal.screen().logical_line("apply("), 10)
    terminal.settle(0.7)
    screen = terminal.screen()
    line = screen.logical_line("apply(")
    check("the outer arguments of apply keep their labels",
          "value: 5" in line and "func: " in line)
    check("the lambda parameter list is not labelled as a call",
          "[](int x) { return x * 2; }" in line and "[](value:" not in line)
    check("the cursor sits at the end of the labelled line",
          screen.before_cursor().rstrip() == screen.text(screen.row) and
          line.endswith(";"))
    mark = len(terminal.output)
    terminal.key(b"\r")
    submitted = terminal.wait_for(lambda: PROMPT in bytes(terminal.output[mark:]), 10)
    check("Enter on a lambda argument submits the line", submitted)
    if submitted:
        terminal.settle(0.5)
        check("Enter does not edit the lambda's parameter list",
              "[](int x, " not in plain(bytes(terminal.output[mark:])))
        check("the submitted call evaluates to the lambda's result",
              "(int) 10" in terminal.submit("k"))
    else:
        terminal.cancel()

    # --- Enter inside a lambda body starts a new line ------------------------
    terminal.clear()
    terminal.type("int h() {")
    terminal.settle(0.5)
    terminal.key(b"\r")
    terminal.settle(0.5)
    terminal.type("return apply(5, [](int x) {")
    terminal.settle(0.8)
    terminal.key(b"\r")
    terminal.settle(0.7)
    terminal.type("return x * 2;")
    terminal.settle(0.7)
    screen = terminal.screen()
    body_row = [row for row in range(ROWS) if screen.text(row).strip() == "return x * 2;"]
    check("Enter after the lambda's brace opens a new line for the body",
          bool(body_row) and "[](int x, " not in "".join(screen.text(r) for r in range(ROWS)))
    check("the cursor follows the text typed in the lambda body",
          screen.before_cursor().strip() == "return x * 2;" and
          screen.col == len(screen.text(screen.row)))
    terminal.type("}")
    terminal.type(")")
    terminal.type(";")
    terminal.settle(0.5)
    terminal.key(b"\r")
    terminal.settle(0.5)
    terminal.type("}")
    terminal.settle(0.5)
    mark = len(terminal.output)
    terminal.key(b"\r")
    terminal.wait_for(lambda: PROMPT in bytes(terminal.output[mark:]), 60)
    terminal.settle(0.6)
    defined = plain(bytes(terminal.output[mark:]))
    check("the multi-line function is accepted", "error" not in defined)
    called = terminal.submit("h()")
    check("calling the function prints the lambda's result", "(int) 10" in called)

    terminal.key(b"%quit\r")
    terminal.settle(0.8)
    status = terminal.close()
    check("session exits normally", status == 0)
    if helpers["failures"]:
        fail_report(terminal)
        print(plain(bytes(terminal.output))[-1500:])
sys.exit(bool(helpers["failures"]))
