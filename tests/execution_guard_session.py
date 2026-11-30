#!/usr/bin/env python3
"""Piped sessions that fault, crash the compiler layer or exit in unusual ways.

Usage: execution_guard_session.py <path-to-cpp-repl>
Each scenario is a fresh process; every one must end with a normal prompt-level
result after the fault, and none may die from a signal.
"""
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

binary = os.path.abspath(sys.argv[1])
failures = []
# Piped sessions neither read nor write the history, so checks that need it use a terminal.
terminal_session = runpy.run_path(str(Path(__file__).with_name("pty_smoke.py")))["session"]


def check(label, ok, detail=""):
    print(("PASS " if ok else "FAIL ") + label)
    if not ok:
        failures.append(label)
        if detail:
            print(detail)


def session(text, files=None, timeout=240, memory_limit=None):
    """Runs one piped session in a scratch directory; returns (output, status, history)."""
    with tempfile.TemporaryDirectory() as cwd:
        for name, content in (files or {}).items():
            with open(os.path.join(cwd, name), "w") as handle:
                handle.write(content)
        environment = dict(os.environ, HOME=cwd)
        limit = None
        if memory_limit:
            import resource

            def limit():
                resource.setrlimit(resource.RLIMIT_AS, (memory_limit, memory_limit))
        result = subprocess.run([binary], input=text, cwd=cwd, env=environment, timeout=timeout,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                universal_newlines=True, preexec_fn=limit)
        history = ""
        path = os.path.join(cwd, ".replxx_history")
        if os.path.exists(path):
            with open(path) as handle:
                history = handle.read()
        return result.stdout, result.returncode, history


# 1. Every fault of executed code, one after another in one session.
out, status, _ = session("""\
int keep = 1;
int* p = nullptr;
*p = 1;
keep + 1
#include <stdexcept>
throw std::runtime_error("boom");
keep + 2
#include <vector>
std::vector<int> v;
v.at(3)
v.resize(1ull << 60);
#include <cstdlib>
abort();
int z = 0;
int q = 10 / z;
int f(int n) { return f(n + 1) + 1; }
f(0)
__builtin_trap();
struct B { B() { throw 1; } };
B b;
keep + 3
""")
check("session survives every fault and ends normally", status == 0, out[-1500:])
check("null dereference names the signal",
      "error: execution stopped by signal 11 (Segmentation fault) at address 0x0" in out, out)
check("fault message warns that state may be inconsistent",
      "destructors were skipped, so session state may be inconsistent" in out)
check("exception becomes an error", "error: uncaught exception: boom" in out)
check("library exception text is kept", "vector::_M_range_check" in out)
check("bad_alloc is reported", "uncaught exception: std::bad_alloc" in out)
check("abort is recovered", "signal 6 (Aborted)" in out)
check("division by zero is recovered", "signal 8 (Floating point exception)" in out)
check("stack overflow is recovered", out.count("signal 11 (Segmentation fault)") >= 2)
check("illegal instruction is recovered", "signal 4 (Illegal instruction)" in out)
check("non-standard exception names its type", "uncaught exception of type 'int'" in out)
check("normal inputs before and after faults work",
      "(int) 2" in out and "(int) 3" in out and "(int) 4" in out)

# 2. A trailing control statement without ';'.
out, status, _ = session("""\
int value = 1;
int keep = 1;
if (value) value
keep + 1
while (keep > 100) keep
for (int i = 0; i < 2; ++i) (void)value
if (value) keep = 5 // trailing comment
keep + 1
if (!value) keep = 7; else keep = 9
keep + 1
do keep++; while (keep < 12)
keep
if (value) { keep = 20; }
keep
""")
check("trailing control statements run", status == 0 and "(int) 2" in out and "(int) 6" in out, out[-800:])
check("else branch and do-while without ';' work", "(int) 10" in out and "(int) 12" in out, out[-800:])
check("braces body is left alone", "(int) 20" in out)
check("no compiler crash for control statements", "compiler crashed" not in out, out[-800:])

# 3. Process exit paths.
out, status, _ = session("#include <cstdlib>\nint keep = 1;\nexit(3);\nkeep\n")
check("exit(3) in user code ends the session with that status", status == 3, out)
with tempfile.TemporaryDirectory() as terminal_cwd:
    _, terminal_status = terminal_session(binary, terminal_cwd, [
        ("include", b"#include <cstdlib>\r", True), ("exit", b"exit(3);\r")])
    saved = Path(terminal_cwd) / ".local/state/cpp-repl/history"
    history = saved.read_text() if saved.exists() else ""
    check("exit(3) in a terminal session ends it with status 3",
          os.WIFEXITED(terminal_status) and os.WEXITSTATUS(terminal_status) == 3)
    check("exit(3) saves the history and closes the journal",
          "exit(3);" in history and not list(Path(terminal_cwd).glob(".local/state/cpp-repl/sessions/*/*.journal")),
          history)

