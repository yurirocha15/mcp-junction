# Configuration

The gateway reads one JSON file, named with `--config`. It must be a regular file owned by the
user the gateway runs as or by root, that neither its group nor other users may write. An unknown
key, a value of the wrong type or range, or a missing secret stops the gateway with a message that
names the file and the key. `mcp-junction --config FILE --check` runs the same checks and exits.
On SIGHUP the gateway reads the file again; [Reload](operations.md#reload) lists the keys it
applies while it serves.

[`examples/junction.json`](../examples/junction.json) is a complete file. Every key except
`upstreams` is optional.

## Top level

| Key | Default | Meaning |
|---|---|---|
| `listen` | | The client endpoint, below. |
| `auth` | | How clients authenticate, below. |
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
| `insecure_bind` | `false` | Must be `true` for an address other than `localhost`, `127.0.0.0/8` or `::1`, unless both `tls` and `auth` are set. |
| `allowed_origins` | `[]` | `Origin` values a browser request may carry. Requests without `Origin` are served; requests with one are refused unless it is listed. |
| `allowed_hosts` | `[]` | Host names a request's `Host` header may name, compared without the port and regardless of case. Empty: a request that reaches a loopback address must name `localhost` or a loopback address, and other requests are not checked. |
| `tls` | | Serve HTTPS, below. |

### `listen.tls`

| Key | Default | Meaning |
|---|---|---|
| `certificate_file` | | PEM file of the gateway's certificate, followed by its intermediates. Required. |
| `key_file` | | PEM file of the certificate's private key. Required. |
| `client_ca_files` | `[]` | PEM files of certificate authorities. When set, a client must show a certificate one of them signed. |
| `min_version` | `"1.2"` | The lowest TLS version accepted: `"1.2"` or `"1.3"`. |
| `check_interval_ms` | `60000` | How often the gateway checks the files for a change; once they have changed and load, it serves them to the connections it accepts from then on. `0` leaves reloading them to SIGHUP. |

## `auth`

A client sends its token as `Authorization: Bearer`. With `auth` set, a request without a token
the gateway accepts gets HTTP status 401. `auth` holds `tokens`, `oauth` or both; with both, a
token that is one of `tokens` is accepted as that entry, and any other is checked as an access
token.

| Key | Default | Meaning |
|---|---|---|
| `tokens` | | A list of `{"principal": NAME, "token": VALUE}`, tokens the gateway accepts as they are. |
| `oauth` | | Accept the access tokens an OAuth authorization server issues, below. |

A token holds at least 16 characters and names a secret like the values of `env` (see Secrets).
Two entries may share a principal, so a token can be replaced without a gap, but not a token. The
principal, 1 to 128 printable characters without spaces and not starting with `oauth:`, appears
in the log line of each call the token's client makes. A client's session belongs to its
principal.

### `auth.oauth`

The gateway accepts JWT access tokens (RFC 9068) that the issuer signed with one of the keys it
publishes in its JWKS. It publishes protected resource metadata (RFC 9728) naming the issuer, and
its 401 answers point to that metadata, so an MCP client finds where to authorize.

| Key | Default | Meaning |
|---|---|---|
| `resource` | | The gateway's URL as clients reach it, such as `"https://mcp.example.com/mcp"`. Required. The metadata is served at `/.well-known/oauth-protected-resource` followed by the URL's path. |
| `issuer` | | The issuer identifier of the authorization server. Required. A token's `iss` must equal it. |
| `audiences` | `[resource]` | A token's `aud` must hold one of these. |
| `jwks_uri` | the issuer's | The URL of the issuer's JWKS. Unset, the gateway reads it from the issuer's metadata. |
| `algorithms` | all | The signature algorithms accepted, from `RS256`, `RS384`, `RS512`, `PS256`, `PS384`, `PS512`, `ES256`, `ES384`, `ES512` and `EdDSA` (Ed25519). |
| `token_types` | `["at+jwt"]` | The `typ` header values accepted: `"at+jwt"`, `"JWT"` or both, regardless of case and of an `application/` prefix. A token without `typ` counts as `JWT`. |
| `scopes_supported` | `[]` | Scopes the metadata lists. |
| `required_scopes` | `[]` | Scopes a token must hold in its `scope` or `scp` claim. A token without them gets status 403 with `error="insufficient_scope"`. A token of `auth.tokens` holds them all. |
| `principal_claim` | `"sub"` | The claim that names the client. Its principal is `oauth:` followed by the claim's text, which may hold up to 256 characters. |
| `leeway_seconds` | `60` | The clock difference allowed when checking `exp`, `nbf` and `iat`, 0 to 300. |
| `tls` | | Certificate settings for the issuer and the JWKS, like `upstreams.<id>.tls` without `server_name`. |

`resource`, `issuer` and `jwks_uri` are `https://` URLs, or `http://` URLs of a loopback host.
Without `jwks_uri`, the gateway reads the issuer's metadata from
`/.well-known/oauth-authorization-server` (RFC 8414), or else from
`/.well-known/openid-configuration`. The metadata must name the same issuer, and a `jwks_uri` on
`https://`, or on the issuer's own origin. The gateway fetches only from the issuer's origin and
the JWKS URL's origin, and reads documents of up to 256 KiB.

A token must hold `exp`, and its `nbf` and `iat` are checked when it holds them. The gateway uses
up to 64 RSA, EC (P-256, P-384, P-521) and Ed25519 keys of the JWKS, and skips keys marked for
another use than signing. It fetches the keys when a token first needs them, again for a key ID
they do not hold, and again once they are an hour old, and starts at most ten fetches a minute.
While the gateway holds no keys because none could be fetched, a request whose token needs them
gets status 500 instead of 401, so clients do not start a new authorization. A token accepted once is accepted again without a
signature check until it expires, while it is among the 10,000 the gateway remembers. Tokens
longer than 16 KiB are refused.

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
| `clients_per_upstream` | `8` | The most sessions with each HTTP server, 1 to 16. The first opens at start, and another once a call finds every open one with a call in flight. Calls go to an open session without one, taking them in turn, and each session keeps open between calls as many connections as its share of the server's in-flight limit. A session handles the answers to its calls one at a time, so with fewer sessions calls under load wait longer on one another. |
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
server's tool and prompt names (`<id>__<name>`), and its resource URIs and URI templates
(`mcpj:<id>:<URI>`). A client reads a resource of a listed template at the URI it expands from
it, and the server gets the URI its own template expands to. An entry has either `command` or
`url`.

| Key | Default | Meaning |
|---|---|---|
| `command` | | The program the gateway launches and its arguments, for example `["npx", "-y", "server"]`. |
| `url` | | The server's Streamable HTTP endpoint, an `http://` or `https://` URL. |
| `protocol` | `"auto"` | `"modern"` speaks revision 2026-07-28 only, `"legacy"` the earlier revisions only, and `"auto"` asks the server and uses what it offers. |
| `required` | `true` | The gateway does not start serving until a required server has listed its catalog. A server that is not required gets one attempt at start; if that fails, its tools are absent until the gateway restarts. |
| `clients` | `1` launched, `clients_per_upstream` HTTP | The most sessions with this server, 1 to 16, which open as calls need them. A launched server gets one process per session, so more than one splits its state. |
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

Only for an HTTP server:

| Key | Default | Meaning |
|---|---|---|
| `bearer_token` | | Sent as `Authorization: Bearer` on every request to the server. It names a secret like the values of `env`. An `http://` URL takes a token only when its host is a loopback address. |
| `oauth` | | OAuth for a server that asks for a token, below. Not with `bearer_token`; an `http://` URL takes it only when its host is a loopback address. |
| `tls` | | Certificate settings of an `https://` server, below. Without them the server's certificate must chain to an authority the system trusts. |

### `upstreams.<id>.oauth`

The gateway obtains a token with the OAuth client credentials grant when the server answers
`401`: it reads the server's protected resource metadata, finds the authorization server it
names, and asks that server's token endpoint for a token for the server's URL. The sessions with
the server share the token until it expires. The gateway declares the
`io.modelcontextprotocol/oauth-client-credentials` extension to the server.

| Key | Default | Meaning |
|---|---|---|
| `client_id` | | The client id the authorization server registered for the gateway. Required. |
| `client_secret` | | The client secret, sent with `client_secret_basic` or `client_secret_post`. A secret, as below. |
| `private_key` | | A PEM private key, an RSA key of 2048 bits or more or an EC key on P-256, that signs a `private_key_jwt` assertion for each token request. A secret, as below. |
| `key_id` | | Sent as `kid` in the assertions `private_key` signs. |
| `method` | chosen | `"client_secret_basic"`, `"client_secret_post"` or `"private_key_jwt"`. Unset, the gateway chooses from its credentials and what the authorization server lists. |
| `scope` | the server's | The scope to request. Unset, the gateway requests the scope of the server's challenge, or else every scope the server lists. |
| `authorization_servers` | `[]` | Origins, such as `"https://auth.example.com"`, the gateway may fetch metadata and tokens from besides the server's own. It contacts no other. |

An entry has either `client_secret` or `private_key`. The authorization servers are checked with
the server's `tls` settings.

### `upstreams.<id>.tls`

| Key | Default | Meaning |
|---|---|---|
| `system_roots` | `true` | Trust the operating system's certificate authorities as well as `ca_files`. |
| `ca_files` | `[]` | PEM files of certificate authorities to trust. Required when `system_roots` is `false`. |
| `certificate_file`, `key_file` | | The gateway's own certificate and key, for a server that asks for one. |
| `server_name` | the URL's host | The name the server's certificate must hold, also sent as the TLS server name. |

Relative paths of certificate and key files are read from the configuration file's directory.
`--check` reads every certificate and key file.

## Secrets

A value in `env`, a `bearer_token`, an `oauth` client secret or private key, or a client token
may name a secret instead of holding it:

- `${NAME}` is the gateway's environment variable `NAME`. The gateway does not start when it is
  unset.
- `file:PATH` is the text of the file at `PATH` without its final line break. A relative path is
  read from the configuration file's directory. The file must pass the same ownership check as the
  configuration.

The gateway replaces every resolved secret and every token of 4 characters or more with
`[redacted]` in its log, in the error texts it sends and in the results it passes on.
