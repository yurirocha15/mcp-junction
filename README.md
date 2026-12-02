# mcp-junction

mcp-junction is a gateway for the [Model Context Protocol](https://modelcontextprotocol.io). It
starts or connects to several MCP servers and serves their tools, prompts and resources to clients
on one Streamable HTTP endpoint. It is built on the
[MCP C++ SDK](https://github.com/yurirocha15/mcp-cpp-sdk).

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
own (elicitation, sampling, roots) get an error and are never passed on. Resource subscriptions
and the servers' log notifications are not passed on either.

The gateway listens on a loopback address unless the configuration sets another one with both
TLS and client authentication, or with `insecure_bind`.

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

## Contributing

See [docs/contributing.md](docs/contributing.md).

## License

Apache-2.0. See [LICENSE](LICENSE).
