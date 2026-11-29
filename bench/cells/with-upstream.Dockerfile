# check=skip=InvalidDefaultArgInFrom
# A gateway image with the benchmark's upstream server added, for the workload in which the gateway
# launches its servers.
ARG GATEWAY_IMAGE
ARG UPSTREAM_IMAGE
FROM ${UPSTREAM_IMAGE} AS upstream
FROM ${GATEWAY_IMAGE}
COPY --from=upstream /junction-bench-upstream /usr/local/bin/junction-bench-upstream
