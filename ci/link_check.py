#!/usr/bin/env python3
"""Link check: relative links in the docs must point at files in the repository.

Run in CI by `.github/workflows/docs.yml`.

Why only relative links: external URLs come and go with the remote site and
the network, and making them a blocking gate would turn CI red for nothing
(the convention here is standard library only, checking what we are
responsible for). A broken relative link is always ours; they break when
docs are split or renamed.

Rules:
- the relative path in `[text](target)` / `![alt](target)` must exist
  (for `file#anchor` only the file part is checked);
- `http(s)://`, `mailto:`, `#anchor` and site-absolute `/...` targets are
  skipped;
- code fences and inline code are not parsed;
- `--external` also sends a HEAD request to each http(s) link; the result is
  informational only (needs network, off by default).

Usage:
    python ci/link_check.py              # relative links only; exit 1 on problems
    python ci/link_check.py -v           # also print the number of markdown files scanned
    python ci/link_check.py --external   # also probe external links (informational)
    python ci/link_check.py --root DIR   # repository root given by hand

Read-only. Exit status: 0 = all resolve; 1 = a relative link points at a
missing file.
"""
from __future__ import annotations

import argparse
import os
import re
import sys
import urllib.parse
import urllib.request

SKIP_DIRS = {".git", "__pycache__", "node_modules"}
FENCE_RE = re.compile(r"^(\s*)(`{3,}|~{3,})")
INLINE_CODE_RE = re.compile(r"`+[^`]*`+")
LINK_RE = re.compile(r"!?\[[^\]]*\]\(\s*([^)\s]+?)(?:\s+\"[^\"]*\")?\s*\)")
SKIP_PREFIXES = ("http://", "https://", "mailto:", "#", "/", "ftp://")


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


def strip_code(text: str) -> list[tuple[int, str]]:
    """Drop code fences and inline code; return [(line number, remaining line)]."""
    out: list[tuple[int, str]] = []
    fence: str | None = None
    for lineno, line in enumerate(text.splitlines(), start=1):
        m = FENCE_RE.match(line)
        if m:
            marker = m.group(2)[0]
            if fence is None:
                fence = marker
            elif fence == marker:
                fence = None
            continue
        if fence is not None:
            continue
        out.append((lineno, INLINE_CODE_RE.sub("CODE", line)))
    return out


def external_ok(url: str) -> bool:
    req = urllib.request.Request(url, method="HEAD", headers={"User-Agent": "zt9612-link-check"})
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            return 200 <= resp.status < 400
    except Exception:
        return False


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser(description="relative link check")
    parser.add_argument("-v", "--verbose", action="store_true", help="print the number of files scanned")
    parser.add_argument("--external", action="store_true", help="also probe external links (informational)")
    parser.add_argument("--root", default=os.getcwd(), help="repository root (default: current directory)")
    args = parser.parse_args()

    root = find_root(args.root)
    problems: list[str] = []
    external: list[tuple[str, str]] = []
    scanned = 0
    checked = 0

    for path in iter_markdown(root):
        rel = os.path.relpath(path, root)
        scanned += 1
        with open(path, encoding="utf-8") as fh:
            text = fh.read()
        for lineno, line in strip_code(text):
            for target in LINK_RE.findall(line):
                if target.startswith(SKIP_PREFIXES):
                    if args.external and target.startswith(("http://", "https://")):
                        external.append((rel, target))
                    continue
                local = urllib.parse.unquote(target.split("#", 1)[0])
                if not local:
                    continue
                checked += 1
                resolved = os.path.normpath(os.path.join(os.path.dirname(path), local))
                if not os.path.exists(resolved):
                    problems.append(f"{rel}:{lineno}: relative link to a missing file: {target}")

    if args.verbose:
        print(f"scanned {scanned} markdown files, checked {checked} relative links (root: {root})")

    if args.external:
        bad: list[tuple[str, str]] = []
        for rel, url in external:
            if not external_ok(url):
                bad.append((rel, url))
        if bad:
            print(f"external links: {len(bad)}/{len(external)} unreachable (informational, not a failure)")
            for rel, url in bad:
                print(f"  note: {rel}: {url}")

    if problems:
        print(f"{len(problems)} broken link(s). Relative links must point at files that exist "
              f"(they break when docs are renamed or split).", file=sys.stderr)
        for item in problems:
            print(f"  {item}", file=sys.stderr)
        return 1

    print("OK: all relative links resolve to existing files")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
