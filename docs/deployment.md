# Deployment

## Container image

Each release publishes the image `ghcr.io/yurirocha15/mcp-junction` for amd64 and arm64, tagged
with its version (`0.1.0`), its minor version (`0.1`) and `latest`. `docker build -t mcp-junction .`
builds the same image from a checkout.

The image runs the gateway as uid and gid 10001 with `--config /etc/mcp-junction/junction.json`,
under tini, which passes signals on to it and reaps the processes that the servers it launches
leave behind. It exposes port 8080 for clients and 9090 for the admin endpoint.

The gateway reads its configuration file, and each `file:` secret, only when the file belongs to
the user it runs as or to root and no other user may write it. Mount a file owned by root, or run
the container as the file's owner:

```sh
chmod go-w junction.json
docker run --user "$(id -u):$(id -g)" -p 127.0.0.1:8080:8080 \
  -v "$PWD/junction.json:/etc/mcp-junction/junction.json:ro" ghcr.io/yurirocha15/mcp-junction:0.1.0
```

To be reachable from outside the container, the file must set `listen.host` to `0.0.0.0` with
`listen.tls` and `auth`, or with `insecure_bind: true`, and `admin.host` to `0.0.0.0` with
`admin.insecure_bind: true`.

[`examples/docker/compose.yaml`](../examples/docker/compose.yaml) runs the gateway with Docker
Compose: a read-only root file system, no capabilities, a client token from the environment, and a
health check on `/readyz`.

The container stops on SIGTERM within `limits.shutdown_timeout_ms` (20 seconds by default), after
the calls in progress have had `limits.drain_timeout_ms` to finish; give it a stop timeout longer
than that. `docker kill --signal HUP <container>` makes it read its configuration again
([Reload](operations.md#reload)).

`/healthz` on the admin port answers 200 while the gateway runs, and `/readyz` once every required
server has listed its catalog ([Admin endpoint](operations.md#admin-endpoint)).

### Servers the gateway launches

A server in `command` runs in the gateway's container, so it must be installed in an image built
on the gateway's:

```dockerfile
FROM ghcr.io/yurirocha15/mcp-junction:0.1.0
USER root
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends python3 \
    && rm -rf /var/lib/apt/lists/*
COPY servers/ /opt/servers/
USER 10001:10001
```

A launched server gets only `PATH`, `HOME`, `LANG` and `TZ` from the gateway's environment, plus
its own `env`. On a read-only root file system, give a server that writes files a writable
directory, such as a tmpfs at `/tmp` and `"env": {"HOME": "/tmp"}`.

## Kubernetes

The Helm chart in [`charts/mcp-junction`](../charts/mcp-junction) deploys the gateway with probes
on its admin endpoint, a read-only root file system, its configuration in a ConfigMap and its
secrets from Secrets. It can serve HTTPS from the pod, with a certificate from a Secret or from
cert-manager, and route clients through an Ingress or a Gateway API HTTPRoute. Each release
publishes it as an OCI chart:

```sh
helm install junction oci://ghcr.io/yurirocha15/charts/mcp-junction --version 0.1.0 -f values.yaml
```

The [chart's README](../charts/mcp-junction/README.md) describes its values, how to pass secrets,
HTTPS, Gateway API routes, servers in sidecars, configuration changes, replicas and session
affinity, and stopping.
