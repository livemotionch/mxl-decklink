#!/usr/bin/env bash
# Output audio from several flows (SPECIFICATION.md §3.4.1, the stack's output
# audio contract v1), end to end with the mock card:
#   - IS-04: OUTPUT_AUDIO_FLOWS (8) audio receivers on the output, the first
#     unchanged, the others "<output> Audio n" tagged urn:x-livemotion:audio-flow;
#   - IS-08: /io (one input per receiver, one output per output channel), the
#     default map (identity from input 1), an activation over two inputs;
#   - media: two inputs write markers (MOCK_AUDIO_PATTERN=index: sub-device,
#     channel and sample index in every sample); the output plays the mapped
#     channels, both flows at the same sample index, unrouted ones silent;
#   - receiver 2 connects over IS-05 with no CHx_AF1_* at start, and neither it
#     nor the IS-08 activation restarts the output;
#   - the map and the route survive a restart.
#
# Usage: tests/integration/output-audio-smoke.sh [path-to-mxl-decklink]
set -u -o pipefail

BIN="${1:-build/mxl-decklink}"
WEB_PORT="${WEB_PORT_OVERRIDE:-19086}"
NMOS_PORT="${NMOS_PORT_OVERRIDE:-13216}"

PID=""
DOMAIN=""
CONFIG=""
LOG=""
AUDIO=""

say() { echo "[output-audio-smoke] $*"; }

fail() {
    echo "[output-audio-smoke] FAIL: $*" >&2
    if [[ -n "$LOG" && -f "$LOG" ]]; then
        echo "[output-audio-smoke] --- log ---" >&2
        tail -n 40 "$LOG" >&2 || true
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
    [[ -n "$AUDIO" ]] && rm -f "$AUDIO" "$AUDIO.tmp"
}
trap cleanup EXIT

command -v curl >/dev/null || { echo "[output-audio-smoke] missing tool: curl" >&2; exit 2; }
command -v python3 >/dev/null || { echo "[output-audio-smoke] missing tool: python3" >&2; exit 2; }
[[ -x "$BIN" ]] || { echo "[output-audio-smoke] binary not found: $BIN" >&2; exit 2; }

DOMAIN=$(mktemp -d /dev/shm/mxl-oa-smoke.XXXXXX)
CONFIG=$(mktemp -d /tmp/oa-smoke-config.XXXXXX)
LOG=$(mktemp /tmp/oa-smoke.XXXXXX.log)
AUDIO=$(mktemp /tmp/oa-smoke-audio.XXXXXX)
rm -f "$AUDIO"

VIDEO0=5fbec3b1-1b0f-417d-9059-8b94a47197ed
AUDIO0=b3bb5be7-9fe9-4324-a5bb-4c70e1084449
VIDEO1=6a7b8c9d-0e1f-4a2b-8c3d-4e5f6a7b8c9d
AUDIO1=c4cc6cf8-0af0-4435-b6cc-5d81f2195550
IDENTITY=0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15

