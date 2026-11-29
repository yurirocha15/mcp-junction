#!/usr/bin/env python3
"""Run the gateway benchmark.

    run_gateway.py prepare                  build and pull the images, fetch the reused scripts
    run_gateway.py capacity [options]       operations a second with 50 clients that never wait
    run_gateway.py paced --rate-from DIR    latency at half the lowest capacity of a capacity run
    run_gateway.py sessions [options]       memory held by idle legacy sessions
    run_gateway.py startup [options]        time until a gateway that launches 8 servers is ready

Every process runs in a container on the host network. The gateway gets 2 CPUs on physical cores
of their own and 2 GiB; the upstream servers 4 CPUs and 2 GiB; k6 and the rest of the host share
the CPUs left. The gateway's CPU time comes from its cgroup, so it counts every thread and child.

Each run writes a directory holding manifest.json, one result.json per cell and round, the raw
files behind them, and summary.json and RESULTS.md (see summarize.py).
"""

from __future__ import annotations

import argparse
import fcntl
import json
import os
import platform
import signal
import socket
import statistics
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import asdict, dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

import cells
import fetch_harness
import summarize
import verify_gateway

BENCH = Path(__file__).resolve().parent
REPO = BENCH.parent
PINS = json.loads((BENCH / "pins.json").read_text())
# The SDK's benchmark takes the same lock, so an SDK run and a gateway run never overlap.
LOCK = Path("/tmp/mcp-cpp-sdk-benchmark.lock")
SYSFS_CPU = Path("/sys/devices/system/cpu")
CGROUP = Path("/sys/fs/cgroup")
GIB = 1 << 30
GATEWAY_MEMORY = 2 * GIB
UPSTREAM_MEMORY = 2 * GIB
K6_MEMORY = 4 * GIB
VUS = 50
NAMES = {"upstream": "mcpj-bench-upstream", "gateway": "mcpj-bench-gateway", "k6": "mcpj-bench-k6"}
OPEN_FILES = 65536
# The SDK's default limit on legacy sessions, which the gateway does not change.
JUNCTION_MAX_SESSIONS = 10000


@dataclass(frozen=True)
class Profile:
    rounds: int
    warmup_s: int
    measure_s: int
    hold_s: int
    starts: int


PROFILES = {
    "validate": Profile(rounds=1, warmup_s=10, measure_s=30, hold_s=30, starts=3),
    "official": Profile(rounds=3, warmup_s=30, measure_s=300, hold_s=120, starts=10),
}


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def run(command: list[str], check: bool = True, **kwargs: Any) -> subprocess.CompletedProcess:
    return subprocess.run(command, check=check, text=True, capture_output=True, **kwargs)


# --- CPU partition ----------------------------------------------------------------------------


def parse_cpu_list(value: str) -> set[int]:
    cpus: set[int] = set()
    for part in value.strip().split(","):
        if part:
            low, _, high = part.partition("-")
            cpus.update(range(int(low), int(high or low) + 1))
    return cpus


def read_siblings(cpus: set[int], sysfs: Path = SYSFS_CPU) -> dict[int, frozenset[int]]:
    siblings = {}
    for cpu in cpus:
        path = sysfs / f"cpu{cpu}" / "topology" / "thread_siblings_list"
        try:
            siblings[cpu] = frozenset(parse_cpu_list(path.read_text()) | {cpu})
        except FileNotFoundError:
            siblings[cpu] = frozenset({cpu})
    return siblings


def partition(cpus: set[int], siblings: dict[int, frozenset[int]], gateway: int = 2,
              upstream: int = 4) -> dict[str, list[int]]:
    """Give the gateway and then the upstream one CPU on each of their own physical cores.

    The highest-numbered cores go to the gateway, the next ones to the upstream. The other hardware
    threads of those cores stay idle; every CPU left is shared by k6 and the host.
    """
    cores: dict[frozenset[int], set[int]] = {}
    for cpu in cpus:
        cores.setdefault(siblings.get(cpu, frozenset({cpu})), set()).add(cpu)
    ranked = sorted(cores.values(), key=max, reverse=True)
    if len(ranked) <= gateway + upstream:
        raise ValueError(f"{len(ranked)} physical cores cannot give the gateway {gateway} and the "
                         f"upstream {upstream} and leave any to share")
    chosen = ranked[:gateway + upstream]
    gateway_cpus = sorted(min(core) for core in chosen[:gateway])
    upstream_cpus = sorted(min(core) for core in chosen[gateway:])
    reserved = set().union(*chosen) - set(gateway_cpus) - set(upstream_cpus)
    shared = cpus - set().union(*chosen)
    return {"gateway": gateway_cpus, "upstream": upstream_cpus, "reserved": sorted(reserved),
            "shared": sorted(shared)}


def cpu_list(cpus: list[int]) -> str:
    return ",".join(str(cpu) for cpu in cpus)


# --- Images -----------------------------------------------------------------------------------


def git(*args: str) -> str:
    return run(["git", "-C", str(REPO), *args]).stdout.strip()


