#!/usr/bin/env python3
"""Emoji check: no emoji in the repository's docs or code.

Run in CI by `.github/workflows/docs.yml`.

Why (repository convention, see AGENTS.md): docs and code comments are in
English; warnings use GitHub alert syntax (`> [!WARNING]`) or plain words.
Emoji render inconsistently in terminals, diffs, mail and patches, and they
pollute `grep` results.

Scope: the text files under the repository root, skipping binaries, the
version control directory and caches.

Usage:
    python ci/emoji_check.py            # report problems only; exit 1 on emoji
    python ci/emoji_check.py -v         # also print the number of files scanned
    python ci/emoji_check.py --root DIR # repository root given by hand

Read-only. Exit status: 0 = clean; 1 = emoji found or the scan failed.
"""
from __future__ import annotations

import argparse
import os
import re
import sys

# Common emoji: the U+1F000 and up planes, miscellaneous symbols and dingbats
# (U+2600-U+27BF), miscellaneous symbols and arrows (U+2B00-U+2BFF), and the
# variation selector U+FE0F (the second code point of the warning sign).
EMOJI_RE = re.compile(
    "[\U0001F000-\U0001FAFF]"
    "|[\u2600-\u27BF]"
    "|[\u2B00-\u2BFF]"
    "|\uFE0F"
)

# Text file suffixes (and common text file names without one).
TEXT_EXT = {
    ".md", ".markdown", ".txt", ".c", ".h", ".sh", ".bash", ".py", ".ps1",
    ".conf", ".yml", ".yaml", ".rules", ".json", ".gitignore", ".gitattributes",
    ".editorconfig", ".checkpatch.conf",
}
TEXT_NAMES = {"Makefile", "MAINTAINERS", "LICENSE", "dkms.conf", "supported-device-IDs"}

# Skipped: version control and caches.
SKIP_DIRS = {".git", "__pycache__", "node_modules"}
SKIP_EXT = {".bin", ".pcap", ".ko", ".o", ".zst", ".png", ".jpg", ".jpeg", ".gif", ".webp", ".pdf"}


def find_root(start: str) -> str:
    if os.path.isfile(os.path.join(start, "dkms.conf")) or os.path.isdir(os.path.join(start, "driver")):
        return start
    parent = os.path.dirname(os.path.abspath(__file__))
    return os.path.dirname(parent)


def is_text(path: str) -> bool:
    name = os.path.basename(path)
    ext = os.path.splitext(name)[1].lower()
    if ext in SKIP_EXT:
        return False
    return ext in TEXT_EXT or name in TEXT_NAMES


def walk(root: str):
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for name in sorted(filenames):
            path = os.path.join(dirpath, name)
            if is_text(path):
                yield path


def main() -> int:
    # Windows consoles are not UTF-8 by default; reported lines may hold any text.
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser(description="emoji check (docs and code)")
    parser.add_argument("-v", "--verbose", action="store_true", help="print the number of files scanned")
    parser.add_argument("--root", default=os.getcwd(), help="repository root (default: current directory)")
    args = parser.parse_args()

    root = find_root(args.root)
    problems: list[str] = []
    scanned = 0

    for path in walk(root):
        rel = os.path.relpath(path, root)
        try:
            with open(path, encoding="utf-8") as fh:
                lines = fh.readlines()
        except (UnicodeDecodeError, OSError):
            continue  # binary or unreadable: not this check's business
        scanned += 1
        for lineno, line in enumerate(lines, start=1):
            hits = EMOJI_RE.findall(line)
            if hits:
                got = " ".join(sorted({h for h in hits}))
                problems.append(f"{rel}:{lineno}: emoji ({got})")

    if args.verbose:
        print(f"scanned {scanned} text files (root: {root})")

    if problems:
        print(f"{len(problems)} emoji found. Repository rule: no emoji in docs or code; "
              f"use `> [!WARNING]` / `> [!IMPORTANT]` or plain words.", file=sys.stderr)
        for item in problems:
            print(f"  {item}", file=sys.stderr)
        return 1

    print("OK: no emoji in docs or code")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
