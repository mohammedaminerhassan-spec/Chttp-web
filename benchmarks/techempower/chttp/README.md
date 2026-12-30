# Chttp-web

The adapter covers the Plaintext and JSON Serialization tests. The pinned source is in [Chttp-web](https://github.com/mohammedaminerhassan-spec/Chttp-web) under `benchmarks/arena/chttp`. The image uses Linux, epoll and HTTP/1.1 on port 8080. The benchmark driver enables Server and Date, builds a JSON object for each request, and uses the library's JSON writer. The handlers serve both endpoints on the same listener.

Place this directory under `frameworks/C++/chttp` in a FrameworkBenchmarks checkout. Use the official harness to verify it before submission. Run container builds and measurements on GitHub Actions. Update REVISION in the Dockerfile to a published source commit when refreshing the adapter.

The repository's adapter job checks a standalone image, mixed pipelines and date refresh. The comparison job measures both revisions on one shared runner. Its numbers are not official TechEmpower results.

[Official test requirements](https://github.com/TechEmpower/FrameworkBenchmarks/wiki/Project-Information-Framework-Tests-Overview)
