# Configuration

The gateway reads one JSON file, named with `--config`. It must be a regular file owned by the
user the gateway runs as or by root, that neither its group nor other users may write. An unknown
key, a value of the wrong type or range, or a missing secret stops the gateway with a message that
names the file and the key. `mcp-junction --config FILE --check` runs the same checks and exits.

[`examples/junction.json`](../examples/junction.json) is a complete file. Every key except
`upstreams` is optional.

## Top level

| Key | Default | Meaning |
|---|---|---|
| `listen` | | The client endpoint, below. |
| `admin` | | The admin endpoint, below. |
| `io_threads` | `2` | Threads that serve clients and talk to the servers, 1 to 64. |
| `log_level` | `"info"` | `"debug"`, `"info"`, `"warn"` or `"error"`. |
| `limits` | | Limits and timeouts, below. |
| `upstreams` | | An object with one entry per server, keyed by the server's id. |

## `listen`

| Key | Default | Meaning |
|---|---|---|
| `host` | `"127.0.0.1"` | The address clients connect to. |
| `port` | `8080` | The port; `0` picks a free one. |
| `insecure_bind` | `false` | Must be `true` for an address other than `localhost`, `127.0.0.0/8` or `::1`, since the gateway does not authenticate its clients. |
| `allowed_origins` | `[]` | `Origin` values a browser request may carry. Requests without `Origin` are served; requests with one are refused unless it is listed. |
| `allowed_hosts` | `[]` | Host names a request's `Host` header may name, compared without the port and regardless of case. Empty: a request that reaches a loopback address must name `localhost` or a loopback address, and other requests are not checked. |

## `admin`

| Key | Default | Meaning |
|---|---|---|
| `enabled` | `true` | Serve `/metrics`, `/healthz` and `/readyz`. |
| `host` | `"127.0.0.1"` | The address of the admin endpoint. |
| `port` | `9090` | The port; `0` picks a free one. |
| `insecure_bind` | `false` | Must be `true` for an address that is not loopback. |

## `limits`

Durations are in milliseconds.

| Key | Default | Meaning |
|---|---|---|
| `clients_per_upstream` | `2` | Sessions with each HTTP server, 1 to 16. Calls take the sessions in turn. |
| `max_inflight_calls` | `100` | Calls the gateway forwards at once, over all servers. |
| `max_inflight_per_upstream` | `64` | Calls forwarded to one server at once. A server's effective value is at most `max_inflight_calls`. |
| `max_result_bytes` | `4194304` (4 MiB) | The largest result a server may send. A server message may hold 64 KiB more for its envelope. |
| `amplification` | `3.0` | How many times its size a result takes in memory while the gateway handles it. Used only for the budget check. |
| `memory_budget_bytes` | `1342177280` (1280 MiB) | The memory the in-flight calls may take. |
| `max_catalog_items` | `5000` | Tools, prompts and resources one server may list. |
| `max_catalog_bytes` | `8388608` (8 MiB) | The total size of one server's list pages. |
| `max_entry_bytes` | `65536` (64 KiB) | The largest single entry. A larger entry is left out. |
| `max_description_chars` | `2048` | Longer descriptions are cut to this many characters. |
| `max_stdio_children` | `64` | Server processes the gateway may run at once. |
| `page_size` | `100` | Entries per page of the lists the gateway serves; `0` serves each list as one page. |
| `call_timeout_ms` | `30000` | How long a call waits for its server. |
| `drain_timeout_ms` | `10000` | How long calls in progress may finish after a stop signal. |
| `upstream_close_timeout_ms` | `5000` | How long the servers get to close after the drain. |
| `shutdown_timeout_ms` | `20000` | When the process stops at the latest, counted from the stop signal. Must be longer than the drain and close timeouts together. |
| `restart_backoff_initial_ms` | `1000` | The first wait before the gateway tries a server again, at start or after it lost the server. |
| `restart_backoff_max_ms` | `60000` | The longest wait. Each failed attempt doubles the wait up to this value; waits after a lost server vary by up to 20%. |
| `circuit_failure_threshold` | `5` | Failed calls in a row after which the gateway stops calling an HTTP server. |
| `circuit_open_ms` | `5000` | How long it stops before it probes the server with `tools/list`. |

The gateway refuses a configuration whose in-flight calls could exceed the memory budget:
`max_inflight_calls` x `amplification` x (`max_result_bytes` + 64 KiB) must not exceed
`memory_budget_bytes`. With the defaults that is 100 x 3.0 x 4.0625 MiB = 1218.75 MiB.

## `upstreams`

Each key is a server id: 1 to 32 characters from `a-z`, `0-9` and `-`. The id prefixes the
server's tool and prompt names (`<id>__<name>`) and its resource URIs
(`mcpj://<id>/<percent-encoded URI>`). An entry has either `command` or `url`.

| Key | Default | Meaning |
|---|---|---|
| `command` | | The program the gateway launches and its arguments, for example `["npx", "-y", "server"]`. |
| `url` | | The server's Streamable HTTP endpoint. Only `http://` URLs are supported. |
| `protocol` | `"auto"` | `"modern"` speaks revision 2026-07-28 only, `"legacy"` the earlier revisions only, and `"auto"` asks the server and uses what it offers. |
| `required` | `true` | The gateway does not start serving until a required server has listed its catalog. A server that is not required gets one attempt at start; if that fails, its tools are absent until the gateway restarts. |
| `clients` | `1` launched, `clients_per_upstream` HTTP | Sessions with this server, 1 to 16. A launched server gets one process per session, so more than one splits its state. |
| `max_inflight` | the lower of the two global limits | Calls forwarded to this server at once. |

Only for a launched server:

| Key | Default | Meaning |
|---|---|---|
| `env` | `{}` | Variables for the server's process. |
| `cwd` | the gateway's | The server's working directory. |
| `stderr` | `"discard"` | `"log"` writes each line the server prints to standard error to the gateway's log. |
| `max_restarts` | `3` | How many times the server is started again after it exits, before the gateway builds a new session with backoff. |

A launched server gets only `PATH`, `HOME`, `LANG` and `TZ` from the gateway's environment, plus
its own `env`.

## Secrets

A value in `env` may name a secret instead of holding it:

- `${NAME}` is the gateway's environment variable `NAME`. The gateway does not start when it is
  unset.
- `file:PATH` is the text of the file at `PATH` without its final line break. A relative path is
  read from the configuration file's directory. The file must pass the same ownership check as the
  configuration.

The gateway replaces every resolved secret of 4 characters or more with `[redacted]` in its log,
in the error texts it sends and in the results it passes on.
