#!/usr/bin/env python3
"""Terminal regression for syntax colours, themes, auto-indent and bracket matching.

Colours are asserted on the raw escape sequences replxx writes, so the checks hold
for what a terminal would actually receive.
"""
import os
import pty
import re
import select
import signal
import sys
import tempfile
import time

PROMPT = re.compile(rb"cpp-repl(?:\x1b\[[0-9;]*m)?> ")
ANY_SGR = re.compile(rb"\x1b\[([0-9;]*)m")
failures = []


def check(label, ok):
    print(("PASS " if ok else "FAIL ") + label)
    if not ok:
        failures.append(label)


def plain(raw):
    text = re.sub(rb"\x1b\[[0-9;?]*[A-Za-z]", b"", raw).decode("utf8", "replace")
    return text.replace("\r\n", "\n")


def colour_parameters(raw):
    """SGR parameters that select a foreground colour: 30-37, 38, 90-97."""
    found = []
    for match in ANY_SGR.finditer(raw):
        for part in match.group(1).split(b";"):
            if part.isdigit() and (30 <= int(part) <= 37 or int(part) == 38 or 90 <= int(part) <= 97):
                found.append(match.group(0))
    return found


def session(binary, cwd, steps, env=None, args=()):
    """Like pty_smoke.session, but with extra environment and a prompt that may be
    plain. A float step sleeps (and keeps collecting output)."""
    pid, fd = pty.fork()
    if pid == 0:
        os.chdir(cwd)
        os.environ["TERM"] = "xterm-256color"
        os.environ["HOME"] = cwd
        os.environ.pop("NO_COLOR", None)
        for key, value in (env or {}).items():
            os.environ[key] = value
        os.execv(binary, [binary, *args])

    def read(wait=False, timeout=30.0, quiet=0.3):
        out = b""
        deadline = time.time() + timeout
        if not wait:
            time.sleep(0.4)
        while time.time() < deadline:
            if not select.select([fd], [], [], quiet)[0]:
                if not wait or PROMPT.search(out[-60:]):
                    break
                continue
            try:
                data = os.read(fd, 65536)
            except OSError:
                break
            if not data:
                break
            out += data
        return out

    outputs = {"start": read(wait=True)}
    for name, keys, *wait in steps:
        if isinstance(keys, float):
            time.sleep(keys)
            outputs[name] = read(wait=False, quiet=0.2)
            continue
        os.write(fd, keys)
        outputs[name] = read(wait=bool(wait and wait[0]))
    time.sleep(0.4)
    done, status = os.waitpid(pid, os.WNOHANG)
    if done == 0:
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
        status = -1
    return outputs, status


binary = os.path.abspath(sys.argv[1])
LEFT = b"\x1b[D"
UP = b"\x1b[A"
CTRL_C = b"\x03"

with tempfile.TemporaryDirectory() as cwd:
    # --- dark theme: keywords, attributes and preprocessor lines ----------------
    out, status = session(binary, cwd, [
        ("keywords", b"concept requires co_await"),
        ("cancel_keywords", CTRL_C, True),
        ("attribute", b"[[nodiscard]] int f();"),
        ("cancel_attribute", CTRL_C, True),
        ("include", b"#include <vector>"),
        ("cancel_include", CTRL_C, True),
        ("define", b"#define SQ(x) 12"),
        ("cancel_define", CTRL_C, True),
        ("literals", b"auto t = \"a\"s + 1'000;"),
        ("cancel_literals", CTRL_C, True),
        ("quit", b"%quit\r"),
    ], args=["-std=c++20"])
    check("C++20 keywords are keywords in a C++20 session",
          all(b"\x1b[0;22;35m" + word in out["keywords"] for word in (b"concept", b"requires", b"co_await")))
    check("attribute names have their own colour inside [[ ]]",
          b"\x1b[0;22;35mnodiscard" in out["attribute"])
    check("the include directive and its path are coloured separately",
          b"\x1b[0;22;33m#include" in out["include"] and b"\x1b[0;22;32m<vector>" in out["include"])
    check("a macro name is coloured apart from the directive and the body",
          b"\x1b[0;22;33m#define" in out["define"] and b"\x1b[0;93mSQ" in out["define"] and
          b"\x1b[0;22;36m12" in out["define"])
    check("a user-defined string suffix stays inside the literal and digit separators in the number",
          b'\x1b[0;22;32m"a"s' in out["literals"] and b"\x1b[0;22;36m1'000" in out["literals"])
    check("the session exits normally", status == 0)

    out, status = session(binary, cwd, [
        ("keywords", b"concept consteval"),
        ("idle", 1.0),
        ("cancel", CTRL_C, True),
        ("quit", b"%quit\r"),
    ])
    check("C++20 words are not keywords in a C++17 session",
          b"\x1b[0;22;35mconcept" not in out["keywords"] + out["idle"] and
          b"\x1b[0;22;35mconsteval" not in out["keywords"] + out["idle"])

