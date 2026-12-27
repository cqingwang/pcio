#!/usr/bin/env bash
# Start the pcio target (native ds41-fast, TP4 ring4) from the managed env.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SPARK="$(cd "$ROOT/.." && pwd)"
ENV_FILE="${ENV_FILE:-$ROOT/.env.pcio}"
ACTION="${1:-serve}"

die() { echo "ERROR: $*" >&2; exit 1; }
info() { echo "[+] $*"; }

[ "$ACTION" = "serve" ] || die "unsupported action: $ACTION (only serve)"
[ -f "$ENV_FILE" ] || die "missing managed env: $ENV_FILE"
set -a
# shellcheck disable=SC1090
source "$ENV_FILE"
set +a

for key in TARGET_ENGINE_ID RUNTIME_ASSETS MODEL_DIR API_KEY PORT \
           SERVED_MODEL_NAME INNER_PORT HEAD_MANAGEMENT_IP WORKER_MANAGEMENT_IPS \
           WORKER_SSH_TARGETS RUNTIME_RANK_ORDER MAX_REQUEST MAX_TOKEN KV_TOKENS \
           MASTER_PORT MEM_MIN_REQUIRED_GIB RUNTIME_SHA_SERVE RUNTIME_SHA_LIB \
           PACK_MANIFEST_SHA256 TOKENIZER_SHA256 SPARKNET_MAP_PATH; do
  [ -n "${!key:-}" ] || die "missing managed parameter $key"
done

[ -d "$RUNTIME_ASSETS/bin" ] || die "missing runtime bin dir: $RUNTIME_ASSETS/bin"
[ -d "$RUNTIME_ASSETS/pack-tp4" ] || die "missing pack dir: $RUNTIME_ASSETS/pack-tp4"
mkdir -p "$RUNTIME_ASSETS/ring" "$RUNTIME_ASSETS/run" "$RUNTIME_ASSETS/logs" "$RUNTIME_ASSETS/rendered"
chmod 700 "$RUNTIME_ASSETS/run"

info "rendering pcio site configuration from $SPARK/config.yaml"
python3 "$ROOT/render.py" --config "$SPARK/config.yaml" --mode render --output "$RUNTIME_ASSETS/rendered" >/dev/null
install -m 600 "$RUNTIME_ASSETS/rendered/nodes-ring4.local.json" "$SPARKNET_MAP_PATH"
GLP_MODEL_NAME="$(sed -n 's/^DS41_GLP_MODEL_NAME=//p' "$RUNTIME_ASSETS/rendered/cluster.conf" | tail -n 1)"

info "staging sparknet node map to workers"
for target in $WORKER_SSH_TARGETS; do
  ssh -o BatchMode=yes -o ConnectTimeout=10 "$target" \
    "mkdir -p $(printf '%q' "$RUNTIME_ASSETS/ring") && cat > $(printf '%q' "$SPARKNET_MAP_PATH")" \
    < "$RUNTIME_ASSETS/rendered/nodes-ring4.local.json"
done

info "checking host prerequisites on all four nodes"
python3 "$ROOT/hostcheck.py" --node "$HEAD_NODE" \
  || die "hostcheck failed on head $HEAD_NODE"
for target in $WORKER_SSH_TARGETS; do
  ssh -o BatchMode=yes -o ConnectTimeout=10 "$target" \
    "python3 $(printf '%q' "$ROOT/hostcheck.py")" \
    || die "hostcheck failed on $target"
done

info "preflight local runtime identity"
[ -x "$RUNTIME_ASSETS/bin/ds41-serve" ] || die "missing executable $RUNTIME_ASSETS/bin/ds41-serve"
[ -r "$RUNTIME_ASSETS/bin/libds41_fast.so" ] || die "missing $RUNTIME_ASSETS/bin/libds41_fast.so"
actual_serve="$(sha256sum "$RUNTIME_ASSETS/bin/ds41-serve" | awk '{print $1}')"
actual_lib="$(sha256sum "$RUNTIME_ASSETS/bin/libds41_fast.so" | awk '{print $1}')"
[ "sha256:$actual_serve" = "$RUNTIME_SHA_SERVE" ] || die "ds41-serve sha256 mismatch"
[ "sha256:$actual_lib" = "$RUNTIME_SHA_LIB" ] || die "libds41_fast.so sha256 mismatch"

info "stopping stale pcio gateway if any"
if [ -f "$RUNTIME_ASSETS/run/gateway.pid" ]; then
  old_gw="$(cat "$RUNTIME_ASSETS/run/gateway.pid" 2>/dev/null || true)"
  if [ -n "$old_gw" ] && kill -0 "$old_gw" 2>/dev/null; then
    kill "$old_gw" 2>/dev/null || true
    for _ in $(seq 1 20); do kill -0 "$old_gw" 2>/dev/null || break; sleep 0.25; done
  fi
  rm -f "$RUNTIME_ASSETS/run/gateway.pid"
fi

info "launching pcio cluster (TP4 ring4, max_request=$MAX_REQUEST, kv_tokens=$KV_TOKENS)"
if ! bash "$ROOT/scripts/cluster_start.sh" --config "$RUNTIME_ASSETS/rendered/cluster.conf"; then
  die "pcio cluster_start failed"
fi

info "starting authenticated API gateway on 0.0.0.0:$PORT -> 127.0.0.1:$INNER_PORT"
setsid python3 "$ROOT/gateway.py" \
  --listen "0.0.0.0:$PORT" \
  --upstream "127.0.0.1:$INNER_PORT" \
  --api-key "$API_KEY" \
  --pid-file "$RUNTIME_ASSETS/run/gateway.pid" \
  >> "$RUNTIME_ASSETS/logs/gateway.log" 2>&1 < /dev/null &
gw_pid=$!
ready=0
for _ in $(seq 1 60); do
  code="$(curl -s -o /dev/null -w '%{http_code}' --max-time 2 "http://127.0.0.1:$PORT/health" || true)"
  if [ "$code" = "200" ]; then ready=1; break; fi
  kill -0 "$gw_pid" 2>/dev/null || break
  sleep 0.5
done
if [ "$ready" != 1 ]; then
  kill "$gw_pid" 2>/dev/null || true
  bash "$ROOT/scripts/cluster_stop.sh" --config "$RUNTIME_ASSETS/rendered/cluster.conf" >/dev/null 2>&1 || true
  die "pcio gateway did not become healthy on :$PORT"
fi

api_check_args=(--base-url "http://127.0.0.1:$PORT" --api-key "$API_KEY" --model "$SERVED_MODEL_NAME")
if [ -n "$GLP_MODEL_NAME" ]; then
  api_check_args+=(--glp-model "$GLP_MODEL_NAME")
fi
if ! python3 "$ROOT/api_check.py" "${api_check_args[@]}"; then
  kill "$gw_pid" 2>/dev/null || true
  rm -f "$RUNTIME_ASSETS/run/gateway.pid"
  bash "$ROOT/scripts/cluster_stop.sh" --config "$RUNTIME_ASSETS/rendered/cluster.conf" >/dev/null 2>&1 || true
  die "pcio API smoke check failed; rolled back pcio only"
fi
echo "pcio ready on $PORT (served_model_name=$SERVED_MODEL_NAME${GLP_MODEL_NAME:+, glp_model_name=$GLP_MODEL_NAME}, max_request=$MAX_REQUEST, max_token=$MAX_TOKEN)"
