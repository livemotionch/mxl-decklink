#!/usr/bin/env bash
# Fill+key smoke test (SPECIFICATION.md §3.3): the full binary with the mock
# DeckLink backend, sub-device 1 sending a key (MOCK_KEY_SUBDEVICES), against a
# real MXL domain in tmpfs. Checks the configuration errors, the video/v210a
# flow and its key plane, the key status and metrics, a lost key, and turning
# a plain input into fill+key with PUT /api/config.
#
# Usage: tests/integration/fillkey-smoke.sh [path-to-mxl-decklink]
set -u -o pipefail

BIN="${1:-build/mxl-decklink}"
WEB_PORT="${WEB_PORT_OVERRIDE:-19081}"
VIDEO_ID=5fbec3b1-1b0f-417d-9059-8b94a47197ed
AUDIO_ID=b3bb5be7-9fe9-4324-a5bb-4c70e1084449

FAILURES=0
PID=""
DOMAIN=""
CONFDIR=""
LOG="/tmp/mxl-fillkey-smoke-$$.log"

say() { echo "[fillkey-smoke] $*"; }

fail() {
    echo "[fillkey-smoke] FAIL: $*" >&2
    FAILURES=$((FAILURES + 1))
}

stop_bin() {
    if [[ -n "$PID" ]] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null
        wait "$PID" 2>/dev/null || true
    fi
    PID=""
}

cleanup() {
    if [[ -n "$PID" ]] && kill -0 "$PID" 2>/dev/null; then
        kill -9 "$PID" 2>/dev/null || true
    fi
    [[ -n "$DOMAIN" ]] && rm -rf "$DOMAIN"
    [[ -n "$CONFDIR" ]] && rm -rf "$CONFDIR"
    rm -f "$LOG"
}
trap cleanup EXIT

command -v curl >/dev/null || { echo "[fillkey-smoke] missing tool: curl" >&2; exit 2; }
command -v python3 >/dev/null || { echo "[fillkey-smoke] missing tool: python3" >&2; exit 2; }
[[ -x "$BIN" ]] || { echo "[fillkey-smoke] binary not found: $BIN" >&2; exit 2; }

base_env() {
    # HD720p50 keeps the rings small enough for a 64 MiB /dev/shm. exec, so
    # that `base_env … &` gives the binary's PID in $!.
    exec env -i \
        PATH="$PATH" \
        LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
        MXL_DECKLINK_BACKEND=mock \
        MXL_DECKLINK_CARD_ID=0xa1b2c3d4 \
        MXL_DOMAIN_PATH="${DOMAIN:-/nonexistent}" \
        WEB_PORT="$WEB_PORT" \
        LOG_LEVEL=info \
        MOCK_KEY_SUBDEVICES=1 \
        CONFIG_DIR="${CONFDIR:-/nonexistent-config}" \
        "$@"
}

channel_env=(
    CH0_DIRECTION=input
    CH0_SUBDEVICE_INDEX=0
    CH0_VIDEO_MODE=HD720p50
    CH0_AUDIO_CHANNEL_COUNT=2
    CH0_MXL_VIDEO_FLOW_ID=$VIDEO_ID
    CH0_AF0_FLOW_ID=$AUDIO_ID
    CH0_AF0_CHANNEL_COUNT=2
    CH0_AF0_MAP=0,1
    CH0_LABEL=cg
)

http_code() {
    curl -s -o /dev/null -w '%{http_code}' --max-time 3 "http://127.0.0.1:$WEB_PORT$1" 2>/dev/null
}

wait_for_readyz() {
    local deadline=$(( $(date +%s) + $1 ))
    while (( $(date +%s) < deadline )); do
        [[ "$(http_code /readyz)" == "200" ]] && return 0
        sleep 0.5
    done
    return 1
}

statusz_field() {
    curl -s --max-time 3 "http://127.0.0.1:$WEB_PORT/statusz" |
        python3 -c "
import json, sys
ch = [c for c in json.load(sys.stdin)['channels'] if c['label'] == 'cg'][0]
print(ch.get('$1'))
"
}

