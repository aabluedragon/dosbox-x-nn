# Browser / native netplay

DOSBox-X-NN supports direct WebRTC data channels in either host direction for
IPXNET, serial nullmodem, StreamNet remote play, InputNet and RollbackNet.
NukemNet also orchestrates IPX/NullModem-over-StreamNet and RollbackNet clusters
in browsers. Native/native UDP clients can still join the same native host.
A browser game host accepts WebRTC peers; browsers cannot listen for raw UDP
or incoming WebTransport sessions. A native guest uses its original game UDP
socket for ICE, DTLS, SCTP and optional QUIC signaling. No additional emulator
listening port is opened.

NukemNet's packages contain the transport library from release 20261225 on,
except the Windows XP one: the library needs Windows 10. On Windows 7 and 8 the
emulator runs without it, for native players only.

For a local build, build the native executable normally, then run
`./build-browsernet.sh` (`--target <Rust target>` cross-compiles). Keep
`libdosbox_nn_browsernet.so` (or its platform equivalent) beside the executable;
in a macOS bundle that is `Contents/MacOS`, where `make dosbox-x.app` puts it.
The Linux package keeps it in `lib/`: its launcher starts the executable through
a loader, so only the library path leads there. `verify-browser-host.py
<executable>` checks that a build can host players from the browser.
The script also builds `dosbox-nn-signaling`. Build WASM with `./build-wasm.sh`
and serve `web/` over HTTPS (HTTP is sufficient on localhost).

Select this current native build in NukemNet's **Settings → DOSBox**. Older NN
emulators can support native IPX while lacking browser crossplay. Current builds
declare `browserNetplay: true` in `nn-capabilities.json`; NukemNet checks this
and the browser transport library before starting a crossplay session. A native
browser IPX client refuses a legacy UDP fallback if its transport cannot load.
Allow the configured game UDP port through the native machine's firewall for
the intended peers. Signaling alone does not establish that UDP path.

