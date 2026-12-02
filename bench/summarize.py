#!/usr/bin/env python3
"""Turn a benchmark result folder into summary.json and RESULTS.md.

Each value in a table is the median over the rounds of the run. A cell that the gate excluded, or
that cannot run a workload, is a row with the reason in place of numbers. Results of different
runs are never combined: each folder is summarized on its own.

    summarize.py RESULT_FOLDER
"""

from __future__ import annotations

import json
import statistics
import sys
from pathlib import Path
from typing import Any, Iterable

CELL_ORDER = ("direct", "junction", "agentgateway", "docker-mcp-gateway")
ERA_TITLES = {"modern": "protocol revision 2026-07-28", "legacy": "protocol revision 2025-11-25"}
WORKLOAD_TITLES = {
    "echo": "tools/call, small result",
    "blob4k": "tools/call, 4 KiB result",
    "catalog": "tools/list of 1,002 tools from 20 servers",
}
MIB = 1 << 20


def spread(values: Iterable[float | None]) -> dict[str, float] | None:
    present = [value for value in values if value is not None]
    if not present:
        return None
    return {"median": statistics.median(present), "min": min(present), "max": max(present)}


def nested(rows: list[dict[str, Any]], *path: str) -> list[Any]:
    found = []
    for row in rows:
        value: Any = row
        for key in path:
            value = value.get(key) if isinstance(value, dict) else None
        found.append(value)
    return found


def group(results: list[dict[str, Any]], fields: dict[str, tuple[str, ...]]) -> dict[str, Any]:
    """One row from the rounds of a cell: medians of the fields of rounds that passed."""
    statuses = {result["status"] for result in results}
    if "failed" in statuses or "running" in statuses:
        failed = next(r for r in results if r["status"] in ("failed", "running"))
        return {"status": "failed", "error": failed.get("error", "did not finish"),
                "rounds": len(results)}
    if statuses != {"ok"}:
        first = next(r for r in results if r["status"] != "ok")
        return {"status": first["status"], "reason": first.get("reason", ""),
                "rounds": len(results)}
    row: dict[str, Any] = {"status": "ok", "rounds": len(results)}
    for name, path in fields.items():
        row[name] = spread(nested(results, *path))
    return row


LOAD_FIELDS = {
    "ops_per_s": ("ops_per_s",),
    "cpu_ms_per_op": ("cpu_ms_per_op",),
    "cpu_cores": ("cpu_cores",),
    "upstream_cpu_ms_per_op": ("upstream_cpu_ms_per_op",),
    "latency_p50_ms": ("latency_ms", "p50"),
    "latency_p95_ms": ("latency_ms", "p95"),
    "latency_p99_ms": ("latency_ms", "p99"),
    "dropped_iterations": ("dropped_iterations",),
    "memory_idle_bytes": ("memory_bytes", "idle"),
    "memory_p95_bytes": ("memory_bytes", "p95"),
    "memory_max_bytes": ("memory_bytes", "max"),
    "upstream_connections_per_1000_ops": ("upstream_connections_per_1000_ops",),
    "listed_tools": ("gate", "listed"),
}
SESSION_FIELDS = {
    "sessions_opened": ("sessions_opened",),
    "sessions_alive": ("sessions_alive",),
    "memory_idle_bytes": ("memory_bytes", "idle"),
    "memory_p95_bytes": ("memory_bytes", "p95"),
    "bytes_per_session": ("bytes_per_session",),
}
STARTUP_FIELDS = {
    "ready_median_s": ("ready_s", "median"),
    "ready_max_s": ("ready_s", "max"),
    "memory_one_session_bytes": ("memory_bytes", "one_session"),
    "memory_five_sessions_bytes": ("memory_bytes", "five_sessions"),
    "processes_one_session": ("processes", "one_session"),
    "processes_five_sessions": ("processes", "five_sessions"),
}


