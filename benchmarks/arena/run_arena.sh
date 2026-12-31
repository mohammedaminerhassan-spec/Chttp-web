#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
THREADS="${THREADS:-$(nproc)}"
DURATION="${DURATION:-10s}"
CONNS="${CONNS:-256}"
WRK_THREADS="${WRK_THREADS:-2}"
PORT_BASE="${PORT_BASE:-18080}"
SUMMARY_FILE="${GITHUB_STEP_SUMMARY:-/tmp/arena_summary.md}"

mkdir -p "${SCRIPT_DIR}/results"

# List of frameworks: "Display Name|binary_path|extra_env"
FRAMEWORKS=(
  "Chttp-web (epoll)|${SCRIPT_DIR}/chttp/build/bench_chttp|USE_IO_URING=0"
  "Chttp-web (io_uring)|${SCRIPT_DIR}/chttp/build_uring/bench_chttp|USE_IO_URING=1"
  "Seastar (C++20)|${SCRIPT_DIR}/seastar/build/bench_seastar|"
  "uWebSockets (C++20)|${SCRIPT_DIR}/uwebsockets/build/bench_uws|"
  "Cinatra (C++20)|${SCRIPT_DIR}/cinatra/build/bench_cinatra|"
  "Actix-web (Rust)|${SCRIPT_DIR}/actix/target/release/bench_actix|"
  "hyper (Rust)|${SCRIPT_DIR}/hyper/target/release/bench_hyper|"
  "monoio (Rust io_uring)|${SCRIPT_DIR}/monoio/target/release/bench_monoio|"
  "glommio (Rust io_uring)|${SCRIPT_DIR}/glommio/target/release/bench_glommio|"
  "gnet (Go)|${SCRIPT_DIR}/gnet/bench_gnet|"
  "raw-epoll (C)|${SCRIPT_DIR}/raw_c/bench_raw_c|"
  "raw-io_uring (C)|${SCRIPT_DIR}/raw_uring/bench_raw_uring|"
)

get_rss_kb() {
  local pid="$1"
  if [[ -r "/proc/${pid}/status" ]]; then
    awk '/^VmRSS:/ {print $2}' "/proc/${pid}/status"
  else
    ps -o rss= -p "${pid}" 2>/dev/null | tr -d ' ' || echo "0"
  fi
}

parse_wrk() {
  local file="$1"
  local rps lat
  rps="$(awk '/Requests\/sec:/ {print $2}' "${file}" | tail -n1)"
  lat="$(awk '/Latency / {print $2}' "${file}" | head -n1)"
  echo "${rps:-0}|${lat:-0}"
}