def source_state() -> dict[str, Any]:
    commit = git("rev-parse", "HEAD")
    dirty = bool(git("status", "--porcelain", "--untracked-files=no"))
    return {"commit": commit, "dirty": dirty, "tag": commit[:12] + ("-dirty" if dirty else "")}


def image_refs(tag: str) -> dict[str, str]:
    return {
        "upstream": f"mcpj-bench/upstream:{tag}",
        "junction": f"mcpj-bench/junction:{tag}",
        "junction-stdio": f"mcpj-bench/junction-stdio:{tag}",
        "agentgateway": PINS["agentgateway"]["image"],
        "agentgateway-stdio": f"mcpj-bench/agentgateway-stdio:{tag}",
        "docker-mcp-gateway": PINS["docker-mcp-gateway"]["image"],
        "k6": PINS["k6"]["image"],
    }


def inspect_image(ref: str) -> dict[str, Any]:
    info = json.loads(run(["docker", "image", "inspect", ref]).stdout)[0]
    return {"ref": ref, "id": info["Id"], "repo_digests": info.get("RepoDigests", []),
            "size_bytes": info.get("Size")}


def cmd_prepare(args: argparse.Namespace) -> int:
    state = source_state()
    refs = image_refs(state["tag"])
    jobs = ["--build-arg", f"BUILD_JOBS={args.build_jobs}"]
    steps = [
        ["docker", "build", *jobs, "-f", str(BENCH / "upstream" / "Dockerfile"), "-t",
         refs["upstream"], str(REPO)],
        ["docker", "build", *jobs, "-f", str(REPO / "Dockerfile"), "-t", refs["junction"],
         str(REPO)],
        ["docker", "pull", refs["agentgateway"]],
        ["docker", "pull", refs["docker-mcp-gateway"]],
        ["docker", "pull", refs["k6"]],
    ]
    for gateway in ("junction", "agentgateway"):
        steps.append(["docker", "build", "-f", str(BENCH / "cells" / "with-upstream.Dockerfile"),
                      "--build-arg", f"GATEWAY_IMAGE={refs[gateway]}", "--build-arg",
                      f"UPSTREAM_IMAGE={refs['upstream']}", "-t", refs[f"{gateway}-stdio"],
                      str(BENCH / "cells")])
    for step in steps:  # one at a time: each compile is a heavy step of its own
        print("+", " ".join(step), flush=True)
        subprocess.run(step, check=True)
    print(fetch_harness.fetch(fetch_harness.sdk_pin()))
    return 0


# --- Containers and cgroups -------------------------------------------------------------------


def remove_containers() -> None:
    for name in NAMES.values():
        run(["docker", "rm", "-f", name], check=False)


def start_container(name: str, cpus: list[int], memory: int, options: list[str]) -> str:
    # The default limit of 1,024 open files is less than a gateway that connects to every server
    # for each list needs under 50 clients, so every container gets the same higher one.
    command = ["docker", "run", "-d", "--name", name, "--network", "host", "--cpuset-cpus",
               cpu_list(cpus), "--memory", str(memory), "--memory-swap", str(memory),
               "--ulimit", f"nofile={OPEN_FILES}:{OPEN_FILES}", *options]
    return run(command).stdout.strip()


def container_end(name: str) -> str:
    """Why a container stopped before the driver stopped it; empty while it runs or is gone."""
    state = run(["docker", "inspect", "-f", "{{.State.Running}} {{.State.OOMKilled}} "
                 "{{.State.ExitCode}}", name], check=False)
    if state.returncode != 0:
        return ""
    running, oom_killed, code = state.stdout.split()
    if running == "true":
        return ""
    if oom_killed == "true":
        return "the container ran out of memory"
    return f"the container exited with status {code}"


def ended_containers() -> list[str]:
    """The gateway and upstream containers that stopped before the driver stopped them."""
    return [f"{role}: {ended}" for role in ("gateway", "upstream")
            if (ended := container_end(NAMES[role]))]


def failure(error: Exception) -> str:
    """The error of a failed cell, led by the containers that ended first."""
    return "; ".join([*ended_containers(), f"{type(error).__name__}: {error}"])


def stop_container(name: str, log: Path) -> float | None:
    """Save the container's log, stop it and remove it; returns how long the stop took."""
    if run(["docker", "inspect", name], check=False).returncode != 0:
        return None
    with open(log, "w") as out:
        subprocess.run(["docker", "logs", name], stdout=out, stderr=subprocess.STDOUT, check=False)
    started = time.monotonic()
    run(["docker", "stop", "-t", "30", name], check=False)
    took = time.monotonic() - started
    run(["docker", "rm", "-f", name], check=False)
    return took


def cgroup_of(container_id: str) -> Path:
    path = CGROUP / "system.slice" / f"docker-{container_id}.scope"
    if not path.is_dir():
        raise RuntimeError(f"no cgroup at {path}; the benchmark needs cgroup v2 and systemd")
    return path


def cpu_usec(cgroup: Path) -> int:
    for line in (cgroup / "cpu.stat").read_text().splitlines():
        key, value = line.split()
        if key == "usage_usec":
            return int(value)
    raise RuntimeError(f"no usage_usec in {cgroup}/cpu.stat")


