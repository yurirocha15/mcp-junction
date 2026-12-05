#!/usr/bin/env bash
# Installs the chart with HTTPS from the pod and a Gateway API route in a kind cluster of node image
# NODE_IMAGE, behind an Istio Gateway, and checks it end to end: a client that trusts only the
# cluster's own authority calls the gateway in both protocol eras through the Gateway, which
# terminates HTTPS and connects to the pod over HTTPS. Then cert-manager renews the pod's
# certificate, and the pod serves the new one to the connections it accepts next, without a
# restart.
#
#   .github/kind/test_https.sh NODE_IMAGE GATEWAY_API_VERSION CERT_MANAGER_VERSION ISTIO_VERSION
#
# Needs the images mcp-junction:ci and junction-bench-upstream:ci, and kind, kubectl and helm.
set -euo pipefail
node_image="$1"
gateway_api="$2"
cert_manager="$3"
istio="$4"
cluster=junction-https
scratch="$(mktemp -d "${RUNNER_TEMP:-$PWD}/junction-https.XXXXXX")"
forwards=()

cleanup() {
    local status=$?
    for forward in "${forwards[@]}"; do
        kill "$forward" 2>/dev/null || true
    done
    if [ "$status" -ne 0 ]; then
        cat "$scratch"/*-forward.log >&2 2>/dev/null || true
    fi
    rm -rf "$scratch"
    kind delete cluster --name "$cluster"
}

kind create cluster --name "$cluster" --image "$node_image" --wait 120s
trap cleanup EXIT
kind load docker-image --name "$cluster" mcp-junction:ci junction-bench-upstream:ci

kubectl apply --server-side -f \
    "https://github.com/kubernetes-sigs/gateway-api/releases/download/$gateway_api/standard-install.yaml"
kubectl apply -f \
    "https://github.com/cert-manager/cert-manager/releases/download/$cert_manager/cert-manager.yaml"
kubectl -n cert-manager rollout status deployment/cert-manager-webhook --timeout 180s
helm install istio-base base --repo https://blob.istio.io/istio-release/charts \
    --version "$istio" --namespace istio-system --create-namespace --wait
helm install istiod istiod --repo https://blob.istio.io/istio-release/charts \
    --version "$istio" --namespace istio-system --wait

# An authority of the cluster's own: it signs the Gateway's certificate and the pod's.
kubectl create namespace apps
kubectl create namespace gateways
cat > "$scratch/authority.yaml" <<'EOF'
apiVersion: cert-manager.io/v1
kind: ClusterIssuer
metadata:
  name: self-signed
spec:
  selfSigned: {}
---
apiVersion: cert-manager.io/v1
kind: Certificate
metadata:
  name: test-ca
  namespace: cert-manager
spec:
  isCA: true
  commonName: junction test authority
  secretName: test-ca
  privateKey:
    algorithm: ECDSA
    size: 256
  issuerRef:
    name: self-signed
    kind: ClusterIssuer
---
apiVersion: cert-manager.io/v1
kind: ClusterIssuer
metadata:
  name: test-ca
spec:
  ca:
    secretName: test-ca
---
apiVersion: cert-manager.io/v1
kind: Certificate
metadata:
  name: edge
  namespace: gateways
spec:
  secretName: edge-tls
  dnsNames: [localhost]
  issuerRef:
    name: test-ca
    kind: ClusterIssuer
---
apiVersion: gateway.networking.k8s.io/v1
kind: Gateway
metadata:
  name: public
  namespace: gateways
  annotations:
    # kind has no load balancer.
    networking.istio.io/service-type: ClusterIP
spec:
  gatewayClassName: istio
  listeners:
    - name: https
      port: 443
      protocol: HTTPS
      tls:
        mode: Terminate
        certificateRefs:
          - name: edge-tls
      allowedRoutes:
        namespaces:
          from: All
EOF
# cert-manager's webhook may refuse requests for a few seconds after it reports ready.
for attempt in $(seq 1 20); do
    if kubectl apply -f "$scratch/authority.yaml"; then
        break
    fi
    if [ "$attempt" -eq 20 ]; then
        exit 1
    fi
    sleep 3
done
kubectl -n cert-manager wait certificate/test-ca --for condition=Ready --timeout 120s
kubectl -n cert-manager get secret test-ca -o jsonpath='{.data.ca\.crt}' | base64 -d > "$scratch/ca.crt"
kubectl -n apps create configmap test-ca --from-file=ca.crt="$scratch/ca.crt"
kubectl -n apps create secret generic junction-ci --from-literal=token=ci-token-over-https

helm install t charts/mcp-junction --namespace apps --wait --timeout 4m -f - <<'EOF'
image:
  repository: mcp-junction
  tag: ci
  pullPolicy: Never
config:
  listen:
    tls:
      check_interval_ms: 1000
  auth:
    tokens:
      - principal: https-client
        token: "${JUNCTION_CLIENT_TOKEN}"
  upstreams:
    u00:
      url: http://127.0.0.1:18700/mcp
env:
  - name: JUNCTION_CLIENT_TOKEN
    valueFrom:
      secretKeyRef:
        name: junction-ci
        key: token
tls:
  enabled: true
  certManager:
    enabled: true
    issuerRef:
      name: test-ca
      kind: ClusterIssuer
httpRoute:
  enabled: true
  parentRefs:
    - name: public
      namespace: gateways
      sectionName: https
  timeouts:
    request: 300s
  backendTLS:
    caCertificateRefs:
      - group: ""
        kind: ConfigMap
        name: test-ca
sidecars:
  - name: upstream
    image: junction-bench-upstream:ci
    imagePullPolicy: Never
    args: ["--port", "18700", "--servers", "1", "--tools", "0", "--threads", "2"]
EOF
kubectl -n apps get secret t-mcp-junction-tls >/dev/null
kubectl -n gateways wait gateway/public --for condition=Programmed --timeout 180s
kubectl -n apps wait httproute/t-mcp-junction --for jsonpath='{.status.parents[0].conditions[?(@.type=="Accepted")].status}'=True --timeout 120s

# kubectl logs each connection a client closes first; the logs are shown when the test fails.
kubectl -n gateways port-forward service/public-istio 18443:443 >"$scratch/gateway-forward.log" 2>&1 &
forwards+=($!)
kubectl -n apps port-forward service/t-mcp-junction 18444:8080 >"$scratch/pod-forward.log" 2>&1 &
forwards+=($!)
for port in 18443 18444; do
    for _ in $(seq 1 50); do
        if (exec 3<>/dev/tcp/127.0.0.1/"$port") 2>/dev/null; then
            break
        fi
        sleep 0.2
    done
done

# Calls through the Gateway in the protocol era $1. The route may take a moment to reach the
# Gateway's proxy: the first calls are retried briefly.
call_through_gateway() {
    for _ in $(seq 1 30); do
        if SSL_CERT_FILE="$scratch/ca.crt" python3 bench/verify_gateway.py --cell junction \
            --era "$1" --workload echo --url https://localhost:18443/mcp \
            --token ci-token-over-https; then
            return 0
        fi
        sleep 2
    done
    return 1
}
call_through_gateway modern
call_through_gateway legacy

# The pod itself serves HTTPS only: it accepts a connection on its MCP port and gives a plain HTTP
# request no HTTP response.
pod="$(kubectl -n apps get pods -l app.kubernetes.io/instance=t -o jsonpath='{.items[0].metadata.name}')"
reply="$(kubectl -n apps exec "$pod" -c mcp-junction -- bash -c \
    'exec 3<>/dev/tcp/127.0.0.1/8080 && printf "GET /mcp HTTP/1.1\r\nHost: x\r\n\r\n" >&3 &&
     timeout 10 head -c 5 <&3 | tr -c "A-Za-z/" "."')"
if [ "$reply" = "HTTP/" ]; then
    echo "the pod answered plain HTTP" >&2
    exit 1
fi

# The serial number of the certificate the pod serves to a new connection.
serial() {
    python3 -I -c '
import socket
import ssl
import sys

context = ssl.create_default_context(cafile=sys.argv[1])
with socket.create_connection(("127.0.0.1", 18444), timeout=10) as raw:
    with context.wrap_socket(raw, server_hostname="t-mcp-junction.apps.svc") as tls:
        print(tls.getpeercert()["serialNumber"])
' "$scratch/ca.crt"
}
restarts() {
    kubectl -n apps get pod "$pod" \
        -o jsonpath='{.status.containerStatuses[?(@.name=="mcp-junction")].restartCount}'
}
first="$(serial)"
restarts_before="$(restarts)"
# cert-manager issues a new certificate and key once the Secret is gone; the kubelet then updates
# the mounted files, which can take a minute or more.
kubectl -n apps delete secret t-mcp-junction-tls
renewed=""
for _ in $(seq 1 120); do
    current="$(serial 2>/dev/null || true)"
    if [ -n "$current" ] && [ "$current" != "$first" ]; then
        renewed="$current"
        break
    fi
    sleep 2
done
if [ -z "$renewed" ]; then
    echo "the pod still serves certificate $first" >&2
    exit 1
fi
if [ "$(restarts)" != "$restarts_before" ]; then
    echo "the gateway restarted to serve the renewed certificate" >&2
    exit 1
fi
kubectl -n apps logs "$pod" -c mcp-junction | grep -q '"event":"tls_reloaded"'
call_through_gateway modern
echo "HTTPS works through the Gateway on $node_image, and a renewed certificate needs no restart"
