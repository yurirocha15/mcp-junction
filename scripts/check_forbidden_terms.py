#!/usr/bin/env python3
"""Fail when tracked files or commit messages hold internal tracking identifiers or tool markers.

Usage: check_forbidden_terms.py [--log-range BASE..HEAD]

Every tracked text file is read, and with --log-range the subject and body of every commit in
the range. Each match is printed as file:line: text, and the exit status is 1 when there is one.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys

PATTERNS = [
    (re.compile(r"\b[A-Z]{1,3}[0-9]{1,2}[a-z]?-[0-9]+\b"), "tracking identifier"),
    (re.compile(r"\b(?:G|D|M|T)-?[0-9]{1,2}[ab]?\b"), "tracking identifier"),
    (re.compile(r"\b(?:T|AR|CR)[0-9]?-[0-9A-Za-z]+"), "review key"),
    (re.compile(r"\bspike\b", re.IGNORECASE), "internal wording"),
    (re.compile("Co-" "Authored-By|Generated with|\\bCl" "aude\\b"), "tool marker"),
]

# The checker itself names the patterns it looks for.
SKIPPED = {"scripts/check_forbidden_terms.py"}


def tracked_files() -> list[str]:
    output = subprocess.run(["git", "ls-files", "-z"], check=True, capture_output=True).stdout
    return [name for name in output.decode().split("\0") if name and name not in SKIPPED]


def scan(origin: str, text: str) -> list[str]:
    problems = []
    for number, line in enumerate(text.splitlines(), start=1):
        for pattern, kind in PATTERNS:
            match = pattern.search(line)
            if match:
                problems.append(f"{origin}:{number}: {kind} {match.group(0)!r}: {line.strip()}")
    return problems


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--log-range", help="commits whose messages are checked, as BASE..HEAD")
    args = parser.parse_args()

    problems: list[str] = []
    for name in tracked_files():
        try:
            with open(name, encoding="utf-8") as handle:
                text = handle.read()
        except (UnicodeDecodeError, IsADirectoryError, FileNotFoundError):
            continue
        problems.extend(scan(name, text))

    if args.log_range and not args.log_range.startswith("0000000000000000000000000000000000000000"):
        log = subprocess.run(
            ["git", "log", "--format=%H%n%s%n%b%n", args.log_range],
            check=True,
            capture_output=True,
            text=True,
        ).stdout
        problems.extend(scan(f"commits {args.log_range}", log))

    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