start_node() {
env -i \
    PATH="$PATH" \
    LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
    MXL_DECKLINK_BACKEND=mock \
    MXL_DECKLINK_CARD_ID=0xa1b2c3d4 \
    MXL_DOMAIN_PATH="$DOMAIN" \
    MXL_DOMAIN_SCAN_PATH=/dev/shm \
    MXL_TIMESTAMP_SOURCE=host \
    CONFIG_DIR="$CONFIG" \
    WEB_PORT="$WEB_PORT" \
    NMOS_ENABLE=true \
    NMOS_PORT="$NMOS_PORT" \
    LOG_LEVEL=info \
    MOCK_AUDIO_PATTERN=index \
    MOCK_PLAYBACK_AUDIO_FILE="$AUDIO" \
    CH0_DIRECTION=input \
    CH0_SUBDEVICE_INDEX=0 \
    CH0_VIDEO_MODE=HD720p50 \
    CH0_AUDIO_CHANNEL_COUNT=16 \
    CH0_MXL_VIDEO_FLOW_ID=$VIDEO0 \
    CH0_AF0_FLOW_ID=$AUDIO0 \
    CH0_AF0_CHANNEL_COUNT=16 \
    CH0_AF0_MAP=$IDENTITY \
    CH0_LABEL=oa-in-a \
    CH1_DIRECTION=input \
    CH1_SUBDEVICE_INDEX=1 \
    CH1_VIDEO_MODE=HD720p50 \
    CH1_AUDIO_CHANNEL_COUNT=16 \
    CH1_MXL_VIDEO_FLOW_ID=$VIDEO1 \
    CH1_AF0_FLOW_ID=$AUDIO1 \
    CH1_AF0_CHANNEL_COUNT=16 \
    CH1_AF0_MAP=$IDENTITY \
    CH1_LABEL=oa-in-b \
    CH2_DIRECTION=output \
    CH2_SUBDEVICE_INDEX=2 \
    CH2_VIDEO_MODE=HD720p50 \
    CH2_AUDIO_CHANNEL_COUNT=16 \
    CH2_MXL_VIDEO_FLOW_ID=$VIDEO0 \
    CH2_AF0_FLOW_ID=$AUDIO0 \
    CH2_AF0_CHANNEL_COUNT=16 \
    CH2_AF0_MAP=$IDENTITY \
    CH2_LABEL=oa-out \
    "$BIN" >>"$LOG" 2>&1 &
PID=$!

deadline=$(( $(date +%s) + 20 ))
ready=0
while (( $(date +%s) < deadline )); do
    kill -0 "$PID" 2>/dev/null || fail "process exited before the Node API was ready"
    if curl -sf --max-time 2 "http://127.0.0.1:${NMOS_PORT}/x-nmos/channelmapping/v1.0/io" >/dev/null; then
        ready=1
        break
    fi
    sleep 0.3
done
[[ "$ready" == 1 ]] || fail "Channel Mapping API did not answer on :${NMOS_PORT}"
}

stop_node() {
    kill -TERM "$PID"
    wait "$PID"
    rc=$?
    PID=""
    [[ "$rc" == 143 ]] || fail "expected exit 143 on SIGTERM, got $rc"
}

# Waits until the output plays the expected channels. Each argument is one
# DeckLink channel: "s:c" = sub-device s's channel c, "0" = silence. Every
# routed channel must carry the same sample index (one time for all flows).
expect_audio() {
    python3 - "$AUDIO" "$@" <<'PY'
import os, struct, sys, time
path, want = sys.argv[1], sys.argv[2:]
channels = 16
expected = []
for w in want:
    if w == "0":
        expected.append(None)
    else:
        s, c = (int(x) for x in w.split(":"))
        expected.append((s * 32 + c + 1) & 0x7F)
expected += [None] * (channels - len(expected))
deadline = time.time() + 8
last = "no audio file"
while time.time() < deadline:
    try:
        data = open(path, "rb").read()
    except OSError:
        time.sleep(0.1)
        continue
    frames = len(data) // (4 * channels)
    if frames == 0:
        time.sleep(0.1)
        continue
    samples = struct.unpack(f"<{frames * channels}i", data[: frames * channels * 4])
    ok = True
    for f in range(frames):
        row = samples[f * channels:(f + 1) * channels]
        positions = set()
        for k, want_id in enumerate(expected):
            v = row[k]
            if want_id is None:
                if v != 0:
                    ok, last = False, f"frame {f} ch {k}: {v:#x}, expected silence"
                    break
            else:
                if (v >> 24) & 0x7F != want_id:
                    ok, last = False, f"frame {f} ch {k}: id {(v >> 24) & 0x7F}, expected {want_id}"
                    break
                positions.add((v >> 12) & 0xFFF)
        if not ok:
            break
        if len(positions) > 1:
            ok, last = False, f"frame {f}: flows at different sample indexes {sorted(positions)}"
            break
    if ok:
        print("audio ok:", frames, "frames")
        sys.exit(0)
    time.sleep(0.2)
print("audio mismatch:", last)
sys.exit(1)
PY
}

say "starting mock node on :$NMOS_PORT"
start_node