def memory_bytes(cgroup: Path) -> int:
    """Memory in use as docker stats reports it: the cgroup's charge less inactive page cache."""
    current = int((cgroup / "memory.current").read_text())
    for line in (cgroup / "memory.stat").read_text().splitlines():
        key, value = line.split()
        if key == "inactive_file":
            return current - int(value)
    return current


def process_count(cgroup: Path) -> int:
    return len((cgroup / "cgroup.procs").read_text().split())


def wait_port(port: int, timeout: float = 30.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        with socket.socket() as sock:
            if sock.connect_ex(("127.0.0.1", port)) == 0:
                return
        time.sleep(0.1)
    raise RuntimeError(f"port {port} did not open within {timeout:.0f} s")


class Sampler(threading.Thread):
    """Samples a cgroup's memory and processes, and the connections made to the upstream ports."""

    def __init__(self, cgroup: Path, upstream_ports: range | None, interval: float = 0.25):
        super().__init__(daemon=True)
        self.cgroup, self.ports, self.interval = cgroup, upstream_ports, interval
        self.memory: list[int] = []
        self.processes: list[int] = []
        self.connections: set[str] = set()
        self.done = threading.Event()

    def run(self) -> None:
        while not self.done.is_set():
            try:
                self.memory.append(memory_bytes(self.cgroup))
                self.processes.append(process_count(self.cgroup))
            except OSError:
                pass
            if self.ports is not None:
                query = f"( dport >= :{self.ports.start} and dport <= :{self.ports.stop - 1} )"
                listing = run(["ss", "-tanH", query], check=False).stdout
                for line in listing.splitlines():
                    fields = line.split()
                    if len(fields) >= 4 and fields[0] != "LISTEN":
                        self.connections.add(fields[3])
            self.done.wait(self.interval)

    def finish(self) -> None:
        self.done.set()
        self.join()


def percentile(values: list[int], fraction: float) -> int | None:
    if not values:
        return None
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, max(0, int(len(ordered) * fraction + 0.5) - 1))]


# --- One run ----------------------------------------------------------------------------------


@dataclass
class Context:
    out: Path
    mode: str
    profile_name: str
    profile: Profile
    cpus: dict[str, list[int]]
    images: dict[str, str]
    harness: Path
    uid: int
    gid: int
    host_memory: int


def k6(ctx: Context, env: dict[str, str], out: Path, collect: bool) -> dict[str, Any]:
    """Run k6 in its container; with collect, the k6 container and the host are sampled."""
    out.mkdir(parents=True, exist_ok=True)
    options = ["--user", f"{ctx.uid}:{ctx.gid}", "-v", f"{out}:/out", "-v",
               f"{BENCH}:/scripts:ro", "-e", "K6_NO_USAGE_REPORT=true"]
    for key, value in env.items():
        options += ["-e", f"{key}={value}"]
    options += [ctx.images["k6"], "run", "--quiet", "/scripts/gateway.js"]
    start_container(NAMES["k6"], ctx.cpus["shared"], K6_MEMORY, options)
    collectors = []
    if collect:
        collectors = [collector(ctx, NAMES["k6"], out / "k6-stats.json"),
                      collector(ctx, "@host", out / "host-stats.json")]
    code = int(run(["docker", "wait", NAMES["k6"]]).stdout.strip() or 1)
    for process in collectors:
        stop_collector(process)
    stop_container(NAMES["k6"], out / "k6.log")
    summary_path = out / "summary.json"
    summary = json.loads(summary_path.read_text()) if summary_path.exists() else None
    return {"exit": code, "summary": summary}


def collector(ctx: Context, target: str, path: Path) -> subprocess.Popen:
    log = open(path.with_suffix(".log"), "w")
    return subprocess.Popen([sys.executable, str(ctx.harness / "collect_stats.py"), target,
                             str(path), "1.0"], stdout=log, stderr=subprocess.STDOUT)


def stop_collector(process: subprocess.Popen) -> None:
    process.send_signal(signal.SIGTERM)
    try:
        process.wait(timeout=30)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()


def headroom(ctx: Context, out: Path, resources: list[str], observed: list[str]) -> dict:
    command = [sys.executable, str(ctx.harness / "validate_resource_headroom.py"),
               str(out / "headroom.json"), "--expected-duration", f"{ctx.profile.measure_s}s",
               "--threshold", "0.90"]
    for resource in resources:
        command += ["--resource", resource]
    for resource in observed:
        command += ["--observed-resource", resource]
    checked = run(command, check=False)
    (out / "headroom.txt").write_text(checked.stdout + checked.stderr)
    return {"valid": checked.returncode == 0, "detail": (checked.stdout + checked.stderr).strip()}


def metric(summary: dict[str, Any], name: str, key: str) -> float | None:
    values = summary.get("metrics", {}).get(name, {}).get("values", {})
    return values.get(key)


