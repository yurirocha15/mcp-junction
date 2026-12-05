# Builds the gateway and a small runtime image. Servers the gateway launches must be installed in
# an image built on this one.
FROM ubuntu:26.04 AS build
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        ca-certificates git g++ cmake ninja-build libboost-dev nlohmann-json3-dev libssl-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
ARG BUILD_JOBS=4
RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DMCP_JUNCTION_BUILD_TESTS=OFF \
    && cmake --build /build --parallel "${BUILD_JOBS}" --target mcp-junction \
    && strip /build/mcp-junction

FROM ubuntu:26.04
LABEL org.opencontainers.image.title="mcp-junction" \
      org.opencontainers.image.description="An MCP gateway that serves the tools, prompts and resources of several MCP servers on one endpoint" \
      org.opencontainers.image.source="https://github.com/yurirocha15/mcp-junction" \
      org.opencontainers.image.licenses="Apache-2.0"
# tini runs as process 1: it passes signals on to the gateway and reaps the processes that the
# servers the gateway launches leave behind.
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        ca-certificates libssl3t64 tini \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --gid 10001 junction \
    && useradd --create-home --uid 10001 --gid 10001 junction
COPY --from=build /build/mcp-junction /usr/local/bin/mcp-junction
# Numeric, so that a runtime that requires a non-root user can tell that it is one.
USER 10001:10001
EXPOSE 8080 9090
ENTRYPOINT ["/usr/bin/tini", "--", "/usr/local/bin/mcp-junction"]
CMD ["--config", "/etc/mcp-junction/junction.json"]
