# Benchmark results

The official run of `bench/run_gateway.py` from 2026-12-02T00:50:40+00:00 to 2026-12-02T09:17:24+00:00: mcp-junction d52d6affa658 with mcp-cpp-sdk 53db668347c1, agentgateway v1.7.0, docker/mcp-gateway v0.44.3, and k6 v2.4.0.

Host: AMD Ryzen 9 9900X 12-Core Processor, 24 CPUs, Linux 7.0.0-43-generic, Docker 29.9.2. Each gateway gets 2 CPUs and 2 GiB, the upstream 4 CPUs, and k6 12 CPUs with 50 clients. Each value is the median of 3 rounds of 300 seconds after 30 seconds of warmup, with the cells in a different order each round.

## capacity (official profile, capacity-official-20261202-095040, complete)

### tools/call, 4 KiB result, protocol revision 2026-07-28

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 34,374 | 0.058 | 12.9 | 1.40 / 1.90 | 0.0 |
| agentgateway | 37,601 | 0.053 | 26.1 | 1.26 / 1.85 | 0.0 |
| docker-mcp-gateway | not supported: serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1) | | | | |

### tools/list of 1,002 tools from 20 servers, protocol revision 2026-07-28

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 2,873 | 0.694 | 13.4 | 15.87 / 18.48 | 0.5 |
| agentgateway | 657 | 3.046 | 177.1 | 75.08 / 115.79 | 5.1 |
| docker-mcp-gateway | not supported: serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1) | | | | |

### tools/call, small result, protocol revision 2026-07-28

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 44,485 | 0.045 | 10.1 | 1.08 / 1.82 | 0.0 |
| agentgateway | 40,392 | 0.049 | 24.4 | 1.19 / 1.72 | 0.0 |
| docker-mcp-gateway | not supported: serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1) | | | | |

### tools/call, 4 KiB result, protocol revision 2025-11-25

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 34,654 | 0.058 | 17.7 | 1.37 / 1.89 | 0.0 |
| agentgateway | 43,761 | 0.046 | 26.2 | 1.08 / 1.61 | 0.0 |
| docker-mcp-gateway | 5,204 | 0.374 | 37.8 | 8.92 / 23.40 | 0.2 |

### tools/list of 1,002 tools from 20 servers, protocol revision 2025-11-25

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 2,976 | 0.672 | 35.5 | 15.61 / 17.32 | 0.7 |
| agentgateway | 782 | 2.557 | 171.2 | 64.30 / 115.40 | 4.1 |
| docker-mcp-gateway | 985 | 1.943 | 38.5 | 42.66 / 161.81 | 0.1 |

### tools/call, small result, protocol revision 2025-11-25

| Cell | Operations/s | CPU ms per operation | Memory p95 MiB | Latency p50 / p99 ms | Upstream connections per 1,000 operations |
|---|---:|---:|---:|---:|---:|
| junction | 45,838 | 0.044 | 9.6 | 1.03 / 1.76 | 0.0 |
| agentgateway | 47,937 | 0.042 | 23.7 | 1.00 / 1.46 | 0.0 |
| docker-mcp-gateway | 12,648 | 0.153 | 37.2 | 3.57 / 9.67 | 0.1 |

## paced (official profile, paced-official-20261202-140300, complete)

### tools/call, 4 KiB result, protocol revision 2026-07-28, 17,186 operations/s

| Cell | Latency p50 / p95 / p99 ms | Added p50 / p99 ms | CPU ms per operation | Memory p95 MiB | Not started on time |
|---|---:|---:|---:|---:|---:|
| direct | 0.05 / 0.13 / 0.16 | - | 0.033 | 6.7 | 522 |
| junction | 0.10 / 0.13 / 0.19 | 0.06 / 0.02 | 0.072 | 12.0 | 1,937 |
| agentgateway | 0.12 / 0.16 / 0.20 | 0.07 / 0.04 | 0.062 | 23.9 | 728 |
| docker-mcp-gateway | not supported: serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1) | | | | |

### tools/call, small result, protocol revision 2026-07-28, 20,195 operations/s

| Cell | Latency p50 / p95 / p99 ms | Added p50 / p99 ms | CPU ms per operation | Memory p95 MiB | Not started on time |
|---|---:|---:|---:|---:|---:|
| direct | 0.04 / 0.13 / 0.16 | - | 0.032 | 4.5 | 848 |
| junction | 0.09 / 0.11 / 0.15 | 0.04 / -0.02 | 0.057 | 7.9 | 2,596 |
| agentgateway | 0.11 / 0.15 / 0.19 | 0.06 / 0.03 | 0.057 | 21.7 | 1,296 |
| docker-mcp-gateway | not supported: serves protocol revisions up to 2025-11-25 (Go SDK v1.4.1) | | | | |

### tools/call, 4 KiB result, protocol revision 2025-11-25, 2,601 operations/s

| Cell | Latency p50 / p95 / p99 ms | Added p50 / p99 ms | CPU ms per operation | Memory p95 MiB | Not started on time |
|---|---:|---:|---:|---:|---:|
| direct | 0.06 / 0.11 / 0.14 | - | 0.040 | 10.5 | 0 |
| junction | 0.15 / 0.21 / 0.25 | 0.09 / 0.11 | 0.093 | 14.0 | 0 |
| agentgateway | 0.15 / 0.20 / 0.25 | 0.08 / 0.11 | 0.074 | 20.9 | 0 |
| docker-mcp-gateway | 0.36 / 1.12 / 1.87 | 0.30 / 1.73 | 0.404 | 32.4 | 17 |

### tools/call, small result, protocol revision 2025-11-25, 6,324 operations/s

| Cell | Latency p50 / p95 / p99 ms | Added p50 / p99 ms | CPU ms per operation | Memory p95 MiB | Not started on time |
|---|---:|---:|---:|---:|---:|
| direct | 0.07 / 0.11 / 0.13 | - | 0.031 | 5.1 | 0 |
| junction | 0.16 / 0.23 / 0.27 | 0.09 / 0.14 | 0.067 | 7.7 | 0 |
| agentgateway | 0.15 / 0.23 / 0.26 | 0.08 / 0.13 | 0.063 | 18.6 | 0 |
| docker-mcp-gateway | 0.27 / 1.43 / 2.34 | 0.20 / 2.21 | 0.163 | 34.4 | 158 |

## sessions (official profile, sessions-official-20261202-175618, complete)

### 5,000 idle sessions of protocol revision 2025-11-25

| Cell | Sessions held | Memory idle MiB | Memory held p95 MiB | Bytes per session |
|---|---:|---:|---:|---:|
| junction | 5,000 | 3.0 | 52.8 | 10,459 |
| agentgateway | 5,000 | 11.1 | 37.3 | 5,495 |
| docker-mcp-gateway | 5,000 | 9.1 | 110.6 | 21,295 |

## startup (official profile, startup-official-20261202-181609, complete)

### Start with 8 launched servers

| Cell | Ready median / max s | Memory after 1 / 5 sessions MiB | Processes after 1 / 5 sessions |
|---|---:|---:|---:|
| junction | 0.11 / 0.12 | 11.5 / 10.4 | 9 / 9 |
| agentgateway | 0.14 / 0.15 | 18.2 / 37.7 | 9 / 41 |
| docker-mcp-gateway | not supported: runs local servers as containers through the Docker daemon | | |
