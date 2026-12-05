#!/usr/bin/env bash
# Installs the chart into a kind cluster of node image NODE_IMAGE and checks it end to end: the
# gateway is ready, serves calls in both protocol eras with a token from the environment and one
# from a mounted file, and a pod being stopped still serves while its sidecar server outlives it.
#
#   .github/kind/test_chart.sh NODE_IMAGE
#
# Needs the images mcp-junction:ci and junction-bench-upstream:ci, and kind, kubectl and helm.
set -euo pipefail
node_image="$1"
cluster=junction-chart
forward=""

cleanup() {
    if [ -n "$forward" ]; then
        kill "$forward" 2>/dev/null || true
    fi
    kind delete cluster --name "$cluster"
}

# Starts a port-forward of $1 to local port $2 and waits until it accepts connections.
forward_to() {
    if [ -n "$forward" ]; then
        kill "$forward" 2>/dev/null || true
    fi
    kubectl port-forward "$1" "$2:8080" >/dev/null &
    forward=$!
    for _ in $(seq 1 50); do
        if (exec 3<>"/dev/tcp/127.0.0.1/$2") 2>/dev/null; then
            return 0
        fi
        sleep 0.2
    done
    echo "port-forward of $1 did not start" >&2
    return 1
}

# Calls a tool through local port $1 in both eras with each of the two tokens, or with $2 alone.
check_calls() {
    local tokens=("${@:2}")
    if [ "${#tokens[@]}" -eq 0 ]; then
        tokens=(ci-token-from-the-environment ci-token-from-a-mounted-file)
    fi
    for token in "${tokens[@]}"; do
        for era in modern legacy; do
            python3 bench/verify_gateway.py --cell junction --era "$era" --workload echo \
                --url "http://127.0.0.1:$1/mcp" --token "$token"
        done
    done
}

kind create cluster --name "$cluster" --image "$node_image" --wait 120s
trap cleanup EXIT
docker pull --quiet busybox:1.38.0
kind load docker-image --name "$cluster" mcp-junction:ci junction-bench-upstream:ci busybox:1.38.0
kubectl apply -f .github/kind/secrets.yaml
helm install t charts/mcp-junction -f charts/mcp-junction/ci/kind-values.yaml --wait --timeout 3m
helm test t --logs

forward_to service/t-mcp-junction 18080
check_calls 18080

pod="$(kubectl get pods -l app.kubernetes.io/instance=t -o jsonpath='{.items[0].metadata.name}')"
forward_to "pod/$pod" 18081
kubectl delete pod "$pod" --wait=false
# Within the gateway's preStop sleep: it still serves, and so does its sidecar server.
sleep 2
check_calls 18081 ci-token-from-the-environment
echo "the chart works on $node_image"