def load(folder: Path) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    manifest = json.loads((folder / "manifest.json").read_text())
    results = [json.loads(path.read_text()) for path in sorted(folder.glob("round-*/*/*/result.json"))]
    return manifest, results


def summarize(folder: Path) -> dict[str, Any]:
    manifest, results = load(folder)
    mode = manifest["mode"]
    summary: dict[str, Any] = {"mode": mode, "profile": manifest["profile"]["name"],
                               "status": manifest["status"], "folder": folder.name}
    if mode in ("capacity", "paced"):
        table: dict[str, Any] = {}
        keys = sorted({(r["era"], r["workload"], r["cell"]) for r in results})
        for era, workload, cell in keys:
            rows = [r for r in results if (r["era"], r["workload"], r["cell"]) == (era, workload, cell)]
            table.setdefault(era, {}).setdefault(workload, {})[cell] = group(rows, LOAD_FIELDS)
        summary[mode] = table
        if mode == "paced":
            summary["rates"] = manifest["settings"]["rates"]
    else:
        settings = manifest.get("settings", {})
        summary["settings"] = {key: settings.get(key) for key in ("count", "servers")}
        fields = SESSION_FIELDS if mode == "sessions" else STARTUP_FIELDS
        summary[mode] = {cell: group([r for r in results if r["cell"] == cell], fields)
                         for cell in sorted({r["cell"] for r in results})}
    return summary


def median(row: dict[str, Any], name: str) -> float | None:
    value = row.get(name)
    return value["median"] if value else None


def number(value: float | None, digits: int = 0) -> str:
    if value is None:
        return "-"
    return f"{value:,.{digits}f}"


def mib(value: float | None) -> str:
    return "-" if value is None else f"{value / MIB:,.1f}"


def ordered(by_cell: dict[str, Any]) -> list[tuple[str, dict[str, Any]]]:
    rank = {name: index for index, name in enumerate(CELL_ORDER)}
    return sorted(by_cell.items(), key=lambda item: rank.get(item[0], len(rank)))


def not_measured(cell: str, row: dict[str, Any], columns: int) -> str:
    text = row.get("reason") or row.get("error") or row["status"]
    label = "not supported" if row["status"] == "unsupported" else row["status"]
    return f"| {cell} | {label}: {text} |" + " |" * (columns - 2)


def capacity_tables(table: dict[str, Any]) -> list[str]:
    lines = []
    for era in ("modern", "legacy"):
        for workload, by_cell in sorted(table.get(era, {}).items()):
            lines += [f"### {WORKLOAD_TITLES.get(workload, workload)}, {ERA_TITLES[era]}", "",
                      "| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | "
                      "Latency p50 / p99 ms | Upstream connections per 1,000 operations |",
                      "|---|---:|---:|---:|---:|---:|"]
            for cell, row in ordered(by_cell):
                if row["status"] != "ok":
                    lines.append(not_measured(cell, row, 6))
                    continue
                latency = (f"{number(median(row, 'latency_p50_ms'), 2)} / "
                           f"{number(median(row, 'latency_p99_ms'), 2)}")
                lines.append(
                    f"| {cell} | {number(median(row, 'ops_per_s'))} | "
                    f"{number(median(row, 'cpu_ms_per_op'), 3)} | "
                    f"{mib(median(row, 'memory_p95_bytes'))} | {latency} | "
                    f"{number(median(row, 'upstream_connections_per_1000_ops'), 1)} |")
            lines.append("")
    return lines


