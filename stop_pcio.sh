#!/usr/bin/env bash
# Stop only the pcio target: gateway pid + pcio-r0..r3 native processes.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SPARK="$(cd "$ROOT/.." && pwd)"
ENV_FILE="${ENV_FILE:-$ROOT/.env.pcio}"
RUNTIME_ASSETS="${RUNTIME_ASSETS:-/opt/runtime_assets/pcio}"

info() { echo "[+] $*"; }

if [ -f "$ENV_FILE" ]; then
  set -a
  # shellcheck disable=SC1090
  source "$ENV_FILE"
  set +a
else
  # .env.pcio 是 deploy.sh start 生成的受管输出，sync_to.sh 不保留未跟踪文件；
  # stop 不能因此跳过 native 进程清理。停服只依赖固定运行时资产路径。
  info "managed env not found: $ENV_FILE; using runtime defaults (RUNTIME_ASSETS=$RUNTIME_ASSETS)"
fi

gw_pidfile="$RUNTIME_ASSETS/run/gateway.pid"
if [ -f "$gw_pidfile" ]; then
  gw_pid="$(cat "$gw_pidfile" 2>/dev/null || true)"
  if [ -n "$gw_pid" ] && kill -0 "$gw_pid" 2>/dev/null; then
    info "stopping pcio gateway (pid $gw_pid)"
    kill "$gw_pid" 2>/dev/null || true
    for _ in $(seq 1 40); do kill -0 "$gw_pid" 2>/dev/null || break; sleep 0.25; done
    kill -9 "$gw_pid" 2>/dev/null || true
  fi
  rm -f "$gw_pidfile"
fi

conf="$RUNTIME_ASSETS/rendered/cluster.conf"
if [ ! -f "$conf" ]; then
  mkdir -p "$RUNTIME_ASSETS/rendered" "$RUNTIME_ASSETS/run"
  if ! python3 "$ROOT/render.py" --config "$SPARK/config.yaml" --mode render --output "$RUNTIME_ASSETS/rendered" >/dev/null 2>&1; then
    info "pcio render unavailable; no cluster.conf to run cluster_stop"
    exit 0
  fi
fi

info "stopping pcio cluster processes (pcio-r0..r3 only)"
bash "$ROOT/scripts/cluster_stop.sh" --config "$conf" || true
exit 0
