#!/usr/bin/env python3
"""Drive t_io (PID 1) through all its phases, including the interactive terminal tests.

usage: run_io_tests.py BUILD_DIR [--no-interactive] [--persist] [--nvme]

t_io prints "@@ READY <step>" when it is blocked in read() (or poll) waiting for input;
this script types the input for that step over the serial port or with the PS/2 keyboard
(QEMU monitor sendkey) and checks the echo where that matters. t_io itself checks what
read() returned and prints PASS/FAIL. At the end this script counts every PASS/FAIL line
on the serial port (t_io's, the musl programs', and its own echo checks).
"""
import re, sys, time
sys.path.insert(0, __import__("os").path.dirname(__file__))
from qemu_drive import Qemu

SERIAL = {
    "erase": "hello\x7f\x7fp me\r",
    "kill": "garbage\x15ok\r",
    "werase": "foo bar\x17baz\r",
    "partial-eof": "abc\x04",
    "lnext": "a\x16\x03b\r",
    "twolines": "one\rtwo\r",
    "smallbuf": "abcdefgh\r",
    "eof": "\x04",
    "raw-byte": "q",
    "raw-arrow": "\x1b[A",
    "raw-cr": "\r",
    "poll": "z",
    "sigint": "\x03",
    "sigquit": "\x1c",
    "noisig": "\x03\r",
}
KEYS = {
    "erase": ["h", "e", "l", "l", "o", "backspace", "backspace", "p", "spc", "m", "e", "ret"],
    "eof": ["ctrl-d"],
    "raw-byte": ["q"],
    "raw-arrow": ["up"],
    "sigint": ["ctrl-c"],
}
ECHO = {  # step -> text that must appear (echo) between READY and the result
    "serial-erase": "hello\b \b\b \bp me\r\n",
    "keyboard-erase": "hello\b \b\b \bp me\r\n",
    "serial-kill": "garbage\b \b\b \b\b \b\b \b\b \b\b \b\b \bok",
    "serial-werase": "foo bar\b \b\b \b\b \bbaz",
    "serial-sigint": "^C",
    "keyboard-sigint": "^C",
    "serial-lnext": "a^\b^Cb",
}


def main():
    build = sys.argv[1]
    interactive = "--no-interactive" not in sys.argv
    persist = "--persist" in sys.argv
    log = build + ("/io-persist.log" if persist else "/io-tests.log")
    q = Qemu(build, log=log, disk_bus="nvme" if "--nvme" in sys.argv else "ahci")
    extra_pass = extra_fail = 0
    try:
        if persist:
            q.expect("IOTEST DONE", 240)
        else:
            q.expect("@@ INTERACTIVE?", 300)
            q.send("y\r" if interactive else "n\r")
            while interactive:
                # the whole line: a regex can match a partly received name ("@@ READY s")
                m = q.expect(r"@@ READY (\S+)\r?\n|== musl programs", 300, regex=True)
                mm = re.search(r"@@ READY (\S+)\r?\n", m)
                if not mm:
                    break
                step = mm.group(1)
                how, name = step.split("-", 1)
                time.sleep(0.3)
                if how == "serial":
                    q.send(SERIAL[name], delay=0.01)
                else:
                    for k in KEYS[name]:
                        q.sendkey(k)
                if step in ECHO:
                    out = q.expect(r"@@ GOT " + re.escape(step) + r"|PASS " + re.escape(step) +
                                   r"|FAIL " + re.escape(step), 30, regex=True)
                    ok = ECHO[step] in out
                    print(("PASS" if ok else "FAIL") + f" echo {step}" + ("" if ok else f": {out!r}"))
                    if ok:
                        extra_pass += 1
                    else:
                        extra_fail += 1
            q.expect("IOTEST DONE", 1200)
        time.sleep(4)  # let init's shutdown unmount the filesystem
    except Exception as e:
        print("DRIVER ERROR:", e)
        extra_fail += 1
    finally:
        q.quit()
    text = open(log, "rb").read().decode("latin-1")
    passes = len(re.findall(r"^PASS ", text, re.M)) + extra_pass
    fails = re.findall(r"^FAIL .*", text, re.M)
    for f in fails:
        print(f)
    panics = "KERNEL PANIC" in text
    print(f"{'persistence' if persist else 'io tests'}: {passes} PASS, {len(fails) + extra_fail} FAIL"
          + (", KERNEL PANIC" if panics else ""))
    sys.exit(1 if fails or extra_fail or panics else 0)


if __name__ == "__main__":
    main()