def k6_env(cell: cells.Cell, era: str, workload: cells.Workload, listed: int) -> dict[str, str]:
    env = {"SERVER_URL": cell.url(), "ERA": era, "VUS": str(VUS)}
    if workload.kind == "call":
        env.update({"WORKLOAD": "call", "TOOL": cell.call_name(workload),
                    "ARGS": json.dumps(workload.args)})
        if workload.expect_text is not None:
            env["EXPECT_TEXT"] = workload.expect_text
        if workload.expect_bytes >= 0:
            env["EXPECT_BYTES"] = str(workload.expect_bytes)
    else:
        env.update({"WORKLOAD": "list", "EXPECT_TOOLS": str(listed)})
    return env


def start_cell(ctx: Context, cell: cells.Cell, workload: cells.Workload, out: Path,
               result: dict[str, Any]) -> tuple[str, str | None]:
    """Start the upstream (for HTTP workloads) and the gateway; returns their container ids."""
    remove_containers()
    upstream_id = None
    if not workload.stdio:
        upstream_args = [ctx.images["upstream"], *cells.upstream_command(workload)]
        upstream_id = start_container(NAMES["upstream"], ctx.cpus["upstream"], UPSTREAM_MEMORY,
                                      upstream_args)
        result["containers"]["upstream"] = upstream_args
        wait_port(cells.UPSTREAM_PORT + workload.servers - 1)
    if isinstance(cell, cells.Direct):
        return upstream_id or "", upstream_id
    image = ctx.images[cell.image_key + ("-stdio" if workload.stdio else "")]
    config = cells.write_config(cell, workload, out / "config")
    gateway_args = cell.run_args(config, image, ctx.uid, ctx.gid)
    gateway_id = start_container(NAMES["gateway"], ctx.cpus["gateway"], GATEWAY_MEMORY,
                                 gateway_args)
    result["containers"]["gateway"] = gateway_args
    return gateway_id, upstream_id


def stop_cell(out: Path) -> None:
    stop_container(NAMES["gateway"], out / "gateway.log")
    stop_container(NAMES["upstream"], out / "upstream.log")


def new_result(cell: cells.Cell, era: str, workload: cells.Workload, label: str) -> dict:
    return {"cell": cell.name, "era": era, "workload": workload.name, "round": label,
            "started": utc_now(), "status": "running", "containers": {}}


def skip_unsupported(cell: cells.Cell, era: str, workload: cells.Workload,
                     result: dict[str, Any]) -> bool:
    """Record a cell that cannot be started at all for this workload."""
    reason = cell.unsupported_reason(workload, era)
    if reason and (isinstance(cell, cells.Direct) or workload.stdio):
        result.update({"status": "unsupported", "reason": reason})
        return True
    return False


def gate_cell(cell: cells.Cell, era: str, workload: cells.Workload,
              result: dict[str, Any]) -> verify_gateway.GateResult | None:
    """Run the gate; None when the cell is not to be timed (and the result says why)."""
    reason = cell.unsupported_reason(workload, era)
    checked = verify_gateway.wait_for_gate(cell, era, workload, deadline_s=90)
    result["gate"] = checked.to_json()
    if not checked.ok:
        result.update({"status": "unsupported" if reason else "excluded",
                       "reason": reason or checked.reason})
        return None
    if reason:
        result.update({"status": "failed",
                       "error": f"listed as unsupported ({reason}) but the gate passed"})
        return None
    return checked