# Checks the newest committed grain of the video flow in the domain: a
# v210a grain of 1280x720, its key plane, and the fill where the key is
# transparent. $1: "pattern" (the mock key) or "transparent" (no key); $2:
# the flow id (default the configured one).
check_grain() {
    python3 - "$DOMAIN" "${2:-$VIDEO_ID}" "$1" <<'EOF'
import glob, json, os, struct, sys

domain, flow, expect = sys.argv[1], sys.argv[2], sys.argv[3]
fdir = os.path.join(domain, flow + ".mxl-flow")
media = json.load(open(os.path.join(fdir, "flow_def.json")))["media_type"]
if media != "video/v210a":
    sys.exit(f"media_type {media}")

# MXL grain file: 8 KiB header (mxlGrainInfo: version, size, index u64,
# flags u32, grainSize u32, ...), then the payload.
best = None
for path in glob.glob(os.path.join(fdir, "grains", "data.*")):
    with open(path, "rb") as f:
        head = f.read(24)
        _, _, index, flags, size = struct.unpack("<IIQII", head)
        if flags != 0 or size == 0:
            continue
        if best is None or index > best[0]:
            f.seek(8192)
            best = (index, f.read(size))
if best is None:
    sys.exit("no committed grain")

w, h = 1280, 720
fill_row = (w + 47) // 48 * 128
key_row = (w + 2) // 3 * 4
data = best[1]
if len(data) != (fill_row + key_row) * h:
    sys.exit(f"grain size {len(data)}, want {(fill_row + key_row) * h}")

def samples(row, n):
    out = []
    for i in range(0, len(row), 4):
        word = struct.unpack_from("<I", row, i)[0]
        out += [word & 0x3FF, (word >> 10) & 0x3FF, (word >> 20) & 0x3FF]
    return out[:n]

counts = {}
not_black = 0
for y in range(h):
    keys = samples(data[fill_row * h + key_row * y:fill_row * h + key_row * (y + 1)], w)
    comps = samples(data[fill_row * y:fill_row * (y + 1)], 2 * w)
    for x, k in enumerate(keys):
        counts[k] = counts.get(k, 0) + 1
        if k == 64 and (comps[2 * x + 1] != 64 or comps[2 * x] != 512):
            not_black += 1

if expect == "pattern":
    # The mock key: a 320x180 box at 940, 90 rows at 502, 64 elsewhere.
    want = {940: 320 * 180, 502: 1280 * 90, 64: w * h - 320 * 180 - 1280 * 90}
    if counts != want:
        sys.exit(f"key plane {counts}, want {want}")
    if not_black:
        sys.exit(f"{not_black} transparent pixels are not black (premultiplied fill)")
else:
    if counts != {64: w * h}:
        sys.exit(f"key plane {counts}, want all 64")
print(f"grain {best[0]}: key plane {sorted(counts.items())}")
EOF
}

# ---------------------------------------------------------------------------
say "test 1: configuration errors exit 78"
(base_env "${channel_env[@]}" CH0_PIXEL_FORMAT=10BitYUVA "$BIN" >"$LOG" 2>&1)
rc=$?
[[ $rc == 78 ]] || fail "10BitYUVA without a key sub-device: exit $rc, want 78"
grep -q "10BitYUVA on an input needs CH0_KEY_SUBDEVICE_INDEX" "$LOG" || fail "10BitYUVA error message missing"
(base_env "${channel_env[@]}" CH0_KEY_SUBDEVICE_INDEX=0 "$BIN" >"$LOG" 2>&1)
rc=$?
[[ $rc == 78 ]] || fail "key on the own sub-device: exit $rc, want 78"
(base_env CH0_DIRECTION=output CH0_SUBDEVICE_INDEX=0 CH0_VIDEO_MODE=HD720p50 CH0_AUDIO_ENABLE=false \
    CH0_MXL_VIDEO_FLOW_ID=00000000-0000-0000-0000-000000000000 CH0_KEY_SUBDEVICE_INDEX=1 "$BIN" >"$LOG" 2>&1)
rc=$?
[[ $rc == 78 ]] || fail "key sub-device on an output: exit $rc, want 78"

# ---------------------------------------------------------------------------
say "test 2: fill+key input writes one v210a flow with the key plane"
DOMAIN=$(mktemp -d /dev/shm/mxl-fillkey.XXXXXX)
base_env "${channel_env[@]}" CH0_KEY_SUBDEVICE_INDEX=1 CH0_KEY_PREMULTIPLIED=true "$BIN" >"$LOG" 2>&1 &
PID=$!
if ! wait_for_readyz 30; then
    fail "/readyz did not reach 200"
    sed -n '1,40p' "$LOG" >&2
