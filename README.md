# mxl-decklink

**MXL MediaFunction container for Blackmagic DeckLink** — a bidirectional
bridge between DeckLink capture/playback hardware (SDI and IP) and the
[Media eXchange Layer](https://github.com/dmf-mxl/mxl) (MXL) shared-memory
data plane of the EBU/Linux Foundation Dynamic Media Facility.

Part of [mxl-stack](https://github.com/LeeO86/mxl-stack), a collection of open-source MXL media functions with Docker Compose and Kubernetes examples.

![mxl-decklink dashboard with an input and an output channel (mock card)](docs/images/web-ui.png)

One container process exclusively owns **one physical DeckLink card** and
serves **1..16 logical channels** on it — input channels (`DeckLink → MXL`)
and output channels (`MXL → DeckLink`) in any combination. See
[`SPECIFICATION.md`](SPECIFICATION.md) for the normative specification and
[`IMPLEMENTATION_PLAN.md`](IMPLEMENTATION_PLAN.md) for how this codebase maps
onto it (including the few places where the implementation follows the actual
MXL v1.1 API rather than the spec's paraphrase of it).

## Feature summary

- **Input path**: DeckLink v210 frames → MXL `video/v210` grains (single
  `memcpy`), interleaved PCM → deinterleaved `audio/float32` sample batches,
  optional SMPTE 291 ANC → `video/smpte291` grains (RFC 8331 §2 payload).
- **Output path**: MXL grain reader with preroll → `ScheduleVideoFrame`
  completion-driven playback, `audio/float32` → interleaved PCM pull.
- **Timing**: TAI (`CLOCK_TAI`) grain indexing via the MXL time API;
  optional hardware-reference-clock calibration that tracks the clock rate and slews its corrections (§3.5), with a steady frame index.
- **Resilience**: per-channel fault isolation with exponential-backoff
  reconnect; signal-loss standby + stream reset; auto format detection with
  flow replacement (new UUID) on format change; card-profile ownership with
  fail-fast (exit 2) on external profile changes. Output channels re-open
  an MXL reader whose flow was re-created under the same id
  (`MXL_ERR_FLOW_INVALID`) and repeat the last frame meanwhile
  (`mxl_decklink_flow_reopens_total`, log `mxl_flow_recreated`). When a
  source stalls (its flow stays, no new grains), the output repeats the last
  frame and plays silence without a preroll reset, and is `degraded` after
  1 s (`mxl_decklink_frames_repeated_total{reason="source_stall"}`,
  `mxl_decklink_source_stalls_total`, log `source_stall`). A source that gets
  later slips the read position instead of freezing; `CHx_READ_OFFSET_GRAINS`
  reads mirrored sources behind their newest grain. The preroll reset is left
  to output-side trouble (frames the card shows late or drops).
- **Ops + web control** (spec §7.1 / §7.5): one consolidated HTTP port
  `WEB_PORT` (default 8080) serves `/livez`, `/readyz`, `/statusz`, Prometheus
  `/metrics`, and — when `WEB_ENABLE=true` — the embedded Vue SPA + REST API
  (dashboard, per-channel forms that adapt to the matched card's sub-devices,
  live DeckLink SDK status, MXL domain/flow browser with flow→output
  assignment and domain creation; domain deletion is not supported).
  Per-channel changes apply at runtime; global changes are flagged
  `restart_required`. Unauthenticated by design — keep it on protected
  networks or set `WEB_ENABLE=false` (health/metrics remain). Structured JSON
  logging.
- **GPU copies** (Livemotion, `GPU_FLOWS`, spec §3.12): an input's video flow
  uploads each grain into its [mxl-gpu](https://github.com/livemotionch/mxl-gpu)
  copy and publishes it there before the host commit (a native writer, in
  step with the host grains), while a GPU reader (mixer, multiviewer, replay)
  reads it. See "GPU copies" below.
- **NMOS**: the container image and CI link Sony nmos-cpp. With
  `NMOS_ENABLE=true` the process is an AMWA IS-04 v1.3 / IS-05 v1.2 node for
  MXL ([BCP-007-03](https://specs.amwa.tv/bcp-007-03/)). Input channels are MXL
  senders, output channels are MXL receivers (`urn:x-nmos:transport:mxl`).
  A controller connects them with `mxl_domain_id` and `mxl_flow_id`; there is
  no SDP. Each receiver has its own domain, so an output's video and audio
  may come from different functions. Activations are saved and restored
  after a restart (`NMOS_RESUME_CONNECTIONS`, `state/connections.json`).
  This is separate from a DeckLink IP card's own ST 2110 NMOS node.
- **Config**: environment variables, optionally layered over a JSON
  configuration file (`MXL_CONFIG_FILE`, spec §4.5) that the web interface
  persists to. Precedence: env > file > default; env-set keys are shown
  read-only in the UI. Indexed `CHx_*` per-channel blocks; fully backward
  compatible with the v1.0 single-channel variable set. Invalid config exits
  78 (`EX_CONFIG`).

## Building

Requirements: Linux, CMake ≥ 3.24, GCC ≥ 12 or Clang ≥ 16, Node.js ≥ 20
(for the Vue web UI build), and an installed
[MXL](https://github.com/dmf-mxl/mxl) `release/v1.1` at `218ddaa` (`find_package(mxl)`).

```bash
# Build and install MXL release/v1.1 at 218ddaa first (uses vcpkg for its dependencies):
git clone --branch release/v1.1 https://github.com/dmf-mxl/mxl
git -C mxl checkout --detach 218ddaa0a08c12ffe75fc475ae65aa3d9eef16d7
cmake -S mxl -B mxl/build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=OFF -DBUILD_TOOLS=OFF \
  -DBUILD_UTILS=OFF -DBUILD_DOCS=OFF -DMXL_ENABLE_FABRICS_OFI=OFF \
  -DCMAKE_INSTALL_PREFIX=/opt/mxl
cmake --build mxl/build -j && sudo cmake --install mxl/build

# Then this project:
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  "-DCMAKE_PREFIX_PATH=/opt/mxl;$(pwd)/../mxl/build/vcpkg_installed/x64-linux"
cmake --build build -j
```

### NMOS node (BCP-007-03)

The published image and CI already link this in. A local build opts in the
same way. It links [sony/nmos-cpp](https://github.com/sony/nmos-cpp) at the
commit in `docker/Dockerfile` (`NMOS_CPP_REF`; that tree contains the MXL
transport, the older Conan Center package does not). Dependencies are Boost,
the C++ REST SDK, OpenSSL, and Avahi's `libdns_sd` compatibility library.
Pass the `Development` directory:

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DMXL_DECKLINK_NMOS=ON \
  -DNMOS_CPP_DIR=/path/to/nmos-cpp/Development \
  "-DCMAKE_PREFIX_PATH=/opt/mxl;$(pwd)/../mxl/build/vcpkg_installed/x64-linux"
cmake --build build -j
```

Run with `NMOS_ENABLE=true`. Point `NMOS_REGISTRY_ADDRESS` at an IS-04
registry, or leave it empty to discover one with DNS-SD (Avahi, below).

**Ports.** The web UI, REST API, health, and metrics stay on `WEB_PORT`
(default 8080). That is this process's own HTTP server. The NMOS HTTP APIs
share a second listener, `NMOS_PORT` (default 3212): Node, Connection, and
Events. IS-04/IS-05 subscriptions use a WebSocket listener on `NMOS_PORT + 1`
(3213). nmos-cpp binds those as two sockets. Putting the WebSocket on
`NMOS_PORT` as well drops the HTTP APIs: clients then get `426 Upgrade
Required` from the WebSocket listener. `NMOS_PORT` and `NMOS_PORT + 1` must
not collide with `WEB_PORT`.

**DNS-SD.** Leave `NMOS_REGISTRY_ADDRESS` empty only when an `avahi-daemon`
is reachable on the system D-Bus and mDNS (UDP 5353) can leave the host.
Docker bridge networks and typical Kubernetes CNIs do not forward mDNS, so
the process logs `DNSServiceCreateConnection` errors and does not register.
Unicast registration needs no daemon: set `NMOS_REGISTRY_ADDRESS` (and
`NMOS_REGISTRY_PORT`, default 3210) and keep the published ports above.

Docker, using the host's Avahi (the host must already run `avahi-daemon`):

```yaml
network_mode: host
volumes:
  - /run/dbus:/run/dbus
  - /run/avahi-daemon:/run/avahi-daemon
```

`ports:` is ignored with host networking; the process binds 8080, 3212, and
3213 on the host. A Kubernetes pod needs those same two mounts, plus
`hostNetwork: true` and `dnsPolicy: ClusterFirstWithHostNet`, because the
pod otherwise has no multicast path to the LAN. `deploy/mxl-decklink.yaml`
does not set `hostNetwork`; add `NMOS_REGISTRY_ADDRESS` there for unicast
registration.

Senders write `MXL_OUTPUT_DOMAIN_DIR` (`MXL_DOMAIN_PATH` is the same setting).
Its `domain_def.json` `id` is `mxl_domain_id`. Receivers may read any domain
under `MXL_DOMAIN_SCAN_PATH`, also one created after the start: an activation
that names an unknown domain scans the path again. Each receiver keeps its own
domain: an output's video can come from one function and its audio from
another. `master_enable` starts and stops that
leg's MXL writer or reader and is stored in the config file when the
environment does not already pin `CHx_MXL_ACTIVE` / `CHx_AFn_MXL_ACTIVE`.

**Restart.** With `NMOS_RESUME_CONNECTIONS=true` (default) every applied
activation is saved to `state/connections.json` next to the config file
(`$CONFIG_DIR/state/connections.json`; mount `CONFIG_DIR` writable to keep
it). At the next start the node applies the saved routes before the channels
start and shows them in IS-05 `/active`, so SDI comes back without a
controller. Saved routes win over flow ids from the environment. A receiver
whose domain or flow is not there yet waits for it; a saved route that is no
longer valid comes up with `master_enable` false (log
`restored_activation_disabled`). Spec §7.7.

**Output audio from several flows (IS-08).** Every output with audio has
`OUTPUT_AUDIO_FLOWS` (default 8, 1–16) audio receivers: `<output> Audio`
(`CHx_AF0`, unchanged) and `<output> Audio 2` … `<output> Audio N` (tag
`urn:x-livemotion:audio-flow`), each connected over IS-05 on its own. The
node serves the IS-08 Channel Mapping API v1.0 on `NMOS_PORT`
(`/x-nmos/channelmapping/v1.0/`): input `ch<x>-audio-<n>` per receiver,
output `ch<x>` per output channel. An activation picks, per embedded SDI
channel, an input channel or silence; it plays from the next audio block,
without a restart, and is saved with the routes. Never activated, an output
plays its `CHx_AFn_MAP` matrix. Changing only an output's audio receivers
over IS-05 does not restart it either. Spec §3.4.1.

```bash
curl -s localhost:3212/x-nmos/channelmapping/v1.0/io
curl -s -X POST localhost:3212/x-nmos/channelmapping/v1.0/map/activations -H 'content-type: application/json' \
  -d '{"activation":{"mode":"activate_immediate"},"action":{"ch1":{"0":{"input":"ch1-audio-1","channel_index":0},"2":{"input":"ch1-audio-2","channel_index":3},"3":{"input":null,"channel_index":null}}}}'
```

### Exit codes

| Code | When |
|---|---|
| 0 | The process is still running. SIGTERM does not use 0. `--diagnose` exits 0 once it printed its report. |
| 2 | The card profile changed outside this process. |
| 75 | Temporary failure: card retries exhausted, or a TCP port cannot be bound. |
| 78 | Invalid configuration, including a `domain_def.json` id that does not match `MXL_OUTPUT_DOMAIN_ID`. |
| 143 | SIGTERM or SIGINT finished (or the shutdown watchdog fired). |

### HTTP API

Always: `GET /livez`, `GET /readyz`, `GET /statusz`, `GET /metrics`, `GET /api/v1/config/export`, `POST /api/v1/config/import`, `GET /api/v1/av`, `GET`/`PUT /api/v1/av/{id}`.

With `WEB_ENABLE=true`: `GET /`, `GET /api/status`, `GET /api/card`, `GET /api/config`, `PUT /api/config`, `GET /api/domains`, `POST /api/domains`, `GET /api/flows`.

The export document is `{"settings":{...}}` of the config file. It contains no secrets (this function stores none). Import replaces that file. Environment variables still win on the next start.

Settings are listed in `SPECIFICATION.md` §4. `CHx_SDI_LEVEL` (`A`, `B`, `driver`; default `A`) sets an output's 3G-SDI level before it starts: `A` is SMPTE Level A on a single link for HD modes (1080p50 then shows as 1080p50, not 1080i50, on receivers that read Level B as interlaced); `driver` keeps the Desktop Video setting. A card without Level A support keeps the driver's setting (log `sdi_level_not_set`). The effective level is in `/api/card` and `/statusz` (`sdi_output`). On the platform, set `NMOS_SEED`, `NMOS_TAGS`, `NMOS_REGISTRY_ADDRESS`, `NMOS_DNS_SD=false`, `MXL_OUTPUT_DOMAIN_DIR`, `MXL_DOMAIN_SCAN_PATH=/Volumes/mxl`, and `MXL_CLEANUP_ON_EXIT=true`. Leave `NMOS_HOST_ADDRESS` unset so the pod IP is announced.

A/V sync (SPECIFICATION §3.11): each channel has a video and an audio delay (0..1000 ms). An input stamps that path that much later, an output reads it that much later. The video delay is rounded up to whole frames and the excess is added to the audio delay (50p, video 30 ms: 2 frames, audio + 10 ms). Start values come from `CHx_AV_VIDEO_DELAY_MS` and `CHx_AV_AUDIO_DELAY_MS`; `PUT /api/v1/av/{id}` with `{"video_delay_ms": 0, "audio_delay_ms": 40}` changes them live, without a restart (`{id}`: the channel's `CHx_LABEL`, URL-encoded, or its index). A delay the flows' history cannot hold is rejected with 422 (with the default 200 ms history: inputs 80 ms video at 50p and 100 ms audio, outputs with preroll 3 80 ms video and 120 ms audio; raise `MXL_HISTORY_DURATION_MS` for more). Gauge `mxl_decklink_av_delay_ms{channel,essence}`.

```sh
curl -s localhost:8080/api/v1/av
curl -s -X PUT localhost:8080/api/v1/av/SDI%20in%202 -d '{"video_delay_ms": 0, "audio_delay_ms": 40}'
```

Fill+key input (SPECIFICATION §3.3): a CG sends fill and key on two ports of the card. One input channel captures both and writes one `video/v210a` flow (fill plane, then the 10-bit key plane), which the vision mixer keys with its alpha.

| Variable | Type | Default | Description |
|---|---|---|---|
| `CHx_KEY_SUBDEVICE_INDEX` | Integer 0..7 | unset | Input channels only (an error on outputs). The sub-device that carries the key. Set: the channel is fill+key and its video flow (and NMOS flow and sender) is `video/v210a`. Empty is unset. It must differ from the channel's own sub-device and must not be used by any other channel, in either direction or as a key. |
| `CHx_KEY_PREMULTIPLIED` | bool | `true` | The fill arrives premultiplied (shaped) by the key, as CasparCG and Viz send it. It is written as it comes and the flow (MXL flow definition and NMOS flow) is tagged `"urn:x-livemotion:alpha": ["premultiplied"]`, so the vision mixer composites it as premultiplied. `false`: the fill is straight and copied as it is; the flow has no tag (no tag means straight). Accepted and ignored on channels without a key sub-device. |
| `CHx_KEY_STRAIGHTEN` | bool | `false` | With a premultiplied fill: un-premultiply it on the CPU and write a straight flow (no tag), for readers that only know straight fill. Costs 1.6 to 7 ms per 1080p frame. |

`CHx_PIXEL_FORMAT=10BitYUVA` on an input needs `CHx_KEY_SUBDEVICE_INDEX`; without it the configuration is rejected. Both ports are captured as 10-bit YUV. The key plane is the key port's luma in video range (64 transparent, 940 opaque). A fill whose key does not come within one frame (key cable out, no key signal, a key in another format) is written with a transparent key, so the graphic disappears instead of showing a full-frame fill. These fills are counted in `mxl_decklink_key_missing_total`; in a premultiplied flow their fill is written black. Key lock and the flow's alpha are in `/api/status`, `/statusz` (`key_signal_locked`, `key_missing`, `flow_alpha`), the web UI and the gauge `mxl_decklink_key_signal_lock`.


The Blackmagic **DeckLink interface headers** are vendored under
`third_party/decklink/` (the same Blackmagic-licensed copies GStreamer
redistributes); `libDeckLinkAPI.so` is **never linked** — it is `dlopen`ed at
runtime, so the binary builds and runs without Desktop Video installed.

### Prebuilt images

CI publishes the container to GitHub Container Registry
(`ghcr.io/leeo86/mxl-decklink`):

| Tag | Meaning |
|---|---|
| `1.2.3`, `1.2`, `1`, `latest` | releases (git tags `v*.*.*`) |
| `nightly-dev` | latest build from `main` |
| `git-<sha>` | every published build, for pinning |

The image includes the BCP-007-03 node. Set `NMOS_ENABLE=true` to serve it
on `NMOS_PORT` (default 3212) with WebSocket subscriptions on the next port.
See "NMOS node" below for Avahi / DNS-SD.

Or build the container image (multi-stage, builds MXL and nmos-cpp internally):

```bash
docker build -f docker/Dockerfile .
# bundled Desktop Video userland (must match the host driver version):
docker build -f docker/Dockerfile \
  --build-arg DESKTOPVIDEO_DEB_URL=https://…/desktopvideo_16.0_amd64.deb .
```

## Running

Host prerequisites (§5.4): Blackmagic Desktop Video ≥ 16.0 with the
`blackmagic`/`blackmagic-io` kernel modules loaded, a tmpfs MXL domain, and
TAI-disciplined system time (chrony with a correct kernel TAI offset).

Recommended host tmpfs (CBC [`mxl-hands-on`](https://github.com/cbcrc/mxl-hands-on)
pattern — see `docker/docker-compose.yaml` for the full Compose example):

```bash
sudo mkdir -p /Volumes/mxl && sudo chown 1000:1000 /Volumes/mxl
echo 'tmpfs /Volumes/mxl tmpfs defaults,noatime,size=8G,uid=1000,gid=1000,mode=0755 0 0' \
  | sudo tee -a /etc/fstab
sudo mount /Volumes/mxl
mkdir -p /Volumes/mxl/mxl
```

Deployment lessons from field testing (details in SPECIFICATION.md §5):

- **Run as the uid/gid that owns the MXL domain** (e.g. `user: "1000:1000"`)
  and add the host `video` group (`group_add: [video]`) so `/dev/blackmagic`
  (`root:video` 0660) is accessible.
- **Prefer `DECKLINK_LIB_MODE=hostmount`** — bind-mount the host's
  `libDeckLinkAPI.so` read-only (path often
  `/usr/lib/x86_64-linux-gnu/libDeckLinkAPI.so` on Debian/Ubuntu; confirm with
  `find /usr -name 'libDeckLinkAPI.so'`). The bundled `.deb` only works when it
  exactly matches the host driver version.
- **Mount a dedicated MXL tmpfs** (`/Volumes/mxl`), not the host's whole
  `/dev/shm`, so unrelated shared-memory files stay out of the container.
  Mount only one domain subdirectory when sibling discovery is not needed.

Minimal single-channel example (local/CI can keep using `/dev/shm/mxl`):

```bash
MXL_DECKLINK_CARD_ID=0xa1b2c3d4 \
MXL_DOMAIN_PATH=/Volumes/mxl/mxl \
CH0_DIRECTION=input \
CH0_SUBDEVICE_INDEX=0 \
CH0_VIDEO_MODE=auto \
CH0_MXL_VIDEO_FLOW_ID=5fbec3b1-1b0f-417d-9059-8b94a47197ed \
CH0_AF0_FLOW_ID=b3bb5be7-9fe9-4324-a5bb-4c70e1084449 \
CH0_AF0_CHANNEL_COUNT=2 \
CH0_AF0_MAP=0,1 \
./build/mxl-decklink
```

### GPU copies (`GPU_FLOWS`, Livemotion)

`GPU_FLOWS=auto` (or a CUDA ordinal, or a GPU UUID from `nvidia-smi -L`) makes
every input's video flow the native writer of its mxl-gpu copy: each complete
grain is uploaded from the host grain into the copy (byte for byte, v210 or
v210a) and published there **before** the host grain is committed, so GPU
readers at read offset 1 never wait for an agent's later copy, and
mxl-gpu-agent keeps out of these flows. Nothing is uploaded while the copy has
no reader. Default `off`.

```bash
docker run --runtime nvidia --gpus all -e GPU_FLOWS=auto ... ghcr.io/livemotionch/mxl-decklink:<version>
```

The image ships `libmxl-gpu.so.0` (built from `MXL_GPU_REF` in
`docker/Dockerfile`, the only mxl-gpu pin) and loads it and libcuda at run
time: without the NVIDIA runtime, the copy is `unavailable` and the inputs
run as with `off`. A GPU error turns the copy of that flow off (logged once);
the host grains are never affected. Each upload delays the host commit by its
duration (`upload_ms`). `/statusz` and `/api/status` show `gpu_copy` per input
(state, readers, uploads/s, upload ms, errors), `/metrics` has
`mxl_decklink_gpu_copy_*`.

### First deploy (empty config)

No card selector and no `CHx_*` variables are required to bring the process up.
Defaults: `MXL_DECKLINK_CARD_INDEX=0`, `MXL_OUTPUT_DOMAIN_DIR=/Volumes/mxl/mxl-decklink`
(created if missing; `MXL_DOMAIN_PATH` is an alias), zero channels, readiness
threshold clamped to 0. Mount a config volume
and open the web UI to add channels:

```bash
# Absolutely minimal — UI on :8080, configure everything there
MXL_CONFIG_FILE=/config/mxl-decklink.json \
MXL_DECKLINK_BACKEND=mock \
./build/mxl-decklink
```

On real hardware, omit `MXL_DECKLINK_BACKEND` (or set `sdk`). If the card is not
yet visible, the process still starts the UI with a mock-card fallback when no
channels are configured; set `MXL_DECKLINK_CARD_ID` and restart before going live.

The full variable reference is SPECIFICATION.md §4 (global) and §4.2
(per-channel `CHx_*`, including the `CHx_AFn_*` audio routing matrix). Docker Compose and Kubernetes examples live in
[`docker/docker-compose.yaml`](docker/docker-compose.yaml),
[`deploy/mxl-decklink.yaml`](deploy/mxl-decklink.yaml) and
[`deploy/generic-device-plugin.yaml`](deploy/generic-device-plugin.yaml).

Then open the web interface at `http://<host>:8080/` for interactive setup:
mount a config volume and set `MXL_CONFIG_FILE=/config/mxl-decklink.json` so
changes persist. The Channels tab includes an **Open routing matrix…** dialog
for the DeckLink↔audio-flow crosspoints. The process runs as UID 1000 and must
be able to create/rewrite that file — fix ownership once with a throwaway
container (do **not** run the service as root just to chown):

```bash
sudo mkdir -p /var/lib/mxl-decklink/config
docker run --rm -v /var/lib/mxl-decklink/config:/config busybox \
  chown -R 1000:1000 /config
```

The Settings tab renders the effective configuration as a
copyable `KEY=value` block if you prefer to freeze a web-configured setup
back into environment variables (which then override the file and become
read-only in the UI).

### Exit codes

| Code | Meaning |
|---|---|
| 0 | The process is still running. SIGTERM does not use 0. `--diagnose` exits 0 once it printed its report. |
| 2 | The card profile changed outside this process. |
| 75 | Temporary failure: card retries exhausted, or a TCP port cannot be bound. |
| 78 | Invalid configuration, including a `domain_def.json` id that does not match `MXL_OUTPUT_DOMAIN_ID`. |
| 143 | SIGTERM or SIGINT finished (or the shutdown watchdog fired). |

### Diagnose

`mxl-decklink --diagnose` (also as the container's argument: `docker run --rm
--network none --device /dev/blackmagic --group-add video -v
/usr/lib/libDeckLinkAPI.so:/usr/lib/libDeckLinkAPI.so:ro -e
DECKLINK_LIB_MODE=hostmount ghcr.io/livemotionch/mxl-decklink:1.0.8-lm.1 --diagnose`)
prints one JSON document of checks (`device_nodes`, `library`, `devices`,
`library_driver_match`) and facts (the library, and every DeckLink
sub-device with its `card_index` as `MXL_DECKLINK_CARD_INDEX` counts and its
`sub_device_index` as `CHx_SUBDEVICE_INDEX` counts) and exits 0. It needs no
configuration and no MXL domain, starts nothing, and only reads attributes
and status, so it can run next to an instance that is on air. Without
Desktop Video:

```json
{"checks":[{"id":"device_nodes","title":"DeckLink device nodes","status":"fail","detail":"/dev/blackmagic is missing in the container: …"},{"id":"library","title":"DeckLink API library","status":"na","detail":"libDeckLinkAPI.so not found (…)"},{"id":"devices","title":"DeckLink devices (SDK)","status":"na","detail":"the DeckLink API library is not loaded"}],"facts":{"library":{"loaded":false},"devices":[]}}
```

Spec §3.10.1.

## Testing without hardware

The build always contains a deterministic **mock DeckLink backend**
(`MXL_DECKLINK_BACKEND=mock`): a software card with SMPTE-style bars, a frame
counter band, a 1 kHz tone, an ANC test packet, TAI-paced callbacks, and
scriptable fault injection (`MOCK_SIGNAL_LOSS_AFTER_FRAMES`,
`MOCK_FORMAT_CHANGE_AFTER_FRAMES`, `MOCK_SUBDEVICE_COUNT`). This drives the
identical channel/MXL code paths as real hardware. In interlaced modes the
counter band of the odd lines is mid grey, so the two fields of a frame can be
told apart. `MOCK_PLAYBACK_FRAME_FILE=<path>` makes the mock output
write every 25th frame it is given to that file, to check what an output
plays.
`MOCK_KEY_SUBDEVICES=1` (comma-separated indexes) makes those sub-devices
send a key instead of bars, for a fill+key input: a moving opaque box, a
half-transparent band and transparent elsewhere.
`MOCK_KEY_LOSS_AFTER_FRAMES` / `MOCK_KEY_LOSS_DURATION_FRAMES` take the key's
signal away. `MOCK_AUDIO_PATTERN=index` replaces the tone by a marker per
channel and sample (sub-device × 32 + channel + 1 in the top byte, the TAI
sample index below), and `MOCK_PLAYBACK_AUDIO_FILE=<path>` writes every 25th
audio block an output plays to that file, to check which input channel an
output channel plays and that flows stay in sync.

```bash
# unit tests
LD_LIBRARY_PATH=/opt/mxl/lib ./build/unit-tests
# end-to-end smoke test (mock card + real MXL domain in /dev/shm)
LD_LIBRARY_PATH=/opt/mxl/lib tests/integration/smoke.sh build/mxl-decklink
# fill+key input (mock key sub-device, checks the v210a key plane)
LD_LIBRARY_PATH=/opt/mxl/lib tests/integration/fillkey-smoke.sh build/mxl-decklink
# BCP-007-03 node (binary built with -DMXL_DECKLINK_NMOS=ON)
LD_LIBRARY_PATH=/opt/mxl/lib tests/integration/nmos-smoke.sh build/mxl-decklink
# GPU_FLOWS: validation, the copy reported; with MXL_GPU_TEST=<mxl-gpu-test> and a GPU, a reader at offset 1
LD_LIBRARY_PATH=/opt/mxl/lib tests/integration/gpu-smoke.sh build/mxl-decklink
# output audio from several flows: IS-04 receivers, IS-08 map, media through the mock card
LD_LIBRARY_PATH=/opt/mxl/lib tests/integration/output-audio-smoke.sh build/mxl-decklink
# AMWA nmos-testing IS-08-01 against the node (needs docker and host networking)
LD_LIBRARY_PATH=/opt/mxl/lib tests/integration/is08-conformance.sh build/mxl-decklink
```

## Known deviations from SPECIFICATION.md

Documented in detail in IMPLEMENTATION_PLAN.md §3:

- **Ring depth** (`CHx_GRAIN_COUNT`, `CHx_AUDIO_BUFFER_MS`): MXL sizes ring
  buffers domain-globally from the `history_duration` option in
  `{domain}/options.json`, not per flow. The container logs a warning when
  the actual depth differs from the requested one and exposes the actual
  value via `/statusz` and logs. It never rewrites a mounted domain's
  `options.json`.
- **Audio batch size** is capped by `mxlFlowWriterGetMaxWriteLengthSamples` /
  `mxlFlowReaderGetMaxReadLengthSamples`. Larger DeckLink packets are split.
- **Output alignment** uses `mxlFlowSynchronizationGroup`: before each video
  grain is read, the channel waits until that grain and the audio samples at
  the same TAI time are available. Each channel's group lives on its own MXL
  instance of the domain: MXL walks the groups of a reader's instance without
  locking them when a reader is released. The channel's readers live on
  instances of its own, one per domain it reads (not the one shared with the
  writers), so a re-created flow can be re-opened without the other channels
  and video and audio may come from different domains.
- **Grain commit semantics** follow the real API (`validSlices`/`totalSlices`
  and `MXL_GRAIN_FLAG_INVALID`) rather than the spec's `committedSize` field.

## Pre-go-live checks (hardware required, spec §9)

- DeckLink IP 100G sub-device enumeration against a real card. Done 2026-10-03, see below.
- MXL handle thread-safety confirmation with the MXL maintainers.
- Empirical resource sizing on target hardware (the §6.3 table is estimates). One data point below.

### Lab run 2026-10-03: DeckLink IP 100G

Host: Ubuntu 24.04, kernel 6.8, Desktop Video 16.1 (API 16.1, `hostmount`), 2× Xeon Gold 6136, chrony with TAI offset 37 s, image built from this repository (1.0.1).

- Enumeration: one card, persistent id `0x84ef8e60`, eight sub-devices `DeckLink IP 100G (1)`…`(8)` with persistent ids `0x84ef8e60`…`0x84ef8e67` and the same group id. Each reports capture, playback and format detection, no profile manager. PCIe Gen3 x8. `MXL_DECKLINK_CARD_ID=0x84ef8e60` selects it.
- Channels: three 1080p50 inputs (sub-devices 0, 2, 7, format detection, 16 DeckLink audio channels, one stereo flow, ANC) and one 1080p50 output (sub-device 1) fed by mxl-test-player through IS-05 (video and 16-channel audio).
- 3 minutes: 9003 frames per channel (50.0 fps), 0 dropped, 0 late output frames, output reader lag 0. `grain_commit_latency_seconds` mean 1.27 ms, p95 at or below 2.5 ms (`MXL_TIMESTAMP_SOURCE=hardware`). Process 0.62 cores and 1.5 GB RSS.
- The card was not locked to PTP (`reference_locked: false` on every sub-device). The 2110 inputs dropped together every 20–35 s during part of the run (all three `signal_lost` at the same time), and the hardware clock drifted about 5 ms per minute against TAI.
- Spec §3.6 says loss of PTP lock on the IP 100G degrades readiness and sets `mxl_ptp_locked=0`. Neither exists: input channels stay `healthy`, `/readyz` stays 200, and there is no PTP metric. Open.
- An output channel whose `CHx_MXL_VIDEO_FLOW_ID` is set in the environment only finds that flow in this function's own domain (`mxlCreateFlowReader` status 2 for a flow of another domain). Route outputs with IS-05; then the flow is found under `MXL_DOMAIN_SCAN_PATH`.

## License

MIT for this project's code (see [`LICENSE`](LICENSE)). Vendored components:
`third_party/decklink/` under the Blackmagic Design license headers contained
in those files; `third_party/doctest/doctest.h` under MIT. MXL itself is
Apache-2.0.
