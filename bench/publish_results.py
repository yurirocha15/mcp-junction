#!/usr/bin/env python3
"""Write the results of one official run, its four mode folders, as one RESULTS.md.

The folders must be official runs of the same gateway, SDK and images that finished. The file
starts with what the manifests record about the run and holds each mode's tables as
summarize.py writes them, so the README can cite rows of it (see check_readme_numbers.py).

    publish_results.py OUT_FILE FOLDER...
"""

from __future__ import annotations

import json
import sys
from pathlib import Path
from typing import Any

import summarize

MODES = ("capacity", "paced", "sessions", "startup")
# Manifest values that must be the same in every folder of one run.
SAME = (("junction", "commit"), ("sdk", "commit"), ("harness", "commit"), ("competitors",),
        ("k6", "image"), ("host", "cpu_model"), ("limits",), ("cpu_sets",), ("profile",))
IMAGES = ("junction", "junction-stdio", "upstream", "agentgateway", "agentgateway-stdio",
          "docker-mcp-gateway")


class RunError(Exception):
    """The folders are not one finished official run."""


def value(manifest: dict[str, Any], path: tuple[str, ...]) -> Any:
    found: Any = manifest
    for key in path:
        found = found.get(key) if isinstance(found, dict) else None
    return found


def image_ids(manifest: dict[str, Any]) -> dict[str, Any]:
    images = manifest.get("images", {})
    return {name: images[name].get("id") for name in IMAGES if name in images}


def check(manifests: dict[str, dict[str, Any]]) -> None:
    missing = [mode for mode in MODES if mode not in manifests]
    if missing:
        raise RunError("missing modes: " + ", ".join(missing))
    first = manifests[MODES[0]]
    for mode, manifest in manifests.items():
        if manifest["profile"]["name"] != "official":
            raise RunError(f"{mode} ran the {manifest['profile']['name']} profile")
        if manifest["status"] != "complete":
            raise RunError(f"{mode} did not complete: {manifest['status']}")
        if manifest["junction"].get("dirty"):
            raise RunError(f"{mode} measured an uncommitted tree")
        for path in SAME:
            if value(manifest, path) != value(first, path):
                raise RunError(f"{mode} differs from {MODES[0]} in {'.'.join(path)}")
        if image_ids(manifest) != image_ids(first):
            raise RunError(f"{mode} ran other images than {MODES[0]}")


def header(manifest: dict[str, Any], started: str, finished: str) -> list[str]:
    profile = manifest["profile"]
    host = manifest["host"]
    limits = manifest["limits"]
    competitors = manifest["competitors"]
    gib = 1 << 30
    return [
        "# Benchmark results",
        "",
        f"The official run of `bench/run_gateway.py` from {started} to {finished}: mcp-junction "
        f"{manifest['junction']['commit'][:12]} with mcp-cpp-sdk {manifest['sdk']['commit'][:12]}, "
        f"agentgateway {competitors['agentgateway']['version']}, docker/mcp-gateway "
        f"{competitors['docker-mcp-gateway']['version']}, and k6 {manifest['k6']['version']}.",
        "",
        f"Host: {host['cpu_model']}, {host['cpus']} CPUs, Linux {host['kernel']}, Docker "
        f"{host['docker']}. Each gateway gets {limits['gateway']['cpus']} CPUs and "
        f"{limits['gateway']['memory_bytes'] / gib:g} GiB, the upstream {limits['upstream']['cpus']} "
        f"CPUs, and k6 {limits['k6']['cpus']} CPUs with {limits['k6']['vus']} clients. Each value is "
        f"the median of {profile['rounds']} rounds of {profile['measure_s']} seconds after "
        f"{profile['warmup_s']} seconds of warmup, with the cells in a different order each round.",
        "",
    ]


def publish(out: Path, folders: list[Path]) -> None:
    manifests: dict[str, dict[str, Any]] = {}
    for folder in folders:
        manifest = json.loads((folder / "manifest.json").read_text())
        if manifest["mode"] in manifests:
            raise RunError(f"two {manifest['mode']} folders")
        manifests[manifest["mode"]] = manifest
    check(manifests)
    started = min(manifest["started"] for manifest in manifests.values())
    finished = max(manifest["finished"] for manifest in manifests.values())
    lines = header(manifests[MODES[0]], started, finished)
    by_mode = {json.loads((folder / "manifest.json").read_text())["mode"]: folder
               for folder in folders}
    for mode in MODES:
        lines.append(summarize.markdown(summarize.write(by_mode[mode])).rstrip())
        lines.append("")
    out.write_text("\n".join(lines))


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__.strip().split("\n\n")[-1].strip(), file=sys.stderr)
        return 2
    try:
        publish(Path(sys.argv[1]), [Path(folder) for folder in sys.argv[2:]])
    except RunError as error:
        print(f"publish_results.py: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
