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

[Deployment](deployment.md) describes the container image, the Docker Compose example and the
Helm chart.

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

A failed `prompts/get`, `resources/read` or `completion/complete` returns JSON-RPC error -32603,
with the text of the table above. When the server refused the request's params, with -32602, the
client gets -32602 as well. An unknown tool or prompt name, and completion for a prompt or
resource template the gateway does not list, return -32602. A resource URI that the gateway does
not list, or whose server answers that it does not have it, returns -32602 with the URI in `data`
to clients of revision 2026-07-28, and -32002 to clients of earlier revisions.

A launched server that sends a message larger than the limit is stopped and started again, and
its calls in progress fail as `upstream unavailable`.

Results pass through as the server sent them, except that the gateway removes the fields that
describe the server itself (`serverInfo` in `_meta`, `resultType`, `cacheScope`, `ttlMs`), puts
`mcpj:<id>:` before resource URIs and replaces configured secrets with `[redacted]`. Lists and
`resources/read` results tell clients not to cache them.

A client of revision 2025-11-25 or earlier whose stream breaks can resume it from the last 16
events of its session, as long as they hold 1 MiB or less (the newest event is kept whatever its
size). Resuming from an older event gets HTTP status 410.

## Cancellation, progress, questions and completion

A client cancels a call with `notifications/cancelled`, or, in revision 2026-07-28, by closing
the call's response stream. The gateway checks the calls in progress every 25 milliseconds,
cancels a cancelled one at its server, and counts it with the outcome `cancelled`.

A request that carries a `progressToken` gets the progress its server reports, as
`notifications/progress` with the client's token, before its answer. The gateway asks the server
for progress only for such requests. When the server reports faster than the client takes the
reports, the gateway passes on the newest one and drops those it replaced.

A server of revision 2026-07-28 may answer a `tools/call`, `prompts/get` or `resources/read`
with questions for the client: elicitation, sampling or roots requests. The gateway declares to
the server the ones the client declared it can answer (roots without its notice of changed
roots), asks the client each question and gives the server the answer. A client of revision
2026-07-28 gets the question in an `input_required` result and sends its request again with the
answer; a client of an earlier revision gets it as a request. A question waits up to 5 minutes for
its answer. That time does not count against `call_timeout_ms`, and the call keeps its place among
the calls in flight meanwhile. A client that declared none of them is not asked, and the server's
question fails the call. Servers of earlier revisions send their questions as requests of their
own, which the gateway answers with an error.

`completion/complete` for a listed prompt or resource template goes to the server that serves
it, under the server's own prompt name or URI template. A server that does not declare
completions gets no request, and the answer lists no values.

## Resource subscriptions

A client subscribes to a listed resource with `resources/subscribe` (revisions before
2026-07-28) or names it in a `subscriptions/listen` stream (2026-07-28), and gets
`notifications/resources/updated` with the listed URI when the resource's server reports a change.
The gateway subscribes at the server once per resource, whatever the number of clients, with the
server's own URI and in the server's revision. It refuses a subscription to a resource no server
serves, or whose server does not declare subscriptions, and to a new resource of a server that
already has 4096 subscribed resources.

The gateway keeps the server subscribed while a client still wants the resource: a stream that
names it is open, or a client of an earlier revision subscribed to it and has neither
unsubscribed nor ended its session. After a server restarts, the gateway subscribes again and
reports each subscribed resource as updated, as changes may have been missed meanwhile. An
update of a resource no client subscribed to is counted as dropped.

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
| `junction_dropped_notifications_total` | `kind` | Server notifications the gateway does not pass on: `log`, `resource_updated` for a resource no client subscribed to, and `progress` reports that a newer one replaced, that arrived after the call's answer, or that the client's stream did not take. |
| `junction_rejected_calls_total` | `reason` | Calls the gateway refused or failed itself: `busy`, `too_large`, `shutting_down`. |
| `junction_auth_failures_total` | | Client requests refused because their bearer token is not accepted. |
| `junction_config_reloads_total` | `result` | Configuration files read on SIGHUP, by whether the gateway `applied` or `refused` them. |
| `junction_tls_reloads_total` | `result` | Loads of the `listen.tls` files after start, on SIGHUP or once they changed, by whether the gateway `applied` or `refused` them. |
| `junction_oauth_key_fetches_total` | `result` | Fetches of the `auth.oauth` issuer's keys, `done` or `failed`. |

## Logs

The gateway writes one JSON object per line to standard error, with `ts`, `level` and `event`
fields. Each forwarded call logs a `call` event with `request_id`, `upstream`, `method`, `name`,
`outcome`, `duration_ms` and, for a client that authenticated, `principal`, at `info` level, or
`warn` when the call failed. Other events name
what happened to a server, such as `upstream_ready`, `upstream_restarted`,
`upstream_circuit_opened` or `upstream_rebuild_scheduled`.

With `auth.oauth`, `oauth_keys_fetched` names the JWKS URL and the number of keys read, and
`oauth_keys_failed` (at `warn`) the error of a fetch that failed. `oauth_key_skipped` names a key
of the JWKS the gateway cannot use and why, and `oauth_keys_truncated` reports a JWKS of more than
64 keys. At `debug` level, `oauth_token_refused` gives the reason a token was refused.

## Reload

On SIGHUP the gateway reads its configuration file again, with the checks it runs at start, and
applies these keys at once: `log_level`, `auth.tokens`, `limits.max_inflight_calls`,
`limits.max_inflight_per_upstream`, each server's `max_inflight` and `limits.call_timeout_ms`.
`limits.memory_budget_bytes` and `limits.amplification` are checked against the new limits. Calls
in progress keep the limits and the timeout they started with. A token taken out of `auth.tokens`
is refused from the next request on, on connections and sessions opened with it too.

The gateway also reads the files of `listen.tls` again, and applies its keys other than
`check_interval_ms`, so a renewed certificate needs no restart. Between reloads it checks the files
every `listen.tls.check_interval_ms` and loads them once they have changed. The new certificate,
key, client authorities and minimum version serve the connections the gateway accepts from then
on; open connections keep theirs. Each load logs `tls_reloaded`. Files that do not load, such as a
new certificate written before its key, change nothing: a reload with them is refused whole, and
the check logs `tls_reload_refused` and tries them again once they change.

A file that fails a check, or that changes any other key, is refused whole: the gateway keeps the
configuration it has and logs `config_reload_refused` with the error and, for keys that take a
restart, `restart_required`. Turning client authentication or TLS on or off, and adding, removing
or changing a server other than in its `max_inflight`, take a restart. An applied file logs
`config_reloaded` with the keys it changed. In a container, `docker kill --signal HUP <container>`
sends the signal.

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
