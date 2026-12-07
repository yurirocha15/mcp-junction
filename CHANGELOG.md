# Changelog

All notable changes to this project are documented in this file. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses
[Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- The Helm chart serves HTTPS from the pod, with a certificate from a Secret or from cert-manager, and routes clients through a Gateway API HTTPRoute.
- The gateway serves a renewed `listen.tls` certificate without a restart: it reads the files again on SIGHUP and once they change.

### Changed

- Sessions with an HTTP server open as its calls overlap, up to `clients_per_upstream`, so a server whose calls do not overlap holds one session instead of eight.

## [0.1.0] - 2026-12-05

### Added

- A gateway that serves the tools, prompts and resources of several MCP servers, launched or reached over HTTP, on one Streamable HTTP endpoint.
- Limits on calls in progress and result size, with a memory budget check at start, so the gateway refuses work it cannot hold.
- Supervision of the servers: restarts with backoff, and a circuit breaker for HTTP servers.
- Prometheus metrics, liveness and readiness on an admin endpoint, and JSON log lines.
- Completion of prompt arguments, and cancellation of a call passed on to the server answering it.
- HTTPS on both sides, client certificates, bearer tokens for clients and for HTTP servers.
- `--stdio` serves one client over standard input and output instead of HTTP.
- Resource templates of the servers are listed, read and completed through the gateway.
- OAuth for HTTP servers: the gateway obtains tokens with the client credentials grant, with a client secret or a signed assertion.
- On SIGHUP the gateway reads its configuration again and applies the log level, client tokens, in-flight limits and call timeout without a restart.
- On Linux the gateway program allocates memory with mimalloc; `-DMCP_JUNCTION_MIMALLOC=OFF` keeps the C library's allocator.
- A benchmark of the gateway against direct access, agentgateway and docker/mcp-gateway, in `bench/`.
- OAuth for clients: the gateway accepts JWT access tokens that the configured issuer signed, checked against its published keys, and publishes protected resource metadata.
- A server's refusal of a request's params, and its answer that a resource does not exist, reach the client with the matching JSON-RPC error instead of an internal error.
- Sessions with HTTP servers keep open the connections their share of in-flight calls uses, and client sessions keep the last 16 events (1 MiB) for resuming streams.
- The gateway holds eight sessions with each HTTP server by default, so calls under load wait less on one another's answers.
- The container image runs the gateway under tini, as uid and gid 10001.
- A Helm chart in `charts/mcp-junction`, and a Docker Compose example in `examples/docker`.
- Each release publishes the container image, for amd64 and arm64, and the Helm chart to GitHub Container Registry.
- Progress a server reports for a call reaches the client that asked for progress; the server is asked for progress only then.
- Questions a server of revision 2026-07-28 asks during a call (elicitation, sampling, roots) reach a client that declared it can answer them.
- Clients that subscribe to a resource, with resources/subscribe or a subscriptions/listen stream, get the updates its server reports.