with tempfile.TemporaryDirectory() as cwd:
    # --- themes ----------------------------------------------------------------
    out, status = session(binary, cwd, [
        ("define", b"int theme_value = 5; int theme_add(int a, int b) { return a + b; }\r", True),
        ("query", b"$theme\r", True),
        ("info_dark", b"%info theme_value\r", True),
        ("to_light", b"%set theme = light\r", True),
        ("light_query", b"$theme\r", True),
        ("light_code", b"int x = 1; // note"),
        ("cancel_light", CTRL_C, True),
        ("info_light", b"%info theme_value\r", True),
        ("to_none", b"%set theme = none\r"),
        ("none_code", b'int y = (2); "s\\n" // note [[nodiscard]]'),
        ("cancel_none", CTRL_C),
        ("none_info", b"%info theme_value\r"),
        ("none_hint", b"theme_add("),
        ("cancel_hint", CTRL_C),
        ("bad_theme", b"%set theme = solarized\r"),
        ("complete_set", b"%set the\t"),
        ("complete_value", b" = l\t"),
        ("cancel_complete", CTRL_C),
        ("back_to_dark", b"%set theme = dark\r"),
        ("dark_code", b"int z = 3;"),
        ("cancel_dark", CTRL_C),
        ("quit", b"%quit\r"),
    ])
    check("the default theme is dark and its prompt is green",
          "theme = dark" in plain(out["query"]) and b"\x1b[1;32mcpp-repl" in out["start"])
    check("dark inspection output keeps the historical colours", b"\x1b[36m  Kind" in out["info_dark"])
    check("%set theme = light switches the prompt", b"\x1b[1;38;5;22mcpp-repl" in out["to_light"])
    check("$theme reports the active theme", "theme = light" in plain(out["light_query"]))
    check("light keywords use a fixed 256-colour entry",
          b"\x1b[0;38;5;24mint" in out["light_code"] and b"\x1b[0;38;5;240m// note" in out["light_code"])
    check("light theme does not emit the dark theme's colours in the editor",
          b"\x1b[0;96m" not in out["light_code"] and b"\x1b[0;22;37m" not in out["light_code"])
    check("light inspection output uses the light colours",
          b"\x1b[38;5;24m  Kind" in out["info_light"] and b"\x1b[37m" not in out["info_light"])
    check("%set theme = none leaves a plain prompt", b"cpp-repl> " in out["to_none"] and
          not colour_parameters(out["to_none"].split(b"theme = none", 1)[-1]))
    check("none: editor text has no colour escapes", not colour_parameters(out["none_code"]))
    check("none: inspection output has no colour escapes", not colour_parameters(out["none_info"]))
    check("none: hints stay visible as dim text without colour",
          "theme_add(" in plain(out["none_hint"]) and "a:" in plain(out["none_hint"]) and
          b"\x1b[0;2m" in out["none_hint"] and not colour_parameters(out["none_hint"]))
    check("an unknown theme is rejected with the choices",
          "expected dark, light or none" in plain(out["bad_theme"]))
    check("%set completes option names and values",
          "%set theme" in plain(out["complete_set"]) and "%set theme = light" in plain(out["complete_value"]))
    check("%set theme = dark restores the colours",
          b"\x1b[0;96mint" in out["dark_code"] and b"\x1b[1;32mcpp-repl" in out["back_to_dark"])
    check("theme sessions exit normally", status == 0)

