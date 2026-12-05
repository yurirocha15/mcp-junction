"""Tests of the benchmark's driver, gate and summaries. They start no container."""

from __future__ import annotations

import json
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import cells  # noqa: E402
import check_readme_numbers  # noqa: E402
import fetch_harness  # noqa: E402
import publish_results  # noqa: E402
import run_gateway  # noqa: E402
import summarize  # noqa: E402
import verify_gateway  # noqa: E402

# --- A gateway double for the gate -------------------------------------------------------------


class FakeGateway:
    """Answers tools/list with the given names, in pages of two, and tools/call with a text.

    With a token, a request without it as its bearer token gets status 401.
    """

    def __init__(self, names: list[str], text: str, refuse: bool = False,
                 token: str | None = None):
        names_ = names
        text_ = text

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self) -> None:  # noqa: N802 - the handler interface
                request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                if token is not None and self.headers.get("Authorization") != f"Bearer {token}":
                    self.send_response(401)
                    self.end_headers()
                    return
                if refuse:
                    self.send_response(400)
                    self.end_headers()
                    self.wfile.write(b"Unsupported protocol version")
                    return
                if "id" not in request:
                    self.send_response(202)
                    self.end_headers()
                    return
                if request["method"] == "tools/list":
                    start = int(request["params"].get("cursor", 0))
                    result = {"tools": [{"name": name} for name in names_[start:start + 2]]}
                    if start + 2 < len(names_):
                        result["nextCursor"] = str(start + 2)
                elif request["method"] == "initialize":
                    result = {"protocolVersion": verify_gateway.LEGACY}
                else:
                    result = {"content": [{"type": "text", "text": text_}]}
                body = json.dumps({"jsonrpc": "2.0", "id": request["id"], "result": result})
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Mcp-Session-Id", "s1")
                self.end_headers()
                self.wfile.write(body.encode())

            def log_message(self, *args: object) -> None:
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)

    def __enter__(self) -> str:
        self.thread.start()
        return f"http://127.0.0.1:{self.server.server_port}/mcp"

    def __exit__(self, *args: object) -> None:
        self.server.shutdown()
        self.server.server_close()


def junction_names(workload: cells.Workload) -> list[str]:
    return sorted(cells.CELLS["junction"].expected_tools(workload))


@pytest.mark.parametrize("era", cells.ERAS)
def test_correctness_gate_excludes_cell_with_wrong_listing(era: str) -> None:
    workload = cells.WORKLOADS["echo"]
    listing = junction_names(workload)[1:]
    with FakeGateway(listing, "hello") as url:
        result = verify_gateway.gate(cells.CELLS["junction"], era, workload, url)
    assert not result.ok
    assert "lacks 1 of 2 tools" in result.reason


def test_correctness_gate_passes_a_right_cell_and_counts_extra_tools() -> None:
    workload = cells.WORKLOADS["echo"]
    with FakeGateway([*junction_names(workload), "own-tool"], "hello") as url:
        result = verify_gateway.gate(cells.CELLS["junction"], "legacy", workload, url)
    assert result.ok, result.reason
    assert result.listed == 3 and result.extra_tools == ["own-tool"]


def test_correctness_gate_checks_the_result_text() -> None:
    workload = cells.WORKLOADS["blob4k"]
    with FakeGateway(junction_names(workload), "x" * 4095) as url:
        result = verify_gateway.gate(cells.CELLS["junction"], "modern", workload, url)
    assert not result.ok and "4095 bytes" in result.reason


def test_gate_stops_waiting_when_the_gateway_refuses_the_request() -> None:
    with FakeGateway([], "", refuse=True) as url:
        started = time.monotonic()
        result = verify_gateway.wait_for_gate(cells.CELLS["junction"], "modern",
                                              cells.WORKLOADS["echo"], 30, url)
    assert not result.ok and "HTTP 400" in result.reason
    assert time.monotonic() - started < 5


