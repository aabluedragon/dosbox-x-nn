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

It needs emsdk (tested with 7.0.1; JSPI needs a recent release); source its
`emsdk_env.sh` first or point `EMSDK_DIR` at it. Switching to a different
emsdk rebuilds everything, because LTO objects from another compiler cannot be
reused. The flags it uses are worth knowing about:

- `--enable-dynrec` builds the WebAssembly recompiling core
  (`src/cpu/core_dynrec/risc_wasm.h`), see "The recompiling core" below.
- `-s JSPI` uses native stack switching rather than Asyncify instrumentation.
- `-s INITIAL_MEMORY` with no `ALLOW_MEMORY_GROWTH`: growth copies the whole
  heap, which shows up as a multi-hundred-millisecond freeze.
- `--disable-gamelink` is required, or `C_GAMELINK` routes RAM allocation
  through a library the emscripten link excludes and the machine aborts at
  boot.
- `PKG_CONFIG_LIBDIR=/nonexistent` keeps the host's pkg-config from offering
  a native SDL2 with `-framework Cocoa` in its link line.

The emsdk SDL2 port is used as shipped; nothing inside the emsdk needs
patching. SDL expects a page, so `worker.js` gives the worker a minimal
`document`, `screen` and canvas shim before it loads `dosbox-x.js`.

## Run

```sh
./serve.sh   # http://localhost:8000/ (wasm cannot load from file://)
```

Pick a folder to mount as C: (Chromium: File System Access API, read-write
with "Sync changes back to disk"; other browsers: read-only directory upload).
The config panel is written into the emulator as `dosbox-x.conf` at launch.
`cycles=max` works in the browser (NukemNet uses it): the guess moves in small steps, and up to 40 ms of missed time is
made up instead of 20 (`increaseticks()` in `src/dosbox.cpp`), since a page's worker gets the processor in larger pieces.

## The recompiling core

Two stages, both of which write WebAssembly modules at run time:

1. **Blocks** (`risc_wasm.h`): every basic block of the guest is a function of its own. Quick to make; the guest's
   registers live in memory and every jump goes from module to module.
2. **Regions** (`region_wasm.h`): a block that has run 4,000 times is compiled again together with the blocks it leads
   to, as one function: jumps between them are real branches, called routines are taken in, and registers, flags and the
   cycle counter are locals. The entry checks what the region takes for constant. Only its first block's address leads
   in, every block keeps its own function, and a region goes out of use as soon as one of its blocks changes.

The guest must not be able to tell the stages apart: the same cycle checks, order of memory accesses and state at every
exit. When adding a helper that generated code calls, give it a class in `rgn_init_classes()` (what it reads and changes);
a block that calls an unknown helper stays out of regions. Helpers that read the guest's registers only on a rare path
(FPU exceptions record their operand's address) need them written back there.

- Rarely taken branches carry a hint (`rgn_rare()`, the `metadata.code.branch_hint` section): the browser's optimiser
  then saves registers around the calls there and not on the way everything else takes. About 10% in Shadow Warrior.
- Patched code (the Build engine switches instructions a hundred times a second) is put aside with its functions and taken
  back when its bytes return.
- **Floating point in regions** (`region_fpu_wasm.h`): the x87 stack's registers are locals too. That needs the stack's
  top and which registers hold numbers to be known at every place, so a place reached with different ones becomes several
  nodes (at most `RGN_FPU_COPIES` each); where that is too much, the unit's state is written back and helpers do the work,
  as in blocks. `rgn_fpu_ops` lists what is translated. After three failed tries at one place its regions do without.
  `__drcTune.fpu = 0` switches it off. Precision is the interpreter's: this build computes with 64-bit doubles.
- An instruction that neither stage translates goes to the interpreter and ends the block, which costs far more than the
  instruction. When a game is slow, count those first: Quake left the core 150,000 times a second for `bts`/`btr`,
  Tyrian 86,000 times for `xlat` (both translated since). What is left is rare (`bsf`, `bswap`, `lss`, `rep cmps`).
- Writes to mode 13h and Mode X go to video memory directly (`VGA_QuickWriteB` and so on, `vga_memory.cpp`) instead of
  through two function tables.
- With paging on (Windows 95) the core stands aside for the interpreter, as on every platform. Its speed depends on where
  the linker puts the page tables that every memory access looks up: `paging` is kept on a page boundary (`paging.cpp`),
  since new tables elsewhere had moved it and cost Windows 95 10 to 15%. Measure a Windows 95 game too after a change.
- The display's status port (3BAh/3DAh) takes 300 ns to read; other VGA ports take none (`iohandler.cpp`). Without that a
  wait for retrace makes hundreds of thousands of reads an emulated millisecond, and the machine falls behind.

For comparisons, set on the worker's `Module`: `__drcNoRegions = 1` (blocks only), `__drcTune = {heat: …, rare: 0, …}` (the
limits in `rgn_tune`); `__drcRegions` has the statistics.

Measured in Chrome 159 on a desktop PC, December 2026, with `cycles=max`, before regions and after:

| Game | Before | After |
|------|--------|-------|
| Shadow Warrior 800x600, turning and walking, in NukemNet's web version | 36-47 pictures/s, 260-354 MIPS | 70 (the display's rate), 880-1080 MIPS |
| Quake shareware, `timedemo demo1` | 37-43 frames/s | 48-55 |
| Duke Nukem 3D shareware, in play | 289-328 MIPS | 760-930 |
| Doom shareware, in play | 377 MIPS | 917 |
| Wacky Wheels, menu | 97% of real time | 100%, frames evenly spaced |
| Necrodome shareware (Windows 95) | 82-103 MIPS | the same |

And after floating point in regions, bit tests, `xlat` and the direct writes to video memory, on the same PC under load:

| Game | Regions without them | With them |
|------|--------|-------|
| Quake shareware, `timedemo demo1` | 45 frames/s, 22.0 s | 82 frames/s, 12.6 s |
| Doom shareware, `-timedemo demo3` | 186 frames/s | 227 frames/s |
| Necrodome shareware (Windows 95) | 92 MIPS | 91 MIPS |

### Checking the core

`tests/cpu_random_program.py <seed> <16|32> <kernels> <out.asm> [def] [fp] [bt] [pg]` writes a DOS program of random
instructions (nasm makes it a .COM) that prints a checksum of registers, flags and memory per kernel. The interpreter,
blocks (`__drcNoRegions = 1`) and regions have to print the same ones with `core=normal` and `core=dynamic`; each
difference so far was a fault, several of them older than this core and in the desktop builds too. `def` keeps flags that
Intel leaves undefined out of it, `fp` adds x87 instructions, `bt` favours bit tests, `pg` runs in ring 3 with pages that
go away. Two things may differ: with `pg fp` the handler takes the unit for itself, and a page fault inside an x87
instruction runs the handler within it here; and the desktop computes with 80 bits, so `fp` compares only web builds.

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
