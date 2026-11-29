# The benchmark's upstream server as one static program. The gateway images of the benchmark copy
# it from this image, so each gateway can also launch it as a local server.
FROM ubuntu:26.04 AS build
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        ca-certificates git g++ cmake ninja-build libboost-dev nlohmann-json3-dev libssl-dev \
        zlib1g-dev libzstd-dev libjitterentropy3-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
ARG BUILD_JOBS=4
# The static libcrypto leaves its own dependencies to the program: zlib, zstd and jitterentropy.
# The standard libraries come last on the link line, after it.
RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DMCP_JUNCTION_BUILD_TESTS=OFF \
        -DMCP_JUNCTION_BUILD_BENCH=ON -DMCP_JUNCTION_BENCH_STATIC=ON -DOPENSSL_USE_STATIC_LIBS=ON \
        "-DCMAKE_CXX_STANDARD_LIBRARIES=-lz -lzstd -ljitterentropy" \
    && cmake --build /build --parallel "${BUILD_JOBS}" --target junction-bench-upstream \
    && strip /build/bench/upstream/junction-bench-upstream

FROM scratch
COPY --from=build /build/bench/upstream/junction-bench-upstream /junction-bench-upstream
USER 10001
ENTRYPOINT ["/junction-bench-upstream"]
