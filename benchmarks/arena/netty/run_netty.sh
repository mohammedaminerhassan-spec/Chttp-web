#!/usr/bin/env bash
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec java -XX:+UseParallelGC -jar "${SCRIPT_DIR}/target/bench_netty.jar"
