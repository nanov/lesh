#!/usr/bin/env python3
"""Guard the release lesh's dynamic surface (#357).

The release binary links only libSystem. This reads `otool -L` and
`dyld_info -imports`, prints the dylibs, the import count per library and the
weak-def count, and compares them with tools/dynamic_surface.baseline.

Fails (exit 1) when a dylib appears, a library's import count goes up, or any
weak-def import shows up. `--update` rewrites the baseline, and only when
nothing got worse. The baseline moves down, never up. Skips on non-macOS.

A libSystem function lesh starts to call belongs in the list of
src/lazy_libsystem.c, which binds it on first call instead of at launch (#435).
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
BASELINE = HERE / "dynamic_surface.baseline"
DEFAULT_BINARY = HERE.parent / "build" / "release" / "lesh"
IMPORT = re.compile(r"^\s+0x[0-9A-Fa-f]+\s+(\S+)\s+\(from ([^)]+)\)(.*)$")


def run(*cmd):
	return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def measure(binary):
	dylibs = []
	for line in run("otool", "-L", binary).splitlines()[1:]:
		m = re.match(r"^\s+(\S+)\s+\(", line)
		if m:
			dylibs.append(m.group(1))
	counts, weak = {}, 0
	for line in run("dyld_info", "-imports", binary).splitlines():
		m = IMPORT.match(line)
		if not m:
			continue
		counts[m.group(2)] = counts.get(m.group(2), 0) + 1
		if "weak" in line.lower():
			weak += 1
	return sorted(dylibs), counts, weak


def read_baseline():
	dylibs, counts = [], {}
	for raw in BASELINE.read_text().splitlines():
		line = raw.strip()
		if not line or line.startswith("#"):
			continue
		kind, _, rest = line.partition(" ")
		if kind == "dylib":
			dylibs.append(rest)
		elif kind == "imports":
			name, _, n = rest.rpartition(" ")
			counts[name] = int(n)
	return sorted(dylibs), counts


def write_baseline(dylibs, counts):
	out = ["# Release lesh's dynamic surface (tools/dynamic_surface.py). Moves down only."]
	out += [f"dylib {d}" for d in dylibs]
	out += [f"imports {lib} {n}" for lib, n in sorted(counts.items())]
	BASELINE.write_text("\n".join(out) + "\n")


def main():
	ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	ap.add_argument("binary", nargs="?", default=str(DEFAULT_BINARY))
	ap.add_argument("--update", action="store_true", help="rewrite the baseline when counts went down")
	args = ap.parse_args()

	if sys.platform != "darwin":
		print("dynamic_surface: skipped (not macOS)")
		return 0
	if not Path(args.binary).exists():
		print(f"dynamic_surface: {args.binary} not found; build it with "
			"`cmake --preset release && cmake --build --preset release -j8`")
		return 1

	dylibs, counts, weak = measure(args.binary)
	print("dylibs:")
	for d in dylibs:
		print(f"  {d}")
	print("imports per library:")
	for lib, n in sorted(counts.items()):
		print(f"  {lib}: {n}")
	print(f"weak-def imports: {weak}")

	if not BASELINE.exists():
		print(f"dynamic_surface: no baseline at {BASELINE}")
		return 1
	base_dylibs, base_counts = read_baseline()
	problems = []
	for d in sorted(set(dylibs) - set(base_dylibs)):
		problems.append(f"new dylib: {d}")
	for lib, n in sorted(counts.items()):
		was = base_counts.get(lib)
		if was is None:
			problems.append(f"imports from unbaselined library {lib}: {n}")
		elif n > was:
			problems.append(f"imports from {lib} went up: {was} -> {n} "
				"(add the function to src/lazy_libsystem.c)")
	if weak:
		problems.append(f"{weak} weak-def import(s)")

	if problems:
		print("FAIL:")
		for p in problems:
			print(f"  {p}")
		return 1

	if dylibs != base_dylibs or counts != base_counts:
		if args.update:
			write_baseline(dylibs, counts)
			print(f"baseline updated: {BASELINE}")
		else:
			print("counts went down; run with --update to lower the baseline")
	else:
		print("OK: matches baseline")
	return 0


if __name__ == "__main__":
	sys.exit(main())
