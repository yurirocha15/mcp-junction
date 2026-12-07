# mcp-junction

mcp-junction is a gateway for the [Model Context Protocol](https://modelcontextprotocol.io). It
starts or connects to several MCP servers and serves their tools, prompts and resources to clients
on one Streamable HTTP endpoint. It is built on the
[MCP C++ SDK](https://github.com/yurirocha15/mcp-cpp-sdk).

## Why use it

One mcp-junction process serves all of its clients from the same upstream connections and the
same launched servers, with little memory and CPU time for each request. In
[the benchmark](#performance), where each gateway gets the same CPUs and memory in front of the
same servers, mcp-junction:

- used the least memory of the gateways under load in every workload but one, catalog listings
  over sessions of revision 2025-11-25, where docker/mcp-gateway used slightly less, and held
  each idle session in less memory than either of them;
- listed a catalog gathered from many servers several times as often as agentgateway and
  docker/mcp-gateway, for a fraction of their CPU time per listing: it answers from the catalog
  it gathered at start, where agentgateway asks every server again for each listing;
- served at least as many tool calls a second as agentgateway in every workload, clearly more
  over revision 2026-07-28, and several times as many as docker/mcp-gateway;
- added about as much latency to a call as agentgateway at a fixed rate, or less, and less than
  docker/mcp-gateway;
- started no processes for new clients, since it launches each server once for all of them,
  where agentgateway launches the servers again for each session.

## What it does

- Serves tools (`tools/list`, `tools/call`), prompts (`prompts/list`, `prompts/get`, with
  `completion/complete` for their arguments) and resources (`resources/list`, `resources/read`)
  from every configured server. Clients may speak protocol revision 2026-07-28 or any earlier
  revision back to 2024-11-05.
- Passes a client's cancellation of a call on to the server answering it, and the server's
  progress reports back to a client that asked for them.
- Asks the client the questions a server of revision 2026-07-28 asks during a call
  (elicitation, sampling, roots), when the client declared it can answer them, and gives the
  server the answers.
- Passes on the updates of the resources a client subscribed to, with `resources/subscribe` or a
  `subscriptions/listen` stream, from servers that send them.
- Reaches each server over standard input and output (the gateway launches it) or over
  Streamable HTTP, plain or with TLS, sending a bearer token or an OAuth token it obtains with
  the client credentials grant. For each server it uses revision 2026-07-28, the earlier
  revisions or whichever the server offers.
- Serves clients over plain HTTP or HTTPS, with optional client certificates, and can require a
  bearer token: one of a list of configured tokens, or an OAuth access token that an
  authorization server signed, checked against the server's published keys. With `--stdio` it
  serves one client over standard input and output instead, for clients that launch their
  servers.
- Prefixes every tool and prompt name with the server's id (`files__read_file`), and every
  resource URI and URI template with `mcpj:<server>:` (`mcpj:files:file:///notes.txt`), so
  names from different servers never clash.
- Refuses a call it cannot take at once instead of queueing it. It limits how many calls run at
  once in total and per server, and how large an answer may be. At start it refuses a
  configuration whose limits could exceed its memory budget.
- Starts a launched server again when it exits, and reconnects to a server it lost, with capped
  backoff. It stops calling an HTTP server that keeps failing until a probe reaches it again.
- Serves Prometheus metrics, liveness and readiness on a separate admin port, and writes one JSON
  log line per event.

The gateway reads each server's catalog once, when it starts. A server that changes its tools,
prompts or resources later needs a gateway restart for clients to see the change.

Tool and prompt descriptions, schemas and resource text come from the servers, and the gateway
passes them on as they are, within its length limits. Configure only servers whose text you are
willing to show to your clients' models.

## Not supported yet

Live catalogs. The questions a server of revision 2025-11-25 or earlier sends as requests of its
own (elicitation, sampling, roots) get an error and are never passed on. The servers' log
notifications are not passed on either.

The gateway listens on a loopback address unless the configuration sets another one with both
TLS and client authentication, or with `insecure_bind`.

## Performance

<!-- benchmark: begin -->
The tables come from [`bench/RESULTS.md`](bench/RESULTS.md), which names the host, the
versions and the limits of the run and holds all of its tables, for protocol revision 2026-07-28
as well; [`bench/README.md`](bench/README.md) describes the method. Each gateway runs in a
container with the same CPUs and memory, in front of the same upstream servers, and each value is
the median of the run's rounds. The tables here use protocol revision 2025-11-25, which every
gateway in the comparison serves.

### tools/list of 1,002 tools from 20 servers, protocol revision 2025-11-25

The most operations a second, with clients that send each request as soon as the last answer
arrives:

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 3,195 | 0.625 | 41.2 | 14.55 / 15.95 | 0.7 |
| agentgateway | 790 | 2.532 | 174.6 | 63.80 / 114.08 | 4.1 |
| docker-mcp-gateway | 990 | 1.939 | 39.4 | 42.20 / 163.27 | 0.1 |

### tools/call, small result, protocol revision 2025-11-25

The most operations a second, with clients that send each request as soon as the last answer
arrives:

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 49,454 | 0.040 | 9.6 | 0.94 / 1.33 | 0.0 |
| agentgateway | 48,713 | 0.041 | 23.6 | 0.98 / 1.43 | 0.0 |
| docker-mcp-gateway | 12,780 | 0.152 | 36.8 | 3.53 / 9.53 | 0.1 |

### tools/call, 4 KiB result, protocol revision 2025-11-25

The most operations a second, with clients that send each request as soon as the last answer
arrives:

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 45,484 | 0.044 | 16.0 | 1.01 / 1.50 | 0.0 |
| agentgateway | 44,113 | 0.045 | 26.1 | 1.07 / 1.57 | 0.0 |
| docker-mcp-gateway | 5,203 | 0.374 | 37.6 | 8.93 / 23.27 | 0.2 |

### tools/call, small result, protocol revision 2025-11-25, 6,390 operations/s

Latency at a fixed rate that every gateway sustains, next to direct access to the upstream
server:

| Cell | Latency p50 / p95 / p99 ms | Added p50 / p99 ms | CPU ms per operation | Memory p95 MiB | Not started on time |
|---|---:|---:|---:|---:|---:|
| direct | 0.07 / 0.10 / 0.13 | - | 0.030 | 4.6 | 0 |
| junction | 0.16 / 0.22 / 0.25 | 0.10 / 0.12 | 0.061 | 7.8 | 0 |
| agentgateway | 0.15 / 0.24 / 0.26 | 0.08 / 0.14 | 0.063 | 19.1 | 0 |
| docker-mcp-gateway | 0.27 / 1.42 / 2.25 | 0.21 / 2.12 | 0.161 | 34.7 | 188 |

### 5,000 idle sessions of protocol revision 2025-11-25

Memory before and while holding idle sessions; each one takes less in mcp-junction than in the
other gateways:

| Cell | Sessions held | Memory idle MiB | Memory held p95 MiB | Bytes per session |
|---|---:|---:|---:|---:|
| junction | 5,000 | 5.5 | 23.1 | 3,687 |
| agentgateway | 5,000 | 11.1 | 38.6 | 5,706 |
| docker-mcp-gateway | 5,000 | 9.3 | 112.7 | 21,588 |

### Start with 8 launched servers

Servers the gateway launches over standard input and output: the time until a client lists every
tool, and the memory and processes of the gateway's container, its servers included, as clients
arrive:

| Cell | Ready median / max s | Memory after 1 / 5 sessions MiB | Processes after 1 / 5 sessions |
|---|---:|---:|---:|
| junction | 0.11 / 0.12 | 12.7 / 10.8 | 10 / 10 |
| agentgateway | 0.14 / 0.15 | 18.0 / 37.5 | 9 / 41 |
| docker-mcp-gateway | not supported: runs local servers as containers through the Docker daemon | | |

<!-- benchmark: end -->

## Build

The gateway needs a C++20 compiler, CMake 3.20 or later, Boost 1.74 to 1.90, nlohmann_json
3.10.5 or later and OpenSSL 3. CI builds it with GCC on Ubuntu 22.04 and 24.04 and with Apple
Clang on macOS. CMake fetches the SDK at the commit `CMakeLists.txt` names, jwt-cpp 0.7.3 and,
on Linux, mimalloc 3.7.1, which the gateway program allocates its memory with;
`-DMCP_JUNCTION_MIMALLOC=OFF` keeps the C library's allocator.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

`-DMCP_JUNCTION_BUILD_TESTS=OFF` builds the gateway only. A container image builds from the
`Dockerfile`:

```sh
docker build -t mcp-junction .
```

## Run

The configuration is a JSON file owned by the user the gateway runs as (or by root) that no
group or other user may write.
[`examples/junction.json`](examples/junction.json) is a starting point, and
[docs/configuration.md](docs/configuration.md) describes every key.

```sh
install -m 600 examples/junction.json junction.json
mcp-junction --config junction.json --check
mcp-junction --config junction.json
```

`--check` reads and checks the file, then exits. Clients connect to `http://127.0.0.1:8080/mcp`
with the example file.

A client that launches its MCP servers can launch the gateway as one of them with
`mcp-junction --config junction.json --stdio`. It then serves that client over standard input and
output, and `listen` does not apply. Its admin endpoint still starts: set `admin.enabled` to
`false`, or `admin.port` to `0`, when several gateways run at once. [docs/operations.md](docs/operations.md) describes errors, metrics, logs,
readiness and shutdown.

[docs/deployment.md](docs/deployment.md) describes the container image each release publishes,
a Docker Compose example, and the Helm chart for Kubernetes.

## Contributing

See [docs/contributing.md](docs/contributing.md).

## License

Apache-2.0. See [LICENSE](LICENSE).