@pytest.mark.parametrize("era", cells.ERAS)
def test_gate_sends_the_bearer_token_it_is_given(era: str) -> None:
    workload = cells.WORKLOADS["echo"]
    with FakeGateway(junction_names(workload), "hello", token="secret-token") as url:
        refused = verify_gateway.gate(cells.CELLS["junction"], era, workload, url)
        accepted = verify_gateway.gate(cells.CELLS["junction"], era, workload, url,
                                       token="secret-token")
    assert not refused.ok and "HTTP 401" in refused.reason
    assert accepted.ok, accepted.reason


def test_check_listing_reports_names_listed_twice() -> None:
    assert "twice" in verify_gateway.check_listing({"a"}, ["a", "a"])
    assert verify_gateway.check_listing({"a"}, ["a", "b"]) == ""


def test_parse_answer_reads_the_answer_from_an_event_stream() -> None:
    body = 'event: message\ndata: {"jsonrpc":"2.0","method":"x"}\n\ndata: {"id":7,"result":{}}\n\n'
    assert verify_gateway.parse_answer("text/event-stream", body, 7) == {"id": 7, "result": {}}


def test_gate_result_marks_excluded_and_unsupported_cells(monkeypatch) -> None:
    failed = verify_gateway.GateResult(False, "the listing lacks 2 of 2 tools")
    monkeypatch.setattr(verify_gateway, "wait_for_gate", lambda *args, **kwargs: failed)
    result: dict = {}
    assert run_gateway.gate_cell(cells.CELLS["junction"], "modern", cells.WORKLOADS["echo"],
                                 result) is None
    assert result["status"] == "excluded" and result["reason"] == failed.reason
    result = {}
    run_gateway.gate_cell(cells.CELLS["docker-mcp-gateway"], "modern", cells.WORKLOADS["echo"],
                          result)
    assert result["status"] == "unsupported" and "2025-11-25" in result["reason"]


def test_a_cell_listed_as_unsupported_that_passes_the_gate_fails(monkeypatch) -> None:
    monkeypatch.setattr(verify_gateway, "wait_for_gate",
                        lambda *args, **kwargs: verify_gateway.GateResult(True))
    result: dict = {}
    run_gateway.gate_cell(cells.CELLS["docker-mcp-gateway"], "modern", cells.WORKLOADS["echo"],
                          result)
    assert result["status"] == "failed"


# --- Manifest -----------------------------------------------------------------------------------


def make_context(tmp_path: Path) -> run_gateway.Context:
    cpus = run_gateway.partition(set(range(24)), {cpu: frozenset({cpu % 12, cpu % 12 + 12})
                                                  for cpu in range(24)})
    return run_gateway.Context(out=tmp_path, mode="capacity", profile_name="official",
                               profile=run_gateway.PROFILES["official"], cpus=cpus,
                               images={}, harness=tmp_path, uid=1000, gid=1000,
                               host_memory=64 << 30)


def test_bench_manifest_records_pins_and_limits(tmp_path: Path) -> None:
    ctx = make_context(tmp_path)
    images = {"agentgateway": {"ref": run_gateway.PINS["agentgateway"]["image"], "id": "sha256:1",
                               "repo_digests": ["ghcr.io/agentgateway/agentgateway@sha256:2"]}}
    harness = {"commit": "c" * 40, "sha256": {"collect_stats.py": "d" * 64}}
    manifest = run_gateway.build_manifest(
        ctx, {"commit": "a" * 40, "dirty": False}, images, harness, {"cpus": 24},
        [["junction", "direct"]], {"seed": 1})
    assert manifest["sdk"]["commit"] == fetch_harness.sdk_pin()
    assert manifest["harness"] == harness
    assert manifest["images"]["agentgateway"]["repo_digests"]
    assert manifest["competitors"]["agentgateway"]["version"] == "v1.7.0"
    assert manifest["competitors"]["docker-mcp-gateway"]["commit"]
    assert manifest["k6"]["image"].startswith("grafana/k6:")
    assert manifest["limits"]["gateway"] == {"cpus": 2, "memory_bytes": 2 << 30}
    assert manifest["limits"]["upstream"]["cpus"] == 4
    assert manifest["limits"]["k6"]["vus"] == 50
    assert manifest["max_sessions"]["junction"] == 10000
    assert "SDK linked statically" in manifest["junction"]["build"]
    assert manifest["junction"]["commit"] == "a" * 40
    assert manifest["workers"]["agentgateway"] == "WORKER_THREADS=2"
    assert manifest["profile"]["rounds"] == 3 and manifest["profile"]["measure_s"] == 300