def paced_tables(summary: dict[str, Any]) -> list[str]:
    lines = []
    for era in ("modern", "legacy"):
        for workload, by_cell in sorted(summary["paced"].get(era, {}).items()):
            rate = summary["rates"].get(era, {}).get(workload)
            direct = by_cell.get("direct", {})
            lines += [f"### {WORKLOAD_TITLES.get(workload, workload)}, {ERA_TITLES[era]}, "
                      f"{number(rate)} operations/s", "",
                      "| Cell | Latency p50 / p95 / p99 ms | Added p50 / p99 ms | "
                      "CPU ms per operation | Memory p95 MiB | Not started on time |",
                      "|---|---:|---:|---:|---:|---:|"]
            for cell, row in ordered(by_cell):
                if row["status"] != "ok":
                    lines.append(not_measured(cell, row, 6))
                    continue
                latency = " / ".join(number(median(row, f"latency_{p}_ms"), 2)
                                     for p in ("p50", "p95", "p99"))
                added = "-"
                if cell != "direct" and direct.get("status") == "ok":
                    added = " / ".join(
                        number(median(row, f"latency_{p}_ms") - median(direct, f"latency_{p}_ms"), 2)
                        for p in ("p50", "p99"))
                lines.append(f"| {cell} | {latency} | {added} | "
                             f"{number(median(row, 'cpu_ms_per_op'), 3)} | "
                             f"{mib(median(row, 'memory_p95_bytes'))} | "
                             f"{number(median(row, 'dropped_iterations'))} |")
            lines.append("")
    return lines


def sessions_table(by_cell: dict[str, Any]) -> list[str]:
    lines = ["| Cell | Sessions held | Memory idle MiB | Memory held p95 MiB | "
             "Bytes per session |", "|---|---:|---:|---:|---:|"]
    for cell, row in ordered(by_cell):
        if row["status"] != "ok":
            lines.append(not_measured(cell, row, 5))
            continue
        lines.append(f"| {cell} | {number(median(row, 'sessions_alive'))} | "
                     f"{mib(median(row, 'memory_idle_bytes'))} | "
                     f"{mib(median(row, 'memory_p95_bytes'))} | "
                     f"{number(median(row, 'bytes_per_session'))} |")
    return lines + [""]


def startup_table(by_cell: dict[str, Any]) -> list[str]:
    lines = ["| Cell | Ready median / max s | Memory after 1 / 5 sessions MiB | "
             "Processes after 1 / 5 sessions |", "|---|---:|---:|---:|"]
    for cell, row in ordered(by_cell):
        if row["status"] != "ok":
            lines.append(not_measured(cell, row, 4))
            continue
        lines.append(
            f"| {cell} | {number(median(row, 'ready_median_s'), 2)} / "
            f"{number(median(row, 'ready_max_s'), 2)} | "
            f"{mib(median(row, 'memory_one_session_bytes'))} / "
            f"{mib(median(row, 'memory_five_sessions_bytes'))} | "
            f"{number(median(row, 'processes_one_session'))} / "
            f"{number(median(row, 'processes_five_sessions'))} |")
    return lines + [""]


def markdown(summary: dict[str, Any]) -> str:
    mode = summary["mode"]
    lines = [f"## {mode} ({summary['profile']} profile, {summary['folder']}, {summary['status']})",
             ""]
    if mode == "capacity":
        lines += capacity_tables(summary["capacity"])
    elif mode == "paced":
        lines += paced_tables(summary)
    elif mode == "sessions":
        count = summary.get("settings", {}).get("count")
        lines += [f"### {number(count)} idle sessions of {ERA_TITLES['legacy']}", ""]
        lines += sessions_table(summary["sessions"])
    else:
        servers = summary.get("settings", {}).get("servers")
        lines += [f"### Start with {number(servers)} launched servers", ""]
        lines += startup_table(summary["startup"])
    return "\n".join(lines).rstrip() + "\n"


def write(folder: Path) -> dict[str, Any]:
    summary = summarize(folder)
    (folder / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    (folder / "RESULTS.md").write_text(markdown(summary))
    return summary


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__.strip().split("\n\n")[-1].strip(), file=sys.stderr)
        return 2
    folder = Path(sys.argv[1])
    write(folder)
    print((folder / "RESULTS.md").read_text(), end="")
    return 0


if __name__ == "__main__":
    sys.exit(main())
