# Benchmark results

The official run of `bench/run_gateway.py` from 2026-12-07T12:23:14+00:00 to 2026-12-07T20:53:36+00:00: mcp-junction ec7a1d085944 with mcp-cpp-sdk 2c89fdd4f561, agentgateway v1.7.0, docker/mcp-gateway v0.44.3, and k6 v2.4.0.

Host: AMD Ryzen 9 9900X 12-Core Processor, 24 CPUs, Linux 7.0.0-44-generic, Docker 29.9.2. Each gateway gets 2 CPUs and 2 GiB, the upstream 4 CPUs, and k6 12 CPUs with 50 clients. Each value is the median of 3 rounds of 300 seconds after 30 seconds of warmup, with the cells in a different order each round.

## capacity (official profile, capacity-official-20261207-212314, complete)

### tools/call, 4 KiB result, protocol revision 2026-07-28

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 44,435 | 0.045 | 12.5 | 1.06 / 1.39 | 0.0 |
| agentgateway | 38,110 | 0.052 | 26.7 | 1.25 / 1.80 | 0.0 |
| docker-mcp-gateway | not supported: serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1) | | | | |

### tools/list of 1,002 tools from 20 servers, protocol revision 2026-07-28

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 2,849 | 0.701 | 14.2 | 16.17 / 18.16 | 0.8 |
| agentgateway | 656 | 3.049 | 173.7 | 75.14 / 115.52 | 5.3 |
| docker-mcp-gateway | not supported: serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1) | | | | |

### tools/call, small result, protocol revision 2026-07-28

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 46,851 | 0.043 | 10.4 | 1.02 / 1.31 | 0.0 |
| agentgateway | 41,097 | 0.049 | 24.0 | 1.17 / 1.67 | 0.0 |
| docker-mcp-gateway | not supported: serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1) | | | | |

### tools/call, 4 KiB result, protocol revision 2025-11-25

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 45,484 | 0.044 | 16.0 | 1.01 / 1.50 | 0.0 |
| agentgateway | 44,113 | 0.045 | 26.1 | 1.07 / 1.57 | 0.0 |
| docker-mcp-gateway | 5,203 | 0.374 | 37.6 | 8.93 / 23.27 | 0.2 |

### tools/list of 1,002 tools from 20 servers, protocol revision 2025-11-25

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 3,195 | 0.625 | 41.2 | 14.55 / 15.95 | 0.7 |
| agentgateway | 790 | 2.532 | 174.6 | 63.80 / 114.08 | 4.1 |
| docker-mcp-gateway | 990 | 1.939 | 39.4 | 42.20 / 163.27 | 0.1 |

### tools/call, small result, protocol revision 2025-11-25

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 49,454 | 0.040 | 9.6 | 0.94 / 1.33 | 0.0 |
| agentgateway | 48,713 | 0.041 | 23.6 | 0.98 / 1.43 | 0.0 |
| docker-mcp-gateway | 12,780 | 0.152 | 36.8 | 3.53 / 9.53 | 0.1 |

## paced (official profile, paced-official-20261208-013740, complete)

### tools/call, 4 KiB result, protocol revision 2026-07-28, 19,054 operations/s

| Cell | Latency p50 / p95 / p99 ms | Added p50 / p99 ms | CPU ms per operation | Memory p95 MiB | Not started on time |
|---|---:|---:|---:|---:|---:|
| direct | 0.05 / 0.13 / 0.17 | - | 0.034 | 6.6 | 440 |
| junction | 0.09 / 0.12 / 0.15 | 0.04 / -0.02 | 0.058 | 12.0 | 1,521 |
| agentgateway | 0.12 / 0.16 / 0.20 | 0.07 / 0.03 | 0.062 | 23.3 | 727 |
| docker-mcp-gateway | not supported: serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1) | | | | |

### tools/call, small result, protocol revision 2026-07-28, 20,548 operations/s

| Cell | Latency p50 / p95 / p99 ms | Added p50 / p99 ms | CPU ms per operation | Memory p95 MiB | Not started on time |
|---|---:|---:|---:|---:|---:|
| direct | 0.04 / 0.13 / 0.16 | - | 0.032 | 4.2 | 563 |
| junction | 0.08 / 0.11 / 0.13 | 0.04 / -0.03 | 0.054 | 10.1 | 1,622 |
| agentgateway | 0.11 / 0.15 / 0.18 | 0.06 / 0.02 | 0.057 | 21.3 | 833 |
| docker-mcp-gateway | not supported: serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1) | | | | |

### tools/call, 4 KiB result, protocol revision 2025-11-25, 2,601 operations/s

| Cell | Latency p50 / p95 / p99 ms | Added p50 / p99 ms | CPU ms per operation | Memory p95 MiB | Not started on time |
|---|---:|---:|---:|---:|---:|
| direct | 0.06 / 0.11 / 0.13 | - | 0.038 | 9.9 | 0 |
| junction | 0.13 / 0.18 / 0.21 | 0.07 / 0.08 | 0.072 | 14.1 | 0 |
| agentgateway | 0.14 / 0.19 / 0.23 | 0.08 / 0.10 | 0.073 | 20.9 | 0 |
| docker-mcp-gateway | 0.36 / 1.10 / 1.81 | 0.30 / 1.68 | 0.403 | 32.6 | 51 |

### tools/call, small result, protocol revision 2025-11-25, 6,390 operations/s

| Cell | Latency p50 / p95 / p99 ms | Added p50 / p99 ms | CPU ms per operation | Memory p95 MiB | Not started on time |
|---|---:|---:|---:|---:|---:|
| direct | 0.07 / 0.10 / 0.13 | - | 0.030 | 4.6 | 0 |
| junction | 0.16 / 0.22 / 0.25 | 0.10 / 0.12 | 0.061 | 7.8 | 0 |
| agentgateway | 0.15 / 0.24 / 0.26 | 0.08 / 0.14 | 0.063 | 19.1 | 0 |
| docker-mcp-gateway | 0.27 / 1.42 / 2.25 | 0.21 / 2.12 | 0.161 | 34.7 | 188 |

## sessions (official profile, sessions-official-20261208-053230, complete)

### 5,000 idle sessions of protocol revision 2025-11-25

| Cell | Sessions held | Memory idle MiB | Memory held p95 MiB | Bytes per session |
|---|---:|---:|---:|---:|
| junction | 5,000 | 5.5 | 23.1 | 3,687 |
| agentgateway | 5,000 | 11.1 | 38.6 | 5,706 |
| docker-mcp-gateway | 5,000 | 9.3 | 112.7 | 21,588 |

## startup (official profile, startup-official-20261208-055221, complete)

### Start with 8 launched servers

| Cell | Ready median / max s | Memory after 1 / 5 sessions MiB | Processes after 1 / 5 sessions |
|---|---:|---:|---:|
| junction | 0.11 / 0.12 | 12.7 / 10.8 | 10 / 10 |
| agentgateway | 0.14 / 0.15 | 18.0 / 37.5 | 9 / 41 |
| docker-mcp-gateway | not supported: runs local servers as containers through the Docker daemon | | |