# NO_COLOR is honoured from the start and an explicit %set overrides it.
with tempfile.TemporaryDirectory() as cwd:
    out, status = session(binary, cwd, [
        ("query", b"$theme\r"),
        ("code", b"int w = (1); // c"),
        ("cancel", CTRL_C),
        ("diagnostic", b"int = ;\r"),
        ("override", b"%set theme = dark\r"),
        ("colored", b"int v;"),
        ("cancel2", CTRL_C),
        ("quit", b"%quit\r"),
    ], env={"NO_COLOR": "1"})
    check("NO_COLOR gives a plain prompt", b"cpp-repl> " in out["start"] and not colour_parameters(out["start"]))
    check("NO_COLOR selects the none theme", "theme = none" in plain(out["query"]))
    check("NO_COLOR leaves editor text uncoloured", not colour_parameters(out["code"]))
    check("NO_COLOR also silences compiler diagnostics",
          "error" in plain(out["diagnostic"]) and not colour_parameters(out["diagnostic"]))
    check("an explicit theme overrides NO_COLOR", b"\x1b[0;96mint" in out["colored"])

with tempfile.TemporaryDirectory() as cwd:
    out, status = session(binary, cwd, [("diagnostic", b"int = ;\r", True), ("quit", b"%quit\r")])
    check("without NO_COLOR compiler diagnostics are coloured", bool(colour_parameters(out["diagnostic"])))

# An empty NO_COLOR does not count (no-color.org: present and not empty).
with tempfile.TemporaryDirectory() as cwd:
    out, status = session(binary, cwd, [("query", b"$theme\r", True), ("quit", b"%quit\r")],
                          env={"NO_COLOR": ""})
    check("an empty NO_COLOR is ignored", "theme = dark" in plain(out["query"]))

with tempfile.TemporaryDirectory() as cwd:
    # --- matching bracket --------------------------------------------------------
    MARK = b"\x1b[0;91;4;1m"
    out, status = session(binary, cwd, [
        ("typed", b"x = (1 + [2]) * 3"),
        ("on_close", LEFT * 5),
        ("cancel", CTRL_C, True),
        ("string", b'f("(", 1)'),
        ("cancel_string", CTRL_C, True),
        ("plain_text", b"1 + 2"),
        ("cancel_plain", CTRL_C, True),
        ("to_none", b"%set theme = none\r", True),
        ("none_bracket", b"g(1)"),
        ("cancel_none", CTRL_C),
        ("quit", b"%quit\r"),
    ])
    check("the partner of the bracket under the cursor is marked", MARK + b"(" in out["on_close"] and
          MARK + b")" in out["on_close"])
    check("a bracket inside a string is not paired with real ones",
          b"f" + MARK + b"(" in out["string"] and b'"' + MARK + b"(" not in out["string"])
    check("text without brackets is unmarked", MARK not in out["plain_text"])
    check("without colour the pair is underlined and bold", b"\x1b[0;4;1m(" in out["none_bracket"] and
          not colour_parameters(out["none_bracket"]))

