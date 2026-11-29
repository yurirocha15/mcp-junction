#!/usr/bin/env python3
"""Check a gateway image end to end: it starts, is ready, serves a call, and stops on SIGTERM.

The image serves the benchmark's upstream server, which runs in a container of its own.

    smoke_image.py --image mcp-junction:ci --upstream-image junction-bench-upstream:ci
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

import cells
import verify_gateway

READY_WITHIN_S = 30
STOPPED_WITHIN_S = 25


def docker(*args: str) -> str:
    return subprocess.run(["docker", *args], check=True, text=True, capture_output=True).stdout


def ready() -> bool:
    url = f"http://127.0.0.1:{cells.ADMIN_PORT}/readyz"
    try:
        with urllib.request.urlopen(url, timeout=2) as response:
            return response.status == 200
    except (urllib.error.URLError, OSError):
        return False


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--image", required=True)
    parser.add_argument("--upstream-image", required=True)
    args = parser.parse_args()
    workload = cells.WORKLOADS["echo"]
    cell = cells.CELLS["junction"]
    names = ("smoke-upstream", "smoke-gateway")
    failures = []
    with tempfile.TemporaryDirectory(dir=Path.cwd()) as scratch:
        config = cells.write_config(cell, workload, Path(scratch) / "config")
        try:
            docker("run", "-d", "--name", names[0], "--network", "host", args.upstream_image,
                   *cells.upstream_command(workload))
            started = time.monotonic()
            docker("run", "-d", "--name", names[1], "--network", "host",
                   *cell.run_args(config, args.image, os.getuid(), os.getgid()))
            while not ready() and time.monotonic() - started < READY_WITHIN_S:
                time.sleep(0.2)
            took = time.monotonic() - started
            if not ready():
                failures.append(f"not ready within {READY_WITHIN_S} s")
            else:
                print(f"ready after {took:.2f} s")
                for era in cells.ERAS:
                    result = verify_gateway.gate(cell, era, workload)
                    print(f"{era}: {result.to_json()}")
                    if not result.ok:
                        failures.append(f"{era}: {result.reason}")
            stopping = time.monotonic()
            docker("kill", "--signal", "TERM", names[1])
            code = docker("wait", names[1]).strip()
            stopped = time.monotonic() - stopping
            print(f"stopped after {stopped:.2f} s with status {code}")
            if stopped > STOPPED_WITHIN_S:
                failures.append(f"took {stopped:.1f} s to stop")
            if code != "0":
                failures.append(f"exited with status {code}")
        finally:
            print(subprocess.run(["docker", "logs", names[1]], text=True, capture_output=True,
                                 check=False).stderr, end="")
            for name in names:
                subprocess.run(["docker", "rm", "-f", name], capture_output=True, check=False)
    for failure in failures:
        print(f"FAILED: {failure}", file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