fi
sleep 2
[[ "$(statusz_field state)" == "healthy" ]] || fail "state: $(statusz_field state)"
[[ "$(statusz_field key_signal_locked)" == "True" ]] || fail "key_signal_locked: $(statusz_field key_signal_locked)"
[[ "$(statusz_field key_subdevice_index)" == "1" ]] || fail "key_subdevice_index: $(statusz_field key_subdevice_index)"
missing1=$(statusz_field key_missing)
grains1=$(statusz_field grains_committed)
sleep 2
missing2=$(statusz_field key_missing)
grains2=$(statusz_field grains_committed)
delta=$((grains2 - grains1))
(( delta >= 60 && delta <= 140 )) || fail "grain rate implausible for 50 fps: $delta grains in 2 s"
# Every fill finds its key. The mock renders in software and skips a frame
# when a callback runs late (log mock_capture_frame_skipped, a loaded machine):
# a skipped key frame is a fill without key, so allow a few.
(( (missing2 - missing1) * 10 <= delta )) || fail "fills without key in the steady state: $missing1 -> $missing2 ($delta grains)"
say "grains $grains1 -> $grains2, fills without key $missing1 -> $missing2"
out=$(check_grain pattern) && say "$out" || fail "key plane: $out"
[[ -d "$DOMAIN/$AUDIO_ID.mxl-flow" ]] || fail "the fill's audio flow is missing"
metrics=$(curl -s --max-time 3 "http://127.0.0.1:$WEB_PORT/metrics")
echo "$metrics" | grep -q 'mxl_decklink_key_signal_lock{.*channel_label="cg".*} 1' || fail "mxl_decklink_key_signal_lock is not 1"
echo "$metrics" | grep -q 'mxl_decklink_key_missing_total{.*channel_label="cg".*}' || fail "mxl_decklink_key_missing_total missing"
api=$(curl -s --max-time 3 "http://127.0.0.1:$WEB_PORT/api/status")
echo "$api" | python3 -c "
import json, sys
c = json.load(sys.stdin)['channels'][0]
assert c['key_subdevice_index'] == 1 and c['key_signal_locked'] is True and c['key_premultiplied'] is True, c
" || fail "/api/status key fields"
grep -q '"event":"key_capture_started"' "$LOG" || fail "no key_capture_started log"
stop_bin
rm -rf "$DOMAIN"

# ---------------------------------------------------------------------------
say "test 3: the key loses its signal: transparent key, counted, key unlocked"
DOMAIN=$(mktemp -d /dev/shm/mxl-fillkey.XXXXXX)
base_env "${channel_env[@]}" CH0_KEY_SUBDEVICE_INDEX=1 \
    MOCK_KEY_LOSS_AFTER_FRAMES=25 MOCK_KEY_LOSS_DURATION_FRAMES=1000000 "$BIN" >"$LOG" 2>&1 &
PID=$!
wait_for_readyz 30 || fail "/readyz did not reach 200"
sleep 3
[[ "$(statusz_field state)" == "healthy" ]] || fail "state with the key lost: $(statusz_field state)"
[[ "$(statusz_field signal_locked)" == "True" ]] || fail "the fill lost its lock"
[[ "$(statusz_field key_signal_locked)" == "False" ]] || fail "key_signal_locked: $(statusz_field key_signal_locked)"
missing=$(statusz_field key_missing)
(( missing >= 50 )) || fail "key_missing: $missing, want >= 50"
out=$(check_grain transparent) && say "$out" || fail "key plane without key: $out"
curl -s --max-time 3 "http://127.0.0.1:$WEB_PORT/metrics" | grep -q 'mxl_decklink_key_signal_lock{.*channel_label="cg".*} 0' ||
    fail "mxl_decklink_key_signal_lock is not 0"
stop_bin
rm -rf "$DOMAIN"

