#!/usr/bin/env python3
"""A closed output pipe (`cpp-repl | head -1`) ends the session normally, not by SIGPIPE."""
import os
import subprocess
import sys
import tempfile

exe = os.path.abspath(sys.argv[1])
with tempfile.TemporaryDirectory() as work:
    env = dict(os.environ, HOME=work)
    lines = "".join("%d+%d\n" % (i, i) for i in range(200)) + "%quit\n"
    reader = subprocess.Popen([exe], cwd=work, env=env, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    reader.stdin.write(lines.encode())
    reader.stdin.close()
    reader.stdout.readline()   # the banner
    reader.stdout.close()      # the consumer goes away
    code = reader.wait(timeout=120)
    if code < 0:
        sys.exit("cpp-repl was killed by signal %d" % -code)
print("ok")
