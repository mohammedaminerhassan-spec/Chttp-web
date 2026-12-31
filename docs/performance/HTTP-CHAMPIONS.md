# Chttp Performance against 15 HTTP servers

[GitHub Actions run 52973396168](https://github.com/mohammedaminerhassan-spec/Chttp-web/actions/runs/52973396168) · [Benchmark code](https://github.com/mohammedaminerhassan-spec/Chttp-web/tree/3aa1a60daf4038042f1f1268d56593eafb6ed571/benchmarks/arena/champions) · [Earlier tournament](../../benchmarks/arena/CHAMPIONS.md)

Chttp Performance led the final score by 3.2% over may-minihttp. At 48 connections their final median throughput differed by 1.3%, with overlapping trial ranges. The 490,756 score combines four workloads and is not single-request throughput.

At 48 connections in qualifying, Balanced used 40 KiB less memory and delivered 0.7% more RPS than Performance. Performance reduced p99 from 443.5 to 340 µs. At eight JSON connections, uWebSockets had the lowest final p99 at 80 µs. Chttp's 96-connection JSON p99 was unavailable for one or more trials.

The [earlier 401,880 RPS result](PROFILES.md) used a different Intel Xeon host. The current runner exposed four logical CPUs on two physical cores. Compare competitors within this run only.

## Single requests at 48 and 24 connections

All entries ran on one AMD EPYC 7763 runner. Server CPU set 0,2. Two unrestricted wrk threads shared the runner with each server. Rows are sorted by 48-connection throughput in the two qualifying runs. Latencies are microseconds. Peak memory is the process high-water mark over the entire round.

| Server | RPS at 48 | Mean µs | p99 µs | RPS at 24 | Mean µs | p99 µs | Peak KiB |
|---|---:|---:|---:|---:|---:|---:|---:|
| Chttp Balanced¹ | 151,188 | 182.7 | 443.5 | 146,493 | 102.8 | 183.0 | 724 |
| Chttp Performance | 150,122 | 179.9 | 340.0 | 148,242 | 101.4 | 181.5 | 764 |
| Hyper | 149,913 | 215.2 | 440.5 | 145,816 | 128.4 | 227.0 | 5,832 |
| may-minihttp | 148,611 | 189.8 | 356.5 | 145,030 | 111.6 | 234.0 | 24,852 |
| Actix Web | 147,147 | 281.4 | 394.0 | 144,736 | 152.8 | 308.0 | 5,960 |
| uWebSockets | 146,134 | 286.9 | 1802.5 | 143,294 | 115.7 | 678.0 | 3,872 |
| Cinatra | 145,903 | 315.0 | 682.5 | 145,914 | 154.7 | 311.0 | 5,748 |
| H2O | 141,925 | 246.5 | 2365.0 | 143,294 | 123.2 | 375.0 | 4,080 |
| ntex | 135,657 | 339.0 | 398.5 | 132,496 | 173.7 | 224.0 | 5,104 |
| Drogon | 130,668 | 358.5 | 720.5 | 128,549 | 185.2 | 472.5 | 13,116 |
| Axum | 130,004 | 357.9 | 576.0 | 129,419 | 177.0 | 292.0 | 5,972 |
| Fiber | 111,631 | 505.5 | 3245.0 | 94,051 | 420.5 | 3255.0 | 19,120 |
| fasthttp | 108,468 | 554.2 | 3645.0 | 92,810 | 446.8 | 3315.0 | 18,672 |
| ASP.NET Core Kestrel | 85,634 | 546.8 | 1305.0 | 81,595 | 301.5 | 1087.5 | 118,248 |
| Vert.x | 78,853 | 595.7 | 1235.0 | 81,936 | 301.2 | 767.5 | 249,868 |
| Gin | 59,367 | 905.0 | 3915.0 | 56,939 | 514.0 | 3295.0 | 20,536 |
| Go net/http | 58,663 | 895.0 | 3685.0 | 56,158 | 519.5 | 3295.0 | 20,500 |

¹ Chttp Balanced is an unranked reference. Both Chttp builds use static musl, LTO, epoll, pinned workers, Date and Server headers. The other adapters use their own runtimes, headers and serialization libraries. All servers had the same two-CPU affinity mask.

## Five-server final

The score is the geometric mean of the four median RPS values at 96 connections. Plain and JSON are single requests. Each ×16 column counts responses per second for batches of 16. The 24- and 48-connection cases were measured separately and do not affect qualification or score.

| Server | Plain | JSON | Plain ×16 | JSON ×16 | Score | Peak KiB |
|---|---:|---:|---:|---:|---:|---:|
| Chttp Performance | 154,232 | 152,895 | 1,562,138 | 1,574,618 | 490,756 | 768 |
| may-minihttp | 151,080 | 151,005 | 1,507,280 | 1,486,882 | 475,518 | 27,912 |
| uWebSockets | 150,528 | 147,623 | 1,449,967 | 1,443,225 | 464,372 | 3,876 |
| Cinatra | 146,995 | 143,767 | 1,412,707 | 1,079,303 | 423,681 | 5,840 |
| Hyper | 147,552 | 147,986 | 1,100,586 | 1,030,669 | 396,714 | 5,716 |

### Single-request retest

| Server | RPS at 48 | Mean µs | p99 µs | RPS at 24 | Mean µs | p99 µs | Peak KiB |
|---|---:|---:|---:|---:|---:|---:|---:|
| Chttp Performance | 150,786 | 179.1 | 350.0 | 147,398 | 101.5 | 191.0 | 768 |
| may-minihttp | 148,808 | 188.3 | 351.0 | 147,095 | 108.7 | 188.0 | 27,912 |
| Cinatra | 146,733 | 317.4 | 533.0 | 147,260 | 151.1 | 233.0 | 5,840 |
| Hyper | 145,385 | 225.6 | 474.0 | 145,613 | 127.4 | 228.0 | 5,716 |
| uWebSockets | 144,827 | 201.4 | 547.0 | 141,518 | 170.8 | 2430.0 | 3,876 |

### Latency and alternating requests

Plain and JSON latency use 96 connections, except for the last column. Mixed batches alternate eight plaintext and eight JSON requests on one connection.

| Server | Plain mean µs | Plain p99 µs | JSON mean µs | JSON p99 µs | Mixed ×16 RPS | JSON p99 µs at 8 |
|---|---:|---:|---:|---:|---:|---:|
| Chttp Performance | 337.7 | 638.0 | 337.0 | — | 1,530,710 | 87.0 |
| may-minihttp | 348.7 | 675.0 | 351.9 | 743.0 | 1,489,713 | 83.0 |
| uWebSockets | 349.6 | 656.0 | 361.0 | 1010.0 | 1,452,681 | 80.0 |
| Cinatra | 632.9 | 850.0 | 657.5 | 833.0 | 1,197,811 | 122.0 |
| Hyper | 379.8 | 836.0 | 378.9 | 696.0 | 1,058,317 | 104.0 |

## Qualifying scores

| Server | Plain | JSON | Plain ×16 | JSON ×16 | Score | Peak KiB |
|---|---:|---:|---:|---:|---:|---:|
| Chttp Performance | 152,465 | 152,271 | 1,557,934 | 1,527,140 | 484,790 | 764 |
| Chttp Balanced¹ | 150,890 | 148,763 | 1,553,700 | 1,548,893 | 482,099 | 724 |
| may-minihttp | 149,614 | 149,835 | 1,495,339 | 1,493,065 | 472,989 | 24,852 |
| uWebSockets | 147,972 | 149,100 | 1,489,177 | 1,472,933 | 469,026 | 3,872 |
| Cinatra | 147,125 | 142,972 | 1,395,933 | 1,075,710 | 421,574 | 5,748 |
| Hyper | 145,845 | 143,993 | 1,102,778 | 1,029,916 | 392,989 | 5,832 |
| Actix Web | 144,605 | 144,867 | 837,842 | 826,615 | 347,060 | 5,960 |
| ntex | 136,421 | 133,785 | 813,048 | 786,748 | 328,708 | 5,104 |
| Drogon | 129,822 | 129,319 | 724,067 | 693,682 | 303,031 | 13,116 |
| fasthttp | 125,126 | 115,951 | 728,286 | 629,961 | 285,634 | 18,672 |
| Fiber | 121,286 | 113,231 | 691,507 | 598,750 | 274,603 | 19,120 |
| ASP.NET Core Kestrel | 77,638 | 81,065 | 631,075 | 506,046 | 211,736 | 118,248 |
| Vert.x | 81,075 | 70,595 | 359,370 | 325,065 | 160,803 | 249,868 |
| H2O | 146,653 | 147,375 | 184,915 | 164,846 | 160,211 | 4,080 |
| Axum | 133,685 | 130,547 | 37,447 | 37,587 | 70,401 | 5,972 |
| Gin | 60,764 | 58,346 | 69,050 | 65,831 | 63,360 | 20,536 |
| Go net/http | 59,913 | 57,106 | 66,495 | 64,484 | 61,889 | 20,500 |

## Method

One server ran at a time over loopback HTTP/1.1 keep-alive without TLS. Each served a 13-byte greeting and serialized the 27-byte JSON response per request. The harness verified response order, status, type and body before load. Two 2-second qualifying trials ran in opposite order. The top five repeated each case in three 4-second finals with alternating order. A fresh process started for every round, with a 3-second warm-up.

Rows report the median of trial-level throughput, mean latency and p99 values. For two samples that is their arithmetic mean. A dash indicates missing data. Peak RSS includes the runtime but excludes kernel socket memory. The short trials and shared client CPU budget limit precision. These figures do not establish a general ranking for TLS, database traffic, WAN requests or other hardware.

Run **HTTP Champions** on the benchmark branch to repeat the comparison. The champion-results artifact contains trial logs and JSON summaries.
