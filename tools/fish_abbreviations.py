#!/usr/bin/env python3
"""Types tests/fixtures/abbreviations/cases.txt into a real fish (#383).

    python3 tools/fish_abbreviations.py [fish]

lesh's own test, UiPty.AnAbbreviationExpandsWhereFishsDoes, reads the same file. Run this
one after an update of fish: it prints every case where that fish does something else.
"""
import os
import pty
import re
import select
import shutil
import sys
import tempfile
import time

import memory_guard

FILE = os.path.join(os.path.dirname(__file__), "../tests/fixtures/abbreviations/cases.txt")


def unescape(text):
    return re.sub(rb"\\x(..)|\\(.)", lambda m: bytes.fromhex(m[1].decode()) if m[1] else
                  {b"r": b"\r", b"n": b"\n", b"t": b"\t"}.get(m[2], m[2]), text.encode())


def main():
    memory_guard.start()
    fish = shutil.which(sys.argv[1] if len(sys.argv) > 1 else "fish")
    if fish is None:
        sys.exit("no fish here")
    setup, cases = open(FILE).read().split("-----\n")
    with tempfile.TemporaryDirectory() as home:
        os.makedirs(home + "/fish")
        with open(home + "/fish/config.fish", "w") as config:
            config.write(setup + "function fish_greeting; end\nfunction dump\n"
                         "  printf '%s\\x01%s\\x02' (commandline -b | string collect -N) (commandline -C) >$HOME/line\n"
                         "  commandline -r ''\nend\nbind ctrl-g dump\n")
        pid, terminal = pty.fork()
        if pid == 0:
            os.chdir(home)
            os.execve(fish, ["fish", "-i"], {
                "HOME": home, "XDG_CONFIG_HOME": home, "XDG_DATA_HOME": home, "PATH": "/usr/bin:/bin",
                "TERM": "xterm-256color", "LC_ALL": "en_US.UTF-8"})

        def listen(seconds):
            end = time.monotonic() + seconds
            while (left := end - time.monotonic()) > 0:
                if select.select([terminal], [], [], left)[0]:
                    said = os.read(terminal, 65536)
                    if b"\x1b[0c" in said or b"\x1b[c" in said:
                        os.write(terminal, b"\x1b[?62;c")

        listen(2)
        wrong = 0
        for case in cases.splitlines():
            keys, _, want = case.partition("\t")
            for part in re.findall(rb"\x1b\[200~.*?\x1b\[201~|.", unescape(keys), re.S):
                os.write(terminal, part)
                listen(0.03)
            line = b""
            os.write(terminal, b"\x07")
            for _ in range(100):
                listen(0.02)
                if os.path.exists(home + "/line"):
                    line = open(home + "/line", "rb").read()
                    if line.endswith(b"\x02"):
                        break
            if os.path.exists(home + "/line"):
                os.unlink(home + "/line")
            buffer, _, cursor = line[:-1].partition(b"\x01")
            buffer = buffer.removesuffix(b"\n")  # `commandline` ends it with one
            at = int(cursor or 0)
            got = buffer[:at] + b"@" + buffer[at:]
            if got != unescape(want):
                wrong += 1
                print(f"{keys}\n  the file {unescape(want)!r}\n  fish     {got!r}")
        os.close(terminal)
    print(f"{wrong} of {len(cases.splitlines())} cases are not as this fish does it")
    return wrong != 0


if __name__ == "__main__":
    sys.exit(main())
