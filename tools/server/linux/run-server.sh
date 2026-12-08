#!/usr/bin/env bash
# Start AilaServer with the Linux AilaWorker. Extra arguments are forwarded.
# Example: tools/server/linux/run-server.sh --model ../models/Qwen3-0.6B-BNB-NF4 --no-webui
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
ONEAPI_PREFIX="${ONEAPI_PREFIX:-/opt/intel/oneapi}"

if [[ -f "$ONEAPI_PREFIX/setvars.sh" ]]; then
    # shellcheck disable=SC1090
    source "$ONEAPI_PREFIX/setvars.sh" --force >/dev/null 2>&1
fi

SERVER="$ROOT/build-linux-server/AilaServer"
WORKER="$ROOT/build-linux/AilaWorker"
if [[ ! -x "$SERVER" || ! -x "$WORKER" ]]; then
    echo "Build first: tools/server/linux/build.sh" >&2
    exit 1
fi

exec "$SERVER" --worker "$WORKER" "$@"
