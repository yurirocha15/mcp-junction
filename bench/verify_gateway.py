#!/usr/bin/env python3
"""The correctness gate: a cell is timed only after it serves the right tools and results.

The gate lists the cell's tools, checks that every upstream tool is there under the cell's name for
it, and calls the workload's tool (or one catalog tool) and checks the text that comes back. A cell
that fails is reported with the reason and not timed. Tools a gateway adds of its own are allowed
and counted.

    verify_gateway.py --cell junction --era modern --workload echo
"""

from __future__ import annotations

import argparse
import json
import sys
import time
import urllib.error
import urllib.request
from collections import Counter
from dataclasses import asdict, dataclass, field
from typing import Any

import cells

MODERN = "2026-07-28"
LEGACY = "2025-11-25"
CLIENT_INFO = {"name": "mcp-junction-bench", "version": "1.0.0"}


class McpError(RuntimeError):
    pass


def parse_answer(content_type: str, body: str, request_id: int) -> dict[str, Any]:
    """The JSON-RPC answer with the given id, from a JSON body or an SSE stream."""
    media = content_type.split(";")[0].strip().lower()
    if media == "application/json":
        return json.loads(body)
    if media == "text/event-stream":
        for event in body.replace("\r\n", "\n").split("\n\n"):
            data = "\n".join(line[5:].lstrip() for line in event.split("\n")
                             if line.startswith("data:"))
            if not data:
                continue
            message = json.loads(data)
            if message.get("id") == request_id:
                return message
        raise McpError("the event stream held no answer")
    raise McpError(f"unexpected content type {content_type!r}")


class McpClient:
    """A minimal client of the two protocol eras the benchmark runs."""

    def __init__(self, url: str, era: str, timeout: float = 30.0, token: str | None = None):
        self.url, self.era, self.timeout = url, era, timeout
        self.auth = {"Authorization": f"Bearer {token}"} if token else {}
        self.session: str | None = None
        self.next_id = 0

    def _post(self, payload: dict[str, Any], headers: dict[str, str]) -> tuple[str, str, Any]:
        request = urllib.request.Request(
            self.url, data=json.dumps(payload).encode(), method="POST",
            headers={"Accept": "application/json, text/event-stream",
                     "Content-Type": "application/json", **self.auth, **headers})
        try:
            with urllib.request.urlopen(request, timeout=self.timeout) as response:
                return (response.headers.get("Content-Type", ""), response.read().decode(),
                        response.headers)
        except urllib.error.HTTPError as error:
            detail = error.read().decode(errors="replace")[:200]
            raise McpError(f"HTTP {error.code} for {payload.get('method')}: {detail}") from error

    def open(self) -> None:
        """Initialize a legacy session; a modern client has nothing to open."""
        if self.era != "legacy" or self.session is not None:
            return
        self.next_id += 1
        payload = {"jsonrpc": "2.0", "id": self.next_id, "method": "initialize",
                   "params": {"protocolVersion": LEGACY, "capabilities": {},
                              "clientInfo": CLIENT_INFO}}
        content_type, body, headers = self._post(payload, {})
        answer = parse_answer(content_type, body, self.next_id)
        if "result" not in answer:
            raise McpError(f"initialize failed: {answer.get('error')}")
        if answer["result"].get("protocolVersion") != LEGACY:
            raise McpError(f"initialize chose {answer['result'].get('protocolVersion')}")
        session = headers.get("Mcp-Session-Id")
        if not session:
            raise McpError("initialize gave no session")
        self.session = session
        self._post({"jsonrpc": "2.0", "method": "notifications/initialized"},
                   {"Mcp-Session-Id": session, "MCP-Protocol-Version": LEGACY})

    def request(self, method: str, params: dict[str, Any], name: str | None = None) -> Any:
        self.open()
        self.next_id += 1
        if self.era == "modern":
            meta = {"io.modelcontextprotocol/protocolVersion": MODERN,
                    "io.modelcontextprotocol/clientCapabilities": {},
                    "io.modelcontextprotocol/clientInfo": CLIENT_INFO}
            payload = {"jsonrpc": "2.0", "id": self.next_id, "method": method,
                       "params": {**params, "_meta": meta}}
            headers = {"MCP-Protocol-Version": MODERN, "Mcp-Method": method}
            if name:
                headers["Mcp-Name"] = name
        else:
            payload = {"jsonrpc": "2.0", "id": self.next_id, "method": method, "params": params}
            headers = {"Mcp-Session-Id": self.session or "", "MCP-Protocol-Version": LEGACY}
        content_type, body, _ = self._post(payload, headers)
        answer = parse_answer(content_type, body, self.next_id)
        if "error" in answer:
            raise McpError(f"{method} failed: {answer['error']}")
        return answer["result"]

    def list_tools(self) -> list[str]:
        names: list[str] = []
        cursor = None
        while True:
            result = self.request("tools/list", {} if cursor is None else {"cursor": cursor})
            names += [tool["name"] for tool in result.get("tools", [])]
            cursor = result.get("nextCursor")
            if not cursor:
                return names

    def call_text(self, name: str, arguments: dict[str, Any]) -> str:
        result = self.request("tools/call", {"name": name, "arguments": arguments}, name)
        if result.get("isError"):
            raise McpError(f"{name} answered with an error result: {result.get('content')}")
        content = result.get("content") or []
        if len(content) != 1 or content[0].get("type") != "text":
            raise McpError(f"{name} answered with unexpected content")
        return content[0]["text"]


