# Native/browser crossplay validation

Tested 10–11 December 2026, Israel time. These results cover the source changes
in this commit and the corresponding NukemNet integration. They do not publish
a new NukemNet version.

## Gameplay matrix

All **30 applicable game × mode × host-direction cases reached playable gameplay**.
The browser was a real Chrome instance on an authorized Windows laptop; native
NukemNet ran its native Linux emulator. Each match had one native and one browser
player. Checks included entering the match, movement, and controls; Doom and Duke
shots were verified using their HUD ammunition counts in representative runs.
NetKeen sprites were checked during gameplay, including scrolling and jumping.

| Game | Mode | Native hosts | Browser hosts |
| --- | --- | --- | --- |
| NetKeen CK5 | IPX | Pass | Pass |
| NetKeen CK5 | IPX-over-StreamNet | Pass | Pass |
| NetKeen CK5 | IPX-over-RollbackNet | Pass | Pass |
| Duke3D shareware 1.3d | IPX | Pass | Pass |
| Duke3D shareware 1.3d | serial nullmodem | Pass | Pass |
| Duke3D shareware 1.3d | IPX-over-StreamNet | Pass | Pass |
| Duke3D shareware 1.3d | serial-over-StreamNet | Pass | Pass |
| Duke3D shareware 1.3d | IPX-over-RollbackNet | Pass | Pass |
| Duke3D shareware 1.3d | serial-over-RollbackNet | Pass | Pass |
| Doom shareware 1.9 | IPX | Pass | Pass |
| Doom shareware 1.9 | serial nullmodem | Pass | Pass |
| Doom shareware 1.9 | IPX-over-StreamNet | Pass | Pass |
| Doom shareware 1.9 | serial-over-StreamNet | Pass | Pass |
| Doom shareware 1.9 | IPX-over-RollbackNet | Pass | Pass |
| Doom shareware 1.9 | serial-over-RollbackNet | Pass | Pass |

NetKeen's catalogue offers the three IPX variants, not serial. CK5 was used;
this matrix does not claim CK6 coverage. Direct serial runs included 9600 and
57600 baud; the paired modes also used their normal catalogue configuration.

Gameplay used direct WebRTC between the two machines. The native public endpoint
used the existing game UDP port (2150 in these tests). Automatic SDP exchange
used NukemNet commands on a private IRC test server, without a gameplay relay.
Local copy links and control sockets remained internal implementation details.
No extra public signaling listener or firewall rule was added.

The full matrix used a harness around production `launchGame`, the pair host,
room WebRTC and command handler. Additional tests mounted the production App and
used its start hook, normal IRC launch broadcast, and automatic
`clientLaunchGame`: browser-hosted Doom IPX-over-StreamNet and
IPX-over-RollbackNet, and native-hosted Doom serial-over-StreamNet and
serial-over-RollbackNet. Both sides moved and fired in those matches.

App-installed seat controls were exercised on a browser host: Take opened a local
viewer; Release closed it; moving the native viewer between copies 2 and 3 of a
three-copy Doom match preserved its native process and allowed firing in the new
copy. Live blocked-key changes were also checked: a blocked fire key left ammo
unchanged, and unblocking allowed firing again.

## Rollback startup limitation

Cross-architecture startup still requires automatic resynchronization while DOS
and the game initialize. It is not a zero-desync startup: the last native-hosted
Duke serial run needed 11 resynchronizations before gameplay. This can take
minutes on a slower connection. Representative cases then completed thousands
of checksum comparisons with unchanged desync counters while playing.
These are short interactive runs, not a long-duration soak test.

The changes fix independent failures found during those runs: portable OPL
member-function pointers, shared I/O timing, file mappings between isolated WASM
workers, progress overlays replacing SDL's game canvas, and ordinary pre-session
CPU guesses overriding RollbackNet's shared speed. The speed regression test
checks that BIOS auto-cycle guesses cannot later reduce the shared machine to
200 cycles.

## Performance

