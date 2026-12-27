#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PORT="${PORT:-18080}"
THREADS="${THREADS:-4}"
DOC_DIR="/tmp/chttp_arena_h2o_doc"
mkdir -p "${DOC_DIR}"
printf 'Hello, World!' > "${DOC_DIR}/plaintext"
printf '{"message":"Hello, World!"}' > "${DOC_DIR}/json"
CONF="/tmp/chttp_arena_h2o_${PORT}.conf"
sed -e "s/__PORT__/${PORT}/g" -e "s/__THREADS__/${THREADS}/g" "${SCRIPT_DIR}/h2o.conf.in" > "${CONF}"
exec h2o -c "${CONF}"
