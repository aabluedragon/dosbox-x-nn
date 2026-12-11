# DOSBox-X in the browser (WebAssembly)

A js-dos-style browser frontend: the emulator runs single-threaded (JSPI) inside
a Web Worker (`worker.js`); the page (`index.html`) only composites the
transferred OffscreenCanvas, plays audio through an AudioWorklet, and forwards
input into the SDL event queue via the `EMWORKER_*` exports in
`src/gui/sdlmain.cpp` / `src/hardware/mixer.cpp`.

## Build

```sh
./build-wasm.sh      # from the repository root
```

The script builds the WebAssembly target from a git worktree of this same
repository under `build-wasm/` (ignored) and deploys `dosbox-x.js` and
`dosbox-x.wasm` into `web/`. A worktree is used because autotools will not do
a VPATH build against a source directory that is already configured, and the
source directory holds the native build's configuration.

It needs emsdk (tested with 6.0.5, which JSPI requires); source its
`emsdk_env.sh` first or point `EMSDK_DIR` at it. The flags it uses are worth
knowing about:

- `--enable-dynrec` builds the WebAssembly recompiling core
  (`src/cpu/core_dynrec/risc_wasm.h`), roughly twice the interpreter's speed.
- `-s JSPI` uses native stack switching rather than Asyncify instrumentation.
- `-s INITIAL_MEMORY` with no `ALLOW_MEMORY_GROWTH`: growth copies the whole
  heap, which shows up as a multi-hundred-millisecond freeze.
- `--disable-gamelink` is required, or `C_GAMELINK` routes RAM allocation
  through a library the emscripten link excludes and the machine aborts at
  boot.
- `PKG_CONFIG_LIBDIR=/nonexistent` keeps the host's pkg-config from offering
  a native SDL2 with `-framework Cocoa` in its link line.

The emsdk SDL2 port also needs small worker-proofing patches (guards around
`document`, `window`, `screen` and `canvas.style` in
`src/video/emscripten/*.c`, and `MAIN_THREAD_EM_ASM_INT` for the sampleRate
read in `src/audio/emscripten/SDL_emscriptenaudio.c`). Delete
`cache/sysroot/lib/wasm32-emscripten/libSDL2.a` after patching so it rebuilds.

## Run

```sh
./serve.sh   # http://localhost:8000/ (wasm cannot load from file://)
```

Pick a folder to mount as C: (Chromium: File System Access API, read-write
with "Sync changes back to disk"; other browsers: read-only directory upload).
The config panel is written into the emulator as `dosbox-x.conf` at launch.
Keep fixed `cycles=` — `cycles=max` mis-calibrates badly under browser timing.

## HLS streaming and command privacy

The standalone web frontend's **HLS streaming** panel and the embedded runtime's
**Stream** button support Standard, short-segment and LL-HLS output, optional
upload headers and Basic authentication. **Hide DOS commands** masks outgoing
DOS text screens while the local display stays visible. See [HLS.md](HLS.md) for
browser output, CORS, privacy behavior and the capture API.

## Multiplayer on the existing UDP port

Build the native companion transport library, then build DOSBox-X normally:

```sh
./build-browsernet.sh
make -j4
```

This produces `src/libdosbox_nn_browsernet.so` (`.dylib` on macOS, `.dll` on
Windows). Keep it beside the native executable. `NN_BROWSER_LIBRARY` can point
to an explicit library path. Without the library, existing native networking
continues to work and browser endpoints are unavailable. Cargo and a current
Rust toolchain are required to build the companion; the emulator loads it at
runtime, so legacy platforms do not acquire a Rust link dependency.

Start the native server as usual. Enable `ipx=true` for IPXNET, or
`streamnet=true` in `[streamnet]` for StreamNet/RollbackNet. For serial use
`serial1=nullmodem sock:1 port:5000` (add `nonlocal:1` to accept remote peers).
Run `WEBNET public-hostname` in DOS to show each active endpoint and its TLS
certificate SHA-256 fingerprint. The certificate is generated when the
listener starts; copy its current fingerprint when connecting.

In the browser's Multiplayer panel, choose the matching mode and transport,
enter `https://public-hostname:port` and the fingerprint, then start. IPXNET and
RollbackNet mount the game's folder; StreamNet is a viewer and needs no copy
of the game. Nullmodem exposes the reliable connection on COM1. Its handshake
control bytes use the existing native nullmodem protocol.