# ---------------------------------------------------------------------------
say "test 4: PUT /api/config turns a plain input into fill+key"
DOMAIN=$(mktemp -d /dev/shm/mxl-fillkey.XXXXXX)
CONFDIR=$(mktemp -d /tmp/mxl-fillkey-conf.XXXXXX)
cat >"$CONFDIR/config.json" <<EOF
{"CH0_DIRECTION":"input","CH0_SUBDEVICE_INDEX":"0","CH0_VIDEO_MODE":"HD720p50",
 "CH0_AUDIO_ENABLE":"false","CH0_MXL_VIDEO_FLOW_ID":"$VIDEO_ID","CH0_LABEL":"cg"}
EOF
base_env MXL_CONFIG_FILE="$CONFDIR/config.json" "$BIN" >"$LOG" 2>&1 &
PID=$!
wait_for_readyz 30 || fail "/readyz did not reach 200"
[[ "$(statusz_field key_subdevice_index)" == "None" ]] || fail "plain input shows a key sub-device"
code=$(curl -s -o /dev/null -w '%{http_code}' --max-time 5 -X PUT "http://127.0.0.1:$WEB_PORT/api/config" \
    -d '{"set":{"CH0_PIXEL_FORMAT":"10BitYUVA"}}')
[[ "$code" == "422" ]] || fail "10BitYUVA without a key over the API: HTTP $code, want 422"
code=$(curl -s -o /dev/null -w '%{http_code}' --max-time 5 -X PUT "http://127.0.0.1:$WEB_PORT/api/config" \
    -d '{"set":{"CH0_KEY_SUBDEVICE_INDEX":"1","CH0_KEY_PREMULTIPLIED":"true"}}')
[[ "$code" == "200" ]] || fail "PUT fill+key: HTTP $code"
# The flow is re-created as v210a (another writer, same id): wait for its grains.
deadline=$(( $(date +%s) + 15 ))
until [[ "$(statusz_field key_signal_locked)" == "True" ]] && check_grain pattern >/dev/null 2>&1; do
    (( $(date +%s) < deadline )) || break
    sleep 0.5
done
out=$(check_grain pattern) && say "after PUT: $out" || fail "after PUT: $out"
# Unset gives the plain v210 input back.
code=$(curl -s -o /dev/null -w '%{http_code}' --max-time 5 -X PUT "http://127.0.0.1:$WEB_PORT/api/config" \
    -d '{"unset":["CH0_KEY_SUBDEVICE_INDEX"]}')
[[ "$code" == "200" ]] || fail "PUT unset key: HTTP $code"
sleep 2
[[ "$(statusz_field key_subdevice_index)" == "None" ]] || fail "key still set after unset"
stop_bin
rm -rf "$DOMAIN" "$CONFDIR"
CONFDIR=""

# ---------------------------------------------------------------------------
say "test 5: auto mode: the key follows the fill's format change"
DOMAIN=$(mktemp -d /dev/shm/mxl-fillkey.XXXXXX)
# Short domain history keeps the HD1080p50 auto-start ring inside a 64 MiB /dev/shm.
printf '{"urn:x-mxl:option:history_duration/v1.0": 100000000}' > "$DOMAIN/options.json"
auto_env=("${channel_env[@]/CH0_VIDEO_MODE=HD720p50/CH0_VIDEO_MODE=auto}")
base_env "${auto_env[@]}" CH0_KEY_SUBDEVICE_INDEX=1 \
    MOCK_FORMAT_CHANGE_AFTER_FRAMES=100 MOCK_FORMAT_CHANGE_MODE=HD720p50 "$BIN" >"$LOG" 2>&1 &
PID=$!
wait_for_readyz 30 || fail "/readyz did not reach 200"
new_flow=""
deadline=$(( $(date +%s) + 20 ))
while (( $(date +%s) < deadline )); do
    flow=$(statusz_field active_video_flow_id 2>/dev/null) || flow=""
    if [[ -n "$flow" && "$flow" != "$VIDEO_ID" ]]; then
        new_flow="$flow"
        break
    fi
    sleep 0.5
done
if [[ -z "$new_flow" ]]; then
    fail "video flow was not replaced after the format change"
else
    sleep 2
    [[ "$(statusz_field key_signal_locked)" == "True" ]] || fail "key not locked after the format change"
    out=$(check_grain pattern "$new_flow") && say "after the format change: $out" || fail "after the format change: $out"
fi
stop_bin

if (( FAILURES > 0 )); then
    say "$FAILURES failure(s)"
    exit 1
fi
say "all fill+key smoke tests passed"