def test_every_pinned_image_names_a_digest() -> None:
    for key in ("k6", "agentgateway", "docker-mcp-gateway"):
        assert "@sha256:" in run_gateway.PINS[key]["image"], key


def test_sdk_pin_is_read_from_the_build() -> None:
    assert len(fetch_harness.sdk_pin()) == 40


# --- CPU partition ------------------------------------------------------------------------------


def test_partition_gives_whole_cores_to_the_gateway_and_the_upstream() -> None:
    siblings = {cpu: frozenset({cpu % 12, cpu % 12 + 12}) for cpu in range(24)}
    cpus = run_gateway.partition(set(range(24)), siblings)
    assert cpus["gateway"] == [10, 11]
    assert cpus["upstream"] == [6, 7, 8, 9]
    assert cpus["reserved"] == [18, 19, 20, 21, 22, 23]
    assert cpus["shared"] == [0, 1, 2, 3, 4, 5, 12, 13, 14, 15, 16, 17]


def test_partition_refuses_a_host_without_cores_to_share() -> None:
    with pytest.raises(ValueError):
        run_gateway.partition(set(range(6)), {cpu: frozenset({cpu}) for cpu in range(6)})


def test_parse_cpu_list() -> None:
    assert run_gateway.parse_cpu_list("0-2,5,7-8\n") == {0, 1, 2, 5, 7, 8}


# --- Cells --------------------------------------------------------------------------------------


def test_catalog_workload_lists_1002_tools_under_every_gateway() -> None:
    workload = cells.WORKLOADS["catalog"]
    for name in ("junction", "agentgateway", "docker-mcp-gateway"):
        assert len(cells.CELLS[name].expected_tools(workload)) == 1002, name


def test_tool_names_follow_each_gateway() -> None:
    echo = cells.WORKLOADS["echo"]
    assert cells.CELLS["direct"].call_name(echo) == "echo"
    assert cells.CELLS["junction"].call_name(echo) == "u00__echo"
    assert cells.CELLS["agentgateway"].call_name(echo) == "echo"
    assert cells.CELLS["agentgateway"].tool_name(3, "s03_t000", 20) == "u03_s03_t000"
    assert cells.CELLS["docker-mcp-gateway"].tool_name(3, "s03_t000", 20) == "s03_t000"


def test_configs_name_every_upstream(tmp_path: Path) -> None:
    catalog = cells.WORKLOADS["catalog"]
    junction = json.loads(cells.CELLS["junction"].config_files(catalog)["junction.json"])
    assert junction["io_threads"] == 2 and junction["log_level"] == "warn"
    assert junction["upstreams"]["u19"] == {"url": "http://127.0.0.1:18719/mcp"}
    agent = json.loads(cells.CELLS["agentgateway"].config_files(catalog)["config.yaml"])
    targets = agent["binds"][0]["listeners"][0]["routes"][0]["backends"][0]["mcp"]["targets"]
    assert [t["name"] for t in targets] == [f"u{i:02d}" for i in range(20)]
    docker = cells.CELLS["docker-mcp-gateway"]
    files = docker.config_files(catalog)
    assert len(json.loads(files["bench.yaml"])["registry"]) == 20
    config = cells.write_config(docker, catalog, tmp_path / "docker")
    args = docker.run_args(config, "image", 1000, 1000)
    assert "--servers=" + ",".join(f"u{i:02d}" for i in range(20)) in args
    assert oct(config.joinpath("bench.yaml").stat().st_mode & 0o777) == "0o644"


