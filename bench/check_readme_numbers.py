#!/usr/bin/env python3
"""Check that the benchmark numbers in README.md are those of bench/RESULTS.md.

The README's benchmark section lies between the lines `<!-- benchmark: begin -->` and
`<!-- benchmark: end -->`. Each table there must be part of a table of RESULTS.md: the same
heading, the same header row, and rows that RESULTS.md holds under that heading, byte for byte.
The text around the tables names no figure, apart from protocol revisions such as 2026-07-28, so
every number the section shows is a measured one.

    check_readme_numbers.py [README] [RESULTS]
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

BEGIN = "<!-- benchmark: begin -->"
END = "<!-- benchmark: end -->"
REVISION = re.compile(r"\b\d{4}-\d{2}-\d{2}\b")
DIGIT = re.compile(r"\d")


class Table:
    """A table under a heading: its header row and its rows."""

    def __init__(self, heading: str, header: str):
        self.heading = heading
        self.header = header
        self.rows: list[str] = []


def tables(lines: list[str]) -> list[Table]:
    """The tables of @p lines, each under the nearest heading above it."""
    found: list[Table] = []
    heading = ""
    current: Table | None = None
    for line in lines:
        if line.startswith("#"):
            heading = line.lstrip("#").strip()
            current = None
        elif line.startswith("|"):
            if current is None:
                current = Table(heading, line)
                found.append(current)
            elif not set(line) <= set("|-: "):
                current.rows.append(line)
        else:
            current = None
    return found


def section(readme: str) -> list[str] | None:
    lines = readme.splitlines()
    if BEGIN not in lines:
        return None
    start = lines.index(BEGIN) + 1
    if END not in lines[start:]:
        raise ValueError(f"README.md has {BEGIN} without {END}")
    return lines[start:lines.index(END, start)]


def problems(readme: str, results: str) -> list[str]:
    lines = section(readme)
    if lines is None:
        return []
    known: dict[tuple[str, str], set[str]] = {}
    for table in tables(results.splitlines()):
        known.setdefault((table.heading, table.header), set()).update(table.rows)
    found: list[str] = []
    for table in tables(lines):
        rows = known.get((table.heading, table.header))
        if rows is None:
            found.append(f"no table of RESULTS.md has the heading {table.heading!r} and the header "
                         f"{table.header!r}")
            continue
        found += [f"under {table.heading!r}, RESULTS.md has no row {row!r}"
                  for row in table.rows if row not in rows]
    for line in lines:
        if line.startswith(("|", "#")):
            continue
        if DIGIT.search(REVISION.sub("", line)):
            found.append(f"the text names a figure outside the tables: {line.strip()!r}")
    return found


def main() -> int:
    root = Path(__file__).resolve().parents[1]
    readme = Path(sys.argv[1]) if len(sys.argv) > 1 else root / "README.md"
    results = Path(sys.argv[2]) if len(sys.argv) > 2 else root / "bench" / "RESULTS.md"
    text = readme.read_text()
    try:
        if section(text) is None:
            print(f"{readme.name} has no benchmark section")
            return 0
        if not results.exists():
            print(f"check_readme_numbers.py: {readme.name} cites {results}, which does not exist",
                  file=sys.stderr)
            return 1
        found = problems(text, results.read_text())
    except ValueError as error:
        print(f"check_readme_numbers.py: {error}", file=sys.stderr)
        return 1
    for problem in found:
        print(f"check_readme_numbers.py: {problem}", file=sys.stderr)
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
