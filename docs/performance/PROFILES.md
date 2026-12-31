# Chttp performance profiles

Use the **Chttp profiles** workflow in GitHub Actions. The workflow tests the server, HTTP client, WebSocket and networking code with TLS enabled in the performance build. It then compares three plaintext Release binaries on the same machine. The HTTP performance comparison workflow covers the default build and QUIC separately.

## Choosing a profile

| CMake setting | Balanced (default) | Performance |
|---|---|---|
| `CHTTP_MAX_PERFORMANCE` | `OFF` | `ON` |
| Per-worker short static route cache | 64 entries | 512 entries |
| Initial epoll registration reserve | Up to 128 entries | Up to 4,096 entries, plus free index storage |
| Recycled partial request buffers per worker | Up to 64, 256 KiB total capacity | Up to 128, 1 MiB total capacity |
| Recycled incremental parser states per worker | Up to 64 | Up to 128 |
| Epoll dispatch | Validate each ready handle | Also prefetch two events ahead on GCC and Clang |

The extra space is a reuse budget, not a target RSS. The performance profile is intended for connection churn, split requests and larger route sets. Small hot paths can run just as fast or faster in balanced mode. Link with the CMake target `chttp` so the library and consumer inherit identical layout definitions. Use distinct build directories when switching toolchains.

## Transport and binary size

- The top-level build keeps `CHTTP_ENABLE_TLS=ON` by default when OpenSSL is available. The performance switch does not disable authentication, validation, timeouts, UTF-8 checks or queue limits.
- For a plaintext service, `CHTTP_ENABLE_TLS=OFF` removes TLS support. HTTP, the HTTP client, plain WebSocket and TCP/UDP remain available. HTTPS, WSS and the HTTP/3 client require TLS. The HTTP arena explicitly uses plaintext.
- `CHTTP_MINIMAL_RAM=ON` controls Release exception and unwind options independently. The arena enables it by default. Do not infer a fixed memory limit from this option.
- The [Zig toolchain](../../cmake/zig-musl.cmake) targets Linux x86-64-v3 with static musl, Zig 0.14.0 and LLVM 19 archive tools. It defaults to no TLS or liburing to avoid host library mixing. It retains AVX2 simdjson and builds Chttp's runtime-dispatched AVX-512 functions separately. The [workflow](../../.github/workflows/http-profiles.yml) contains the CMake invocations for Actions.

## Historical result

