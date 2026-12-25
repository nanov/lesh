#!/usr/bin/env python3
"""What the stack room check relies on, read from a release lesh (#485).

    python3 tools/stack_frames.py [binary] [--groups]

The code that recurses asks stack_room::low() before a level (src/substrate/
stack_room.h). The reserve below the floor must hold everything that can run
until the next such question. This reads the frame sizes and the direct calls
out of the disassembly (arm64 macOS), takes the asking functions out of the
call graph and prints the deepest paths that are left. A group of functions
that call one another counts once, so each group listed by --groups must have
a bound of its own that is small. Calls through a pointer, a builtin's handler
above all, are not followed: a handler is a path of its own, to be added to the
path that reaches it. Library calls count nothing.
"""
import re
import subprocess
import sys

ASKING = [
    r"tree_walking_executor::run_noted<(?!.*run_simple_command)",
    r"tree_walking_executor::(run_command_list|try_run_function|condition|run_negation)\(",
    r"expander::(expand_text|expand_braces)\(",
    r"parser_impl::(parse_command_or_compound|parse_pipeline|parse_cond_not|parse_cond_primary)\(",
    r"evaluator<(true|false)>::(parse_assignment|parse_unary|climb|conditional_tail)\(",
    r"test_parser::", r"bash_test::", r"renderer::walk\(", r"put_format\(",
    r"printer::(command|cond)\(",
]


def read(binary):
    text = subprocess.run(["xcrun", "otool", "-tvV", binary], capture_output=True, text=True,
                          check=True).stdout
    text = subprocess.run(["c++filt"], input=text, capture_output=True, text=True, check=True).stdout
    frames, calls, name = {}, {}, None
    for line in text.splitlines():
        if line.endswith(":") and not line[:1].isdigit():
            name = line[:-1]
            frames[name], calls[name] = 0, set()
            continue
        parts = line.split("\t")
        if name is None or len(parts) < 3:
            continue
        op, args = parts[1], "\t".join(parts[2:])
        if op in ("stp", "str") and (m := re.search(r"\[sp, #-(0x[0-9a-f]+|\d+)\]!", args)):
            frames[name] += int(m.group(1), 0)
        elif op == "sub" and (m := re.match(r"sp, sp, #(0x[0-9a-f]+|\d+)(, lsl #12)?", args)):
            frames[name] += int(m.group(1), 0) << (12 if m.group(2) else 0)
        elif op in ("bl", "b"):
            calls[name].add(args.split(" ; ")[0])
    return frames, {f: {c for c in cs if c in frames} for f, cs in calls.items()}


def groups_of(graph):
    """Tarjan's strongly connected components, callees first."""
    index, low, stack, held, out = {}, {}, [], set(), []
    for root in graph:
        if root in index:
            continue
        work = [(root, iter(graph[root]))]
        index[root] = low[root] = len(index)
        stack.append(root)
        held.add(root)
        while work:
            at, rest = work[-1]
            for to in rest:
                if to not in index:
                    index[to] = low[to] = len(index)
                    stack.append(to)
                    held.add(to)
                    work.append((to, iter(graph[to])))
                    break
                if to in held:
                    low[at] = min(low[at], index[to])
            else:
                work.pop()
                if work:
                    low[work[-1][0]] = min(low[work[-1][0]], low[at])
                if low[at] == index[at]:
                    group = []
                    while not group or group[-1] != at:
                        group.append(stack.pop())
                        held.discard(group[-1])
                    out.append(group)
    return out


def short(name):
    return re.sub(r"\(.*", "", name.replace("(anonymous namespace)::", "").replace("lesh::", ""))[:90]


def main():
    arguments = [a for a in sys.argv[1:] if a != "--groups"]
    frames, calls = read(arguments[0] if arguments else "build/release/lesh")
    asking = {f for f in frames if any(re.search(p, f) for p in ASKING)}
    missing = [p for p in ASKING if not any(re.search(p, f) for f in frames)]
    if missing:
        print("inlined or gone, look for the callers:", ", ".join(missing))
    graph = {f: {c for c in cs if c not in asking} for f, cs in calls.items()}
    depth, path = {}, {}
    for group in groups_of(graph):
        inside = set(group)
        below = max((c for f in group for c in graph[f] if c not in inside),
                    key=lambda c: depth[c], default=None)
        own = sum(frames[f] for f in group)
        if "--groups" in sys.argv and (len(group) > 1 or group[0] in graph[group[0]]):
            print("group", own, " ".join(short(f) for f in sorted(group, key=lambda f: -frames[f])[:6]))
        largest = max(group, key=lambda f: frames[f])
        for f in group:
            depth[f] = own + (depth[below] if below else 0)
            path[f] = ((f if len(group) == 1 else largest, own), below)
    for f in sorted((f for f in asking), key=lambda f: -depth[f])[:3] + \
            sorted((f for f in frames if f not in asking), key=lambda f: -depth[f])[:12]:
        steps, at = [], f
        while at:
            (name, own), at = path[at]
            if own >= 1000:
                steps.append(f"{short(name)}:{own}")
        print(depth[f], short(f), "|", " > ".join(steps))


if __name__ == "__main__":
    main()
