#!/usr/bin/env bash
# GPU_FLOWS smoke test (SPECIFICATION.md §3.12): the mock card with GPU copies
# of its inputs' video flows.
#
# Without a GPU (CI): GPU_FLOWS is validated, GPU_FLOWS=auto runs the inputs
# as with off and reports the copy unavailable (or idle when libmxl-gpu and a
# GPU are there), outputs have no copy.
# With MXL_GPU_TEST=<path to mxl-gpu-test> (livemotionch/mxl-gpu 0.3) and a
# GPU: a GPU reader at read offset 1 gets every grain from the copy, byte for
# byte the host grain, and nothing is uploaded without a reader.
#
# Usage: tests/integration/gpu-smoke.sh [path-to-mxl-decklink]
set -u -o pipefail

BIN="${1:-build/mxl-decklink}"
WEB_PORT="${WEB_PORT_OVERRIDE:-19090}"
MXL_GPU_TEST="${MXL_GPU_TEST:-}"

FAILURES=0
PID=""
DOMAIN=""
LOG="/tmp/mxl-gpu-smoke-$$.log"

say() { echo "[gpu-smoke] $*"; }
fail() {
    echo "[gpu-smoke] FAIL: $*" >&2
    FAILURES=$((FAILURES + 1))
}
cleanup() {
    if [[ -n "$PID" ]] && kill -0 "$PID" 2>/dev/null; then
        kill -9 "$PID" 2>/dev/null || true
    fi
    [[ -n "$DOMAIN" ]] && rm -rf "$DOMAIN"
    rm -f "$LOG"
}
trap cleanup EXIT

command -v curl >/dev/null && command -v python3 >/dev/null || { echo "[gpu-smoke] needs curl and python3" >&2; exit 2; }
[[ -x "$BIN" ]] || { echo "[gpu-smoke] binary not found: $BIN" >&2; exit 2; }

VIDEO_FLOW=6a0d5c1e-3b2f-4e7a-9c8d-1f2e3d4c5b6a

run_env() {
    exec env -i \
        PATH="$PATH" \
        LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
        MXL_DECKLINK_BACKEND=mock \
        MXL_DECKLINK_CARD_ID=0xa1b2c3d4 \
        MXL_DOMAIN_PATH="$DOMAIN" \
        WEB_PORT="$WEB_PORT" \
        LOG_LEVEL=info \
        CH0_DIRECTION=input \
        CH0_SUBDEVICE_INDEX=0 \
        CH0_VIDEO_MODE=HD720p50 \
        CH0_AUDIO_ENABLE=false \
        CH0_MXL_VIDEO_FLOW_ID=$VIDEO_FLOW \
        CH0_LABEL=gpu-in \
        CH1_DIRECTION=output \
        CH1_SUBDEVICE_INDEX=1 \
        CH1_VIDEO_MODE=HD720p50 \
        CH1_AUDIO_ENABLE=false \
        CH1_MXL_VIDEO_FLOW_ID=$VIDEO_FLOW \
        CH1_LABEL=gpu-out \
        "$@"
}

wait_ready() {
    local deadline=$(( $(date +%s) + $1 ))
    while (( $(date +%s) < deadline )); do
        [[ "$(curl -s -o /dev/null -w '%{http_code}' --max-time 2 "http://127.0.0.1:$WEB_PORT/readyz")" == "200" ]] && return 0
        sleep 0.5
    done
    return 1
}

# gpu_copy of a channel from /statusz ("null" when it has none).
gpu_copy() {
    curl -s --max-time 3 "http://127.0.0.1:$WEB_PORT/statusz" | python3 -c "
import json, sys
ch = [c for c in json.load(sys.stdin)['channels'] if c['label'] == '$1'][0]
g = ch.get('gpu_copy')
print('null' if g is None else (g['$2'] if '$2' else json.dumps(g)))
"
}

# ---------------------------------------------------------------------------
say "test 1: GPU_FLOWS is validated (exit 78)"
DOMAIN=$(mktemp -d /dev/shm/mxl-gpu-smoke.XXXXXX)
(run_env GPU_FLOWS=nvidia "$BIN") >/dev/null 2>&1
rc=$?
[[ $rc == 78 ]] || fail "GPU_FLOWS=nvidia: expected exit 78, got $rc"

# ---------------------------------------------------------------------------
say "test 2: GPU_FLOWS=auto, the input runs, its copy is reported"
(run_env GPU_FLOWS=auto "$BIN") >"$LOG" 2>&1 &
PID=$!
if ! wait_ready 20; then
    fail "/readyz did not reach 200"
    sed -n '1,40p' "$LOG" >&2
else
    sleep 2
    state=$(gpu_copy gpu-in state)
    case "$state" in
        unavailable | idle | active | waiting) say "input gpu_copy.state = $state ($(gpu_copy gpu-in reason))" ;;
        *) fail "input gpu_copy.state = $state" ;;
    esac
    [[ "$(gpu_copy gpu-out state)" == "null" ]] || fail "an output reports a GPU copy"
    committed=$(curl -s --max-time 3 "http://127.0.0.1:$WEB_PORT/statusz" |
        python3 -c "import json,sys; print([c for c in json.load(sys.stdin)['channels'] if c['label']=='gpu-in'][0]['grains_committed'])")
    (( committed > 50 )) || fail "input committed $committed grains in 2 s"
    api=$(curl -s --max-time 3 "http://127.0.0.1:$WEB_PORT/api/status" |
        python3 -c "import json,sys; c={x['label']:x for x in json.load(sys.stdin)['channels']}; print(c['gpu-in']['gpu_copy'] is not None, c['gpu-out']['gpu_copy'] is None)")
    [[ "$api" == "True True" ]] || fail "/api/status gpu_copy: $api"

    if [[ -n "$MXL_GPU_TEST" && "$state" == "idle" ]]; then
        say "test 3: a GPU reader at offset 1 reads every grain from the copy, the host grain's bytes"
        sleep 1
        uploads0=$(gpu_copy gpu-in uploads)
        sleep 1
        [[ "$(gpu_copy gpu-in uploads)" == "$uploads0" ]] || fail "uploads without a reader"
        out=$("$MXL_GPU_TEST" gpu-reader --domain "$DOMAIN" --flow $VIDEO_FLOW --offset 1 --verify host --fallback off 2>&1 & rp=$!; sleep 6; kill -INT $rp; wait $rp 2>/dev/null)
        last=$(echo "$out" | grep '"dev_ok"' | tail -2 | head -1)
        say "reader: $last"
        echo "$last" | python3 -c "
import json, sys
s = sys.stdin.read().strip()
d = json.loads(s[s.index('{'):]) if '{' in s else {}
sys.exit(0 if d.get('dev_ok', 0) >= 45 and d.get('missed', 1) == 0 and d.get('host_diff', 1) == 0 else 1)
" || fail "GPU reader: $last"
        sleep 1
        [[ "$(gpu_copy gpu-in readers)" == "False" ]] || fail "readers still reported after the reader left"
    fi
fi
kill -TERM "$PID" 2>/dev/null
wait "$PID" 2>/dev/null || true
PID=""

if (( FAILURES > 0 )); then
    echo "[gpu-smoke] $FAILURES failure(s)" >&2
    exit 1
fi
say "all GPU_FLOWS checks passed"
