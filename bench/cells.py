"""The gateways the benchmark compares, the workloads it runs, and how each cell is configured.

A cell is one way of reaching the upstream servers: `direct` (the client talks to the upstream
itself), or one gateway in front of them. Every gateway runs with its documented defaults except
for the settings every cell shares: two worker threads, warnings-only logging, no TLS, no client
authentication.
"""

from __future__ import annotations

import json
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

UPSTREAM_PORT = 18700
GATEWAY_PORT = 18720
ADMIN_PORT = 18721
GATEWAY_THREADS = 2
UPSTREAM_THREADS = 4

# The program the gateways launch in the stdio workload; bench/cells/with-upstream.Dockerfile
# puts it there.
UPSTREAM_PROGRAM = "/usr/local/bin/junction-bench-upstream"

ERAS = ("modern", "legacy")


@dataclass(frozen=True)
class Workload:
    """What the load generator does against a cell."""

    name: str
    kind: str  # "call" (tools/call of one tool) or "list" (tools/list of the whole catalog)
    servers: int  # upstream servers behind the gateway
    tools: int  # catalog tools on each server, besides server 0's echo and blob
    tool: str = ""
    args: dict[str, Any] = field(default_factory=dict)
    expect_text: str | None = None
    expect_bytes: int = -1
    stdio: bool = False  # the gateway launches its servers instead of reaching them over HTTP


WORKLOADS = {
    "echo": Workload("echo", "call", 1, 0, "echo", {"text": "hello"}, expect_text="hello"),
    "blob4k": Workload("blob4k", "call", 1, 0, "blob", {"bytes": 4096}, expect_bytes=4096),
    "catalog": Workload("catalog", "list", 20, 50),
}
# Servers the gateway launches in the startup workload, and catalog tools on each.
STARTUP = Workload("startup", "list", 8, 50, stdio=True)


def server_id(index: int) -> str:
    return f"u{index:02d}"


def upstream_tools(servers: int, tools: int) -> list[tuple[int, str]]:
    """Every tool the upstream servers list, as (server index, tool name)."""
    names = [(0, "echo"), (0, "blob")]
    for index in range(servers):
        names += [(index, f"s{index:02d}_t{tool:03d}") for tool in range(tools)]
    return names


def upstream_command(workload: Workload, index: int = 0) -> list[str]:
    """Arguments of the upstream program: all HTTP servers at once, or one stdio server."""
    if workload.stdio:
        return ["--stdio", "--index", str(index), "--tools", str(workload.tools)]
    return ["--port", str(UPSTREAM_PORT), "--servers", str(workload.servers), "--tools",
            str(workload.tools), "--threads", str(UPSTREAM_THREADS)]


def upstream_url(index: int) -> str:
    return f"http://127.0.0.1:{UPSTREAM_PORT + index}/mcp"


class Cell:
    """A way of reaching the upstream servers."""

    name = ""
    image_key = ""  # key of the image in the run's image table; empty for no container
    # Workloads and eras the cell cannot run, with the reason; the reason is reported in place of
    # a result. The correctness gate runs on these too, so a reason that stops being true shows.
    unsupported: dict[tuple[str, str], str] = {}

    def url(self) -> str:
        return f"http://127.0.0.1:{GATEWAY_PORT}/mcp"

    def tool_name(self, index: int, tool: str, servers: int) -> str:
        raise NotImplementedError

    def expected_tools(self, workload: Workload) -> set[str]:
        return {self.tool_name(index, tool, workload.servers)
                for index, tool in upstream_tools(workload.servers, workload.tools)}

    def call_name(self, workload: Workload) -> str:
        return self.tool_name(0, workload.tool, workload.servers)

    def config_files(self, workload: Workload) -> dict[str, str]:
        """Files of the gateway's configuration, by name in its configuration directory."""
        return {}

    def run_args(self, config_dir: Path, image: str, uid: int, gid: int) -> list[str]:
        """`docker run` options from the image on: mounts, environment, image and arguments."""
        raise NotImplementedError

    def unsupported_reason(self, workload: Workload, era: str) -> str | None:
        return self.unsupported.get((workload.name, era)) or self.unsupported.get((workload.name, "*"))


class Direct(Cell):
    name = "direct"
    unsupported = {
        ("catalog", "*"): "no single endpoint lists the tools of 20 servers",
        ("startup", "*"): "no gateway launches the servers",
    }

    def url(self) -> str:
        return upstream_url(0)

    def tool_name(self, index: int, tool: str, servers: int) -> str:
        return tool