def run_load(ctx: Context, cell: cells.Cell, era: str, workload: cells.Workload, label: str,
             out: Path, extra_env: dict[str, str]) -> dict[str, Any]:
    out.mkdir(parents=True, exist_ok=True)
    result = new_result(cell, era, workload, label)
    if skip_unsupported(cell, era, workload, result):
        return finish(out, result)
    try:
        target_id, upstream_id = start_cell(ctx, cell, workload, out, result)
        checked = gate_cell(cell, era, workload, result)
        if checked is None:
            return finish(out, result)
        target = cgroup_of(target_id)
        upstream = cgroup_of(upstream_id) if upstream_id and upstream_id != target_id else None
        result["idle_memory_bytes"] = memory_bytes(target)
        env = {**k6_env(cell, era, workload, checked.listed), **extra_env}
        warm = k6(ctx, {**env, "DURATION": f"{ctx.profile.warmup_s}s"}, out / "warmup", False)
        if warm["exit"] != 0:
            raise RuntimeError(f"the warmup k6 run exited with status {warm['exit']}")

        ports = range(cells.UPSTREAM_PORT, cells.UPSTREAM_PORT + workload.servers)
        sampler = Sampler(target, None if isinstance(cell, cells.Direct) else ports)
        upstream_stats = (collector(ctx, NAMES["upstream"], out / "upstream-stats.json")
                          if upstream is not None else None)
        cpu_before = cpu_usec(target)
        upstream_before = cpu_usec(upstream) if upstream is not None else None
        sampler.start()
        measured = k6(ctx, {**env, "DURATION": f"{ctx.profile.measure_s}s"}, out / "measure", True)
        sampler.finish()
        cpu_after = cpu_usec(target)
        upstream_after = cpu_usec(upstream) if upstream is not None else None
        if upstream_stats is not None:
            stop_collector(upstream_stats)

        shared = len(ctx.cpus["shared"])
        resources = [f"k6:{out / 'measure' / 'k6-stats.json'}:{shared}:{K6_MEMORY}",
                     f"host:{out / 'measure' / 'host-stats.json'}:{shared}:{ctx.host_memory}"]
        if upstream is not None:
            resources.append(f"upstream:{out / 'upstream-stats.json'}:"
                             f"{len(ctx.cpus['upstream'])}:{UPSTREAM_MEMORY}")
        result["headroom"] = headroom(ctx, out, resources, [])

        summary = measured["summary"] or {}
        ops = int(metric(summary, "benchmark_operations", "count") or 0)
        result.update({
            "k6_exit": measured["exit"],
            "ops": ops,
            "ops_per_s": ops / ctx.profile.measure_s,
            "checks_rate": metric(summary, "checks", "rate"),
            "http_req_failed_rate": metric(summary, "http_req_failed", "rate"),
            "dropped_iterations": int(metric(summary, "dropped_iterations", "count") or 0),
            "latency_ms": {key: metric(summary, "op_duration", stat) for key, stat in
                           (("p50", "med"), ("p95", "p(95)"), ("p99", "p(99)"),
                            ("max", "max"))},
            "cpu_ms_per_op": (cpu_after - cpu_before) / 1000 / ops if ops else None,
            "cpu_cores": (cpu_after - cpu_before) / 1e6 / ctx.profile.measure_s,
            "upstream_cpu_ms_per_op": ((upstream_after - upstream_before) / 1000 / ops
                                       if ops and upstream is not None else None),
            "memory_bytes": {"idle": result["idle_memory_bytes"],
                             "p95": percentile(sampler.memory, 0.95),
                             "max": max(sampler.memory, default=None)},
            "processes_max": max(sampler.processes, default=None),
        })
        if not isinstance(cell, cells.Direct):
            result["upstream_connections"] = len(sampler.connections)
            result["upstream_connections_per_1000_ops"] = (
                len(sampler.connections) * 1000 / ops if ops else None)
        problems = []
        if measured["exit"] != 0:
            problems.append(f"k6 exited with status {measured['exit']}")
        if result["checks_rate"] != 1 or result["http_req_failed_rate"] != 0:
            problems.append("k6 saw failed checks or requests")
        if not result["headroom"]["valid"]:
            problems.append("a shared resource ran short: " + result["headroom"]["detail"])
        problems[:0] = ended_containers()
        result["status"] = "failed" if problems else "ok"
        if problems:
            result["error"] = "; ".join(problems)
    except Exception as error:  # noqa: BLE001 - the result records why the cell failed
        result.update({"status": "failed", "error": failure(error)})
    finally:
        stop_cell(out)
    return finish(out, result)


