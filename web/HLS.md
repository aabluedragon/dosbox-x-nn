# HLS streaming from DOSBox-X-NN WASM

Open **HLS streaming** in the standalone web frontend. In NukemNet's embedded
emulator, use **Stream**. Start the emulator, select an output and HLS type,
optionally add headers or Basic authentication, and choose **Start HLS**.
**Stop HLS** drains the encoder and publishes the final playlist.

The browser encodes H.264 and AAC in a separate worker. It uses WebCodecs for
video and native AAC when available, with a bundled WASM AAC fallback. No
FFmpeg/curl executable or external encoding service is required. The dependencies
are pinned and served locally; see [vendor/README.md](vendor/README.md).

| HLS type | Media |
| --- | --- |
| Standard | Approximately 6-second segments |
| Short segment | Approximately 1-second segments |
| LL-HLS | Approximately 2-second segments with 0.2-second CMAF parts |

LL-HLS publishes parts before complete segments. The endpoint must publish PUT
objects atomically and serve playlists without stale caching. The publisher does
not advertise blocking reload or preload requests. Completed streams publish
complete segments with `EXT-X-ENDLIST` for regular HLS playback. Actual viewing
delay depends on the origin, connection and player settings. The live LL playlist
starts after the first complete segment and the next part are available.

## Output and headers

An HTTP/HTTPS output is a PUT destination, for example
`https://example.test/live/index.m3u8`. It must accept PUT for the playlist, init
file, media segments and parts. The browser enforces CORS, HTTPS/mixed-content
rules and forbidden request headers. A different-origin endpoint must permit
OPTIONS/PUT, the web app's origin and the supplied header names.

For example, enter these lines in **Optional upload headers**:

```text
Authorization: Bearer YOUR_TOKEN
X-Stream-Key: YOUR_KEY
```

Headers and authentication are applied to every object. An explicit
Authorization header takes precedence over Basic authentication. These fields are
not saved to localStorage or included in capture status/errors. Redirects fail
rather than forwarding credentials to a different destination.

For local output, choose a writable folder in supporting browsers. Otherwise,
files are saved in the site's Origin Private File System, under the requested
relative directory (default `hls/index.m3u8`). Browser storage is not itself an
HTTP streaming server. Six complete segments remain in the live playlist, with
six additional retired segments retained locally for in-flight readers. Remote
object retention is managed by the upload server.

## Hide DOS commands

**Hide DOS commands** is off by default. When enabled it replaces DOS text screens
with black in the outgoing HLS video, including command entry, automated mount
commands, their output, and the return to DOS after a game. The local emulator
screen stays visible. Graphics and audio continue streaming.

This masks whole text screens, so text-based games are also hidden. It is not a
filter for text drawn inside a graphics-mode game or a screen recorder that
captures the surrounding browser/desktop. Native PC-98 capture is conservatively
masked while this setting is enabled. Existing buffered HLS segments already
published before enabling privacy cannot be recalled.

Native and WASM DOS commands use the same controls:

```dos
CAPTURE START --hls-type short --output https://example.test/live/index.m3u8 --hide-commands
CAPTURE HIDE-COMMANDS OFF
CAPTURE HIDE-COMMANDS ON
CAPTURE STOP
```

Omit `--hide-commands`, or use `--show-commands`, to include DOS text screens.
Native builds use their existing FFmpeg/curl encoder/upload implementation.

Same-origin embedders can use `dosboxNnRuntime.captureStart(options)`,
`captureHideCommands(true/false)`, `captureStatus()` and `captureStop()` after
runtime startup. Options include `output`, `type` (`standard`, `short`, `ll`),
`headers` (an array of `Key: Value` strings), `auth` (`username:password`),
`hideCommands`, `quality`, `maxBytes` (per object) and `maxSeconds`.
The iframe RPC exposes these same methods. `captureStop()` waits for finalization.

Up to three media objects upload concurrently. Playlist writes wait for their
media, and superseded pending playlists are skipped so a slow destination does
not create an ever-growing playlist backlog. The UI reports streaming only once
the first usable playlist is written.

Both VM-to-encoder and output queues are bounded at 32 MiB. Codec, upload or
storage failure stops streaming and reports a sanitized error while the game
continues running. Stop streaming before closing the page to finalize the stream.

## Validation

After building, run `node --test tests/hls_web_tests.mjs` for publication,
headers, queue bounds and MP4 timing checks. Native capture integration is
`python3 tests/capture_video_tests.py --binary src/dosbox-x` and requires the
FFmpeg/curl tools described in that test file.

Browser validation used Chrome with an actual DOSBox-X-NN WASM Duke3D shareware
session, a separate hls.js viewer, and FFmpeg decoding of the published H.264/AAC
media. Standard, short-segment and LL media were encoded and decoded; DOS text
masking, return to graphics, live privacy changes, local browser storage and
automatic time limits were checked. The sustained LL viewer test advanced over
30 seconds without fatal errors, but reported brief recoverable buffer stalls
with aggressive low-buffer player settings. This does not certify every browser
or Internet origin; choose a larger player buffer when smoothness takes priority.