class Junction(Cell):
    name = "junction"
    image_key = "junction"

    def tool_name(self, index: int, tool: str, servers: int) -> str:
        return f"{server_id(index)}__{tool}"

    def config_files(self, workload: Workload) -> dict[str, str]:
        upstreams: dict[str, Any] = {}
        for index in range(workload.servers):
            if workload.stdio:
                upstreams[server_id(index)] = {
                    "command": [UPSTREAM_PROGRAM, *upstream_command(workload, index)]}
            else:
                upstreams[server_id(index)] = {"url": upstream_url(index)}
        config = {
            "listen": {"host": "127.0.0.1", "port": GATEWAY_PORT},
            "admin": {"host": "127.0.0.1", "port": ADMIN_PORT},
            "io_threads": GATEWAY_THREADS,
            "log_level": "warn",
            "upstreams": upstreams,
        }
        return {"junction.json": json.dumps(config, indent=2) + "\n"}

    def run_args(self, config_dir: Path, image: str, uid: int, gid: int) -> list[str]:
        # The gateway reads only a configuration file its own user owns.
        return ["--user", f"{uid}:{gid}", "-v", f"{config_dir}:/etc/mcp-junction:ro", image,
                "--config", "/etc/mcp-junction/junction.json"]


class AgentGateway(Cell):
    name = "agentgateway"
    image_key = "agentgateway"

    def tool_name(self, index: int, tool: str, servers: int) -> str:
        # The default prefix mode names tools after their target only when there are several.
        return f"{server_id(index)}_{tool}" if servers > 1 else tool

    def config_files(self, workload: Workload) -> dict[str, str]:
        targets = []
        for index in range(workload.servers):
            if workload.stdio:
                targets.append({"name": server_id(index), "stdio": {
                    "cmd": UPSTREAM_PROGRAM, "args": upstream_command(workload, index)}})
            else:
                targets.append({"name": server_id(index), "mcp": {"host": upstream_url(index)}})
        config = {
            "config": {"logging": {"level": "warn"}},
            "binds": [{"port": GATEWAY_PORT, "listeners": [
                {"routes": [{"backends": [{"mcp": {"targets": targets}}]}]}]}],
        }
        # JSON is YAML, and the configuration loader reads YAML.
        return {"config.yaml": json.dumps(config, indent=2) + "\n"}

    def run_args(self, config_dir: Path, image: str, uid: int, gid: int) -> list[str]:
        # Without a session key the gateway writes a generated one into its configuration file and
        # encrypts MCP session ids with it, so the file is writable by the user it runs as.
        return ["--user", f"{uid}:{gid}", "-e", f"WORKER_THREADS={GATEWAY_THREADS}", "-v",
                f"{config_dir}:/etc/agentgateway", image, "-f", "/etc/agentgateway/config.yaml"]


class DockerMcpGateway(Cell):
    name = "docker-mcp-gateway"
    image_key = "docker-mcp-gateway"
    unsupported = {
        ("echo", "modern"): "serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1)",
        ("blob4k", "modern"): "serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1)",
        ("catalog", "modern"): "serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1)",
        ("startup", "*"): "runs local servers as containers through the Docker daemon",
    }
    CATALOG_DIR = "/root/.docker/mcp/catalogs"

    def tool_name(self, index: int, tool: str, servers: int) -> str:
        # Tool names are passed on unchanged; names that collide are refused.
        return tool

    def config_files(self, workload: Workload) -> dict[str, str]:
        registry = {server_id(index): {"type": "remote", "remote": {
            "url": upstream_url(index), "transport_type": "http"}}
            for index in range(workload.servers)}
        return {"bench.yaml": json.dumps({"registry": registry}, indent=2) + "\n",
                "servers.txt": ",".join(registry) + "\n"}

    def run_args(self, config_dir: Path, image: str, uid: int, gid: int) -> list[str]:
        servers = (config_dir / "servers.txt").read_text().strip()
        # Without --static the gateway asks the Docker daemon for its container's networks at
        # start and exits when there is no daemon socket. Remote servers are reached by URL in
        # either mode, so the cell runs without the socket. Remote URLs must be public https
        # ones unless DOCKER_MCP_ALLOW_INSECURE_REMOTE_URLS is set; every cell reaches the same
        # loopback http upstream.
        return ["-e", f"GOMAXPROCS={GATEWAY_THREADS}", "-e",
                "DOCKER_MCP_ALLOW_INSECURE_REMOTE_URLS=1", "-v", f"{config_dir}:{self.CATALOG_DIR}:ro",
                image, f"--catalog={self.CATALOG_DIR}/bench.yaml", f"--servers={servers}",
                "--transport=streaming", f"--port={GATEWAY_PORT}", "--allow-unauthenticated",
                "--log-calls=false", "--static"]


CELLS: dict[str, Cell] = {cell.name: cell for cell in
                          (Direct(), Junction(), AgentGateway(), DockerMcpGateway())}


def write_config(cell: Cell, workload: Workload, directory: Path) -> Path:
    """Write the cell's configuration into a directory of its own, readable by any container user."""
    directory.mkdir(parents=True, exist_ok=True)
    for name, content in cell.config_files(workload).items():
        path = directory / name
        path.write_text(content)
        path.chmod(0o644)
    directory.chmod(0o755)
    return directory