def test_stdio_configs_launch_the_upstream_program() -> None:
    junction = json.loads(cells.CELLS["junction"].config_files(cells.STARTUP)["junction.json"])
    assert junction["upstreams"]["u07"]["command"] == [
        cells.UPSTREAM_PROGRAM, "--stdio", "--index", "7", "--tools", "50"]
    agent = json.loads(cells.CELLS["agentgateway"].config_files(cells.STARTUP)["config.yaml"])
    target = agent["binds"][0]["listeners"][0]["routes"][0]["backends"][0]["mcp"]["targets"][7]
    assert target["stdio"]["cmd"] == cells.UPSTREAM_PROGRAM


def test_the_junction_runs_as_the_owner_of_its_configuration(tmp_path: Path) -> None:
    args = cells.CELLS["junction"].run_args(tmp_path, "image", 1234, 5678)
    assert args[:2] == ["--user", "1234:5678"]


# --- Summaries ----------------------------------------------------------------------------------


def write_result(folder: Path, round_label: str, cell: str, **fields: object) -> None:
    path = folder / round_label / "modern-echo" / cell
    path.mkdir(parents=True)
    result = {"cell": cell, "era": "modern", "workload": "echo", "round": round_label, **fields}
    (path / "result.json").write_text(json.dumps(result))


def test_summary_takes_medians_over_rounds_and_keeps_reasons(tmp_path: Path) -> None:
    (tmp_path / "manifest.json").write_text(json.dumps(
        {"mode": "capacity", "profile": {"name": "official"}, "status": "complete"}))
    for index, ops in enumerate((900.0, 1000.0, 1100.0), start=1):
        write_result(tmp_path, f"round-{index}", "junction", status="ok", ops_per_s=ops,
                     cpu_ms_per_op=0.1 * index, latency_ms={"p50": 1.0, "p99": 2.0},
                     memory_bytes={"p95": 10 << 20})
        write_result(tmp_path, f"round-{index}", "docker-mcp-gateway", status="unsupported",
                     reason="serves protocol revisions up to 2025-11-25")
    summary = summarize.write(tmp_path)
    row = summary["capacity"]["modern"]["echo"]["junction"]
    assert row["ops_per_s"] == {"median": 1000.0, "min": 900.0, "max": 1100.0}
    assert row["cpu_ms_per_op"]["median"] == pytest.approx(0.2)
    text = (tmp_path / "RESULTS.md").read_text()
    assert "| junction | 1,000 | 0.200 | 10.0 | 1.00 / 2.00 |" in text
    assert "| docker-mcp-gateway | not supported: serves protocol revisions up to 2025-11-25 |" in text


def test_summary_marks_a_cell_with_a_failed_round(tmp_path: Path) -> None:
    (tmp_path / "manifest.json").write_text(json.dumps(
        {"mode": "capacity", "profile": {"name": "validate"}, "status": "failed"}))
    write_result(tmp_path, "round-1", "junction", status="ok", ops_per_s=1.0)
    write_result(tmp_path, "round-2", "junction", status="failed", error="k6 exited with status 99")
    row = summarize.summarize(tmp_path)["capacity"]["modern"]["echo"]["junction"]
    assert row == {"status": "failed", "error": "k6 exited with status 99", "rounds": 2}


def test_paced_rate_is_half_the_lowest_capacity() -> None:
    summary = {"capacity": {"modern": {"echo": {
        "direct": {"status": "ok", "ops_per_s": {"median": 40000.0}},
        "junction": {"status": "ok", "ops_per_s": {"median": 20000.0}},
        "docker-mcp-gateway": {"status": "unsupported"},
    }}}}
    assert run_gateway.paced_rates(summary) == {"modern": {"echo": 10000}}