out, status, _ = session("#include <thread>\nstd::thread t([] {});\n1+1\n")
check("unjoined thread at exit does not abort the process", status == 0, out)
check("unjoined thread at exit is reported", "while destroying the session" in out, out)
with tempfile.TemporaryDirectory() as terminal_cwd:
    terminal_session(binary, terminal_cwd, [
        ("include", b"#include <thread>\r", True), ("thread", b"std::thread t([] {});\r", True),
        ("quit", b"%quit\r")])
    saved = Path(terminal_cwd) / ".local/state/cpp-repl/history"
    check("history is saved before teardown",
          saved.exists() and "std::thread t" in saved.read_text())

out, status, _ = session("struct D { ~D() { *(volatile int*)0 = 1; } };\nD d;\n1+1\n%quit\n")
check("destructor fault at %quit is reported", status == 0 and "while destroying the session" in out, out)

out, status, _ = session("""\
thread_local int t = 7;
t = 9;
t
#include <cstdio>
struct T { ~T() { std::puts("T dtor"); } };
thread_local T tt;
&tt != nullptr
""")
check("thread_local works across inputs", "(int) 9" in out, out)
check("thread_local destructors run before teardown", status == 0 and "T dtor" in out, out)

# 4. Compiler-layer crash and nesting.
nested = "f(" * 3000 + "1" + ")" * 3000
out, status, _ = session("int f(int x) { return x; }\n" + nested + "\n1+1\n")
check("deeply nested input is rejected with a message",
      "levels deep" in out and "(int) 2" in out and status == 0, out[-600:])

out, status, _ = session("""\
template <class T> struct S { typename T::type y; };
S<int> s;
1+1
S<int> t;
2+2
struct Q { using type = int; };
S<Q> ok;
ok.y = 3;
ok.y
""")
check("template crash leaves a usable session that exits cleanly", status == 0 and "(int) 4" in out, out[-900:])
check("degraded notice appears at most once", out.count("the session is degraded") <= 1, out[-900:])

# 5. Invalid inline assembly.
out, status, _ = session("""\
int keep = 1;
void bad() { __asm__("bogus_instruction %eax"); }
keep + 1
void good() { __asm__("nop"); }
good();
keep + 2
""")
check("invalid inline assembly is an error, not an exit",
      status == 0 and "invalid instruction mnemonic" in out and "(int) 2" in out and "(int) 3" in out,
      out[-800:])

# 6. Messages.
out, status, _ = session("""\
char big[1ull << 40];
big[0] = 1;
1+1
""")
check("failed definition is not reported as undefined", "cannot use big" in out, out)
check("internal version names do not leak", "__cpp_repl_version" not in out, out)
check("misleading hint is gone", "%generate-defines" not in out, out)

# 7. return in top-level statements.
out, status, _ = session("int keep = 1;\nfor (;;) { return; }\n{ keep = 2; return; }\nkeep\n", timeout=60)
check("return in a top-level loop is rejected instead of looping",
      status == 0 and out.count("has no effect in a top-level statement") == 2 and "(int) 1" in out, out)

# 8. Commands, hooks, scripts and added files that run user code.
files = {
    "faults.repl": "int s1 = 1;\nint* sp = nullptr;\n*sp = 3;\nint s2 = 2;\n",
    "throwing.cpp": ('#include <stdexcept>\nstruct Boom { Boom() { throw std::runtime_error("static init boom"); } };\n'
                     "static Boom boom;\nint added() { return 5; }\n"),
}
out, status, _ = session("""\
%source faults.repl
s1
%add throwing.cpp
int f(int x) { return x + 1; }
#include <stdexcept>
%mock int f(int x) cpp`throw std::runtime_error("mock boom"); return 0;`
f(1)
%restore
f(1)
""", files)
check("fault inside %source stops the script and keeps the session",
      "signal 11" in out and "faults.repl:3: C++ input failed" in out and "(int) 1" in out, out)
check("static initializer exception in %add is reported", "static init boom" in out, out)
check("mock body exception is reported", "uncaught exception: mock boom" in out, out)
check("hooks and commands still work after faults", status == 0 and "(int) 2" in out, out)

# 8b. %try runs in a forked child.
out, status, _ = session("""\
int keep = 1;
%try keep = 99; keep
%try *(volatile int*)0 = 1;
keep
%try int scratch = 5; scratch * 2
scratch
""")
check("%try shows the child's result", "(int) 99" in out and "(int) 10" in out, out)
check("%try crash is reported and leaves the session alone",
      "signal 11" in out and "the child exited with status 1" in out and status == 0, out)
check("%try side effects stay in the child",
      "(int) 1" in out and "use of undeclared identifier 'scratch'" in out, out)

# 9. An unexpected exception from cpp-repl's own code does not end the session
# (an 80 MB line makes the lexer run out of address space).
if sys.platform.startswith("linux"):
    out, status, _ = session("int keep = 1;\n" + "1+" * 40000000 + "1\nkeep + 1\n",
                                   memory_limit=3000000000, timeout=300)
    check("std::bad_alloc in cpp-repl's own code is reported and the session continues",
          status == 0 and "internal error while handling input: std::bad_alloc" in out and "(int) 2" in out,
          out[-400:])

sys.exit(bool(failures))
