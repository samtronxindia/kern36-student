#!/usr/bin/env python3
"""End-to-end check with the USERLAND init/shell: boot BUILD_DIR (image built with
init=/bin/sh or the real init), type commands over serial and the PS/2 keyboard, and look
at what comes back. usage: e2e_shell.py BUILD_DIR"""
import re, sys, time
sys.path.insert(0, __import__("os").path.dirname(__file__))
from qemu_drive import Qemu

PROMPT = r"[#$] $"
strip = lambda s: re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", s)
results = []

def check(ok, name, detail=""):
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else "  " + repr(detail[-400:])))

def run(q, cmd, timeout=30):
    q.send(cmd, delay=0.005)
    time.sleep(0.2)
    q.skip()
    q.send("\r")
    out = q.expect(PROMPT, timeout, regex=True)
    return strip(out)

q = Qemu(sys.argv[1], log=sys.argv[1] + "/e2e.log")
try:
    q.expect(PROMPT, 120, regex=True)
    time.sleep(0.5)
    o = run(q, "ls /dev")
    check("null" in o and "console" in o, "ls /dev", o)
    o = run(q, "echo hello pipes | cat")
    check("hello pipes" in o, "echo | cat", o)
    o = run(q, "t_echo abc def | t_upper")
    check("ABC DEF" in o, "t_echo | t_upper (two exec'd programs, one pipe)", o)
    o = run(q, "t_upper < /docs/numbers.txt > /tmp/up.txt; cat /tmp/up.txt | t_upper | cat")
    check(len(o.splitlines()) >= 3, "redirection + three-stage pipeline", o)
    # cat reading the terminal in canonical mode, then Ctrl+C kills cat, not the shell
    q.send("cat\r")
    time.sleep(0.8)
    q.skip()
    q.send("typed line\r")
    o = strip(q.expect("typed line\r\ntyped line", 10))
    check(True, "cat echoes a canonical line back")
    time.sleep(0.3)
    q.send("\x03")
    o = strip(q.expect(PROMPT, 10, regex=True))
    check(True, "Ctrl+C ends cat and the shell survives")
    o = run(q, "echo still here")
    check("still here" in o, "shell alive after Ctrl+C", o)
    q.send("cat\r")
    time.sleep(0.8)
    q.send("\x04")
    o = strip(q.expect(PROMPT, 10, regex=True))
    check(True, "Ctrl+D gives cat end-of-file")
    o = run(q, "stat /dev/null")
    check("character" in o.lower() or "1,3" in o.replace(" ", "") or "char" in o.lower(), "stat /dev/null", o)
    q.send("\x1b[A")   # history: previous command
    time.sleep(0.3)
    q.skip()
    q.send("\r")
    o = strip(q.expect(PROMPT, 10, regex=True))
    check("null" in o, "Up arrow recalls the previous command", o)
    # the PS/2 keyboard path
    q.skip()
    q.type_keys("echo kbd\n")
    o = strip(q.expect(PROMPT, 15, regex=True))
    check("kbd" in o, "command typed on the PS/2 keyboard", o)
    q.type_keys("cat\n")
    time.sleep(0.8)
    q.sendkey("ctrl-c")
    o = strip(q.expect(PROMPT, 10, regex=True))
    check(True, "Ctrl+C from the keyboard")
    # a full-screen editor in raw mode, typed on the keyboard (Enter must arrive as CR)
    q.skip()
    q.type_keys("kilo /tmp/k.txt\n"); time.sleep(1.5)
    q.type_keys("Hello from kilo"); q.sendkey("ret"); q.type_keys("second line")
    q.sendkey("up"); q.sendkey("end"); q.type_keys("!")
    time.sleep(0.5)
    q.monitor("screendump " + sys.argv[1] + "/kilo.ppm")
    q.sendkey("ctrl-s"); time.sleep(0.5); q.sendkey("ctrl-q"); time.sleep(1)
    q.expect(PROMPT, 15, regex=True)
    o = run(q, "cat /tmp/k.txt")
    check("Hello from kilo!\r\nsecond line" in o, "kilo: raw-mode editing with arrows, save, quit", o)
except Exception as e:
    check(False, "driver", str(e))
finally:
    q.quit()
print(f"e2e shell: {sum(results)} PASS, {len(results) - sum(results)} FAIL")