def finish(out: Path, result: dict[str, Any]) -> dict[str, Any]:
    result["finished"] = utc_now()
    (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    line = {key: result.get(key) for key in ("cell", "era", "workload", "round", "status",
                                             "ops_per_s", "cpu_ms_per_op", "reason", "error")}
    print(json.dumps(line), flush=True)
    return result


def run_sessions(ctx: Context, cell: cells.Cell, count: int, label: str, out: Path) -> dict:
    """Open COUNT legacy sessions, leave them idle, and measure the memory they hold."""
    out.mkdir(parents=True, exist_ok=True)
    workload = cells.WORKLOADS["echo"]
    result = new_result(cell, "legacy", workload, label)
    result["workload"] = "sessions"
    try:
        target_id, _ = start_cell(ctx, cell, workload, out, result)
        if gate_cell(cell, "legacy", workload, result) is None:
            return finish(out, result)
        target = cgroup_of(target_id)
        idle = Sampler(target, None)
        idle.start()
        time.sleep(10)
        idle.finish()
        result["idle_memory_bytes"] = int(statistics.median(idle.memory))

        def open_one(_: int) -> verify_gateway.McpClient | None:
            client = verify_gateway.McpClient(cell.url(), "legacy")
            try:
                client.open()
                return client
            except (verify_gateway.McpError, OSError):
                return None

        started = time.monotonic()
        with ThreadPoolExecutor(max_workers=32) as pool:
            clients = list(pool.map(open_one, range(count)))
        result["open_seconds"] = time.monotonic() - started
        opened = [client for client in clients if client is not None]
        result["sessions_opened"] = len(opened)

        hold = Sampler(target, None)
        hold.start()
        time.sleep(ctx.profile.hold_s)
        hold.finish()

        def alive(client: verify_gateway.McpClient) -> bool:
            try:
                client.request("tools/list", {})
                return True
            except (verify_gateway.McpError, OSError):
                return False

        with ThreadPoolExecutor(max_workers=32) as pool:
            result["sessions_alive"] = sum(pool.map(alive, opened))
        p95 = percentile(hold.memory, 0.95)
        result.update({
            "memory_bytes": {"idle": result["idle_memory_bytes"], "p95": p95,
                             "max": max(hold.memory, default=None)},
            "bytes_per_session": ((p95 - result["idle_memory_bytes"]) / len(opened)
                                  if opened and p95 is not None else None),
            "processes_max": max(hold.processes, default=None),
        })
        problems = []
        if len(opened) != count:
            problems.append(f"opened {len(opened)} of {count} sessions")
        if result["sessions_alive"] != len(opened):
            problems.append(f"{len(opened) - result['sessions_alive']} sessions ended in the hold")
        result["status"] = "failed" if problems else "ok"
        if problems:
            result["error"] = "; ".join(problems)
    except Exception as error:  # noqa: BLE001
        result.update({"status": "failed", "error": failure(error)})
    finally:
        stop_cell(out)
    return finish(out, result)


def run_startup(ctx: Context, cell: cells.Cell, starts: int, label: str, out: Path) -> dict:
    """Start a gateway that launches 8 servers, until its first client lists every tool."""
    out.mkdir(parents=True, exist_ok=True)
    workload = cells.STARTUP
    result = new_result(cell, "legacy", workload, label)
    if skip_unsupported(cell, "legacy", workload, result):
        return finish(out, result)
    expected = cell.expected_tools(workload)
    attempts = []
    try:
        for attempt in range(starts):
            started = time.monotonic()
            target_id, _ = start_cell(ctx, cell, workload, out, result)
            client = verify_gateway.McpClient(cell.url(), "legacy", timeout=10)
            deadline = started + 60
            ready = None
            while time.monotonic() < deadline:
                try:
                    if not verify_gateway.check_listing(expected, client.list_tools()):
                        ready = time.monotonic() - started
                        break
                except (verify_gateway.McpError, OSError, ValueError):
                    pass  # not up yet; a session that did open is kept for the next try
                time.sleep(0.02)
            if ready is None:
                raise RuntimeError(f"start {attempt + 1}: not every tool was listed within 60 s")
            target = cgroup_of(target_id)
            first = {"memory_bytes": memory_bytes(target), "processes": process_count(target)}
            for _ in range(4):
                other = verify_gateway.McpClient(cell.url(), "legacy")
                reason = verify_gateway.check_listing(expected, other.list_tools())
                if reason:
                    raise RuntimeError(f"start {attempt + 1}: a later session: {reason}")
            time.sleep(1)
            fifth = {"memory_bytes": memory_bytes(target), "processes": process_count(target)}
            checked = verify_gateway.gate(cell, "legacy", workload)
            if not checked.ok:
                raise RuntimeError(f"start {attempt + 1}: {checked.reason}")
            stop_s = stop_container(NAMES["gateway"], out / f"gateway-{attempt + 1}.log")
            attempts.append({"ready_s": ready, "after_one_session": first,
                             "after_five_sessions": fifth, "stop_s": stop_s})
        result.update({
            "starts": attempts,
            "ready_s": {"median": statistics.median(a["ready_s"] for a in attempts),
                        "max": max(a["ready_s"] for a in attempts)},
            "memory_bytes": {
                "one_session": statistics.median(a["after_one_session"]["memory_bytes"]
                                                 for a in attempts),
                "five_sessions": statistics.median(a["after_five_sessions"]["memory_bytes"]
                                                   for a in attempts)},
            "processes": {
                "one_session": max(a["after_one_session"]["processes"] for a in attempts),
                "five_sessions": max(a["after_five_sessions"]["processes"] for a in attempts)},
            "status": "ok",
        })
    except Exception as error:  # noqa: BLE001
        result.update({"status": "failed", "error": failure(error), "starts": attempts})
    finally:
        stop_cell(out)
    return finish(out, result)


# --- Manifest ---------------------------------------------------------------------------------


def host_info() -> dict[str, Any]:
    model = ""
    for line in Path("/proc/cpuinfo").read_text().splitlines():
        if line.startswith("model name"):
            model = line.split(":", 1)[1].strip()
            break
    docker_version = run(["docker", "version", "--format", "{{.Server.Version}}"],
                         check=False).stdout.strip()
    return {"cpu_model": model, "cpus": os.cpu_count(), "kernel": platform.release(),
            "memory_bytes": host_memory(), "docker": docker_version,
            "loadavg_at_start": os.getloadavg()}


def host_memory() -> int:
    return int(Path("/proc/meminfo").read_text().split("\n")[0].split()[1]) * 1024


def build_manifest(ctx: Context, state: dict[str, Any], images: dict[str, Any],
                   harness: dict[str, Any], host: dict[str, Any],
                   schedule: list[list[str]], settings: dict[str, Any]) -> dict[str, Any]:
    return {
        "schema": 1,
        "mode": ctx.mode,
        "profile": {"name": ctx.profile_name, **asdict(ctx.profile)},
        "status": "running",
        "started": utc_now(),
        "settings": settings,
        "host": host,
        "cpu_sets": ctx.cpus,
        "limits": {
            "gateway": {"cpus": len(ctx.cpus["gateway"]), "memory_bytes": GATEWAY_MEMORY},
            "upstream": {"cpus": len(ctx.cpus["upstream"]), "memory_bytes": UPSTREAM_MEMORY,
                         "threads": cells.UPSTREAM_THREADS},
            "k6": {"cpus": len(ctx.cpus["shared"]), "memory_bytes": K6_MEMORY, "vus": VUS},
        },
        "workers": {"junction": f"io_threads {cells.GATEWAY_THREADS}",
                    "agentgateway": f"WORKER_THREADS={cells.GATEWAY_THREADS}",
                    "docker-mcp-gateway": f"GOMAXPROCS={cells.GATEWAY_THREADS}"},
        "max_sessions": {"junction": JUNCTION_MAX_SESSIONS},
        "junction": {"commit": state["commit"], "dirty": state["dirty"],
                     "build": "Release build of ./Dockerfile, SDK linked statically"},
        "sdk": {"repository": fetch_harness.SDK_REPOSITORY, "commit": fetch_harness.sdk_pin()},
        "harness": harness,
        "competitors": {key: PINS[key] for key in ("agentgateway", "docker-mcp-gateway")},
        "k6": PINS["k6"],
        "images": images,
        "schedule": schedule,
        "results": [],
    }


def write_manifest(ctx: Context, manifest: dict[str, Any]) -> None:
    (ctx.out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")


# --- Modes ------------------------------------------------------------------------------------


def setup(args: argparse.Namespace, mode: str) -> tuple[Context, dict[str, Any], Any]:
    lock = open(LOCK, "a")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        raise SystemExit(f"another benchmark holds {LOCK}")
    state = source_state()
    profile = PROFILES[args.profile]
    if args.profile == "official" and state["dirty"]:
        raise SystemExit("an official run measures a commit; commit or drop the changes first")
    available = set(os.sched_getaffinity(0))
    cpus = partition(available, read_siblings(available))
    # The driver and its samplers stay off the CPUs being measured.
    os.sched_setaffinity(0, cpus["shared"])
    refs = image_refs(state["tag"])
    for override in args.image:
        key, _, ref = override.partition("=")
        if key not in refs or not ref:
            raise SystemExit(f"--image takes KEY=REF with KEY one of {', '.join(refs)}")
        refs[key] = ref
    images = {}
    for key, ref in refs.items():
        try:
            images[key] = inspect_image(ref)
        except subprocess.CalledProcessError:
            raise SystemExit(f"image {ref} is missing; run `run_gateway.py prepare` first")
    harness = fetch_harness.harness_dir(fetch_harness.sdk_pin())
    record = harness / "harness.json"
    if not record.exists():
        raise SystemExit("the reused scripts are missing; run `run_gateway.py prepare` first")
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    out = (args.out or (BENCH / "results")).expanduser().resolve() / f"{mode}-{args.profile}-{stamp}"
    out.mkdir(parents=True)
    ctx = Context(out=out, mode=mode, profile_name=args.profile, profile=profile, cpus=cpus,
                  images={key: info["ref"] for key, info in images.items()},
                  harness=harness, uid=os.getuid(), gid=os.getgid(), host_memory=host_memory())
    print(f"results in {out}", flush=True)
    return ctx, {"state": state, "images": images,
                 "harness": json.loads(record.read_text())}, lock


def orders(ctx: Context, names: list[str], seed: int) -> list[list[str]]:
    if len(names) == 1:
        return [names] * ctx.profile.rounds
    listed = run([sys.executable, str(ctx.harness / "benchmark_order.py"), "--seed", str(seed),
                  "--runs", str(ctx.profile.rounds), *names]).stdout
    return json.loads(listed)["orders"]


def run_mode(args: argparse.Namespace, mode: str, settings: dict[str, Any], cell_names: list[str],
             body) -> int:
    ctx, provenance, _lock = setup(args, mode)
    schedule = orders(ctx, cell_names, args.seed)
    manifest = build_manifest(ctx, provenance["state"], provenance["images"],
                              provenance["harness"], host_info(), schedule,
                              {**settings, "seed": args.seed, "image_overrides": args.image})
    write_manifest(ctx, manifest)
    try:
        for index, order in enumerate(schedule, start=1):
            for result in body(ctx, f"round-{index}", order):
                manifest["results"].append({key: result.get(key) for key in (
                    "cell", "era", "workload", "round", "status", "reason", "error")})
                write_manifest(ctx, manifest)
        failed = [r for r in manifest["results"] if r["status"] == "failed"]
        manifest["status"] = "failed" if failed else "complete"
    except KeyboardInterrupt:
        manifest["status"] = "interrupted"
    finally:
        remove_containers()
        manifest["finished"] = utc_now()
        write_manifest(ctx, manifest)
    summarize.write(ctx.out)
    print(f"{manifest['status']}: {ctx.out}", flush=True)
    return 0 if manifest["status"] == "complete" else 1


def selected(value: str, allowed: list[str]) -> list[str]:
    names = [name for name in value.split(",") if name]
    unknown = sorted(set(names) - set(allowed))
    if unknown:
        raise SystemExit(f"unknown names: {', '.join(unknown)}")
    return names


def cmd_capacity(args: argparse.Namespace) -> int:
    cell_names = selected(args.cells, list(cells.CELLS))
    eras = selected(args.eras, list(cells.ERAS))
    workloads = selected(args.workloads, list(cells.WORKLOADS))

    def body(ctx: Context, label: str, order: list[str]):
        for era in eras:
            for workload in workloads:
                for name in order:
                    out = ctx.out / label / f"{era}-{workload}" / name
                    yield run_load(ctx, cells.CELLS[name], era, cells.WORKLOADS[workload], label,
                                   out, {"EXECUTOR": "vus"})

    return run_mode(args, "capacity", {"eras": eras, "workloads": workloads, "vus": VUS},
                    cell_names, body)


def paced_rates(summary: dict[str, Any], fraction: float = 0.5) -> dict[str, dict[str, int]]:
    """Half the lowest median capacity of every era and workload in a capacity summary."""
    rates: dict[str, dict[str, int]] = {}
    for era, workloads in summary.get("capacity", {}).items():
        for workload, by_cell in workloads.items():
            capacities = [row["ops_per_s"]["median"] for row in by_cell.values()
                          if row.get("status") == "ok" and row.get("ops_per_s")]
            if capacities:
                rates.setdefault(era, {})[workload] = max(1, int(min(capacities) * fraction))
    return rates


def cmd_paced(args: argparse.Namespace) -> int:
    source = Path(args.rate_from).expanduser().resolve()
    rates = paced_rates(json.loads((source / "summary.json").read_text()))
    cell_names = selected(args.cells, list(cells.CELLS))
    workloads = selected(args.workloads, list(cells.WORKLOADS))

    def body(ctx: Context, label: str, order: list[str]):
        for era, by_workload in rates.items():
            for workload, rate in by_workload.items():
                if workload not in workloads:
                    continue
                for name in order:
                    out = ctx.out / label / f"{era}-{workload}" / name
                    yield run_load(ctx, cells.CELLS[name], era, cells.WORKLOADS[workload], label,
                                   out, {"EXECUTOR": "rate", "RATE": str(rate)})

    return run_mode(args, "paced", {"rate_from": str(source), "rates": rates,
                                    "workloads": workloads}, cell_names, body)


def cmd_sessions(args: argparse.Namespace) -> int:
    cell_names = selected(args.cells, [name for name in cells.CELLS if name != "direct"])
    if args.count > JUNCTION_MAX_SESSIONS:
        raise SystemExit(f"the gateway holds at most {JUNCTION_MAX_SESSIONS} legacy sessions")

    def body(ctx: Context, label: str, order: list[str]):
        for name in order:
            yield run_sessions(ctx, cells.CELLS[name], args.count, label,
                               ctx.out / label / "legacy-sessions" / name)

    return run_mode(args, "sessions", {"count": args.count}, cell_names, body)


def cmd_startup(args: argparse.Namespace) -> int:
    cell_names = selected(args.cells, [name for name in cells.CELLS if name != "direct"])

    def body(ctx: Context, label: str, order: list[str]):
        for name in order:
            yield run_startup(ctx, cells.CELLS[name], args.starts or ctx.profile.starts, label,
                              ctx.out / label / "legacy-startup" / name)

    return run_mode(args, "startup", {"servers": cells.STARTUP.servers,
                                      "tools_per_server": cells.STARTUP.tools}, cell_names, body)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    prepare = commands.add_parser("prepare", help="build and pull the images")
    prepare.add_argument("--build-jobs", type=int, default=4)
    prepare.set_defaults(handler=cmd_prepare)

    def common(sub: argparse.ArgumentParser, default_cells: str) -> None:
        sub.add_argument("--profile", choices=sorted(PROFILES), default="validate")
        sub.add_argument("--cells", default=default_cells)
        sub.add_argument("--seed", type=int, default=20261129)
        sub.add_argument("--out", type=Path, help="directory for result folders")
        sub.add_argument("--image", action="append", default=[], metavar="KEY=REF",
                         help="use another image for one role, such as a build to compare; the "
                              "manifest records it")

    all_cells = ",".join(cells.CELLS)
    gateways = ",".join(name for name in cells.CELLS if name != "direct")
    capacity = commands.add_parser("capacity", help="operations a second at 50 clients")
    # Direct access to the upstream outruns what k6 can send from the shared CPUs, so its
    # capacity is not measured; the paced run measures its latency.
    common(capacity, gateways)
    capacity.add_argument("--eras", default=",".join(cells.ERAS))
    capacity.add_argument("--workloads", default=",".join(cells.WORKLOADS))
    capacity.set_defaults(handler=cmd_capacity)
    paced = commands.add_parser("paced", help="latency at a fixed rate")
    common(paced, all_cells)
    paced.add_argument("--rate-from", required=True, help="a capacity result folder")
    paced.add_argument("--workloads", default="echo,blob4k")
    paced.set_defaults(handler=cmd_paced)
    sessions = commands.add_parser("sessions", help="memory of idle legacy sessions")
    common(sessions, gateways)
    sessions.add_argument("--count", type=int, default=5000)
    sessions.set_defaults(handler=cmd_sessions)
    startup = commands.add_parser("startup", help="time to ready with 8 launched servers")
    common(startup, gateways)
    startup.add_argument("--starts", type=int, help="starts per round; the profile's by default")
    startup.set_defaults(handler=cmd_startup)
    args = parser.parse_args()
    return args.handler(args)


if __name__ == "__main__":
    sys.exit(main())
