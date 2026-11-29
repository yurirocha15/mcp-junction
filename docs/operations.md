# Running the gateway

## Start

The gateway reads its configuration, starts the admin endpoint, then connects to every server and
reads its tools, prompts and resources. It serves clients once every required server has listed
its catalog, and keeps trying a required server that fails with the backoff the configuration
sets. A server that is not required gets one attempt.

A server's catalog entries are checked as they are read. The gateway leaves out an entry whose
name it cannot list, that is larger than `max_entry_bytes`, that has a malformed schema or that is
listed twice, and logs `catalog_entry_skipped` for it. It drops `x-mcp-header` annotations from
tool schemas and does not pass on output schemas. A server whose catalog breaks
`max_catalog_items` or `max_catalog_bytes`, or one that sends a list page larger than the message
limit, fails its start.

## Container

The image from the `Dockerfile` runs the gateway as user `junction` (uid 10001) with
`--config /etc/mcp-junction/junction.json`. Mount a configuration file owned by root or by uid
10001, or run the container with `--user` set to the file's owner. To be reachable from outside
the container, the file must set `listen.host` to `0.0.0.0` with `listen.tls` and `auth`, or with
`insecure_bind: true`, and `admin.host` to `0.0.0.0` with `admin.insecure_bind: true`. Servers the
gateway launches must be installed in an image built on this one.

## Errors

A failed `tools/call` returns a result with `isError: true` whose text starts with one of these:

| Text | Cause |
|---|---|
| `upstream error` | The server answered with an error or a malformed result. Its message follows, cut to 1000 characters. |
| `upstream unavailable` | The gateway could not reach the server, or the server ended during the call. |
| `upstream timed out` | No answer within `call_timeout_ms`. |
| `upstream busy` | A limit on calls in progress was reached. The gateway refuses the call instead of queueing it. |
| `upstream result too large` | The answer was larger than `max_result_bytes` plus 64 KiB. |
| `shutting down` | The call arrived as the gateway began to shut down, before it was sent to the server. |
| `cancelled` | The client cancelled the call. The client does not read this result. |

A failed `prompts/get`, `resources/read` or `completion/complete` returns JSON-RPC error -32603, as
does completion for a prompt the gateway does not list. An unknown tool or prompt name returns
-32602. An unknown resource URI returns -32602 to clients of revision 2026-07-28 and -32002 to
clients of earlier revisions.

A launched server that sends a message larger than the limit is stopped and started again, and
its calls in progress fail as `upstream unavailable`.

Results pass through as the server sent them, except that the gateway removes the fields that
describe the server itself (`serverInfo` in `_meta`, `resultType`, `cacheScope`, `ttlMs`), maps
resource URIs to `mcpj://` URIs and replaces configured secrets with `[redacted]`. Lists and
`resources/read` results tell clients not to cache them.

## Cancellation and completion

A client cancels a call with `notifications/cancelled`, or, in revision 2026-07-28, by closing
the call's response stream. The gateway checks the calls in progress every 25 milliseconds,
cancels a cancelled one at its server, and counts it with the outcome `cancelled`.

`completion/complete` for a listed prompt goes to the server that serves it, under the server's
own prompt name. A server that does not declare completions gets no request, and the answer
lists no values. A reference to a resource template lists no values either, since the gateway
serves no templates.

## Admin endpoint

| Path | Answer |
|---|---|
| `/healthz` | `200 ok` while the process runs. |
| `/readyz` | `200` while the gateway serves and every required server is available, `503` otherwise. The JSON body shows `ready`, `draining` and, per server, `required`, `listed` and `available`. |
| `/metrics` | Prometheus text. |

The endpoint answers `GET` and `HEAD` only.

## Metrics

| Metric | Labels | Meaning |
|---|---|---|
| `junction_calls_total` | `upstream`, `method`, `outcome` | Calls forwarded, by how they ended: `ok`, `upstream_error`, `unavailable`, `timeout`, `busy`, `too_large`, `shutting_down`, `cancelled`. |
| `junction_call_seconds` | `upstream`, `part` | Histogram of call durations: the whole call (`part="total"`) and the wait for the server (`part="upstream"`). |
| `junction_upstream_up` | `upstream` | 1 while the server is available. |
| `junction_catalog_items` | `upstream` | Tools, prompts and resources the gateway serves for the server. |
| `junction_catalog_excluded_total` | `upstream` | Catalog entries left out. |
| `junction_catalog_trimmed_total` | `upstream` | Descriptions cut to `max_description_chars`. |
| `junction_catalog_stale` | `upstream` | 1 after the server reported a changed list; the gateway serves the list it read at start until it restarts. |
| `junction_upstream_restarts_total` | `upstream` | Sessions with the server started again after it was first ready. |
| `junction_stdio_children` | | Server processes the gateway launched that are running. |
| `junction_dropped_notifications_total` | `kind` | Server notifications the gateway does not pass on: `log`, `resource_updated`, `progress`. |
| `junction_rejected_calls_total` | `reason` | Calls the gateway refused or failed itself: `busy`, `too_large`, `shutting_down`. |
| `junction_auth_failures_total` | | Client requests refused for a bearer token that is not one of `auth.tokens`. |

## Logs

The gateway writes one JSON object per line to standard error, with `ts`, `level` and `event`
fields. Each forwarded call logs a `call` event with `request_id`, `upstream`, `method`, `name`,
`outcome`, `duration_ms` and, for a client that authenticated, `principal`, at `info` level, or
`warn` when the call failed. Other events name
what happened to a server, such as `upstream_ready`, `upstream_restarted`,
`upstream_circuit_opened` or `upstream_rebuild_scheduled`.

## Shutdown

On SIGTERM or SIGINT the gateway stops being ready, and answers a request that arrives after that
with HTTP status 503 and `Connection: close`. Calls in progress may finish for
`drain_timeout_ms`. Then the gateway closes its admin endpoint and the servers, and waits up to
`upstream_close_timeout_ms` for launched servers to end. The process exits at most
`shutdown_timeout_ms` after the signal.

With `--stdio`, the end of standard input stops the gateway as a signal does. A call that arrives
during the drain fails as `shutting down`. Standard output carries only protocol messages: the
gateway points the process's standard output at standard error while it serves, so a stray write
cannot reach the client.
