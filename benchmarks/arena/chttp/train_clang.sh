#!/usr/bin/env bash
# Run in GitHub Actions. Keep training separate from timed samples.
set -euo pipefail
build=${1:?Expected a dedicated build directory}
src=$(cd "$(dirname "$0")" && pwd)
export CC=clang CXX=clang++
major=$(clang -dumpversion | cut -d. -f1)
profdata="llvm-profdata-$major"
profile=$(mktemp -d "$build.profile.XXXXXX")
configure() {
  cmake -S "$src" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld "$@"
  cmake --build "$build" --parallel
}
configure -DCHTTP_PGO=generate
url=http://127.0.0.1:18201
LLVM_PROFILE_FILE="$profile/server.profraw" HTTP_HEADERS=1 API_WORKLOAD=1 \
  PORT=18201 THREADS=2 SPIN_ITERS=32 "$build/bench_chttp" &
pid=$!
trap 'kill "$pid" 2>/dev/null || true' EXIT
curl -fsS --retry 10 --retry-delay 1 --retry-connrefused "$url/json" >/dev/null
kill -0 "$pid"
train() {
  wrk -t2 -c64 -d2s "$@" | tee "$profile/train.log"
  if grep -Eq 'Socket errors:|Non-2xx or 3xx' "$profile/train.log"; then exit 1; fi
}
for path in /plaintext /json; do
  train "$url$path"
  train -s "$src/../pipeline.lua" "$url$path" -- "$path" 8
done
cat > "$profile/post.lua" <<'LUA'
wrk.method = "POST"
wrk.headers["Content-Type"] = "application/json"
wrk.body = '{"id":123,"data":"' .. string.rep("x", 512) .. '"}'
LUA
train -s "$profile/post.lua" "$url/api/123"
train "$url/large"
kill -TERM "$pid"
wait "$pid"
trap - EXIT
test -s "$profile/server.profraw"
"$profdata" merge -o "$profile/http.profdata" "$profile/server.profraw"
"$profdata" show "$profile/http.profdata"
configure -DCHTTP_PGO=use -DCHTTP_PROFDATA="$profile/http.profdata"
