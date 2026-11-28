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
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends ca-certificates libssl3t64 \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --create-home --uid 10001 junction
COPY --from=build /build/mcp-junction /usr/local/bin/mcp-junction
USER junction
EXPOSE 8080 9090
ENTRYPOINT ["mcp-junction"]
CMD ["--config", "/etc/mcp-junction/junction.json"]