The native instance opens no additional browser signaling listener. Native
UDP, WebTransport HTTP/3 and WebRTC ICE/DTLS/SCTP reuse the original UDP socket.
WebRTC exchanges SDP over a WebTransport stream on that same port and then
continues independently over its data channel. Serial uses ordered, reliable
streams/channels; the other modes preserve UDP packet boundaries and loss
semantics. Large packets are fragmented and reassembled within bounded queues.
Native peers continue to use their original wire protocols.

The web page and WASM assets can use your existing HTTP(S) website. The page
must run in a secure context (HTTPS, or localhost for development). Both
transports currently need browser WebTransport support; WebRTC also needs a
browser policy permitting direct UDP. No external STUN/TURN service is used:
the existing UDP port must be reachable directly or forwarded through the
host's router. IPv4 endpoints are supported. Set `NN_BROWSER_ORIGINS` on the
native host to a comma-separated origin allowlist if desired.

**RollbackNet compatibility:** network snapshots use a versioned field format
with fixed wire widths, logical device fields and no host pointers. The regular
64-bit native build can exchange these snapshots with the 32-bit WASM build.
The current web frontend runs one emulator instance: use `cluster=1` for shared-
machine games. Multi-copy RollbackNet clusters need additional browser worker
orchestration. Both peers must use this protocol version and matching emulated hardware,
cycles, mixer rate and game files. The callback-layout and settings checks stay
enabled. Rollback mode selects the normal CPU interpreter and common event-time
arithmetic on both targets. Local disk save files retain their existing format;
local rewind frames retain their fast in-process representation.
Games that depend on x87 precision need validation on both builds: the native
x87 and browser FPU arithmetic backends differ. Snapshot portability alone does
not make every floating-point operation bit-identical.

For example, use the following on the native host and in the browser's config:

```ini
[dosbox]
machine=svga_s3
memsize=16
[cpu]
core=normal
cycles=fixed 6000
[mixer]
rate=48000
[sblaster]
sbtype=sb16
oplemu=compat
[joystick]
joysticktype=none
[video]
forcerate=60
[streamnet]
streamnet=true
mode=rollback
```

Choose a cycle count appropriate for the game, identically on every participant.
Without a selected folder, a RollbackNet client mounts an empty writable C: for
files the host permits synchronizing. Files listed in the host's `rollback match
files` rules must already be present and match; they are never downloaded.

WASM uses direct RAM comparisons for rewind snapshots. Browser page-protection
stubs do not deliver write faults, so native write-fault tracking cannot be used
there. The WASM target reserves a 4 MiB stack for full snapshot operations and
builds with exception handling so incompatible snapshots return errors.
Emscripten selects the appropriate libpng exception/longjmp variant through
`USE_LIBPNG`; the link omits a conflicting raw `-lpng` argument.

Developer checks:

```sh
./src/dosbox-x -noconfig -tests -nogui
cargo test --locked --manifest-path src/browsernet/Cargo.toml --lib
python3 tests/portable_state_tests.py  # source emsdk to include WASM interchange
nasm -f bin tests/browsernet_serial_echo.asm -o SERIAL.COM
nasm -f bin tests/browsernet_serial_probe.asm -o PROBE.COM
nasm -f bin tests/rollbacknet_guest_probe.asm -o RBPROBE.COM
```

The DOS serial fixtures run on opposite machines: SERIAL echoes COM1, and PROBE
checks every byte value, including 00 and FF, then writes SERPASS.TXT. For browser
WebRTC, direct UDP must be permitted by browser policy; WebTransport does not use
that WebRTC policy.

The RollbackNet guest probe updates VGA memory and guest RAM from BIOS ticks and
keyboard input. After 200 ticks it writes RBPASS.BIN: three little-endian words
(value, received-key count, tick count). Use `players=2` and `autorun=RBPROBE` on
the host, then type in the browser after the graphics screen appears. Native
`NN_RB_SELFTEST=200` performs periodic rewind/replay checks; `NN_RB_TRACE=1` logs
frame hashes for comparisons. The generated layout visitors can be regenerated
with `tools/generate_portable_layouts.py --apply` using Python libclang; set
`CLANG_RESOURCE_DIR` to the matching Clang builtin include directory if needed.

NukemNet's embedded frontend expands the canvas to fit its popup or iframe at
4:3. Guest storage reports write, truncate, rename and deletion changes to the
embedder immediately, batching only mutations in the same worker turn. NukemNet
uses those events to commit browser files automatically; no save interval is
needed. Disk images retain the paged storage path rather than loading into the
WASM heap.