def test_paced_table_counts_requests_not_started_on_time(tmp_path: Path) -> None:
    (tmp_path / "manifest.json").write_text(json.dumps(
        {"mode": "paced", "profile": {"name": "validate"}, "status": "complete",
         "settings": {"rates": {"modern": {"echo": 5000}}}}))
    latency = {"p50": 1.0, "p95": 1.5, "p99": 2.0}
    write_result(tmp_path, "round-1", "direct", status="ok", cpu_ms_per_op=0.01,
                 latency_ms=latency, dropped_iterations=0)
    write_result(tmp_path, "round-1", "junction", status="ok", cpu_ms_per_op=0.05,
                 latency_ms={"p50": 1.25, "p95": 2.0, "p99": 3.0},
                 memory_bytes={"p95": 12 << 20}, dropped_iterations=164)
    summarize.write(tmp_path)
    text = (tmp_path / "RESULTS.md").read_text()
    assert "| Not started on time |" in text
    assert "| junction | 1.25 / 2.00 / 3.00 | 0.25 / 1.00 | 0.050 | 12.0 | 164 |" in text


# --- Published results and the README -----------------------------------------------------------


def official_folder(root: Path, mode: str, minute: int, **changes: object) -> Path:
    folder = root / mode
    manifest = {
        "mode": mode, "status": "complete",
        "profile": {"name": "official", "rounds": 3, "warmup_s": 30, "measure_s": 300},
        "started": f"2026-12-02T00:{minute:02d}:00+00:00",
        "finished": f"2026-12-02T00:{minute + 1:02d}:00+00:00",
        "settings": {"count": 5000, "servers": 8, "rates": {"modern": {"echo": 5000}}},
        "host": {"cpu_model": "Test CPU", "cpus": 24, "kernel": "7.0.0", "docker": "29.9.2"},
        "limits": {"gateway": {"cpus": 2, "memory_bytes": 2 << 30}, "upstream": {"cpus": 4},
                   "k6": {"cpus": 12, "vus": 50}},
        "cpu_sets": {"gateway": [10, 11]},
        "junction": {"commit": "a" * 40, "dirty": False},
        "sdk": {"commit": "b" * 40}, "harness": {"commit": "b" * 40},
        "competitors": {"agentgateway": {"version": "v1.7.0"},
                        "docker-mcp-gateway": {"version": "v0.44.3"}},
        "k6": {"version": "v2.4.0", "image": "grafana/k6@sha256:1"},
        "images": {"junction": {"id": "sha256:1"}},
    }
    manifest.update(changes)
    folder.mkdir()
    (folder / "manifest.json").write_text(json.dumps(manifest))
    write_result(folder, "round-1", "junction", status="ok", ops_per_s=1000.0, cpu_ms_per_op=0.1,
                 latency_ms={"p50": 1.0, "p95": 1.5, "p99": 2.0}, sessions_alive=5000,
                 ready_s={"median": 0.5, "max": 0.7})
    return folder


def test_published_results_hold_one_run_and_refuse_another(tmp_path: Path) -> None:
    folders = [official_folder(tmp_path, mode, index) for index, mode in
               enumerate(("capacity", "paced", "sessions", "startup"))]
    out = tmp_path / "RESULTS.md"
    publish_results.publish(out, folders)
    text = out.read_text()
    assert text.startswith("# Benchmark results")
    assert "mcp-junction aaaaaaaaaaaa with mcp-cpp-sdk bbbbbbbbbbbb" in text
    assert "from 2026-12-02T00:00:00+00:00 to 2026-12-02T00:04:00+00:00" in text
    assert "### tools/call, small result, protocol revision 2026-07-28" in text
    assert "### 5,000 idle sessions of protocol revision 2025-11-25" in text
    assert "### Start with 8 launched servers" in text

    other = tmp_path / "other"
    other.mkdir()
    changed = official_folder(other, "sessions", 2, junction={"commit": "c" * 40, "dirty": False})
    with pytest.raises(publish_results.RunError, match="junction.commit"):
        publish_results.publish(out, [folders[0], folders[1], changed, folders[3]])
    validate = tmp_path / "validate"
    validate.mkdir()
    short = official_folder(validate, "startup", 3, profile={"name": "validate"})
    with pytest.raises(publish_results.RunError, match="validate profile"):
        publish_results.publish(out, [*folders[:3], short])
    with pytest.raises(publish_results.RunError, match="missing modes: startup"):
        publish_results.publish(out, folders[:3])


