#!/usr/bin/env python3
"""lesh's right prompt against zsh's, as a terminal shows them (#516).

    python3 tools/right_prompt_diff.py [--lesh build/release/lesh] [--seed N]
                                       [--random N] [--show N] [--only NAME]
                                       [--execution inline]

Both shells get the same startup file, the same keys and a pty of the same size.
What they write goes through a small terminal (class Screen), and after every step
the text of the screen, its scrollback and the cursor must be the same.

The written cases name what they are about. The generated ones put together a left
prompt, a right one, ZLE_RPROMPT_INDENT, a width and some keys. `resize` cases are
lesh's own: zsh leaves rubbish there, so they compare with what lesh draws when it
starts at the new size.
"""

import argparse
import concurrent.futures
import fcntl
import os
import pty
import random
import select
import shutil
import signal
import struct
import sys
import tempfile
import termios
import time
import unicodedata
from pathlib import Path

import memory_guard

ROOT = Path(__file__).resolve().parent.parent
MOST = 1 << 20  # bytes one shell may write


def width(char):
    if unicodedata.combining(char) or char in "\u200d\ufe0f":
        return 0
    return 2 if unicodedata.east_asian_width(char) in "WF" else 1


class Screen:
    """Text cells, a scrollback, and rows that know whether they wrapped into the next."""

    def __init__(self, columns, rows):
        self.columns, self.rows = columns, rows
        self.cells = [self.blank() for _ in range(rows)]
        self.wrapped = [False] * rows
        self.past = []   # (cells, wrapped)
        self.row = self.column = 0
        self.pending = False
        self.held = b""
        self.answers = b""

    def blank(self):
        return [" "] * self.columns

    def down(self):
        if self.row + 1 < self.rows:
            self.row += 1
            return
        self.past.append((self.cells.pop(0), self.wrapped.pop(0)))
        self.cells.append(self.blank())
        self.wrapped.append(False)

    def put(self, char):
        wide = width(char)
        if wide == 0:
            at = self.column if self.pending else self.column - 1
            while at > 0 and self.cells[self.row][at] == "":
                at -= 1
            if at >= 0:
                self.cells[self.row][at] += char
            return
        if self.pending or self.column + wide > self.columns:
            self.wrapped[self.row] = True
            self.down()
            self.column = 0
            self.pending = False
        line = self.cells[self.row]
        for at in range(self.column, self.column + wide):
            if line[at] == "" and at > 0:
                line[at - 1] = " "
            if at + 1 < self.columns and line[at + 1] == "":
                line[at + 1] = " "
        line[self.column] = char
        if wide == 2:
            line[self.column + 1] = ""
        self.column += wide
        if self.column >= self.columns:
            self.column = self.columns - 1
            self.pending = True

    def erase(self, row, first, last):
        for at in range(first, last):
            self.cells[row][at] = " "
        if last == self.columns:
            self.wrapped[row] = False

    def csi(self, body, final):
        if body.startswith(("?", ">", "=", "<")):
            if final == "n" and body == "?6":
                self.answers += b"\x1b[?%d;%dR" % (self.row + 1, self.column + 1)
            return
        numbers = [int(n) if n.isdigit() else 0 for n in body.split(";")]
        n = max(1, numbers[0])
        if final == "m":
            return
        if final == "c":
            self.answers += b"\x1b[?62;22c"
            return
        if final == "J":
            if numbers[0] == 0:
                self.erase(self.row, self.column, self.columns)
                for row in range(self.row + 1, self.rows):
                    self.erase(row, 0, self.columns)
            elif numbers[0] == 2:
                for row in range(self.rows):
                    self.erase(row, 0, self.columns)
            return
        if final == "K":
            first = {0: self.column}.get(numbers[0], 0)
            last = self.column + 1 if numbers[0] == 1 else self.columns
            self.erase(self.row, first, last)
            return
        self.pending = False
        if final == "A":
            self.row = max(0, self.row - n)
        elif final == "B":
            self.row = min(self.rows - 1, self.row + n)
        elif final == "C":
            self.column = min(self.columns - 1, self.column + n)
        elif final == "D":
            self.column = max(0, self.column - n)
        elif final == "G":
            self.column = min(self.columns, n) - 1
        elif final == "H":
            self.row = min(self.rows, n) - 1
            self.column = min(self.columns, max(1, numbers[1]) if len(numbers) > 1 else 1) - 1
        elif final == "P":
            line = self.cells[self.row]
            del line[self.column:self.column + n]
            line += [" "] * (self.columns - len(line))
        elif final == "@":
            line = self.cells[self.row]
            line[self.column:self.column] = [" "] * n
            del line[self.columns:]

    def feed(self, data):
        data = self.held + data
        self.held = b""
        text = data.decode("utf-8", "surrogateescape")
        if text and "\udc80" <= text[-1] <= "\udcff":   # a character cut in two
            cut = len(text)
            while cut > 0 and len(text) - cut < 3 and "\udc80" <= text[cut - 1] <= "\udcff":
                cut -= 1
            self.held = text[cut:].encode("utf-8", "surrogateescape")
            text = text[:cut]
        at = 0
        while at < len(text):
            char = text[at]
            if char == "\x1b":
                end = self.escape(text, at)
                if end is None:
                    self.held = text[at:].encode("utf-8", "surrogateescape") + self.held
                    return
                at = end
                continue
            if char == "\r":
                self.column, self.pending = 0, False
            elif char == "\n":
                self.down()
                self.pending = False
            elif char == "\b":
                self.column, self.pending = max(0, self.column - 1), False
            elif char == "\t":
                self.column = min(self.columns - 1, (self.column // 8 + 1) * 8)
            elif char >= " ":
                self.put(char)
            at += 1

    def escape(self, text, at):
        if at + 1 >= len(text):
            return None
        kind = text[at + 1]
        if kind == "[":
            end = at + 2
            while end < len(text) and not "@" <= text[end] <= "~":
                end += 1
            if end == len(text):
                return None
            self.csi(text[at + 2:end], text[end])
            return end + 1
        if kind in "]P_^":
            end = at + 2
            while end < len(text):
                if text[end] == "\a":
                    return end + 1
                if text.startswith("\x1b\\", end):
                    return end + 2
                end += 1
            return None
        return at + 3 if kind in "()" else at + 2

    def resize(self, columns, rows):
        """As a terminal that reflows does it: a line that wrapped is one line."""
        lines, place = [], (0, 0)
        every = self.past + list(zip(self.cells, self.wrapped))
        here = len(self.past) + self.row
        last = max([here] + [i for i, (cells, _) in enumerate(every) if any(c != " " for c in cells)])
        line = []
        for i, (cells, wrapped) in enumerate(every[:last + 1]):
            if i == here:
                place = (len(lines), len(line) + self.column + (1 if self.pending else 0))
            line = line + cells
            if not wrapped:
                lines.append(line)
                line = []
        if line:
            lines.append(line)
        out, cursor = [], (0, 0)
        for i, line in enumerate(lines):
            end = len(line)
            while end > 0 and line[end - 1] == " ":
                end -= 1
            if i == place[0]:
                end = max(end, place[1])
            line = line[:end] + [" "] * (end - len(line))
            start = 0
            while True:
                stop = min(len(line), start + columns)
                if stop < len(line) and line[stop] == "":
                    stop -= 1
                if i == place[0] and start <= place[1] <= stop:
                    cursor = (len(out), place[1] - start)
                out.append((line[start:stop] + [" "] * (columns - stop + start), stop < len(line)))
                start = stop
                if start >= len(line):
                    break
        self.columns, self.rows = columns, rows
        first = max(0, len(out) - rows)
        self.past = out[:first]
        rest = out[first:] + [(self.blank(), False)] * (rows - len(out) + first)
        self.cells = [list(cells) for cells, _ in rest]
        self.wrapped = [wrapped for _, wrapped in rest]
        self.row = max(0, cursor[0] - first)
        self.pending = cursor[1] >= columns
        self.column = min(cursor[1], columns - 1)

    def text(self):
        lines = ["".join(cells).rstrip() for cells, _ in self.past]
        lines += ["".join(cells).rstrip() for cells in self.cells]
        cursor = (len(self.past) + self.row, self.column + (1 if self.pending else 0))
        while lines and lines[-1] == "" and len(lines) > cursor[0] + 1:
            lines.pop()
        return lines, cursor


class Shell:
    def __init__(self, argv, rc, columns, rows, scratch, name, extra=None):
        home = Path(scratch) / name
        home.mkdir(parents=True)
        (home / ".zshrc").write_text(rc)
        (home / ".leshrc").write_text(rc)
        for part, text in (extra or {}).items():
            path = home / ".config" / "lesh" / part
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        env = {"PATH": "/usr/bin:/bin", "TERM": "xterm-256color", "HOME": str(home),
               "ZDOTDIR": str(home), "LANG": "en_US.UTF-8", "LC_ALL": "en_US.UTF-8",
               "XDG_CONFIG_HOME": str(home / ".config"), "XDG_DATA_HOME": str(home / "data"),
               "XDG_CACHE_HOME": str(home / "cache"), "XDG_STATE_HOME": str(home / "state")}
        if name.endswith("inline"):
            env["LESH_EXECUTION"] = "inline"
        self.screen = Screen(columns, rows)
        self.written = 0
        self.wire = b""
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            for number in (signal.SIGINT, signal.SIGQUIT, signal.SIGPIPE):
                signal.signal(number, signal.SIG_DFL)
            os.chdir(home)
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", rows, columns, 0, 0))
            os.execve(argv[0], argv, env)

    def settle(self, quiet, most=4.0, until=None):
        """Reads until nothing came for `quiet`; with `until`, until that is the picture."""
        end = time.monotonic() + most
        while time.monotonic() < end:
            if until is not None and alike(until, self.screen.text()):
                quiet = min(quiet, 0.03)
            ready, _, _ = select.select([self.fd], [], [], quiet)
            if not ready:
                if until is None or alike(until, self.screen.text()):
                    return
                continue
            try:
                data = os.read(self.fd, 65536)
            except OSError:
                return
            if not data:
                return
            self.written += len(data)
            self.wire += data
            if self.written > MOST:
                raise RuntimeError("wrote too much")
            self.screen.feed(data)
            if self.screen.answers:
                os.write(self.fd, self.screen.answers)
                self.screen.answers = b""

    def step(self, one):
        if isinstance(one, tuple):
            self.screen.resize(*one)
            fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", one[1], one[0], 0, 0))
        else:
            os.write(self.fd, one.encode())

    def close(self):
        if self.pid > 0:
            try:
                os.killpg(self.pid, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                pass
            os.close(self.fd)
            os.waitpid(self.pid, 0)


ENTER, UP, LEFT, RIGHT = "\r", "\x1b[A", "\x1b[D", "\x1b[C"
CTRL_C, CTRL_L, CTRL_U, CTRL_A, DELETE = "\x03", "\x0c", "\x15", "\x01", "\x7f"
NEWLINE = "\x1b[200~\n\x1b[201~"   # a pasted line break is text in both


class Between(str):
    """Keys after which the pictures may differ: under TRANSIENT_RPROMPT zsh takes the
    right prompt off each line as Enter leaves it, lesh when the command is accepted."""


P, R = "PROMPT='> '", "RPROMPT='[right]'"

# name, startup lines, columns, rows, steps
WRITTEN = [
    ("empty line", [P, R], 30, 8, ["ls"]),
    ("text reaches it and leaves", [P, R], 20, 8,
     list("abcdefghijkl") + [DELETE, DELETE, DELETE, CTRL_U]),
    ("one paste past it", [P, R], 20, 8, ["abcdefghijklmnopqrstuvwxyz", CTRL_U]),
    ("the text wraps", [P, R], 20, 8, ["a" * 17, "a", "a", "a", DELETE, DELETE, DELETE]),
    ("cursor moves", [P, R], 20, 8, ["abcd", LEFT, LEFT, "x", CTRL_A, RIGHT]),
    ("enter keeps it", [P, R], 30, 8, ["echo a\r", "echo b\r", ENTER]),
    ("transient", [P, R, "setopt transientrprompt"], 30, 8, ["echo a\r", "echo b\r", ENTER]),
    ("transient, one that was hidden", [P, R, "setopt transientrprompt"], 20, 8, ["echo aaaaaaaaaaa\r"]),
    ("ctrl-c", [P, R], 30, 8, ["abc", CTRL_C, "de", CTRL_C]),
    ("ctrl-c, transient", [P, R, "setopt transientrprompt"], 30, 8, ["abc", CTRL_C, "de"]),
    ("ctrl-l", [P, R], 30, 8, ["echo a\r", "abc", CTRL_L, "d"]),
    ("no room at all", ["PROMPT='a long prompt > '", R], 20, 8, ["ab"]),
    ("exact room", ["PROMPT='1234567890'", "RPROMPT='12345678'"], 20, 8, ["a", DELETE]),
    ("one short of it", ["PROMPT='1234567890'", "RPROMPT='123456789'"], 20, 8, []),
    ("indent 0", [P, R, "ZLE_RPROMPT_INDENT=0"], 20, 8,
     ["abcdefg", "h", "i", "j", "k", "l", "m", CTRL_U, "echo a\r"]),
    ("indent 0 on the last row", [P, R, "ZLE_RPROMPT_INDENT=0"], 20, 3,
     ["echo a\r", "echo b\r", "echo c\r", "x"]),
    ("indent 4", [P, R, "ZLE_RPROMPT_INDENT=4"], 20, 8, list("abcdefghij")),
    ("indent below zero", [P, R, "ZLE_RPROMPT_INDENT=-3"], 20, 8, ["ab"]),
    ("indent wider than the screen", [P, R, "ZLE_RPROMPT_INDENT=40"], 20, 8, ["ab"]),
    ("indent no number", [P, R, "ZLE_RPROMPT_INDENT=abc"], 20, 8, ["ab"]),
    ("indent empty", [P, R, "ZLE_RPROMPT_INDENT="], 20, 8, ["ab"]),
    ("indent set at the prompt", [P, R], 40, 8, ["ZLE_RPROMPT_INDENT=0\r", "unset ZLE_RPROMPT_INDENT\r"]),
    ("rprompt set at the prompt", [P], 40, 8, ["RPROMPT=new\r", "RPS1=old\r", "RPROMPT=\r"]),
    ("rps1", [P, "RPS1='<%?>'"], 30, 8, ["false\r", "true\r"]),
    ("two-line left prompt", ["PROMPT=$'top\\n> '", R], 20, 8, ["abcdef", "ghij", "k", CTRL_U, "echo a\r"]),
    ("two-line left prompt, long first line", ["PROMPT=$'top top top top top\\n> '", R], 20, 8, ["ab"]),
    ("escapes", [P, "RPROMPT='%F{red}%B%2~%b%f|%(?.ok.no)|%{\x1b[32m%}g%{\x1b[0m%}'"], 40, 8,
     ["false\r", "x"]),
    ("promptsubst", [P, "setopt promptsubst", "n=0", "RPROMPT='$((++n)):${n}'"], 30, 8, ["echo a\r"]),
    ("wide characters in it", [P, "RPROMPT='日本'"], 20, 8, list("abcdefghijkl") + [DELETE] * 4),
    ("wide characters typed", [P, R], 20, 8, list("日本語日本") + [DELETE] * 3),
    ("combining marks", [P, "RPROMPT='e\u0301e\u0301'"], 20, 8, ["e\u0301" * 3, "abcdefgh", "i", "j"]),
    ("a line break in it", [P, "RPROMPT=$'a\\nb'"], 20, 8, ["ab", CTRL_U + "echo a\r"]),
    ("a tab in it", [P, "RPROMPT=$'a\\tb'"], 30, 8, ["ab"]),
    ("several lines of text", [P, R, "PROMPT2="], 20, 8, ["abc" + NEWLINE, "defghijkl", UP, "ghi", "jklm", "nop"]),
    ("continuation", [P, R, "PROMPT2='> '", "RPROMPT2='<two>'"], 24, 10,
     ["echo 'a\r", "bcdefghijkl", "mno", "p", "q", "r", DELETE * 6, "\r", "c'\r"]),
    ("continuation without its own", [P, R, "PROMPT2='> '"], 24, 10, ["echo 'a\r", "b'\r"]),
    ("continuation, transient", [P, R, "PROMPT2='> '", "RPS2='<two>'", "setopt transientrprompt"], 24, 10,
     [Between("echo 'a\r"), Between("b\r"), "c'\r"]),
    ("continuation, the first line full", [P, R, "PROMPT2='> '", "RPS2='<2>'"], 20, 10,
     ["echo 'aaaaaaaaaaaaa\r", "b\r", "c'\r"]),
    ("history", [P, R], 24, 10, ["echo aaaaaaaaaaaa\r", "echo b\r", UP, UP, CTRL_U]),
    ("reset-prompt", [P, "n=0", "setopt promptsubst", "RPROMPT='<$n>'", "w() { n=$((n+1)); zle reset-prompt }",
                      "zle -N w", "bindkey '^G' w"], 30, 8, ["abc", "\x07", "\x07", "d"]),
    ("a widget that sets it", [P, "RPROMPT=first", "w() { RPROMPT=other; zle reset-prompt }", "zle -N w", "bindkey '^G' w"],
     30, 8, ["abc", "\x07", "d", CTRL_U + "\r"]),
    ("a narrow screen", [P, "RPROMPT='r'"], 6, 8, ["a", "b", DELETE]),
    ("a two-line prompt at the bottom", ["PROMPT=$'top\\n> '", R], 20, 5, ["echo a\r", "echo b\r", "echo c\r", "x"]),
    ("a full first line at the bottom", ["PROMPT=$'0123456789\\n> '", R], 10, 5, ["echo a\r", "echo b\r", "echo c\r", "x"]),
    ("scrolls at the bottom", [P, R], 20, 4, ["echo a\r", "echo b\r", "echo c\r", "x" * 17, "xx", CTRL_U]),
]


def generated(seed, count):
    pick = random.Random(seed)
    lefts = ["'%# '", "'%F{blue}ab%f> '", "'日本> '", "$'one\\n> '", "''", "'long prompt here> '",
             "$'a line that is quite long\\nb> '", "$'\\n%B%#%b '"]
    rights = ["'r'", "'[right]'", "'%F{green}ok%f'", "'日本'", "'e\u0301x'", "'%B%?%b%(1j.j.)'", "''",
              "'a rather long right prompt'", "' x '", "'%K{red} %1~ %k'", "'x%{\x1b[1m%}y%{\x1b[0m%}'"]
    texts = ["a", "ab", "echo ", "日", "e\u0301", "xyzxyz", " ", "echo hello", "日本語", "-"]
    keys = [DELETE, DELETE * 3, LEFT, RIGHT, CTRL_A, "\x05", CTRL_U, CTRL_C, CTRL_L, NEWLINE, CTRL_U + UP]
    for number in range(count):
        rc = ["PROMPT=" + pick.choice(lefts), "RPROMPT=" + pick.choice(rights), "PROMPT2='> '",
              "alias a=: ab=: xyzxyz=:"]
        if pick.random() < 0.3:
            rc.append("ZLE_RPROMPT_INDENT=%d" % pick.choice([0, 0, 1, 2, 5]))
        if pick.random() < 0.3:
            rc.append("setopt transientrprompt")
        if pick.random() < 0.3:
            rc.append("RPS2=" + pick.choice(rights))
        steps = []
        for _ in range(pick.randint(2, 9)):
            kind = pick.random()
            if kind < 0.55:
                steps.append(pick.choice(texts))
            elif kind < 0.85:
                steps.append(pick.choice(keys))
            else:
                middle = Between if "setopt transientrprompt" in rc else str
                steps += [CTRL_U, middle("echo 'q\r"), middle(pick.choice(texts)), "z'\r"] if pick.random() < 0.4 \
                    else [CTRL_U, "echo %s\r" % ("w" * pick.randint(0, 30))]
        columns = pick.randint(9, 44)
        # Things of zsh's that are not about right prompts: a pasted line, or one
        # from the history, has no continuation prompt; Ctrl-A and Ctrl-E go on to the
        # next line; a line that fills its row leaves a blank one behind Enter; a second
        # Up after an emptied line stays where the first one went.
        if CTRL_U + UP in steps:
            at = steps.index(CTRL_U + UP)
            steps = steps[:at + 1] + [one for one in steps[at + 1:] if one != CTRL_U + UP]
        if "z'\r" in steps:
            steps = [one for one in steps if one != CTRL_U + UP]
            columns = max(columns, 26)
        if NEWLINE in steps:
            steps = [one for one in steps if one not in (CTRL_A, "\x05")]
            columns = max(columns, 40)
            rc = [line for line in rc if not line.startswith(("PROMPT2=", "RPS2="))] + ["PROMPT2="]
        yield ("generated %d" % number, rc, columns, pick.randint(6, 12), steps)


# What both shells are told first, so that nothing but the prompts differs.
COMMON = ["unsetopt promptsp beep correct autolist automenu", "bindkey -e", "KEYTIMEOUT=1", "HISTSIZE=50",
          "command_not_found_handler() { return 127 }"]
ZSH_ONLY = []
LESH_ONLY = ["set +o autosuggest", "set +o highlight", "bindkey '^U' kill-whole-line"]


def alike(want, got):
    """The same picture, but for the ^C that lesh writes behind a line it gave up: zsh
    writes nothing there, and its right prompt may stand where the ^C needs the room."""
    if want == got:
        return True
    if want[1] != got[1] or len(want[0]) != len(got[0]):
        return False
    for theirs, ours in zip(want[0], got[0]):
        if theirs == ours:
            continue
        at = ours.rfind("^C")
        if at < 0 or theirs[:at].rstrip() != ours[:at].rstrip():
            return False
        room = theirs[at:at + 3].strip() == ""
        if theirs[at + 2 if room else len(theirs):] != ours[at + 2:]:
            return False
    return True


# name, startup lines, columns, rows, the size it becomes, keys before
RESIZED = [
    ("resize: narrower", [P, R], 40, 10, [(24, 10)], ["ls"]),
    ("resize: narrower twice", [P, R], 40, 10, [(24, 10), (13, 10)], ["ls"]),
    ("resize: wider", [P, R], 24, 10, [(40, 10)], ["ls"]),
    ("resize: too narrow and back", [P, R], 40, 10, [(9, 10), (40, 10)], ["ls"]),
    ("resize: height alone", [P, R], 40, 10, [(40, 14)], ["ls"]),
    ("resize: indent 0", [P, R, "ZLE_RPROMPT_INDENT=0"], 40, 10, [(20, 10), (30, 10)], ["ls"]),
    ("resize: half the width", [P, R, "ZLE_RPROMPT_INDENT=0"], 40, 10, [(20, 10)], ["ls"]),
    ("resize: a two-line prompt", ["PROMPT=$'top\\n> '", R], 40, 10, [(24, 10), (15, 10), (50, 10)], ["ls"]),
    ("resize: wide characters", [P, "RPROMPT='日本'"], 40, 10, [(23, 10), (31, 10)], ["日本"]),
    ("resize: several lines", [P, R, "PROMPT2='> '", "RPS2='<2>'"], 40, 14, [(24, 14), (35, 14)],
     ["echo 'a\r", "b\r", "c"]),
    ("resize: the cursor on the first of several", [P, R, "PROMPT2='> '", "RPS2='<2>'"], 40, 14, [(24, 14), (35, 14)],
     ["ab" + NEWLINE, "cd", UP]),
    ("resize: the text hides it", [P, R], 40, 10, [(24, 10), (40, 10)], ["x" * 25]),
]


def run_resized(case, options):
    """A line whose terminal changes its size is the line of a shell started at that size."""
    name, rc, columns, rows, sizes, keys = case
    scratch = tempfile.mkdtemp(dir=options.scratch)
    text = "\n".join(LESH_ONLY + COMMON + rc) + "\n"
    kind = "-inline" if options.execution == "inline" else ""
    shells, said = [], []
    try:
        one = Shell([options.lesh, "-i"], text, columns, rows, scratch, "one" + kind)
        shells.append(one)
        one.settle(0.2)
        for key in keys:
            one.step(key)
            one.settle(0.15)
        for size in sizes:
            fresh = Shell([options.lesh, "-i"], text, size[0], size[1], scratch, "fresh%dx%d" % size + kind)
            shells.append(fresh)
            fresh.settle(0.2)
            for key in keys:
                fresh.step(key)
                fresh.settle(0.15)
            one.step(size)
            one.settle(0.2, until=fresh.screen.text())
            said.append((size, fresh.screen.text(), one.screen.text()))
            if said[-1][1] != said[-1][2]:
                break
    finally:
        for shell in shells:
            shell.close()
        shutil.rmtree(scratch, ignore_errors=True)
    return name, said[-1][1] == said[-1][2], said, (name, rc, columns, rows, keys)


def run(case, options, attempt=0):
    if len(case) == 6:
        return run_resized(case, options)
    name, rc, columns, rows, steps = case
    quiet = 0.15 if attempt == 0 else 0.5
    scratch = tempfile.mkdtemp(dir=options.scratch)
    text = "\n".join(COMMON + rc) + "\n"
    shells = []
    said = []
    try:
        zsh = Shell(["/bin/zsh", "-i"], "\n".join(ZSH_ONLY) + "\n" + text, columns, rows, scratch, "zsh")
        shells.append(zsh)
        lesh = Shell([options.lesh, "-i"], "\n".join(LESH_ONLY) + "\n" + text, columns, rows, scratch,
                     "lesh-inline" if options.execution == "inline" else "lesh")
        shells.append(lesh)
        for one in [None] + steps:
            if one is not None:
                zsh.step(one)
                lesh.step(one)
            zsh.settle(quiet, most=6 if one is None else 4)
            lesh.settle(quiet, until=None if isinstance(one, Between) else zsh.screen.text())
            want, got = zsh.screen.text(), lesh.screen.text()
            said.append((one, want, got))
            if not alike(want, got) and not isinstance(one, Between):
                break
    finally:
        for shell in shells:
            shell.close()
        shutil.rmtree(scratch, ignore_errors=True)
    same = alike(said[-1][1], said[-1][2])
    if not same and attempt < 1:
        return run(case, options, attempt + 1)
    return name, same, said, case


def show(name, said, case):
    print("== %s: %s, %dx%d" % (name, "; ".join(case[1]), case[2], case[3]))
    print("   keys: %r" % (case[4],))
    one, want, got = said[-1]
    print("   after %r" % (one,))
    for title, (lines, cursor) in ((name.startswith("resize") and "fresh" or "zsh", want), ("lesh", got)):
        print("   %s, cursor %s" % (title, cursor))
        for line in lines:
            print("   |%s|" % line.replace("\x1b", "<ESC>"))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--lesh", default=str(ROOT / "build" / "release" / "lesh"))
    ap.add_argument("--seed", type=int, default=516)
    ap.add_argument("--random", type=int, default=120)
    ap.add_argument("--show", type=int, default=5)
    ap.add_argument("--only")
    ap.add_argument("--pictures", action="store_true", help="print the last picture of each case")
    ap.add_argument("--execution", choices=("fiber", "inline"), default="fiber")
    options = ap.parse_args()
    if not os.access("/bin/zsh", os.X_OK) or not os.access(options.lesh, os.X_OK):
        print("right_prompt_diff: needs /bin/zsh and " + options.lesh)
        return 2
    options.lesh = os.path.abspath(options.lesh)
    memory_guard.start()
    options.scratch = str(ROOT / "build" / "right_prompt_diff")
    shutil.rmtree(options.scratch, ignore_errors=True)
    os.makedirs(options.scratch)
    cases = WRITTEN + RESIZED + list(generated(options.seed, options.random))
    if options.only:
        cases = [case for case in cases if options.only in case[0]]
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        for name, same, said, case in pool.map(lambda case: run(case, options), cases):
            if not same:
                failed += 1
            if options.pictures or (not same and failed <= options.show):
                show(name, said, case)
    print("%d cases, %d differ" % (len(cases), failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
