#!/usr/bin/env python3
"""Checks lesh's alias packs (#519) against the tools they are for.

For each tool that is installed, every subcommand and option an alias uses has to
be in what the tool's own help says. Only help is asked for: no alias runs. The
tools get a scratch HOME, and on macOS a sandbox without network that may write
only there and in the temporary directories.

    python3 tools/alias_packs_check.py [build/release/lesh]
"""

import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

import memory_guard

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# The words after these are commands of theirs. Elsewhere the second word is an
# operand (`kubectl get pods`, `npm run dev`).
NESTED = {
    "docker": {"builder", "compose", "container", "image", "network", "system", "volume"},
    "kubectl": {"config", "rollout"},
    "git": {"bisect", "gui", "remote", "stash", "submodule", "svn", "worktree"},
    "brew": {"services"},
    "npm": set(),
}
# Commands that list the options of every command, and only print.
LISTS = {("options",), ("config", "ls", "-l")}


def packs(lesh, home):
    env = {"PATH": "/usr/bin:/bin", "HOME": home, "TERM": "dumb"}

    def say(*words):
        done = subprocess.run([lesh, "-c", "set -o leshnici; leshper plugins " + " ".join(words)], env=env,
                              stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=10, check=True)
        return done.stdout.splitlines()

    for line in say():
        name = line.split()[0]
        yield name, [row.split(None, 1) for row in say(name)]


def calls(text):
    """The commands of one alias's text, `$( )` bodies aside."""
    text = re.sub(r'"[^"]*\$\((.*?)\)"|\$\(.*?\)', "WORD", text)
    lexer = shlex.shlex(text, posix=True, punctuation_chars="|&")
    lexer.whitespace_split = True
    lexer.commenters = ""
    call = []
    for word in [*lexer, "&&"]:
        if not call and re.match(r"[A-Z_]+=", word):
            continue
        if word and set(word) <= set("|&"):
            if call:
                yield call
            call = []
        else:
            call.append(word)


class tool:
    def __init__(self, name, home):
        self.name, self.home, self.seen = name, home, {}
        self.path = shutil.which(name)

    def help(self, command):
        if command not in self.seen:
            self.seen[command] = self._ask(command)
        return self.seen[command]

    def _ask(self, command):
        if self.name == "git":
            argv = [self.path, "help", "--man", command[0]]
        else:
            argv = [self.path, *command] + ([] if command in LISTS else ["--help"])
        if shutil.which("sandbox-exec"):
            argv = ["sandbox-exec", "-p",
                    '(version 1)(allow default)(deny network*)(deny file-write*)'
                    f'(allow file-write* (subpath "{self.home}") (subpath "/dev") (subpath "/private/tmp")'
                    ' (subpath "/private/var/tmp"))'] + argv
        env = {"PATH": os.environ["PATH"], "HOME": self.home, "TMPDIR": self.home, "TERM": "dumb",
               "MANPAGER": "cat", "PAGER": "cat", "MANWIDTH": "200", "LC_ALL": "C",
               "DOCKER_HOST": f"unix://{self.home}/no-docker", "KUBECONFIG": "/dev/null",
               "npm_config_offline": "true", "npm_config_update_notifier": "false",
               "HOMEBREW_NO_AUTO_UPDATE": "1", "HOMEBREW_NO_ANALYTICS": "1", "HOMEBREW_CACHE": self.home + "/brew"}
        try:
            done = memory_guard.run(argv, timeout=60, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, text=True, errors="replace")
        except subprocess.TimeoutExpired:
            return None
        text = re.sub(r"\x1b\[[0-9;]*m|.\x08", "", done.stdout + done.stderr)
        return text if len(text) > 80 else None


unchecked = set()


def check(one, call):
    """What the tool's help does not know of this call."""
    words = call[1:]
    command = []
    if words and not words[0].startswith("-"):
        command = [words.pop(0)]
        while words and command[-1] in NESTED[one.name] and not words[0].startswith("-") and len(command) < 3:
            command.append(words.pop(0))
    if not command:
        return []
    text = one.help(tuple(command))
    # Options every command of the tool takes, which its help leaves out.
    if text and one.name == "kubectl":
        text += one.help(("options",)) or ""
    if text and one.name == "npm":
        text += re.sub(r"(?m)^([\w-]+) = ", r"--\1 ", one.help(("config", "ls", "-l")) or "")
    if text is None:
        unchecked.add(" ".join([one.name, *command]))
        return []
    wrong = []
    if one.name == "git" and len(command) > 1 and not re.search(rf"\b{re.escape(command[1])}\b", text):
        wrong.append(" ".join(command))
    elif one.name != "git" and not re.search(rf"\b{re.escape(command[-1])}\b", text):
        wrong.append(" ".join(command))
    for word in words:
        option = word.split("=")[0]
        if not option.startswith("-") or option == "--" or " " in option:
            continue
        long = option.startswith("--")
        options = [option] if long or len(option) == 2 or one.name != "git" else ["-" + c for c in option[1:]]
        for each in options:
            # Man pages write a negatable option as --[no-]name.
            known = [each, each.replace("--no-", "--[no-]", 1), each.replace("--", "--[no-]", 1)]
            if not any(re.search(rf"(?<![\w-]){re.escape(k)}(?![\w-])", text) for k in known):
                wrong.append(f"{' '.join(command)} {each}")
    return wrong


def main():
    memory_guard.start()
    lesh = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build/release/lesh")
    bad = 0
    with tempfile.TemporaryDirectory() as made:
        home = os.path.realpath(made)
        tools = {}
        for pack, rows in packs(lesh, home):
            name = "docker" if pack == "docker-compose" else pack
            one = tools.setdefault(name, tool(name, home))
            if one.path is None:
                print(f"{pack}: {name} is not installed, nothing checked")
                continue
            if pack == "docker-compose" and "compose" not in (one.help(("compose", "up")) or ""):
                print(f"{pack}: docker has no compose here, nothing checked")
                continue
            before, checked = bad, 0
            for alias, text in rows:
                for call in calls(text):
                    if call[0] != name:
                        continue
                    checked += 1
                    for what in check(one, call):
                        print(f"{pack}: {alias}={text}: {what}")
                        bad += 1
            print(f"{pack}: {len(rows)} aliases, {checked} calls, {bad - before} unknown to its help")
    if unchecked:
        print("no help here for:", ", ".join(sorted(unchecked)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
