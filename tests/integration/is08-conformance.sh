#!/usr/bin/env bash
# Runs the AMWA NMOS test suite IS-08-01 (Channel Mapping API) against the
# node, with two outputs on the mock card (SPECIFICATION.md §3.4.1). Needs
# docker; the test container uses the host network to reach the node.
#
# Usage: tests/integration/is08-conformance.sh [path-to-mxl-decklink]
# NMOS_TESTING_IMAGE overrides the image (default amwa/nmos-testing:latest).
set -u -o pipefail

BIN="${1:-build/mxl-decklink}"
WEB_PORT="${WEB_PORT_OVERRIDE:-19088}"
NMOS_PORT="${NMOS_PORT_OVERRIDE:-13218}"
IMAGE="${NMOS_TESTING_IMAGE:-amwa/nmos-testing:latest}"

PID=""
DOMAIN=""
CONFIG=""
LOG=""
RESULT=""

say() { echo "[is08-conformance] $*"; }

fail() {
    echo "[is08-conformance] FAIL: $*" >&2
    if [[ -n "$LOG" && -f "$LOG" ]]; then
        tail -n 30 "$LOG" >&2 || true
    fi
    exit 1
}

cleanup() {
    if [[ -n "$PID" ]] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true
        wait "$PID" 2>/dev/null || true
    fi
    [[ -n "$DOMAIN" ]] && rm -rf "$DOMAIN"
    [[ -n "$CONFIG" ]] && rm -rf "$CONFIG"
    [[ -n "$LOG" ]] && rm -f "$LOG"
    [[ -n "$RESULT" ]] && rm -f "$RESULT"
}
trap cleanup EXIT

for tool in curl python3 docker; do
    command -v "$tool" >/dev/null || { echo "[is08-conformance] missing tool: $tool" >&2; exit 2; }
done
[[ -x "$BIN" ]] || { echo "[is08-conformance] binary not found: $BIN" >&2; exit 2; }

HOST=$(hostname -I 2>/dev/null | awk '{print $1}')
[[ -n "$HOST" ]] || HOST=$(ip -4 -o addr show scope global 2>/dev/null | awk '{print $4}' | cut -d/ -f1 | head -n1)
[[ -n "$HOST" ]] || fail "no non-loopback IPv4 address"

DOMAIN=$(mktemp -d /dev/shm/mxl-is08.XXXXXX)
CONFIG=$(mktemp -d /tmp/is08-config.XXXXXX)
LOG=$(mktemp /tmp/is08.XXXXXX.log)
RESULT=$(mktemp /tmp/is08-result.XXXXXX.json)
IDENTITY=0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
NIL=00000000-0000-0000-0000-000000000000

env -i \
    PATH="$PATH" \
    LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
    MXL_DECKLINK_BACKEND=mock \
    MXL_DECKLINK_CARD_ID=0xa1b2c3d4 \
    MXL_DOMAIN_PATH="$DOMAIN" \
    MXL_DOMAIN_SCAN_PATH=/dev/shm \
    CONFIG_DIR="$CONFIG" \
    WEB_PORT="$WEB_PORT" \
    NMOS_ENABLE=true \
    NMOS_PORT="$NMOS_PORT" \
    NMOS_HOST_ADDRESS="$HOST" \
    LOG_LEVEL=info \
    CH0_DIRECTION=input \
    CH0_SUBDEVICE_INDEX=0 \
    CH0_VIDEO_MODE=HD720p50 \
    CH0_AUDIO_CHANNEL_COUNT=16 \
    CH0_MXL_VIDEO_FLOW_ID=5fbec3b1-1b0f-417d-9059-8b94a47197ed \
    CH0_AF0_FLOW_ID=b3bb5be7-9fe9-4324-a5bb-4c70e1084449 \
    CH0_AF0_CHANNEL_COUNT=16 \
    CH0_AF0_MAP=$IDENTITY \
    CH1_DIRECTION=output \
    CH1_SUBDEVICE_INDEX=1 \
    CH1_VIDEO_MODE=HD720p50 \
    CH1_AUDIO_CHANNEL_COUNT=16 \
    CH1_MXL_VIDEO_FLOW_ID=5fbec3b1-1b0f-417d-9059-8b94a47197ed \
    CH1_AF0_FLOW_ID=b3bb5be7-9fe9-4324-a5bb-4c70e1084449 \
    CH1_AF0_CHANNEL_COUNT=16 \
    CH1_AF0_MAP=$IDENTITY \
    CH2_DIRECTION=output \
    CH2_SUBDEVICE_INDEX=2 \
    CH2_VIDEO_MODE=HD720p50 \
    CH2_AUDIO_CHANNEL_COUNT=2 \
    CH2_MXL_VIDEO_FLOW_ID=$NIL \
    CH2_AF0_FLOW_ID=$NIL \
    CH2_AF0_CHANNEL_COUNT=2 \
    CH2_AF0_MAP=0,1 \
    "$BIN" >>"$LOG" 2>&1 &
PID=$!

deadline=$(( $(date +%s) + 20 ))
until curl -sf --max-time 2 "http://${HOST}:${NMOS_PORT}/x-nmos/channelmapping/v1.0/io" >/dev/null; do
    kill -0 "$PID" 2>/dev/null || fail "process exited before the Channel Mapping API was ready"
    (( $(date +%s) < deadline )) || fail "Channel Mapping API did not answer on ${HOST}:${NMOS_PORT}"
    sleep 0.3
done

say "running IS-08-01 ($IMAGE) against ${HOST}:${NMOS_PORT}"
docker run --rm --network host --entrypoint sh "$IMAGE" -c \
    "python3 nmos-test.py suite IS-08-01 --host $HOST --port $NMOS_PORT --version v1.0 --selector null --selection all --output /tmp/r.json >/dev/null 2>&1; cat /tmp/r.json" \
    >"$RESULT" || fail "nmos-testing did not run"

python3 - "$RESULT" <<'PY' || fail "IS-08-01 has failures"
import json, sys
results = json.load(open(sys.argv[1]))["results"]
bad = [r for r in results if r["state"] in ("Fail", "Warning")]
counts = {}
for r in results:
    counts[r["state"]] = counts.get(r["state"], 0) + 1
print(counts)
for r in results:
    if r["state"] not in ("Pass", "Not Applicable", "Test Disabled"):
        print(f"  {r['name']}: {r['state']} {r.get('detail') or ''}")
sys.exit(1 if bad else 0)
PY
say "passed"