@dataclass
class GateResult:
    ok: bool
    reason: str = ""
    listed: int = 0
    expected: int = 0
    extra_tools: list[str] = field(default_factory=list)

    def to_json(self) -> dict[str, Any]:
        return asdict(self)


def check_listing(expected: set[str], listed: list[str]) -> str:
    """Why a listing is wrong, or an empty string when it holds every expected tool once."""
    duplicates = sorted(name for name, count in Counter(listed).items() if count > 1)
    if duplicates:
        return f"the listing names {len(duplicates)} tools twice, such as {duplicates[0]}"
    missing = sorted(expected - set(listed))
    if missing:
        return f"the listing lacks {len(missing)} of {len(expected)} tools, such as {missing[0]}"
    return ""


def gate(cell: cells.Cell, era: str, workload: cells.Workload, url: str | None = None,
         timeout: float = 30.0, token: str | None = None) -> GateResult:
    """Run the correctness gate once against a cell that is up."""
    client = McpClient(url or cell.url(), era, timeout, token)
    expected = cell.expected_tools(workload)
    try:
        listed = client.list_tools()
        reason = check_listing(expected, listed)
        result = GateResult(ok=not reason, reason=reason, listed=len(listed),
                            expected=len(expected),
                            extra_tools=sorted(set(listed) - expected))
        if not result.ok:
            return result
        if workload.kind == "call":
            name = cell.call_name(workload)
            text = client.call_text(name, workload.args)
            if workload.expect_text is not None and text != workload.expect_text:
                return GateResult(False, f"{name} returned {text[:40]!r}", len(listed),
                                  len(expected))
            if workload.expect_bytes >= 0 and len(text) != workload.expect_bytes:
                return GateResult(False, f"{name} returned {len(text)} bytes", len(listed),
                                  len(expected))
        else:
            index = workload.servers - 1
            name = cell.tool_name(index, f"s{index:02d}_t{workload.tools - 1:03d}", workload.servers)
            if client.call_text(name, {"text": "catalog"}) != "catalog":
                return GateResult(False, f"{name} returned the wrong text", len(listed),
                                  len(expected))
        return result
    except (McpError, OSError, ValueError, KeyError) as error:
        return GateResult(False, f"{type(error).__name__}: {error}")


def wait_for_gate(cell: cells.Cell, era: str, workload: cells.Workload, deadline_s: float,
                  url: str | None = None) -> GateResult:
    """Retry the gate until it passes or the deadline passes; the last result is returned."""
    deadline = time.monotonic() + deadline_s
    while True:
        result = gate(cell, era, workload, url, timeout=10.0)
        # A request refused as malformed is an answer, not a gateway still starting.
        refused = result.reason.startswith("McpError: HTTP 400")
        if result.ok or refused or time.monotonic() >= deadline:
            return result
        time.sleep(0.25)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--cell", choices=sorted(cells.CELLS), required=True)
    parser.add_argument("--era", choices=cells.ERAS, required=True)
    parser.add_argument("--workload", choices=sorted([*cells.WORKLOADS, "startup"]), required=True)
    parser.add_argument("--url", help="the cell's endpoint, if not the benchmark's port")
    parser.add_argument("--token", help="a bearer token the endpoint accepts")
    args = parser.parse_args()
    workload = cells.STARTUP if args.workload == "startup" else cells.WORKLOADS[args.workload]
    result = gate(cells.CELLS[args.cell], args.era, workload, args.url, token=args.token)
    print(json.dumps(result.to_json(), indent=2))
    return 0 if result.ok else 1


if __name__ == "__main__":
    sys.exit(main())
