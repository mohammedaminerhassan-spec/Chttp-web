#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PORT="${PORT:-18080}"
CONF="/tmp/chttp_arena_nginx_${PORT}.conf"
sed "s/__PORT__/${PORT}/g" "${SCRIPT_DIR}/nginx.conf.in" > "${CONF}"
exec nginx -c "${CONF}" -g "daemon off;"