Managed Chrome can disable direct UDP even when the website and room signaling
work. The runtime rejects ICE setup without UDP candidates and preflights a
browser host before starting its guest, reporting the browser policy/network
problem instead of sending an unusable invitation to native clients.
An administrator can permit only the NN origin with Chrome's
[`WebRtcIPHandlingUrl` policy](https://chromium.googlesource.com/chromium/src/+/main/components/policy/resources/templates/policy_definitions/WebRtc/WebRtcIPHandlingUrl.yaml).
For example, on Linux a managed policy file can contain:

```json
{
  "WebRtcIPHandlingUrl": [
    {
      "url": "http://localhost:3001",
      "handling": "default_public_and_private_interfaces"
    }
  ]
}
```

Use the actual NN origin, including its port. Other origins continue to follow
the global WebRTC policy; `127.0.0.1` and `localhost` are different origins.
After the policy refreshes, reload NN and start a fresh session.

## Automatic setup in NukemNet

In the NukemNet checkout, run:

```
cd app
node scripts/import-dosbox-wasm.mjs /path/to/dosbox-x-nn/web
```

This copies the matching worker, WASM, transport modules and GPL license into
`res/libs/dosbox-x-nn/`. NukemNet starts this runtime for browser DOS games,
keeps desktop clients native, and exchanges offers and answers through its
existing private IRC messages. Only current room participants can negotiate;
guests accept setup only from the room owner. Room, mode and per-launch session
IDs bind each exchange. Game data flows directly between the peers, outside IRC.
The existing NukemNet website/IRC listener provides automatic signaling; no new
website or native emulator listener is required. Browser hosts use WebCrypto
for the same room authentication tokens as native hosts.

## Three setup methods

**Existing site:** NukemNet provides the automatic integration above. Other
embedders can use the same-origin `dosbox-nn-v1` iframe RPC or
`window.dosboxNnRuntime`. Available methods are `start`, `createOffer`,
`acceptOffer`, `acceptAnswer`, `disconnect`, `export` and `close` (export is RPC).
The standalone page also has a WebSocket signaling adapter for sites implementing
the JSON registration/offer/answer protocol in `web/signaling.js`. Authentication
capabilities travel in the encrypted stream, never in the URL.

**UDP only:** Every native game listener also serves WebTransport `/signal`,
native QUIC signaling and standard STUN on its existing UDP port. `WEBNET`
prints the certificate fingerprint. A separate setup helper, when no native
listener is available, can instead own one UDP port:

```
NN_BROWSER_ORIGINS=https://your-game-site.example dosbox-nn-signaling serve 0.0.0.0:2130
```

It prints the UDP address and SHA-256 certificate fingerprint. Choose the
UDP-only helper in the browser page and enter `https://helper:2130`, the pin,
room and join token. The helper also supplies STUN on **that same port**; it
never forwards game payloads. Do not bind a separate helper on an already
occupied emulator port: use the emulator's `/signal` endpoint directly.

For a native guest, save the browser's connection-details JSON in `signal.json`
and start the normal IPXNET/StreamNet/RollbackNet/serial client with:

```
NN_BROWSER_CLIENT=serial NN_BROWSER_SIGNAL_FILE=/absolute/signal.json dosbox-x ...
```

`NN_BROWSER_CLIENT` accepts `ipx`, `serial`, `streamnet`, `inputnet` or `rollback`.
The normal game's destination can be a local alias (`127.0.0.1:2130`); the RTC
adapter supplies the actual remote endpoint. A native game host can register
with a helper using `NN_BROWSER_HOST=1`, the same signal-file variable and JSON
fields `role:"host"`, `runtime:"native"`, `mode`, `room`, `hostToken`, `joinToken`,
`url` and `fingerprint`. Host and join capabilities must be distinct 64-digit
random hexadecimal values. A guest config uses `token`, not `hostToken`.

**Manual codes:** Start the browser host, click Create player invitation, then:

```
dosbox-nn-signaling offer '<NNRTC1 invitation code>' /tmp/offer.json
NN_BROWSER_CLIENT=serial NN_BROWSER_OFFER_FILE=/tmp/offer.json \
 NN_BROWSER_ANSWER_FILE=/tmp/answer.json dosbox-x ...
dosbox-nn-signaling answer /tmp/answer.json
```

Paste the answer code into the browser's Apply offer / answer box. Raw JSON
files are accepted too. For a native host, use `NN_BROWSER_HOST=1` instead of
`NN_BROWSER_CLIENT`; the browser guest creates the offer. Browser/browser
sessions can exchange offers and answers in the same box. Complete ICE setup
within three minutes. Set `NN_BROWSER_ADDRESS` when a manually advertised native
candidate must use a particular IPv4 address. Across NAT, supply the optional
STUN URL so the browser gathers a reachable candidate. Direct connectivity is
subject to the peers' NAT/firewall rules; there is no automatic TURN relay.

## Runtime scope and verification

NukemNet uses native DOSBox-X-NN on desktop and its WASM runtime for browser DOS
and Windows 95 games. Browser paired modes run separate workers, linked by a
room-local datagram router. Their private control and copy ports are virtual;
the native endpoint still exposes only its selected UDP game port. Native
paired StreamNet hosts forward authenticated viewer traffic through that port
to the private copy router. Browser workers transfer synced file bytes between
their separate filesystems instead of assuming they share native file paths.
Network snapshots use the portable protocol; both sides need this build.
InputNet uses `mode=lockstep`; both deterministic modes force the normal CPU
interpreter so native and WASM execute the same instructions. InputNet also
loads the complete CPU snapshot footer and compares guest register values,
rather than host-sized register structures. Its autorun waits for the expected
players and types the game batch through synchronized input frames.
Native x87 and WASM floating point can differ, so FP-heavy games still need
game-specific validation.

Checks cover native UDP coexistence; real QUIC/WebTransport and full ICE/DTLS/
SCTP for the four wire modes; browser/native setup in both directions; STUN and
signaling on the game port; invitation bounds and authentication; all 256 UART
bytes through a real native RTC client; the WASM serial host and distinct IPX
peer addresses; and NukemNet's iframe launch and file export. Reverse-host
RollbackNet testing ran a WASM server and native guest with over 11,000 checksum
checks and zero desyncs.

Internet crossplay validation now uses an unrestricted Windows laptop browser
and Linux native NukemNet, with automatic room signaling and direct WebRTC in
both host directions. Local Linux Chrome hosting was also verified through NN's
room join, host Start and automatic IRC signaling with native IPX on port 23513,
after allowing direct UDP for the NN origin only. The global UDP policy remains
in place; a second localhost address without that exception still gathers no
UDP candidates.
See [CROSSPLAY-VALIDATION.md](CROSSPLAY-VALIDATION.md) for the gameplay matrix,
benchmark conditions and remaining limits.

```
cargo test --locked --manifest-path src/browsernet/Cargo.toml
node --test tests/browserhost_tests.mjs
CARGO_TARGET_DIR=build-browsernet cargo build --manifest-path src/browsernet/Cargo.toml --example rtc_peer
python3 tests/browsernet_client_tests.py
python3 tests/inputnet_start_tests.py
```


NukemNet uses native DOSBox-X-NN on desktop and this WASM build in browsers for
both DOS and Windows 95. `[ipx] ethernet=true` carries IPv4 and ARP frames with a
versioned `NNE1` envelope through the same IPXNET socket. Native builds advertise
`win95Ethernet` in `nn-capabilities.json`. Maximum Ethernet frames remain intact;
`python3 tests/ethernet_crossplay_tests.py` exercises the real NE2000 transmitter
and receiver through IPXNET. No guest executable patch is needed.

The embedded worker mounts File-backed pages under `/c`. Large disk images do
not occupy the WASM heap. Storage RPC pauses the guest, lists changed pages,
reads bounded chunks, rebases committed File snapshots, then resumes. The host
must abort failed writes, keep the worker alive for retry, and acknowledge each
committed file before resuming. `node --test web/guest-files.test.cjs` covers
sparse files and truncation. `web/catalogue.json` was exported from CONFIG in the
same WASM build (full configuration and all 932 property help records).
