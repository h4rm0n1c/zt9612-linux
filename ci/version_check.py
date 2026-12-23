#!/usr/bin/env python3
"""Version consistency check: there is one version, and any drift is caught.

Reads only tracked files: dkms.conf, driver/zt9612.c, CHANGELOG.md,
README.md and INSTALL.md.

Usage:
    python ci/version_check.py             # report problems only; exit 1 if any
    python ci/version_check.py -v          # also print every version claim
    python ci/version_check.py --root DIR  # repository root given by hand

Claims checked:
  1. `PACKAGE_VERSION="x.y.z"` in `dkms.conf`, the reference (it decides
     which version `dkms install zt9612/<version>` installs);
  2. `MODULE_VERSION("x.y.z")` in `driver/zt9612.c`;
  3. a version in the `driver/zt9612.c` header comment (`vX.Y.Z` or
     "version X.Y.Z"), if there is one;
  4. the latest released `CHANGELOG.md` section, `## [x.y.z] - date`
     (`[Unreleased]` does not count);
  5. version statements in `README.md` and `INSTALL.md`: "Version x.y.z",
     "current version / latest release x.y.z" and DKMS package names
     `zt9612/x.y.z`. The Chinese labels of the upstream project's docs
     (当前版本, 最新发布, ...) are still accepted. A forward-looking version
     ("in development", "next release" x.y.z) is only a note, not a failure.

Repository root: the current directory if it holds dkms.conf or
driver/zt9612.c (the checkout root in CI), otherwise the parent of `ci/`,
so it also runs in an exported tree (`git archive HEAD | tar -x -C DIR`).

Read-only. Exit status: 0 = all claims agree; 1 = a mismatch or a missing
source of truth.
"""
from __future__ import annotations

import io
import os
import re
import sys

DKMS_CONF = "dkms.conf"
DRIVER = os.path.join("driver", "zt9612.c")
CHANGELOG = "CHANGELOG.md"
README = "README.md"
INSTALL = "INSTALL.md"

# Versions are x.y.z (all 0.x milestone versions here have three parts)
VERSION_RE = re.compile(r"v?(\d+\.\d+\.\d+)")
# Statements in README.md / INSTALL.md that must match: (label, regex with
# the version in group 1). Kept tight so that kernel versions and the like
# are not mistaken for the driver version.
DOC_HARD = (
    ("Version x.y.z",
     re.compile(r"(?:^|[.!?|:]\s*|\*\*)Version\s+v?(\d+\.\d+\.\d+)")),
    ("current / latest / released version",
     re.compile(r"\b(?:current|latest|released)\s+(?:version|release)\b[^\d\n]{0,12}?v?(\d+\.\d+\.\d+)",
                re.IGNORECASE)),
    ("DKMS package zt9612/x.y.z",
     re.compile(r"\bzt9612/v?(\d+\.\d+\.\d+)")),
)
# Forward-looking versions (next milestone): a note, not a failure
DOC_SOFT = (
    ("in development / next release",
     re.compile(r"\b(?:in development|next release|next milestone|planned release)\b[^\d\n]{0,12}?v?(\d+\.\d+\.\d+)",
                re.IGNORECASE)),
)
# Chinese labels from the upstream project's docs (and its CHANGELOG
# history); the version may follow anywhere later on the line, as before.
DOC_HARD_ZH = ("当前版本", "当前发布", "最新发布", "最新版本", "发布版本")
DOC_SOFT_ZH = ("开发中", "下一里程碑", "下一个里程碑", "计划发布")
# Version in the driver's header comment (vX.Y.Z, or "version X.Y.Z")
HEAD_VERSION_RE = re.compile(r"(?:[Vv]ersion)[^\n]{0,12}?v?(\d+\.\d+\.\d+)|v(\d+\.\d+\.\d+)")

problems: list[str] = []
notes: list[str] = []


class Claim:
    """One version claim: file, line, wording, version."""

    __slots__ = ("value", "path", "lineno", "label")

    def __init__(self, value: str, path: str, lineno: int, label: str) -> None:
        self.value = value
        self.path = path
        self.lineno = lineno
        self.label = label

    def where(self, root: str) -> str:
        return f"{rel(root, self.path)}:{self.lineno}"


def rel(root: str, path: str) -> str:
    return os.path.relpath(path, root).replace(os.sep, "/")


def read_lines(path: str) -> list[str]:
    with open(path, "rb") as fh:
        return fh.read().decode("utf-8", errors="replace").splitlines()


def find_root() -> str:
    """Repository root: the current directory if it looks like one, else the parent of ci/."""
    cwd = os.getcwd()
    if os.path.isfile(os.path.join(cwd, DKMS_CONF)) or os.path.isfile(os.path.join(cwd, DRIVER)):
        return cwd
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def collect_dkms(root: str) -> Claim | None:
    path = os.path.join(root, DKMS_CONF)
    if not os.path.isfile(path):
        problems.append(f"[version] {DKMS_CONF}: missing, cannot check `PACKAGE_VERSION`")
        return None
    for lineno, line in enumerate(read_lines(path), 1):
        match = re.search(r"^\s*PACKAGE_VERSION\s*=\s*[\"']?" + VERSION_RE.pattern, line)
        if match:
            return Claim(match.group(1), path, lineno, "`PACKAGE_VERSION`")
    problems.append(f"[version] {DKMS_CONF}: no `PACKAGE_VERSION=\"x.y.z\"` (the reference version is missing)")
    return None