with tempfile.TemporaryDirectory() as cwd:
    # --- auto-indent -------------------------------------------------------------
    out, status = session(binary, cwd, [
        ("open", b"int indented() {"),
        ("enter1", b"\r"),
        ("if", b"if (1) {"),
        ("enter2", b"\r"),
        ("body", b"return 5;"),
        ("enter3", b"\r"),
        ("close_if", b"}"),
        ("enter4", b"\r"),
        ("last", b"return 6;"),
        ("close", b"}"),
        ("submit", b"\r", True),
        ("recall", UP),
        ("cancel_recall", CTRL_C, True),
        ("call", b"indented()\r", True),
        ("pasted", b"int pasted() {\r  int a = 1;\r  if (a) {\r    return a;\r  }\r  return 0;\r}\r", True),
        ("recall_pasted", UP),
        ("cancel_pasted", CTRL_C, True),
        ("call_pasted", b"pasted()\r", True),
        ("call_open", b"indented(\r", True),
        ("command_open", b"%define blk cpp`(1 +"),
        ("command_enter", b"\r"),
        ("command_line", b"2"),
        ("cancel_command", CTRL_C, True),
        ("raw_open", b'auto raw = R"(one'),
        ("raw_enter", b"\r"),
        ("raw_line", b"two"),
        ("cancel_raw", CTRL_C, True),
        ("quit", b"%quit\r"),
    ])
    pad = " " * 10  # replxx indents continuation lines by the prompt width
    recalled = plain(out["recall"])
    check("Enter inside blocks indents by bracket depth and a typed } lines up",
          "int indented() {\n" + pad + "  if (1) {\n" + pad + "    return 5;\n" + pad + "  }\n" +
          pad + "  return 6;\n" + pad + "}" in recalled)
    check("the indented function compiles and runs", "(int) 5" in plain(out["call"]))
    check("Enter on 'name(' still submits the call", "(int) 5" in plain(out["call_open"]))
    pasted = plain(out["recall_pasted"])
    check("pasted lines keep their own indentation (not indented twice)",
          "int pasted() {\n" + pad + "  int a = 1;\n" + pad + "  if (a) {\n" + pad + "    return a;\n" +
          pad + "  }\n" + pad + "  return 0;\n" + pad + "}" in pasted)
    check("the pasted function compiles and runs", "(int) 1" in plain(out["call_pasted"]))
    check("a command's code block is not indented",
          "\n" + pad + "2" in plain(out["command_line"]) and "\n" + pad + "  2" not in plain(out["command_line"]))
    check("text inside a raw string literal is not indented",
          "\n" + pad + "two" in plain(out["raw_line"]) and "\n" + pad + "  two" not in plain(out["raw_line"]))
    check("indentation sessions exit normally", status == 0)

with tempfile.TemporaryDirectory() as cwd:
    # --- hint_delay ---------------------------------------------------------------
    out, status = session(binary, cwd, [
        ("define", b"int delay_probe(int a) { return a; }\r", True),
        ("default", b"$hint_delay\r", True),
        ("fast", b"delay_probe(1)"),
        ("cancel_fast", CTRL_C, True),
        ("slow", b"%set hint_delay = 2500\r", True),
        ("slow_query", b"$hint_delay\r", True),
        ("slow_typed", b"delay_probe(1)"),
        ("slow_wait", 3.5),
        ("cancel_slow", CTRL_C, True),
        ("bad", b"%set hint_delay = soon\r", True),
        ("too_big", b"%set hint_delay = 100000\r", True),
        ("zero", b"%set hint_delay = 0\r", True),
        ("quit", b"%quit\r"),
    ])
    check("hint_delay defaults to 160", "hint_delay = 160" in plain(out["default"]))
    check("semantic colours arrive within the default delay", b"\x1b[0;92mdelay_probe" in out["fast"])
    check("hint_delay is queryable after %set", "hint_delay = 2500" in plain(out["slow_query"]))
    check("a long hint_delay defers semantic colours", b"\x1b[0;92mdelay_probe" not in out["slow_typed"])
    check("semantic colours still arrive after the long delay", b"\x1b[0;92mdelay_probe" in out["slow_wait"])
    check("hint_delay rejects words and out-of-range values",
          "expected a delay in milliseconds" in plain(out["bad"]) and
          "expected a delay in milliseconds" in plain(out["too_big"]) and
          "hint_delay = 0" in plain(out["zero"]))
    check("hint_delay sessions exit normally", status == 0)

if failures:
    sys.exit(1)
