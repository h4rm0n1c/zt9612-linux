#!/usr/bin/env python3
"""Markdown rendering check: keep `~` from turning into strikethrough.

Run in CI by `.github/workflows/docs.yml`.

Background (it happened): GitHub markdown treats a single `~` as a
strikethrough delimiter, not only `~~`. In "upload 3.7~4.7 Mbit/s,
download 7~13 Mbit/s" the first and second `~` pair up and the text between
them is struck through (seen several times on release pages).

Rule: no single `~` in `.md` files outside code fences and inline code.
- ranges use an en dash: `3.7–4.7 Mbit/s` (U+2013) or `3.7-4.7`;
- approximations use words: `about 15 Mbit/s`, not `~15 Mbit/s`;
- where `~` is needed (home directory, `~/.bashrc`), put it in inline code
  (backticks) or a code block.

Usage:
    python ci/markdown_check.py            # report problems only; exit 1 on findings
    python ci/markdown_check.py -v         # also print the number of files scanned
    python ci/markdown_check.py --root DIR # repository root given by hand
    python ci/markdown_check.py FILE...    # also check these files (e.g. release
                                           # note drafts, which CI never sees)

Read-only. Exit status: 0 = clean; 1 = problems found.
"""
from __future__ import annotations

import argparse
import os
import re
import sys

SKIP_DIRS = {".git", "__pycache__", "node_modules"}

# code fences (``` or ~~~) and inline code (`...`, any matching run of backticks)
FENCE_RE = re.compile(r"^(\s*)(`{3,}|~{3,})")
INLINE_CODE_RE = re.compile(r"`+[^`]*`+")
# A `~~...~~` strikethrough is legitimate: drop each `~~` first; any single
# `~` left over can pair with another `~`, which is what this check stops.
STRIKE_PAIR_RE = re.compile(r"~~")
TILDE_RE = re.compile(r"~")


def find_root(start: str) -> str:
    if os.path.isfile(os.path.join(start, "dkms.conf")) or os.path.isdir(os.path.join(start, "driver")):
        return start
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def iter_markdown(root: str):
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for name in sorted(filenames):
            if name.lower().endswith((".md", ".markdown")):
                yield os.path.join(dirpath, name)


def scan(path: str) -> list[tuple[int, str]]:
    """Return [(line number, line)] for lines that still have a single ~ outside code."""
    hits: list[tuple[int, str]] = []
    fence: str | None = None
    with open(path, encoding="utf-8") as fh:
        for lineno, line in enumerate(fh, start=1):
            stripped = line.rstrip("\n")
            m = FENCE_RE.match(stripped)
            if m:
                marker = m.group(2)[0]
                if fence is None:
                    fence = marker
                elif fence == marker:
                    fence = None
                continue
            if fence is not None:
                continue
            code_free = INLINE_CODE_RE.sub("CODE", stripped)
            # a legitimate ~~strikethrough~~ uses up the `~~`; a bare `~` left over is the hazard
            leftover = STRIKE_PAIR_RE.sub("", code_free)
            if TILDE_RE.search(leftover):
                hits.append((lineno, stripped))
    return hits


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser(description="markdown rendering check (~ strikethrough)")
    parser.add_argument("-v", "--verbose", action="store_true", help="print the number of files scanned")
    parser.add_argument("--root", default=os.getcwd(), help="repository root (default: current directory)")
    parser.add_argument("files", nargs="*", help="extra files to check (release notes and other files outside the repository)")
    args = parser.parse_args()

    root = find_root(args.root)
    problems: list[str] = []
    scanned = 0

    for path in iter_markdown(root):
        rel = os.path.relpath(path, root)
        scanned += 1
        for lineno, line in scan(path):
            problems.append(f"{rel}:{lineno}: single ~ outside code (renders as strikethrough): {line.strip()}")

    for path in args.files:
        if not os.path.isfile(path):
            problems.append(f"{path}: file not found")
            continue
        for lineno, line in scan(path):
            problems.append(f"{path}:{lineno}: single ~ outside code (renders as strikethrough): {line.strip()}")

    if args.verbose:
        print(f"scanned {scanned} markdown files (root: {root})")

    if problems:
        print(f"{len(problems)} bare ~ found. Write ranges with an en dash '–', approximations as "
              f"'about 15 Mbit/s', and put a needed ~ in inline code (backticks).", file=sys.stderr)
        for item in problems:
            print(f"  {item}", file=sys.stderr)
        return 1

    print("OK: no single ~ in markdown that would render as strikethrough")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