def collect_driver(root: str, claims: list[Claim]) -> None:
    path = os.path.join(root, DRIVER)
    if not os.path.isfile(path):
        problems.append(f"[version] {rel(root, path)}: missing, cannot check `MODULE_VERSION()`")
        return
    lines = read_lines(path)
    for lineno, line in enumerate(lines, 1):
        match = re.search(r"MODULE_VERSION\s*\(\s*[\"']" + VERSION_RE.pattern, line)
        if match:
            claims.append(Claim(match.group(1), path, lineno, "`MODULE_VERSION()`"))
    # a version in the header comment (up to the first */) is a claim too
    head: list[str] = []
    for line in lines:
        head.append(line)
        if "*/" in line:
            break
    head_text = "\n".join(head)
    match = HEAD_VERSION_RE.search(head_text)
    if match:
        value = match.group(1) or match.group(2)
        lineno = head_text[: match.start()].count("\n") + 1
        claims.append(Claim(value, path, lineno, "header comment version"))
    else:
        notes.append(f"[version note] {rel(root, path)}: no version in the header comment (skipped)")


def collect_changelog(root: str) -> Claim | None:
    path = os.path.join(root, CHANGELOG)
    if not os.path.isfile(path):
        problems.append(f"[version] {CHANGELOG}: missing, cannot check the latest released section")
        return None
    for lineno, line in enumerate(read_lines(path), 1):
        # `## [Unreleased]` and `## [x.y.z] - date`: only the latter; the first is the latest release
        match = re.match(r"##\s*\[(\d+\.\d+\.\d+)\]\s*-\s*\S+", line)
        if match:
            return Claim(match.group(1), path, lineno, "latest released section")
    problems.append(f"[version] {CHANGELOG}: no released section `## [x.y.z] - date`")
    return None


def scan_doc(root: str, name: str, claims: list[Claim], required: bool) -> None:
    path = os.path.join(root, name)
    if not os.path.isfile(path):
        if required:
            problems.append(f"[version] {name}: missing, cannot check its version statements")
        else:
            notes.append(f"[version note] {name}: missing (skipped)")
        return
    hard: dict[tuple[int, str], Claim] = {}
    soft: dict[tuple[int, str], Claim] = {}
    for lineno, line in enumerate(read_lines(path), 1):
        for bucket, patterns in ((hard, DOC_HARD), (soft, DOC_SOFT)):
            for label, pattern in patterns:
                for match in pattern.finditer(line):
                    bucket.setdefault((lineno, match.group(1)),
                                      Claim(match.group(1), path, lineno, f"\"{label}\""))
        for bucket, words in ((hard, DOC_HARD_ZH), (soft, DOC_SOFT_ZH)):
            for word in words:
                pos = line.find(word)
                if pos < 0:
                    continue
                match = VERSION_RE.search(line, pos + len(word))
                if match:
                    bucket.setdefault((lineno, match.group(1)),
                                      Claim(match.group(1), path, lineno, f"\"{word}\""))
    claims.extend(hard.values())
    for item in soft.values():
        notes.append(f"[version note] {item.where(root)} {item.label} says {item.value} "
                     f"(forward-looking, not enforced)")
    if not hard:
        notes.append(f"[version note] {name}: no version statement found (skipped)")


def main() -> int:
    root, verbose = parse_args(sys.argv[1:])
    claims: list[Claim] = []
    dkms = collect_dkms(root)
    if dkms:
        claims.append(dkms)
    collect_driver(root, claims)
    changelog = collect_changelog(root)
    if changelog:
        claims.append(changelog)
    scan_doc(root, README, claims, required=True)
    scan_doc(root, INSTALL, claims, required=False)

    # reference: PACKAGE_VERSION in dkms.conf (majority vote only without it)
    base = dkms
    if base is None and claims:
        votes: dict[str, int] = {}
        for item in claims:
            votes[item.value] = votes.get(item.value, 0) + 1
        winner = max(votes, key=lambda key: votes[key])
        base = next(item for item in claims if item.value == winner)

    for item in claims:
        if base is not None and item is not base and item.value != base.value:
            problems.append(
                f"[version] {item.where(root)} {item.label} says {item.value}, "
                f"but the reference {base.where(root)} {base.label} is {base.value}")

    out = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
    if problems:
        print(f"{len(problems)} problem(s):", file=out)
        for item in problems:
            print("  " + item, file=out)
    else:
        value = base.value if base else "?"
        sources = ", ".join(item.where(root) for item in claims)
        print(f"OK: version {value} agrees in all {len(claims)} claims: {sources}", file=out)
    if verbose:
        print(f"\n{len(claims)} version claim(s):", file=out)
        for item in claims:
            print(f"  - {item.where(root)} {item.label} = {item.value}", file=out)
        if notes:
            print(f"\n{len(notes)} note(s):", file=out)
            for item in notes:
                print("  " + item, file=out)
    out.flush()
    return 1 if problems else 0


def parse_args(argv: list[str]) -> tuple[str, bool]:
    root, verbose = None, False
    index = 0
    while index < len(argv):
        if argv[index] == "--root" and index + 1 < len(argv):
            root = os.path.abspath(argv[index + 1])
            index += 2
            continue
        if argv[index] in ("-v", "--verbose"):
            verbose = True
        index += 1
    return root or find_root(), verbose


if __name__ == "__main__":
    sys.exit(main())