run_one() {
  local name="$1"
  local bin="$2"
  local port="$3"
  local extra_env="${4:-}"

  if [[ ! -x "${bin}" ]]; then
    echo "| ${name} | _skipped (missing bin)_ | - | - | - | - | - |" >> "${SUMMARY_FILE}"
    return
  fi

  echo "==> Benchmarking ${name} on 127.0.0.1:${port} (THREADS=${THREADS} ${extra_env})"
  local extra_args=()
  local log_file="${SCRIPT_DIR}/results/server_${port}.log"
  if [[ "${name}" == *"Seastar"* ]]; then
    extra_args=("--smp=${THREADS}" "--memory=256M" "--default-log-level=error" "--overprovisioned")
  fi
  if [[ -n "${extra_env}" ]]; then
    env PORT="${port}" THREADS="${THREADS}" ${extra_env} "${bin}" "${extra_args[@]}" >"${log_file}" 2>&1 &
  else
    PORT="${port}" THREADS="${THREADS}" "${bin}" "${extra_args[@]}" >"${log_file}" 2>&1 &
  fi
  local pid=$!

  # Wait until ready (give Seastar up to 15s for shard initialization)
  local wait_iters=50
  if [[ "${name}" == *"Seastar"* ]]; then wait_iters=150; fi
  local ready=0
  for _ in $(seq 1 "${wait_iters}"); do
    if ! kill -0 "${pid}" 2>/dev/null; then break; fi
    if curl -sf "http://127.0.0.1:${port}/plaintext" >/dev/null 2>&1; then
      ready=1
      break
    fi
    sleep 0.1
  done

  if [[ "${ready}" -ne 1 ]]; then
    echo "    [!] ${name} failed to become ready on port ${port}; last log lines:"
    tail -n 20 "${log_file}" 2>/dev/null || true
    kill "${pid}" 2>/dev/null || true
    wait "${pid}" 2>/dev/null || true
    echo "| ${name} | _failed to start_ | - | - | - | - | - |" >> "${SUMMARY_FILE}"
    return
  fi

  if [[ "$(curl --max-time 3 -fsS "http://127.0.0.1:${port}/plaintext")" != 'Hello, World!' ||
        "$(curl --max-time 3 -fsS "http://127.0.0.1:${port}/json")" != '{"message":"Hello, World!"}' ]]; then
    kill "${pid}" 2>/dev/null || true
    wait "${pid}" 2>/dev/null || true
    echo "| ${name} | _invalid response_ | - | - | - | - | - |" >> "${SUMMARY_FILE}"
    return
  fi

  local idle_rss
  idle_rss="$(get_rss_kb "${pid}")"

  # Sample the server while requests run; a single post-test RSS read can
  # miss short-lived allocations and is not a peak measurement.
  local peak_file="${SCRIPT_DIR}/results/rss_${port}.txt"
  (
    peak="${idle_rss:-0}"
    printf '%s\n' "${peak}" > "${peak_file}"
    while kill -0 "${pid}" 2>/dev/null; do
      current="$(get_rss_kb "${pid}" 2>/dev/null || true)"
      if [[ "${current}" =~ ^[0-9]+$ ]] && (( current > peak )); then
        peak="${current}"
        printf '%s\n' "${peak}" > "${peak_file}"
      fi
      sleep 0.05
    done
    printf '%s\n' "${peak}" > "${peak_file}"
  ) &
  local rss_monitor_pid=$!

  # Warmup
  wrk -t"${WRK_THREADS}" -c64 -d2s "http://127.0.0.1:${port}/plaintext" >/dev/null 2>&1 || true

  # 1. Plaintext (no pipeline)
  local pt_file="${SCRIPT_DIR}/results/pt_${port}.txt"
  wrk -t"${WRK_THREADS}" -c"${CONNS}" -d"${DURATION}" "http://127.0.0.1:${port}/plaintext" > "${pt_file}" 2>&1
  local pt_rss
  pt_rss="$(get_rss_kb "${pid}")"
  local pt_res pt_rps pt_lat
  pt_res="$(parse_wrk "${pt_file}")"
  pt_rps="${pt_res%%|*}"
  pt_lat="${pt_res##*|}"

  # 2. Plaintext (pipelined x16)
  local pp_file="${SCRIPT_DIR}/results/pp_${port}.txt"
  wrk -t"${WRK_THREADS}" -c"${CONNS}" -d"${DURATION}" -s "${SCRIPT_DIR}/pipeline.lua" "http://127.0.0.1:${port}/plaintext" -- /plaintext > "${pp_file}" 2>&1
  local pp_res pp_rps
  pp_res="$(parse_wrk "${pp_file}")"
  pp_rps="${pp_res%%|*}"

  # 3. JSON
  local js_file="${SCRIPT_DIR}/results/js_${port}.txt"
  wrk -t"${WRK_THREADS}" -c"${CONNS}" -d"${DURATION}" "http://127.0.0.1:${port}/json" > "${js_file}" 2>&1
  local js_res js_rps js_lat
  js_res="$(parse_wrk "${js_file}")"
  js_rps="${js_res%%|*}"
  js_lat="${js_res##*|}"

  kill "${pid}" 2>/dev/null || true
  wait "${pid}" 2>/dev/null || true
  wait "${rss_monitor_pid}" 2>/dev/null || true
  if grep -Eq 'Socket errors:|Non-2xx or 3xx' "${pt_file}" "${pp_file}" "${js_file}" ||
     ! awk -v a="$pt_rps" -v b="$pp_rps" -v c="$js_rps" 'BEGIN {exit !(a+0>0 && b+0>0 && c+0>0)}'; then
    echo "| ${name} | _invalid run_ | - | - | - | - | - |" >> "${SUMMARY_FILE}"
    return
  fi
  local peak_rss
  peak_rss="$(cat "${peak_file}" 2>/dev/null || echo "${pt_rss:-${idle_rss:-0}}")"

  local idle_mb peak_mb
  idle_mb="$(awk "BEGIN {printf \"%.2f\", ${idle_rss:-0}/1024}")"
  peak_mb="$(awk "BEGIN {printf \"%.2f\", (${peak_rss:-${pt_rss:-0}})/1024}")"

  echo "| **${name}** | ${pt_rps} | ${pt_lat} | ${pp_rps} | ${js_rps} | ${idle_mb} MB | ${peak_mb} MB |" >> "${SUMMARY_FILE}"
}

CPU_MODEL="$(lscpu 2>/dev/null | awk -F: '/Model name/ {gsub(/^[ \t]+/, "", $2); print $2; exit}' || echo "unknown")"

{
  echo "# HTTP Framework Benchmark Arena (Linux)"
  echo ""
  echo "- **Host CPUs**: \`$(nproc)\` cores (\`${CPU_MODEL}\`)"
  echo "- **Config**: \`THREADS=${THREADS}\`, \`CONNS=${CONNS}\`, \`DURATION=${DURATION}\`, \`WRK_THREADS=${WRK_THREADS}\`"
  echo "- **Pipelining**: 16 requests/batch via \`wrk\` Lua script"
  echo ""
  echo "| Framework | Plaintext RPS | Plaintext Avg Latency | Pipelined x16 RPS | JSON RPS | Idle RSS | Sampled Peak RSS |"
  echo "|---|---:|---:|---:|---:|---:|---:|"
} > "${SUMMARY_FILE}"

idx=0
for entry in "${FRAMEWORKS[@]}"; do
  IFS='|' read -r name bin extra_env <<< "${entry}"
  run_one "${name}" "${bin}" "$((PORT_BASE + idx))" "${extra_env}"
  idx=$((idx + 1))
done

# Post-process SUMMARY_FILE with TechEmpower-style 🥇/🥈/🥉 podium medals per column.
if command -v python3 >/dev/null 2>&1; then
  python3 - "${SUMMARY_FILE}" <<'PY'
import re, sys

path = sys.argv[1]
with open(path, "r", encoding="utf-8") as f:
    lines = f.read().splitlines()

def parse_lat_us(s):
    m = re.match(r"^\s*([0-9.]+)\s*(ns|us|ms|s)\s*$", s)
    if not m:
        return None
    v, u = float(m.group(1)), m.group(2)
    return v * {"ns": 1e-3, "us": 1.0, "ms": 1e3, "s": 1e6}[u]

def parse_num(s):
    m = re.match(r"^\s*([0-9.]+)", s)
    return float(m.group(1)) if m else None

# Column spec: (col_index_in_row, label, lower_is_better, parser)
COLS = [
    (1, "Plaintext RPS", False, parse_num),
    (2, "Plaintext Avg Latency", True, parse_lat_us),
    (3, "Pipelined x16 RPS", False, parse_num),
    (4, "JSON RPS", False, parse_num),
    (5, "Idle RSS", True, parse_num),
    (6, "Sampled Peak RSS", True, parse_num),
]
MEDALS = ["🥇", "🥈", "🥉"]

header_end = -1
rows = []
for i, ln in enumerate(lines):
    if ln.startswith("|---|"):
        header_end = i
        continue
    if header_end >= 0 and ln.startswith("|"):
        cells = [c.strip() for c in ln.strip().strip("|").split("|")]
        if len(cells) == 7:
            rows.append([i, cells])

if rows:
    medal_cells = {(ri, ci): "" for ri in range(len(rows)) for ci, *_ in COLS}
    podium = []
    tally = {}
    for ci, label, lower_better, parser in COLS:
        scored = []
        for ri, (_, cells) in enumerate(rows):
            if "skipped" in cells[1] or "failed" in cells[1]:
                continue
            val = parser(cells[ci])
            if val is not None and val > 0:
                scored.append((val, ri, cells[0].replace("**", ""), cells[ci]))
        scored.sort(key=lambda x: x[0], reverse=not lower_better)
        top3 = scored[:3]
        podium.append((label, top3))
        for rank, (_, ri, name, _) in enumerate(top3):
            medal_cells[(ri, ci)] = MEDALS[rank] + " "
            t = tally.setdefault(name, [0, 0, 0])
            t[rank] += 1

    for ri, (line_idx, cells) in enumerate(rows):
        for ci, *_ in COLS:
            m = medal_cells.get((ri, ci), "")
            if m:
                cells[ci] = f"{m}{cells[ci]}"
        lines[line_idx] = "| " + " | ".join(cells) + " |"

    lines.append("")
    lines.append("## 🏆 Podium Summary (Top 3 per Metric)")
    lines.append("")
    lines.append("| Metric | 🥇 1st | 🥈 2nd | 🥉 3rd |")
    lines.append("|---|---|---|---|")
    for label, top3 in podium:
        cols = [f"**{n}** (`{v}`)" for _, _, n, v in top3]
        while len(cols) < 3:
            cols.append("-")
        lines.append(f"| **{label}** | {cols[0]} | {cols[1]} | {cols[2]} |")

    if tally:
        lines.append("")
        lines.append("### 🎖️ Overall Medal Count")
        lines.append("")
        lines.append("| Framework | 🥇 | 🥈 | 🥉 | Total |")
        lines.append("|---|---:|---:|---:|---:|")
        for name, (g, s, b) in sorted(tally.items(), key=lambda kv: (-kv[1][0], -kv[1][1], -kv[1][2], kv[0])):
            lines.append(f"| **{name}** | {g} | {s} | {b} | {g+s+b} |")

    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
PY
fi

echo ""
echo "========================================"
cat "${SUMMARY_FILE}"
echo "========================================"
