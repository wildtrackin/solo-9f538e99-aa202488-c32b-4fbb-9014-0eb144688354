#!/usr/bin/env bash
# Full local acceptance for the wafer sign-off service.
# Builds the native server, runs the golden API checks, restarts the container
# process to prove state persistence, and stores evidence under /workspace/evidence
# (and $SOLO_CHECK_OUTPUT_DIR when provided).
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

OUT="${CHECK_OUTPUT_DIR:-${SOLO_CHECK_OUTPUT_DIR:-$ROOT/evidence/check-output}}"
EVID="$ROOT/evidence/selfcheck"
mkdir -p "$OUT" "$EVID"
PORT="${SELFCHECK_PORT:-18091}"
BASE="http://127.0.0.1:${PORT}"
DATA="$(mktemp -d /tmp/solo-check.XXXXXXXX)"
SRV_LOG="$OUT/server.log"
VERIFY_LOG="$OUT/verify.log"
PERSIST_LOG="$OUT/persist.log"
REPORT="$OUT/verify-report.json"

echo "== build =="
make clean >/dev/null 2>&1
if ! make 2>&1 | tee "$OUT/build.log"; then
  echo "BUILD FAILED"; exit 1
fi

start_server() {
  WAFER_TIMING=1 "$ROOT/wafer-server" --port "$PORT" --web "$ROOT/web" --data "$DATA" \
      > "$SRV_LOG" 2>&1 &
  SRV=$!
  for i in $(seq 1 60); do
    if curl -fsS -m 2 "$BASE/api/health" >/dev/null 2>&1; then
      echo "server $SRV is healthy after ${i} polls"
      return 0
    fi
    if ! kill -0 "$SRV" 2>/dev/null; then
      echo "server exited early; log:"; cat "$SRV_LOG"; return 1
    fi
    sleep 0.5
  done
  echo "server did not become healthy"; cat "$SRV_LOG"; return 1
}

stop_server() {
  [ -n "${SRV:-}" ] && kill "$SRV" 2>/dev/null
  for i in $(seq 1 20); do kill -0 "${SRV:-0}" 2>/dev/null || break; sleep 0.25; done
  [ -n "${SRV:-}" ] && kill -9 "$SRV" 2>/dev/null || true
}

RC=0
echo "== start server (fresh data: $DATA) =="
start_server || exit 2

echo "== golden API verification =="
python3 -I "$ROOT/scripts/verify_api.py" "$BASE" --pid "$SRV" --report "$REPORT" 2>&1 | tee "$VERIFY_LOG"
RC=${PIPESTATUS[0]}

echo "== restart server with same data dir (persistence) =="
stop_server
sleep 1
start_server || { echo "restart failed"; RC=3; }
if [ "$RC" -ne 3 ]; then
  python3 -I "$ROOT/scripts/verify_persist.py" "$BASE" 2>&1 | tee "$PERSIST_LOG"
  PRC=${PIPESTATUS[0]}
  [ "$PRC" -ne 0 ] && RC=4
fi

stop_server

echo "== collect evidence =="
cp -f "$SRV_LOG" "$EVID/server.log" 2>/dev/null || true
cp -f "$VERIFY_LOG" "$EVID/verify.log" 2>/dev/null || true
cp -f "$PERSIST_LOG" "$EVID/persist.log" 2>/dev/null || true
cp -f "$REPORT" "$EVID/verify-report.json" 2>/dev/null || true
{
  echo "wafer sign-off self-check $(date -Is)"
  echo "root=$ROOT port=$PORT data=$DATA"
  echo "verify_rc=$RC"
  if [ -f "$REPORT" ]; then python3 -I -c "import json;d=json.load(open('$REPORT'));print('checks %d/%d all_pass=%s'%(d['passed'],d['total'],d['all_pass']))"; fi
  echo "--- server timing ---"; grep -E 'ready in|listening' "$SRV_LOG" || true
} | tee "$EVID/SUMMARY.txt" "$OUT/selfcheck-summary.txt"

rm -rf "$DATA"
if [ "$RC" -eq 0 ]; then echo "SELFCHECK OK"; else echo "SELFCHECK FAILED rc=$RC"; fi
exit "$RC"