python3 - "$NMOS_PORT" <<'PY' || fail "IS-04 / IS-08 resources do not match the contract"
import json, sys, urllib.request
base = f"http://127.0.0.1:{sys.argv[1]}"
def get(path):
    with urllib.request.urlopen(base + path, timeout=3) as resp:
        return json.load(resp)

receivers = get("/x-nmos/node/v1.3/receivers")
audio = [r for r in receivers if r["format"] == "urn:x-nmos:format:audio" and r["label"].startswith("oa-out")]
assert len(audio) == 8, [r["label"] for r in audio]
by_label = {r["label"]: r for r in audio}
first = by_label["oa-out Audio"]
assert "urn:x-livemotion:audio-flow" not in first["tags"], first["tags"]
assert first["tags"]["urn:x-nmos:tag:grouphint/v1.0"] == ["oa-out:Audio"], first["tags"]
for n in range(2, 9):
    r = by_label[f"oa-out Audio {n}"]
    assert r["tags"]["urn:x-livemotion:audio-flow"] == [str(n)], r["tags"]
    assert r["tags"]["urn:x-nmos:tag:grouphint/v1.0"] == ["oa-out:Audio"], r["tags"]
for r in audio:
    cc = r["caps"]["constraint_sets"][0]["urn:x-nmos:cap:format:channel_count"]
    assert cc == {"minimum": 1, "maximum": 64}, cc

devices = get("/x-nmos/node/v1.3/devices")
assert any(c["type"] == "urn:x-nmos:control:cm-ctrl/v1.0" for c in devices[0]["controls"]), devices[0]["controls"]

io = get("/x-nmos/channelmapping/v1.0/io")
receiver_id = {r["label"]: r["id"] for r in audio}
inputs = [f"ch2-audio-{n}" for n in range(1, 9)]
for n, iid in enumerate(inputs, start=1):
    i = io["inputs"][iid]
    label = "oa-out Audio" if n == 1 else f"oa-out Audio {n}"
    assert i["parent"] == {"type": "receiver", "id": receiver_id[label]}, i["parent"]
    assert len(i["channels"]) == 64, len(i["channels"])
    assert i["caps"] == {"reordering": True, "block_size": 1}, i["caps"]
    assert i["properties"]["name"] == label, i["properties"]
assert set(io["inputs"]) == set(inputs), sorted(io["inputs"])  # inputs (CH0/CH1) have no IS-08 resources
out = io["outputs"]["ch2"]
assert len(out["channels"]) == 16, len(out["channels"])
assert out["caps"]["routable_inputs"] == inputs + [None], out["caps"]
assert out["source_id"] is None
assert out["properties"]["name"] == "oa-out"

active = get("/x-nmos/channelmapping/v1.0/map/active")["map"]["ch2"]
for k in range(16):
    assert active[str(k)] == {"input": "ch2-audio-1", "channel_index": k}, active
print("IS-04 and IS-08 resources ok")
PY
say "IS-04: 8 audio receivers; IS-08 /io and the default map match"

expect_audio 0:0 0:1 0:2 0:3 0:4 0:5 0:6 0:7 0:8 0:9 0:10 0:11 0:12 0:13 0:14 0:15 || fail "the default map does not play input 1's channels in order"
say "default map: the output plays receiver 1's channels in order"

STARTS=$(grep -c '"event":"output_channel_started","channel_index":2' "$LOG")

python3 - "$NMOS_PORT" "$AUDIO1" <<'PY' || fail "IS-05 + IS-08 activation failed"
import json, sys, urllib.request
base, flow = f"http://127.0.0.1:{sys.argv[1]}", sys.argv[2]
def get(path):
    with urllib.request.urlopen(base + path, timeout=3) as resp:
        return json.load(resp)
def send(method, path, body):
    req = urllib.request.Request(base + path, data=json.dumps(body).encode(), method=method, headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=5) as resp:
        return resp.status, json.load(resp)
