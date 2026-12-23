#!/usr/bin/env python3
"""C comment structure check: unclosed block comments and code swallowed by one.

Run in CI by `.github/workflows/docs.yml`.

Why (it happened): when a block comment is rewritten and its closing `*/`
is lost, the code after it disappears into the comment and the compiler
reports something unrelated:
  * header comment missing `*/` -> `module_param()` swallowed ->
    `error: expected ')' before 'int'`;
  * mac80211 section comment missing `*/` -> `zt_band_2ghz` swallowed ->
    `error: 'zt_band_2ghz' undeclared`.
Both times only the build job caught it. This script catches it earlier and
needs only the `driver/*.c` text, no kernel headers.

Reports only what is certain:
  1. a block comment that is not closed before the end of the file;
  2. a line that is clearly code (preprocessor directive, `static` /
     `struct` / `module_param` ..., a lone `}`) inside a block comment,
     which almost always means a missing `*/`.

Not covered: unusual mixes of comments and strings, code under `#if 0`.
It prefers missing a case to a false alarm.

Usage:
    python ci/check_comments.py                # checks driver/zt9612.c
    python ci/check_comments.py FILE...        # the given files

Read-only. Exit status: 0 = structure fine; 1 = problems found.
"""
from __future__ import annotations

import re
import sys

DEFAULT = ["driver/zt9612.c"]
# lines that are obviously code (suspicious inside a block comment)
CODE_HINT = re.compile(
    r"^\s*(#\s*\w|static\b|struct\b|union\b|enum\b|typedef\b|"
    r"module_param|MODULE_|EXPORT_SYMBOL|int\s+\w+\s*\(|\}\s*;?\s*$)"
)


def scan(path: str) -> list[str]:
    text = open(path, encoding="utf-8", errors="replace").read()
    problems: list[str] = []

    # 1) one pass of a state machine: unclosed block comments / strings
    i, n, line, state, block_start = 0, len(text), 1, "code", 0
    while i < n:
        ch = text[i]
        if ch == "\n":
            line += 1
            if state == "line":
                state = "code"
        if state == "code":
            if text.startswith("//", i):
                state, i = "line", i + 2
                continue
            if text.startswith("/*", i):
                state, block_start, i = "block", line, i + 2
                continue
            if ch == '"':
                state = "string"
            elif ch == "'":
                state = "char"
            i += 1
            continue
        if state == "block":
            if text.startswith("*/", i):
                state, i = "code", i + 2
                continue
            i += 1
            continue
        if state in ("string", "char"):
            if ch == "\\":
                i += 2
                continue
            if (state == "string" and ch == '"') or (state == "char" and ch == "'"):
                state = "code"
            i += 1
            continue
        i += 1

    if state == "block":
        problems.append(f"{path}: the block comment starting at line {block_start} is not closed (it runs to the end of the file)")
    elif state in ("string", "char"):
        kind = "string" if state == "string" else "character constant"
        problems.append(f"{path}: unterminated {kind} at the end of the file")

    # 2) lines that look like code but sit inside a block comment
    in_block = False
    for idx, src_line in enumerate(text.splitlines(), start=1):
        if in_block:
            if "*/" in src_line:
                in_block = False
                continue
            if CODE_HINT.match(src_line) and not src_line.strip().startswith("*"):
                problems.append(f"{path}:{idx}: looks like code but is inside a block comment: {src_line.strip()[:70]}")
            continue
        stripped = src_line.strip()
        if stripped.startswith("/*") and "*/" not in src_line.split("/*", 1)[1]:
            in_block = True
    return problems


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")
    targets = sys.argv[1:] or DEFAULT
    checked: list[str] = []
    all_problems: list[str] = []
    for path in targets:
        try:
            all_problems += scan(path)
            checked.append(path)
        except FileNotFoundError:
            continue
    if not checked:
        print(f"no file to check (tried: {', '.join(targets)})", file=sys.stderr)
        return 1
    if all_problems:
        print(f"{len(all_problems)} comment structure problem(s). Block comments must be closed: a missing "
              f"`*/` swallows the code after it and the compiler error points elsewhere.", file=sys.stderr)
        for item in all_problems:
            print(f"  {item}", file=sys.stderr)
        return 1
    print(f"OK: {', '.join(checked)}: all block comments closed, no code swallowed by a comment")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