RESULTS_TEXT = """# Benchmark results

### A

| Cell | Value |
|---|---:|
| junction | 1.0 |
| other | 2.0 |

### B

| Cell | Value |
|---|---:|
| junction | 3.0 |
"""


def readme_with(body: str) -> str:
    return f"Intro with 42 in it.\n\n{check_readme_numbers.BEGIN}\n{body}{check_readme_numbers.END}\n"


def test_readme_numbers_must_be_rows_of_the_results() -> None:
    table = "| Cell | Value |\n|---|---:|\n"
    good = readme_with(f"In revision 2026-07-28:\n\n### A\n\n{table}| junction | 1.0 |\n")
    assert check_readme_numbers.problems(good, RESULTS_TEXT) == []
    assert check_readme_numbers.problems("No section.\n", RESULTS_TEXT) == []

    moved = readme_with(f"### A\n\n{table}| junction | 3.0 |\n")
    assert check_readme_numbers.problems(moved, RESULTS_TEXT) == [
        "under 'A', RESULTS.md has no row '| junction | 3.0 |'"]
    unknown = readme_with(f"### C\n\n{table}| junction | 1.0 |\n")
    assert "no table of RESULTS.md has the heading 'C'" in check_readme_numbers.problems(
        unknown, RESULTS_TEXT)[0]
    figure = readme_with(f"It is 2 times as fast.\n\n### A\n\n{table}| junction | 1.0 |\n")
    assert check_readme_numbers.problems(figure, RESULTS_TEXT) == [
        "the text names a figure outside the tables: 'It is 2 times as fast.'"]
    with pytest.raises(ValueError):
        check_readme_numbers.problems(f"{check_readme_numbers.BEGIN}\n| x |\n", RESULTS_TEXT)


# --- Container ends -----------------------------------------------------------------------------


class Done:
    def __init__(self, returncode: int, stdout: str = ""):
        self.returncode, self.stdout = returncode, stdout


@pytest.mark.parametrize(("state", "expected"), [
    (Done(0, "true false 0\n"), ""),
    (Done(0, "false true 137\n"), "the container ran out of memory"),
    (Done(0, "false false 1\n"), "the container exited with status 1"),
    (Done(1), ""),
])
def test_a_container_that_ended_is_named_in_the_error(
        monkeypatch: pytest.MonkeyPatch, state: Done, expected: str) -> None:
    monkeypatch.setattr(run_gateway, "run", lambda command, check=True: state)
    assert run_gateway.container_end("mcpj-bench-gateway") == expected
    error = FileNotFoundError("cpu.stat")
    text = run_gateway.failure(error)
    assert text == (f"gateway: {expected}; upstream: {expected}; FileNotFoundError: cpu.stat"
                    if expected else "FileNotFoundError: cpu.stat")


def test_every_container_gets_the_same_open_file_limit(monkeypatch: pytest.MonkeyPatch) -> None:
    commands = []
    monkeypatch.setattr(run_gateway, "run",
                        lambda command, check=True: commands.append(command) or Done(0, "id\n"))
    assert run_gateway.start_container("name", [10, 11], 1 << 30, ["image"]) == "id"
    assert "nofile=65536:65536" in commands[0]
    assert commands[0][-1] == "image"
