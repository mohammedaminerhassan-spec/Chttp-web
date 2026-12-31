# Chttp HTTP/1.1 comparison

[Competition run](https://github.com/mohammedaminerhassan-spec/Chttp-web/actions/runs/52965053832) · [Code at measurement](https://github.com/mohammedaminerhassan-spec/Chttp-web/tree/f793ef03e27e39437a1ebd7a90cd36d75e404789/benchmarks/arena/champions) · [Chttp before and after](https://github.com/mohammedaminerhassan-spec/Chttp-web/actions/runs/52965053848)

## Final

Chttp led this run by 2.9% over may-minihttp on the composite score. It led both pipelines and had the lowest peak RSS. The single JSON difference was only 592 requests/s (0.16%), smaller than trial variation. uWebSockets led single plaintext by 8,326 requests/s over Chttp and had the lowest eight-connection JSON p99 (33 vs 36 µs).

| Framework | Plain RPS | JSON RPS | Plain ×16 | JSON ×16 | Score | Mean µs in column order | Plain, JSON p99 µs | Peak KiB |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Chttp | 383,188 | 379,504 | 3,670,057 | 3,584,883 | 1,176,099 | 133, 138, 130, 131 | 256, 263 | 2092 |
| may-minihttp | 390,447 | 378,912 | 3,404,554 | 3,384,323 | 1,142,637 | 191, 230, 143, 154 | 319, 414 | 27460 |
| uWebSockets | 391,514 | 355,427 | 3,250,140 | 3,032,230 | 1,082,158 | 131, 143, 158, 298 | 252, 293 | 4040 |
| Cinatra | 362,304 | 349,032 | 3,158,878 | 2,590,743 | 1,008,611 | 241, 267, 262, 330 | 311, 351 | 5996 |
| Hyper | 340,160 | 334,300 | 2,462,793 | 2,332,204 | 898,987 | 230, 255, 365, 387 | 424, 435 | 5348 |

The score is the geometric mean of the four median request rates. Each finalist started fresh for three 4-second samples per case, alternating the running order. Compare scores within a round. Small gaps are sensitive to scheduling noise.

| Framework | Mixed ×16 RPS | Mixed µs | JSON 8 RPS | JSON 8 µs | JSON 8 p99 µs | CPU ns/req in test order |
|---|---:|---:|---:|---:|---:|---:|
| Chttp | 3532362 | 135 | 339487 | 22 | 36 | 4434, 4557, 335, 344, 375, 4797 |
| may-minihttp | 3433474 | 147 | 337072 | 24 | 39 | 5025, 5182, 477, 500, 491, 5690 |
| uWebSockets | 3128888 | 183 | 332145 | 21 | 33 | 4417, 4961, 531, 656, 617, 5295 |
| Cinatra | 2835278 | 298 | 316169 | 25 | 38 | 5486, 5681, 632, 767, 703, 6273 |
| Hyper | 2422713 | 372 | 304438 | 25 | 42 | 5754, 5851, 805, 852, 819, 6378 |

CPU order follows the four ranked cases, mixed ×16 and JSON at eight connections. Mixed batches alternate plaintext and JSON. The two diagnostics do not change the score.

## How to read the results

All servers ran one at a time on one four-vCPU Linux Actions runner (Intel(R) Xeon(R) 6975P-C). Each was configured for two workers or an equivalent runtime budget, without CPU isolation. The client shared the runner. Two wrk threads held 96 loopback connections, with HTTP/1.1 keep-alive and no TLS. The low-concurrency diagnostic used eight connections.

Each server returned the same plaintext and serialized the same small object for each JSON request. The probe checked status, content type, payload and response order on a mixed pipeline. Framework-specific headers, serializers, thread pools, garbage collectors and compilation options can affect results. Chttp used epoll with Date and Server enabled. The memory figure is peak process RSS in KiB, including runtime and warm-up.

A depth of 16 means 16 requests in a batch. Latency values come from wrk in microseconds and are batch observations for pipelining. Unavailable or zero samples are omitted. Do not interpret CPU time per request as end-to-end latency. These measurements do not cover databases, TLS, WAN latency or every possible tuning of each framework.

## Qualifying

The two heats used opposite orders and two seconds per case after warm-up. Only the five highest scores advanced. An incomplete trial does not count as a low score.

| Framework | Plain RPS | JSON RPS | Plain ×16 | JSON ×16 | Score | Mean µs in column order | Plain, JSON p99 µs | Peak KiB |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Chttp | 388,874 | 383,979 | 3,309,916 | 3,548,630 | 1,150,796 | 131, 139, 144, 128 | 254, 433 | 2096 |
| may-minihttp | 386,509 | 377,708 | 3,432,772 | 3,339,993 | 1,137,435 | 188, 223, 146, 168 | —, 397 | 27552 |
| uWebSockets | 395,720 | 333,006 | 3,076,559 | 3,044,856 | 1,054,067 | 130, 155, 171, 290 | 252, 334 | 4008 |
| Cinatra | 366,308 | 339,642 | 3,067,998 | 2,496,924 | 988,057 | 235, 273, 273, 339 | 326, 400 | 6008 |
| Hyper | 335,409 | 331,364 | 2,451,115 | 2,278,985 | 887,659 | 251, 234, 365, 395 | 430, 431 | 5140 |
| Actix Web | 358,283 | 351,020 | 1,985,837 | 1,940,715 | 834,384 | 236, 250, 425, 429 | 353, 302 | 6072 |
| ntex | 336,027 | 326,209 | 1,615,235 | 1,557,898 | 724,705 | 270, 291, 530, 523 | 334, 475 | 5284 |
| fasthttp | 293,641 | 282,934 | 1,755,614 | 1,528,203 | 687,113 | 334, 353, 712, 812 | 858, 955 | 18756 |
| Fiber | 288,477 | 278,405 | 1,674,375 | 1,447,729 | 664,251 | 339, 354, 749, 910 | 865, 935 | 19372 |
| Drogon | 328,753 | 323,981 | 1,170,058 | 1,201,169 | 622,014 | 287, 287, 730, 713 | 576, 601 | 13284 |
| ASP.NET Core Kestrel | 204,512 | 197,414 | 1,177,475 | 977,303 | 464,269 | 423, 445, 735, 854 | 2290, 1380 | 687956 |
| H2O | 368,263 | 359,072 | 601,100 | 471,368 | 439,958 | 140, 168, 1405, 1915 | 284, 374 | 4328 |
| Vert.x | 197,887 | 190,080 | 790,928 | 643,647 | 371,993 | 482, 513, 828, 1200 | 920, 965 | 251708 |
| Gin | 157,153 | 156,544 | 200,034 | 196,673 | 176,381 | 701, 688, 5640, 5555 | 3655, 2995 | 20592 |
| Go net/http | 156,090 | 154,649 | 196,833 | 194,154 | 174,278 | 698, 689, 5625, 5680 | 3295, 3035 | 20776 |
| Axum | 302,095 | 298,831 | 37,630 | 37,617 | 106,322 | 314, 318, 22050, 22085 | 498, 498 | 5868 |

All entrants completed qualifying.

## Chttp routing experiment

A separate job compared **3e51d32** and **f793ef0** on the same four-vCPU AMD EPYC 7763 runner. The new code retains one additional validated GET within a single read. It requires a byte-for-byte match, a single Host header, no query or route parameters, and no middleware. It restores the matching request views and still runs the handler. Tests vary the path, host and query.

Two wrk threads used 256 connections. The table shows means of two 3-second trials per revision in base, candidate, candidate, base order.

| Workers / case | Before RPS | After RPS | Change | Before µs | After µs | Before CPU ns/req | After CPU ns/req |
|---|---:|---:|---:|---:|---:|---:|---:|
| 4 / plain | 150396 | 144588 | -3.9% | 890 | 1000 | 11482 | 11265 |
| 4 / pipeline | 1600168 | 1580834 | -1.2% | 786 | 810 | 831 | 806 |
| 4 / json | 151471 | 149436 | -1.3% | 890 | 895 | 11336 | 10952 |
| 4 / json-x16 | 1539359 | 1606273 | 4.3% | 945 | 703 | 825 | 820 |
| 4 / mixed16 | 1530034 | 1563009 | 2.2% | 842 | 791 | 893 | 892 |
| 2 / plain | 152579 | 153706 | 0.7% | 860 | 855 | 11134 | 10951 |
| 2 / pipeline | 1624308 | 1657146 | 2% | 757 | 719 | 812 | 808 |
| 2 / json | 151406 | 152683 | 0.8% | 865 | 875 | 11288 | 10715 |
| 2 / json-x16 | 1616862 | 1620400 | 0.2% | 671 | 630 | 816 | 798 |
| 2 / mixed16 | 1602646 | 1612768 | 0.6% | 772 | 747 | 894 | 875 |

At two workers the repeated JSON path used less server CPU but its single-request p99 rose from 1,685 to 1,780 microseconds. Four-worker plaintext p99 also rose. The short samples do not establish a universal improvement. Repeat longer runs on isolated server and client machines before changing deployment defaults.

## Where to focus next

Keep may-minihttp, uWebSockets, Cinatra and Hyper as the comparison group. For single plaintext, compare syscall counts and time in the socket read/write path with uWebSockets. Its median CPU cost per plaintext request was 4,417 ns against 4,434 ns for Chttp. At this scale the client and scheduler can dominate small differences. For JSON, investigate tail latency at low concurrency with an independent client. Keep the alternating-route test alongside the identical-request pipeline to detect regressions in request parsing.

## Reproduce

Run **HTTP Champions** in GitHub Actions on the benchmark branch. The workflow builds the adapters, checks responses and runs both rounds automatically. The champion-results artifact contains raw wrk logs, trial JSON and round summaries. Some transitive dependency versions and hosted runner images can change between runs.
