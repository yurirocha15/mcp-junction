#!/usr/bin/env python3
"""Fetch the scripts the benchmark reuses from the SDK's benchmark, at the SDK commit the gateway
builds against.

The scripts land in bench/.harness/<commit>/ with a harness.json that records each file's SHA-256.
They are used unmodified: collect_stats.py samples a container or the host,
validate_resource_headroom.py checks that the shared resources were not saturated, and
benchmark_order.py puts the cells of each round in a counterbalanced order.
"""

from __future__ import annotations

import hashlib
import json
import re
import sys
import urllib.request
from pathlib import Path

BENCH = Path(__file__).resolve().parent
REPO = BENCH.parent
SDK_REPOSITORY = "yurirocha15/mcp-cpp-sdk"
FILES = ("collect_stats.py", "validate_resource_headroom.py", "benchmark_order.py")


def sdk_pin(cmakelists: Path = REPO / "CMakeLists.txt") -> str:
    match = re.search(r'set\(_junction_sdk_pin "([0-9a-f]{40})"\)', cmakelists.read_text())
    if not match:
        raise RuntimeError(f"no SDK pin in {cmakelists}")
    return match.group(1)


def harness_dir(commit: str) -> Path:
    return BENCH / ".harness" / commit


def fetch(commit: str) -> Path:
    directory = harness_dir(commit)
    record = directory / "harness.json"
    if record.exists():
        return directory
    directory.mkdir(parents=True, exist_ok=True)
    hashes = {}
    for name in FILES:
        url = f"https://raw.githubusercontent.com/{SDK_REPOSITORY}/{commit}/benchmark/{name}"
        with urllib.request.urlopen(url, timeout=60) as response:
            content = response.read()
        (directory / name).write_bytes(content)
        hashes[name] = hashlib.sha256(content).hexdigest()
    record.write_text(json.dumps({"repository": SDK_REPOSITORY, "commit": commit,
                                  "sha256": hashes}, indent=2) + "\n")
    return directory


def main() -> int:
    print(fetch(sdk_pin()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