Same Windows laptop, Chrome 158.0.8127.108, Core i7-13700H, plugged into AC.
Each measurement used a fresh emulator worker, with the browser cache warm and
other test games stopped. Both engines used the same game files, `cycles=max`,
`core=dynamic`, 32 MB, SB16, and native game resolution. The baseline was
js-dos emulators package 8.5.3 (its runtime reports 8.5.2), classic DOSBox worker.
NN used the production WASM worker and audio playback. The js-dos CI baseline
emulated sound but did not connect it to an audio player, giving it a small
advantage. These measurements do not establish results on every device/browser.

Doom used 1050 tics cut from the official shareware DEMO1 replay, supplied as an
external `NNBENCH.LMP`, then `DOOM.EXE -timedemo NNBENCH`. Four alternating runs
per engine were measured using the browser's wall clock; emulator `realtics`
were not used as the timing reference. The gameplay interval begins at
`ST_Init: Init status bar` and ends at the timedemo result. NN log polling is
100 ms, so small differences should not be overinterpreted.

| Median, four runs | DOSBox-X-NN | js-dos classic |
| --- | ---: | ---: |
| Emulator startup to BENCH_START | 0.867 s | 0.189 s |
| Game initialization | 2.546 s | 0.445 s |
| Gameplay replay | 6.497 s | 8.958 s |
| BENCH_START through exit | 9.047 s | 9.409 s |
| Entire fresh-worker run | 9.915 s | 9.629 s |

The gameplay replay took **27.5% less wall time** in NN. Startup is still
slower: the entire short test is about 3% slower than classic js-dos. The browser
worker now uses DOSBox-X's existing `-fastlaunch` option to skip the BIOS logo and
welcome banner; this reduced NN's measured emulator startup from about 1.87 s
to about 0.87 s. This does not bypass game initialization.

NetKeen CK5 was also run locally with `NETKEEN -ext ck5 -server -nodes 1`.
Two motion/jump runs produced approximately 29 changed pictures/s in both engines
(NN 28.64, 28.91; js-dos 29.14, 29.43). This is near parity in this capped workload,
not proof that NN is faster in NetKeen: their redraw counters differ and the
movement sequence is not a deterministic replay.

Duke's same rooftop scene was checked with `DUKE3D /v1 /l1 /s1 /m`. NN's
presentation counter showed about 51–53 frames/s; classic js-dos's DNRATE display
showed about 36. These are different counters, so this is supporting observation,
not a precise throughput ratio. The Doom replay is the primary quantitative
performance comparison.

The WASM improvements preserve self-modifying 16-bit code correctness, use SIMD
for rollback RAM comparisons, restore CPU timing measurements, avoid hidden-copy
audio playback while still draining their mixer rings, and allow bounded heap
growth for snapshots. They are emulator/runtime changes, not game executable
patches.

## Repeatable checks

Build the native emulator and WASM runtime first. Source emsdk so the Python
codec, I/O and memory tests also run their WASM variants.

```sh
python3 tests/cycle_authority_tests.py
python3 tests/portable_state_tests.py
python3 tests/portable_machine_tests.py
python3 tests/io_delay_tests.py
python3 tests/memory_equal_tests.py
python3 tests/browsernet_client_tests.py
node tests/browserhost_tests.mjs
```

The actual native WebRTC IPX/UART suite needs the browser transport library built
with Cargo (set `CARGO_TARGET_DIR` to that build when using a nondefault location).
It passed all four cases; browser host tests passed 9/9. NukemNet's
`npm run test:dosbox-netplay` passed 43/43; `npm run typecheck` and the production
`npm run build` passed. Native and WASM builds completed successfully.
The 16-bit self-modifying code fixture also produced its expected sum/flags in
native and WASM execution without unbounded JIT recompilation.

Raw local screenshots/logs and the private-device harness were kept outside the
repositories. [crossplay-results.json](crossplay-results.json) contains sanitized
case results and per-run timings; game data, device credentials and room secrets
are excluded. No release/version publishing is part of this validation.