receivers = get("/x-nmos/node/v1.3/receivers")
second = next(r for r in receivers if r["label"] == "oa-out Audio 2")
# The domain of the input's sender (this function's own).
sender = next(s for s in get("/x-nmos/node/v1.3/senders") if s["flow_id"] == flow)
domain = get(f"/x-nmos/connection/v1.2/single/senders/{sender['id']}/active")["transport_params"][0]["mxl_domain_id"]
status, _ = send("PATCH", f"/x-nmos/connection/v1.2/single/receivers/{second['id']}/staged",
                 {"master_enable": True, "sender_id": sender["id"], "activation": {"mode": "activate_immediate"},
                  "transport_params": [{"mxl_domain_id": domain, "mxl_flow_id": flow}]})
assert status == 200, status
action = {str(k): {"input": None, "channel_index": None} for k in range(16)}
action["0"] = {"input": "ch2-audio-1", "channel_index": 0}
action["1"] = {"input": "ch2-audio-1", "channel_index": 1}
action["2"] = {"input": "ch2-audio-2", "channel_index": 3}
action["3"] = {"input": "ch2-audio-2", "channel_index": 3}
status, body = send("POST", "/x-nmos/channelmapping/v1.0/map/activations",
                    {"activation": {"mode": "activate_immediate"}, "action": {"ch2": action}})
assert status == 200, (status, body)
active = get("/x-nmos/channelmapping/v1.0/map/active")["map"]["ch2"]
assert active["2"] == {"input": "ch2-audio-2", "channel_index": 3}, active
assert active["3"] == {"input": "ch2-audio-2", "channel_index": 3}, active
assert active["4"] == {"input": None, "channel_index": None}, active
# Scheduled activations are not offered by the contract; nmos-cpp's own
# handling is fine either way. Bad input: 400.
try:
    send("POST", "/x-nmos/channelmapping/v1.0/map/activations",
         {"activation": {"mode": "activate_immediate"}, "action": {"ch2": {"0": {"input": "ch1-audio-1", "channel_index": 0}}}})
    raise SystemExit("an input of another output was accepted")
except urllib.error.HTTPError as exc:
    assert exc.code == 400, exc.code
print("activated")
PY
say "IS-05 connected receiver 2, IS-08 mapped out 0-1 <- in1 0-1, out 2-3 <- in2 3"

expect_audio 0:0 0:1 1:3 1:3 || fail "the mapped channels are not played (or not in sync)"
say "media: the mapped channels play, both flows at the same sample index, the rest silent"

grep -q '"event":"channel_reconfigured","channel_index":2' "$LOG" && fail "the output restarted (channel_reconfigured)"
[[ $(grep -c '"event":"output_channel_started","channel_index":2' "$LOG") == "$STARTS" ]] || fail "the output restarted"
grep -q '"event":"channel_map_saved"' "$LOG" || fail "the map was not saved"
say "no restart; map saved; restarting the process"

stop_node
rm -f "$AUDIO"
start_node

python3 - "$NMOS_PORT" "$AUDIO1" <<'PY' || fail "the map or the route was not restored"
import json, sys, urllib.request
base, flow = f"http://127.0.0.1:{sys.argv[1]}", sys.argv[2]
def get(path):
    with urllib.request.urlopen(base + path, timeout=3) as resp:
        return json.load(resp)
active = get("/x-nmos/channelmapping/v1.0/map/active")["map"]["ch2"]
assert active["0"] == {"input": "ch2-audio-1", "channel_index": 0}, active
assert active["2"] == {"input": "ch2-audio-2", "channel_index": 3}, active
assert active["5"] == {"input": None, "channel_index": None}, active
second = next(r for r in get("/x-nmos/node/v1.3/receivers") if r["label"] == "oa-out Audio 2")
conn = get(f"/x-nmos/connection/v1.2/single/receivers/{second['id']}/active")
assert conn["master_enable"] is True and conn["transport_params"][0]["mxl_flow_id"] == flow, conn
print("restored")
PY
grep -q '"event":"channel_map_restored"' "$LOG" || fail "no channel_map_restored log"
expect_audio 0:0 0:1 1:3 1:3 || fail "the restored map does not play"
say "map and route restored after the restart"
stop_node
say "passed"
