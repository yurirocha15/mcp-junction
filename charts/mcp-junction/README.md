# mcp-junction Helm chart

Deploys [mcp-junction](https://github.com/yurirocha15/mcp-junction), an MCP gateway that serves the
tools, prompts and resources of several MCP servers on one Streamable HTTP endpoint. It needs
Kubernetes 1.34 or later.

## Install

Each release of the gateway publishes the chart and the image of the same version:

```sh
helm install junction oci://ghcr.io/yurirocha15/charts/mcp-junction --version 0.1.0 -f values.yaml
```

From a checkout, `helm install junction charts/mcp-junction -f values.yaml` installs the chart as
it is in the repository.

A minimal `values.yaml`, for a gateway behind an ingress that terminates TLS, which accepts one
client token and serves one HTTP server:

```yaml
config:
  listen:
    insecure_bind: true
  auth:
    tokens:
      - principal: assistant
        token: "${JUNCTION_CLIENT_TOKEN}"
  upstreams:
    search:
      url: http://search.tools.svc:8001/mcp
env:
  - name: JUNCTION_CLIENT_TOKEN
    valueFrom:
      secretKeyRef:
        name: junction-tokens
        key: client
```

`helm test junction` checks that the gateway is ready.

## Configuration

`config` is the gateway's configuration file, written as YAML;
[docs/configuration.md](https://github.com/yurirocha15/mcp-junction/blob/main/docs/configuration.md)
describes every key. The chart sets `listen.host`, `listen.port` and `admin` itself: the pod
listens on all its addresses, and the probes and metrics use the admin endpoint on port 9090.

The gateway refuses to listen on a non-loopback address without `listen.tls` and `auth`, unless
`listen.insecure_bind` is `true`. The chart refuses such values too, and values with no server in
`config.upstreams`, so `helm install` fails instead of a pod that never starts.

`config` is stored in a ConfigMap, so name secrets instead of writing them there:

- `${NAME}` reads the environment variable `NAME`, which `env` or `envFrom` sets, for example from
  a Secret.
- `file:/path` reads a file, which `secretMounts` mounts from a Secret. The gateway reads such
  files only when no other user may write them; the chart mounts them owned by root and readable
  by the gateway's group (`podSecurityContext.fsGroup`).

`listen.tls` and the `tls` settings of servers name their certificate and key files the same way,
by their path in a `secretMounts` entry.

An `http://` server takes a bearer token or OAuth only when its host is a loopback address. A
server in a sidecar (see `sidecars`) is reached on `127.0.0.1`, so it may take one.

### Servers the gateway launches

A server in `command` must be installed in the image. Build an image on the gateway's, set
`image.repository` and `image.tag` to it, and give servers that write files a directory under
`/tmp`, the one writable directory of the pod's read-only root file system, for example with
`"env": {"HOME": "/tmp"}`. Each launched server runs in the gateway's pod and shares its
resources.

### Configuration changes

A change to `config` restarts the pods, through a checksum annotation. With
`rollOnConfigChange: false` the pods keep running: once the kubelet has updated the mounted file,
which can take a minute or more, `kubectl exec deploy/junction -- kill -HUP 1` makes the gateway
read it again. It applies the log level, client tokens, in-flight limits and call timeout, and
refuses a file that changes anything else.

### Replicas

A client of protocol revision 2026-07-28 may reach any replica. A client of revision 2025-11-25 or
earlier holds a session that lives in the replica that started it; a request that reaches another
replica gets HTTP status 404, and the client starts a new session. With more than one replica,
keep such clients on one replica, for example with `service.sessionAffinity: ClientIP` or the
ingress controller's session affinity.

### Stopping

When a pod stops, the gateway gets SIGTERM after `preStopSleepSeconds`, so that the endpoints
stop sending it clients first. It then stops being ready, answers new requests with HTTP status
503, lets the calls in progress finish within `limits.drain_timeout_ms` and exits within
`limits.shutdown_timeout_ms` of the signal.
`terminationGracePeriodSeconds` must exceed the sleep plus that timeout. Sidecars stop after the
gateway.

### Ingress

Clients hold streams open, for server notifications and long calls. Raise the ingress
controller's read timeout above `limits.call_timeout_ms`, and turn off its response buffering,
so that streamed answers reach clients as they are sent.

## Values

| Key | Default | Meaning |
|---|---|---|
| `config` | `{log_level: info, listen: {insecure_bind: false}, upstreams: {}}` | The gateway's configuration, above. |
| `image.repository` | `ghcr.io/yurirocha15/mcp-junction` | The image. |
| `image.tag` | the chart's appVersion | Its tag. |
| `image.digest` | `""` | A digest, such as `sha256:...`, used instead of the tag. |
| `image.pullPolicy` | `IfNotPresent` | |
| `imagePullSecrets` | `[]` | |
| `replicaCount` | `1` | Pods, when `autoscaling` is off. See Replicas. |
| `env` | `[]` | Environment variables of the gateway, for `${NAME}`. |
| `envFrom` | `[]` | Sources of environment variables. |
| `secretMounts` | `[]` | Secrets mounted as files: `{name, secretName, mountPath}`. |
| `sidecars` | `[]` | Containers that start before the gateway and stop after it, such as MCP servers. |
| `rollOnConfigChange` | `true` | Restart the pods when `config` changes. |
| `containerPorts.mcp`, `containerPorts.admin` | `8080`, `9090` | The gateway's ports in the pod. |
| `service.type` | `ClusterIP` | |
| `service.port`, `service.adminPort` | `8080`, `9090` | The service's ports. |
| `service.sessionAffinity` | `None` | `ClientIP` keeps each client on one replica. |
| `service.sessionAffinityConfig`, `service.annotations` | `{}` | |
| `ingress.enabled` | `false` | Create an Ingress to the MCP port. |
| `ingress.className`, `ingress.annotations`, `ingress.hosts`, `ingress.tls` | | The Ingress. |
| `serviceAccount.create` | `true` | |
| `serviceAccount.name`, `serviceAccount.annotations` | | |
| `serviceAccount.automountServiceAccountToken` | `false` | The gateway does not call the Kubernetes API. |
| `podAnnotations`, `podLabels` | `{}` | |
| `podSecurityContext` | non-root uid and gid 10001, fsGroup 10001, RuntimeDefault seccomp | |
| `securityContext` | no privilege escalation, read-only root file system, no capabilities | |
| `resources` | requests of 100m CPU and 64Mi memory | Set a memory limit above what `limits.memory_budget_bytes` lets calls in progress take. |
| `livenessProbe`, `readinessProbe`, `startupProbe` | `/healthz`, `/readyz`, `/healthz` on the admin port | `/readyz` answers 200 once every required server has listed its catalog. |
| `preStopSleepSeconds` | `5` | See Stopping. |
| `terminationGracePeriodSeconds` | `35` | See Stopping. |
| `tmpVolume.sizeLimit` | `64Mi` | The size of `/tmp`. |
| `extraVolumes`, `extraVolumeMounts` | `[]` | |
| `nodeSelector`, `tolerations`, `affinity`, `topologySpreadConstraints`, `priorityClassName` | | Scheduling. |
| `podDisruptionBudget.enabled` | `false` | With `maxUnavailable` (default 1) or `minAvailable`. |
| `autoscaling.enabled` | `false` | A HorizontalPodAutoscaler on CPU: `minReplicas`, `maxReplicas`, `targetCPUUtilizationPercentage`. |
| `metrics.serviceMonitor.enabled` | `false` | A ServiceMonitor of the Prometheus Operator for `/metrics`, with `interval` and `labels`. |
| `test.image.repository`, `test.image.tag` | `busybox`, `1.38.0` | The image of the `helm test` pod. |
