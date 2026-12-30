FROM ubuntu:24.04 AS build
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    ca-certificates git g++ cmake ninja-build && rm -rf /var/lib/apt/lists/*
ARG REVISION=609cddbef7beddf707ac9dfefa87f1a76fc87ce1
WORKDIR /src
RUN git init -q && git fetch --depth=1 https://github.com/mohammedaminerhassan-spec/Chttp-web.git "$REVISION" && git checkout -q FETCH_HEAD
RUN cmake -G Ninja -S benchmarks/arena/chttp -B /build -DCMAKE_BUILD_TYPE=Release -DCHTTP_ENABLE_URING=OFF \
    && cmake --build /build --target bench_chttp -j 3
FROM scratch
COPY --from=build /build/bench_chttp /chttp
ENV BIND_ALL=1 HTTP_HEADERS=1 PORT=8080
EXPOSE 8080
USER 65534:65534
ENTRYPOINT ["/chttp"]