[Run 52633489229](https://github.com/mohammedaminerhassan-spec/Chttp-web/actions/runs/52633489229) at [09957c2](https://github.com/mohammedaminerhassan-spec/Chttp-web/commit/09957c203f426747219a13817417160a133ba458) logged 660 KiB idle in the musl smoke test and about 0.68 MiB sampled peak in the arena. The current workflow reads the process high-water mark instead of estimating peak RSS by sampling. It includes the current HTTP driver, so the historical value is a reference, not a pass condition.

## Profile comparison

[Run 52970819867](https://github.com/mohammedaminerhassan-spec/Chttp-web/actions/runs/52970819867) used one AMD EPYC 9V74 runner reporting four logical CPUs on two physical cores. The server and wrk shared the runner. Each row averages two 3-second samples taken in opposite orders. The two RSS columns show the larger of the two readings. Idle is after the initial checks. Peak is the high-water mark so far in that process. Route cases start a fresh process with 512 short routes.

The row key gives the build, number of server workers, number of client threads, workload and number of connections. Control uses static glibc with Clang. Balanced and performance use Zig with musl. All three use LTO and send Date and Server headers. This compares entire builds, not just the C library. The 16-request pipeline latencies apply to batches. A missing percentile is unavailable, not zero.

| Build-workers-clients-case-connections | RPS | Mean µs | p99 µs | Idle KiB | Peak KiB |
|---|---:|---:|---:|---:|---:|
| balanced-2-2-json-32 | 197748.57 | 94.08 | 173.0 | 736 | 752 |
| balanced-2-2-json-96 | 200282.97 | 253.81 | 488.0 | 736 | 752 |
| balanced-2-2-plain16-96 | 2077676.23 | 235.5 | n/a | 736 | 756 |
| balanced-2-2-plaintext-32 | 196721.57 | 97.79 | 219.0 | 736 | 736 |
| balanced-2-2-plaintext-64 | 199601.21 | 178.32 | 400.5 | 736 | 748 |
| balanced-2-2-plaintext-8 | 173093.47 | 41.64 | 60.0 | 736 | 736 |
| balanced-2-2-plaintext-96 | 201186.78 | 255.08 | 487.0 | 736 | 752 |
| balanced-2-2-routes-96 | 193981.17 | 263.77 | 498.0 | 860 | 872 |
| balanced-2-2-routes16-96 | 2046781.05 | 230.24 | n/a | 860 | 876 |
| balanced-2-3-plaintext-48 | 202219.21 | 254.14 | 1550.0 | 736 | 752 |
| control-2-2-json-32 | 197944.63 | 93.6 | 174.0 | 2212 | 2240 |
| control-2-2-json-96 | 200105.14 | 255.62 | 590.5 | 2212 | 2240 |
| control-2-2-plain16-96 | 2059685.52 | 240.82 | n/a | 2212 | 2248 |
| control-2-2-plaintext-32 | 195382.39 | 94.94 | 178.0 | 2212 | 2224 |
| control-2-2-plaintext-64 | 198377.08 | 176.51 | 446.0 | 2212 | 2224 |
| control-2-2-plaintext-8 | 184235.05 | 39.23 | 63.0 | 2212 | 2224 |
| control-2-2-plaintext-96 | 200640.63 | 253.81 | 485.5 | 2212 | 2240 |
| control-2-2-routes-96 | 194967.02 | 259.96 | 501.5 | 2316 | 2344 |
| control-2-2-routes16-96 | 2058853.44 | 221.81 | n/a | 2316 | 2352 |
| control-2-3-plaintext-48 | 202313.48 | 278.03 | 2190.0 | 2212 | 2240 |
| performance-2-2-json-32 | 197720.24 | 94.15 | 173.0 | 784 | 796 |
| performance-2-2-json-96 | 199418.79 | 253.22 | 490.0 | 784 | 800 |
| performance-2-2-plain16-96 | 2063349.76 | 270.07 | n/a | 784 | 800 |
| performance-2-2-plaintext-32 | 198884.49 | 91.66 | 170.5 | 784 | 784 |
| performance-2-2-plaintext-64 | 200217.0 | 174.04 | 330.0 | 784 | 792 |
| performance-2-2-plaintext-8 | 181819.56 | 40.4 | 77.0 | 784 | 784 |
| performance-2-2-plaintext-96 | 199415.17 | 257.61 | 646.5 | 784 | 796 |
| performance-2-2-routes-96 | 192905.25 | 278.44 | 928.0 | 908 | 920 |
| performance-2-2-routes16-96 | 2062341.74 | 252.41 | n/a | 908 | 924 |
| performance-2-3-plaintext-48 | 197700.66 | 290.63 | 2305.0 | 784 | 800 |

At 32 connections the performance build averaged 91.66 µs versus 97.79 µs for balanced. Balanced had a lower p99 at 96 connections and used less memory. At 512 routes, performance improved pipelined throughput slightly while the single-request p99 increased. Prefer balanced for general use unless measurements for the intended workload favor performance.

## CPU placement and the 500k target

[Run 52972005282](https://github.com/mohammedaminerhassan-spec/Chttp-web/actions/runs/52972005282) ran the musl performance build on an Intel Xeon 6975P-C with two physical cores and four logical CPUs. Do not compare the absolute numbers with the AMD run to infer a code improvement. Both client and server ran on the same host. All rows use a single listening port, HTTP/1.1 plaintext, persistent connections, no pipelining, Date and Server fields. Results average two 3-second trials with reversed order. The p99 column averages the two reported p99s. Peak is the larger process high-water mark.

- Highest mean throughput below 100 µs mean latency was **401,880 RPS** at 48 connections with pinned workers. The individual samples were 389,330 and 414,429 RPS. Average p99 was 127.5 µs.
- With a 100 µs p99 target, split placement at 24 connections reached **392,131 RPS**. The individual p99 values were 71 and 72 µs. The default at the same concurrency reached 384,029 RPS and 79 µs p99.
- Highest throughput overall was **405,257 RPS** at 96 connections with split placement. It exceeded the latency target. No layout met 500,000 RPS. The server used about 4.23 µs of CPU per request here, compared with a 4 µs budget for 500,000 RPS on two fully used workers. This is CPU time, not request latency.

Use the **placement** input of **Chttp profiles** to rerun this experiment. The [layout driver](../../benchmarks/profiles/placement.py) discovers sibling pairs. On this run the pairs were (0, 2) and (1, 3). Do not hard-code these IDs on another machine.

| Layout | Server | wrk |
|---|---|---|
| default | Two unpinned workers, 32 adaptive polls | Two unrestricted threads |
| blocking | Two unpinned workers, no spinning | Two unrestricted threads |
| one-worker | One worker on CPU 0 | Three threads on 1, 2, 3 |
| split | Two workers pinned to 0 and 1 | Two threads on 2, 3 |
| packed | Two workers pinned to 0 and 2 | Two threads on 1, 3 |
| pinned | Two workers pinned to 0 and 1 | Two unrestricted threads |
| four | Four pinned workers | Two unrestricted threads |
| shared | Four unpinned workers | Four unrestricted threads |

For the pinned or split configuration set `ServerConfig::threads` to 2 and `ServerConfig::pin_threads` to true. The launcher must also constrain the server to the selected logical CPU set. The split configuration additionally constrains the load generator. Keep the default unpinned if the deployment scheduler or physical topology differs.

| Layout | Connections | RPS | Mean µs | p99 µs | Peak KiB | Server CPU ns/req |
|---|---:|---:|---:|---:|---:|---:|
| split | 96 | 405256.67 | 127.45 | 245.0 | 796 | 4226.05 |
| pinned | 48 | 401879.69 | 65.86 | 127.5 | 792 | 4321.66 |
| blocking | 96 | 400213.79 | 126.85 | 245.5 | 796 | 4147.31 |
| blocking | 48 | 399089.95 | 68.78 | 129.0 | 796 | 4171.79 |
| default | 96 | 397809.92 | 128.29 | 247.5 | 796 | 4293.88 |
| shared | 96 | 392278.53 | 330.11 | 2395.0 | 952 | 4490.93 |
| split | 24 | 392131.08 | 39.03 | 71.5 | 796 | 4541.45 |
| pinned | 96 | 391253.51 | 128.78 | 250.5 | 796 | 4373.69 |
| default | 24 | 384028.84 | 39.93 | 79.0 | 796 | 4596.25 |
| pinned | 24 | 383657.82 | 39.63 | 74.5 | 792 | 4523.05 |
| split | 12 | 381489.51 | 25.16 | 40.5 | 796 | 4612.4 |
| split | 48 | 379118.76 | 70.69 | 134.5 | 796 | 4659.5 |
| pinned | 12 | 372702.63 | 25.46 | 42.5 | 792 | 4612.72 |
| shared | 48 | 370003.14 | 279.7 | 2675.0 | 952 | 4710.09 |
| blocking | 24 | 369549.55 | 40.28 | 75.5 | 796 | 4618.09 |
| default | 48 | 368895.85 | 72.68 | 147.5 | 796 | 4705.76 |
| default | 12 | 367904.66 | 26.06 | 44.5 | 796 | 4779.88 |
| blocking | 12 | 361369.84 | 26.61 | 43.5 | 796 | 4682.62 |
| shared | 24 | 350119.7 | 226.28 | 2605.0 | 952 | 4891.39 |
| four | 96 | 343072.85 | 446.16 | 2805.0 | 952 | 4468.43 |
| shared | 12 | 337756.29 | 74.03 | 1435.0 | 952 | 4953.8 |
| packed | 48 | 328141.12 | 81.79 | 154.0 | 796 | 5189.98 |
| packed | 96 | 327247.1 | 153.93 | 297.0 | 796 | 5144.58 |
| four | 48 | 326980.65 | 354.46 | 2640.0 | 948 | 4785.25 |
| packed | 24 | 326307.39 | 46.35 | 81.5 | 796 | 5181.19 |
| packed | 12 | 320635.83 | 27.91 | 46.5 | 796 | 5373.28 |
| four | 24 | 316737.28 | 292.88 | 2525.0 | 948 | 4983.51 |
| four | 12 | 302288.41 | 208.2 | 2345.0 | 948 | 5102.53 |
| one-worker | 96 | 243915.09 | 391.95 | 429.0 | 720 | 4106.17 |
| one-worker | 24 | 243219.68 | 97.88 | 118.5 | 720 | 4105.26 |
| one-worker | 48 | 242489.04 | 196.76 | 223.0 | 720 | 4130.66 |
| one-worker | 12 | 236795.24 | 50.0 | 64.5 | 720 | 4223.95 |
