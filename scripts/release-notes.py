#!/usr/bin/env python3
"""Print one CHANGELOG section, for use as the GitHub release body.

`gh release create --generate-notes` only lists commits, and this repo keeps
its actual "what changed" prose in CHANGELOG.md — so every release page
history looked like a single `**Full Changelog**: .../compare/...` line. CI
passes the tag here instead:

    scripts/release-notes.py v0.16.9 > notes.md
    scripts/release-notes.py --prev v0.16.9    # -> v0.16.8 (the next heading)

`--prev` exists so release.yml can append the compare link without needing
tags in the checkout (actions/checkout is shallow by default).

Output is the body under `## [0.16.9]` (the `- 2026-12-15` date suffix is
optional in the heading), with surrounding blank lines trimmed. An unknown
version prints nothing and exits 0 — release.yml treats an empty file as "no
section, fall back to --generate-notes", so an untagged hotfix still gets a
release instead of a failure.
"""
import pathlib
import re
import sys


def main() -> int:
    args = sys.argv[1:]
    want_prev = bool(args) and args[0] == "--prev"
    if want_prev:
        args = args[1:]
    if len(args) != 1:
        print("usage: release-notes.py [--prev] <version>", file=sys.stderr)
        return 2

    want = args[0].lstrip("v")
    path = pathlib.Path(__file__).resolve().parent.parent / "CHANGELOG.md"
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError as exc:
        print(f"release-notes: {exc}", file=sys.stderr)
        return 2

    body = []
    prev = None
    started = False
    for line in lines:
        if not started:
            if line.startswith(f"## [{want}]"):
                started = True
            continue
        if line.startswith("## ["):
            m = re.match(r"## \[([^\]]+)\]", line)
            if m and m.group(1) != "Unreleased":
                prev = m.group(1)
            break
        body.append(line)

    if want_prev:
        if prev:
            print(f"v{prev}")
        return 0

    while body and not body[0].strip():
        body.pop(0)
    while body and not body[-1].strip():
        body.pop()

    if body:
        print("\n".join(body))
    return 0


if __name__ == "__main__":
    sys.exit(main())