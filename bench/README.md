# Benchmark

Measures what a gateway costs in front of MCP servers: CPU time and memory per operation, the
operations a second it sustains, the latency it adds, the memory idle sessions hold, and how fast
it is ready when it launches its servers. The gateway is compared with direct access to the same
servers, with [agentgateway](https://github.com/agentgateway/agentgateway) and with
[docker/mcp-gateway](https://github.com/docker/mcp-gateway). Versions and image digests are pinned
in [`pins.json`](pins.json).

## Setup

Every process runs in a container on the host network, pinned to CPUs of its own:

| Role | CPUs | Memory |
|---|---|---|
| Gateway under test | 2, on physical cores of their own | 2 GiB |
| Upstream servers ([`upstream/bench_upstream.cpp`](upstream/bench_upstream.cpp), built on the SDK) | 4, on physical cores of their own | 2 GiB |
| k6 2.4 and the rest of the host | the CPUs left | 4 GiB for k6 |

The other hardware threads of the gateway's and the upstream's cores stay idle. Each gateway
runs with its documented defaults, except for what every cell shares: 2 worker threads, logging
of warnings only, plain HTTP, no client authentication, and a limit of 65,536 open files instead
of the container default of 1,024, which agentgateway runs out of when 50 clients list the tools
of 20 servers. The upstream keeps 16 events per session for clients that resume a stream, instead
of the SDK's 1,024: with 1,024 it ran out of its 2 GiB while agentgateway served the legacy
catalog workload.

| Cell | Settings |
|---|---|
| `direct` | k6 talks to the upstream server itself |
| `junction` | `io_threads` 2, `log_level` `"warn"`; everything else default |
| `agentgateway` | `WORKER_THREADS=2`, `logging.level` `warn`; the configuration file is writable, so the gateway stores the session key it generates and encrypts session ids, as it does by default |
| `docker-mcp-gateway` | `GOMAXPROCS=2`, `--log-calls=false`, `--allow-unauthenticated`; `--static`, without which it exits at start when it cannot reach the Docker daemon; `DOCKER_MCP_ALLOW_INSECURE_REMOTE_URLS=1`, without which it refuses `http://` servers |

## Workloads

| Workload | What one operation is |
|---|---|
| `echo` | `tools/call` of a tool that returns a short text |
| `blob4k` | `tools/call` of a tool that returns 4 KiB of text |
| `catalog` | `tools/list` of all 1,002 tools of 20 servers, every page of it |
| startup | 8 servers the gateway launches over stdio, 402 tools |

Each runs in both protocol eras: revision 2026-07-28, where every request stands alone, and
revision 2025-11-25, where each client initializes a session first. An operation counts only when
its answer is checked: the right text, or the whole listing. Any failed check ends the run.

In `catalog`, mcp-junction answers from the catalog it gathered at start, where agentgateway asks
every server again for each listing.

Before a cell is timed, [`verify_gateway.py`](verify_gateway.py) lists its tools, checks that every
upstream tool is there under the cell's name for it, and calls a tool. A cell that fails is
reported with the reason instead of numbers. Cells that cannot run a workload are listed in
[`cells.py`](cells.py) with the reason. The check still runs on such a gateway when it can be
started, so a reason that stops being true fails the run.

## Runs

```console
python3 bench/run_gateway.py prepare                        # build and pull the images
python3 bench/run_gateway.py capacity                       # one short round of everything
python3 bench/run_gateway.py capacity --profile official    # 3 rounds of 5 minutes
python3 bench/run_gateway.py paced --rate-from <capacity folder> --profile official
python3 bench/run_gateway.py sessions --profile official    # 5,000 idle legacy sessions
python3 bench/run_gateway.py startup --profile official
```

| Run | What it measures |
|---|---|
| `capacity` | 50 clients that send their next request as soon as an answer arrives; the gateways only, since direct access outruns what k6 can send from the shared CPUs |
| `paced` | a fixed rate, half the lowest capacity any cell reached for that workload, so every cell does the same work and latency is not queueing; the table counts the requests k6 could not start at their time because all 50 clients were waiting for answers |
| `sessions` | memory before and while holding idle legacy sessions; every session is checked to be alive at the end |
| `startup` | time from `docker run` until a client lists every tool, and memory and processes after one and after five client sessions |

The `validate` profile is one round of 30 seconds after a 10-second warmup; `official` is 3
rounds of 5 minutes after 30 seconds, with the cells in a counterbalanced order each round. An
official run needs a committed tree. The gateway's CPU time is read from its cgroup, so it counts
every thread and every process it launches; its memory is sampled from the cgroup four times a
second, counted as `docker stats` counts it. The k6 container, the upstream and the shared CPUs
are sampled once a second as well, and a run in which the 95th percentile of one of them passed
90 percent of its CPUs or memory is invalid.

`prepare` fetches three scripts of the SDK's benchmark (`collect_stats.py`,
`validate_resource_headroom.py`, `benchmark_order.py`) at the SDK commit the gateway builds
against, and records their hashes.

## Results

Each run writes a folder under `bench/results/` (or `--out`): `manifest.json` with the commits,
image digests, versions, limits and schedule; one `result.json` per cell and round with the raw
files behind it; and `summary.json` and `RESULTS.md`, whose values are medians over the rounds.
Results of different runs are never combined.

```console
python3 bench/summarize.py <result folder>
```

The four folders of one official run become the repository's `bench/RESULTS.md`, which starts
with what their manifests record about the run. The script refuses folders that ran another
profile, other commits or other images, or that did not complete:

```console
python3 bench/publish_results.py bench/RESULTS.md <capacity> <paced> <sessions> <startup>
```

The README cites rows of those tables between `<!-- benchmark: begin -->` and
`<!-- benchmark: end -->`. `check_readme_numbers.py`, which CI runs, fails when a row there is not
in `bench/RESULTS.md` under the same heading, or when the text around the tables names a figure:

```console
python3 bench/check_readme_numbers.py
```

The tests of the driver, the gate and the summaries start no container:

```console
python3 -m pytest bench/tests -q
```
