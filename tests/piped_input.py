#!/usr/bin/env python3
"""Piped stdin continues incomplete C++ on the next line, and an input that ends
inside an open `{` is refused or rejected instead of hanging the parser."""
import json
import os
import subprocess
import sys
import tempfile

exe = os.path.abspath(sys.argv[1])
failures = []


def check(label, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + label)
    if not condition:
        failures.append(label)
        if detail:
            print(detail)


def run(work, label, args, stdin, limit=120):
    """Runs one session; a hang fails the whole test with the name of the case."""
    environment = dict(os.environ, HOME=work)
    try:
        result = subprocess.run([exe, "--no-startup"] + args, cwd=work, env=environment,
                                input=stdin.encode(), stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, timeout=limit)
    except subprocess.TimeoutExpired:
        sys.exit("FAIL %s: cpp-repl did not exit within %d seconds (hung)" % (label, limit))
    return result.returncode, result.stdout.decode("utf8", "replace"), \
        result.stderr.decode("utf8", "replace")


with tempfile.TemporaryDirectory() as work:
    function = "int twice(int v) {\n  return v * 2;\n}\ntwice(3)\n"
    status, out, err = run(work, "multi-line definition", [], function)
    check("a definition spread over lines runs", status == 0 and "(int) 6" in out, out + err)

    status, out, err = run(work, "blank line in a block", [],
                           "int twice(int v) {\n\n  return v * 2;\n}\ntwice(3)\n")
    check("a blank line inside an open block does not end the input",
          status == 0 and "(int) 6" in out, out + err)

    status, out, err = run(work, "one-line inputs", [], "int a = 1;\na + 1\n")
    check("one-line inputs still run one per line", status == 0 and "(int) 2" in out, out + err)

    status, out, err = run(work, "blank line between inputs", [], "int a = 1;\n\n\na + 1\n")
    check("blank lines between inputs are skipped", status == 0 and "(int) 2" in out, out + err)

    # Unfinished C++ at the end of the pipe is not run: an unclosed `(` of a
    # macro call would hang the preprocessor, where nothing else can see it.
    status, out, err = run(work, "open block at end of input", [], "int a = 1;\nvoid f() {\n")
    check("input that ends inside an open block is refused, not hung",
          "incomplete C++ input starting at line 2: void f() {" in err, out + err)

    status, out, err = run(work, "unclosed macro call", [], "#define M(x) x\nM(\n")
    check("an unclosed macro call at the end of input is refused, not hung",
          "incomplete C++ input" in err, out + err)

    with open(os.path.join(work, "open.cpp"), "w") as handle:
        handle.write("namespace n {\n")
    status, out, err = run(work, "%add of an unclosed file", [], "%add open.cpp\n40 + 2\n")
    check("%add of a file that ends inside a brace fails and the session goes on",
          "(int) 42" in out and "expected '}'" in out + err, out + err)

    def records(text):
        return [json.loads(line) for line in text.splitlines() if line.startswith("{")]

    status, out, err = run(work, "--json unfinished -e", ["--json", "-e", "int f() {", "-e", "40 + 2"], "")
    found = records(out)
    check("--json refuses an unfinished -e input and runs the next one",
          len(found) == 2 and found[0].get("ok") is False
          and "incomplete input" in found[0].get("stderr", "")
          and "(int) 42" in found[1].get("stdout", ""), out + err)

    status, out, err = run(work, "--json operator at the end",
                           ["--json", "-e",
                            "struct S { S operator+(const S&) const { return *this; } };",
                            "-e", "&S::operator+"], "")
    found = records(out)
    check("--json runs a valid input that ends in an operator token",
          len(found) == 2 and all(record.get("ok") is True for record in found), out + err)

    status, out, err = run(work, "--json open block through a macro",
                           ["--json", "-e", "#define OPEN_NS namespace n {", "-e", "OPEN_NS",
                            "-e", "40 + 2"], "")
    found = records(out)
    check("the parser guard rejects a block opened by a macro and the session goes on",
          len(found) == 3 and found[0].get("ok") is True and found[1].get("ok") is False
          and "expected '}'" in found[1].get("stderr", "")
          and "(int) 42" in found[2].get("stdout", ""), out + err)

    status, out, err = run(work, "%try open block", [], "%try for (;;) {\n", limit=45)
    check("%try of an unclosed loop continues to the end of input and returns",
          status == 0, out + err)

if failures:
    sys.exit("%d check(s) failed" % len(failures))
print("ok")
