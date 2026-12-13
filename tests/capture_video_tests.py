#!/usr/bin/env python3
"""Capture command + actual AVI/HLS media integration tests.

Run after make: python3 tests/capture_video_tests.py [--binary src/dosbox-x]
Needs g++, nasm, ffmpeg/ffprobe, curl and openssl on the test host.
Only loopback upload servers are used; HTTPS verifies a generated test CA.
"""
import argparse
import base64
from contextlib import contextmanager
import http.server
import json
import os
from pathlib import Path
import re
import ssl
import subprocess
import sys
import tempfile
import threading
import unittest
from urllib.parse import urlsplit

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "src/dosbox-x"


def run(args, **kwargs):
    result = subprocess.run([str(x) for x in args], capture_output=True, timeout=45, **kwargs)
    if result.returncode:
        raise AssertionError(f"Process failed ({result.returncode}): {result.stderr.decode(errors='replace')}")
    return result


def probe(path):
    return json.loads(run(["ffprobe", "-v", "error", "-show_streams", "-show_format", "-of", "json", path]).stdout)


class CaptureVideoTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory(prefix="capture-build-")
        cls.addClassCleanup(cls.build.cleanup)
        cls.helper = Path(cls.build.name) / "capture-hls-fixture"
        run(["g++", "-std=c++14", "-O2", "-pthread", "-I" + str(ROOT / "include"), "-I" + str(ROOT),
             ROOT / "tests/capture_hls_fixture.cpp", ROOT / "src/hardware/capture_hls.cpp", "-o", cls.helper])
        cls.wait = Path(cls.build.name) / "WAIT.COM"
        asm = Path(cls.build.name) / "wait.asm"
        asm.write_text("""bits 16
org 100h
mov ax,0012h
int 10h
mov ax,8600h
mov cx,1
mov dx,34464
int 15h
mov ax,0013h
int 10h
mov ax,0a000h
mov es,ax
mov dx,03c8h
xor al,al
out dx,al
inc dx
mov cx,768
palette:
mov al,cl
and al,63
out dx,al
loop palette
mov bp,75
frame:
xor di,di
mov ax,bp
mov cx,32000
rep stosw
mov ax,8600h
xor cx,cx
mov dx,20000
int 15h
dec bp
jnz frame
mov ax,0003h
int 10h
mov ax,8600h
mov cx,1
mov dx,34464
int 15h
mov ax,4c00h
int 21h
""")
        run(["nasm", "-f", "bin", asm, "-o", cls.wait])

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="video capture ")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.drive = self.root / "drive"
        self.drive.mkdir()
        (self.drive / "WAIT.COM").write_bytes(self.wait.read_bytes())

    def dos(self, commands, env=None):
        conf = self.root / "capture.conf"
        conf.write_text("[sdl]\noutput=surface\n[dosbox]\nmemsize=16\nshow recorded filename=false\n"
                        "[cpu]\ncycles=fixed 10000\n[autoexec]\n@echo off\n"
                        f'mount c "{self.drive}"\nc:\n' + "\n".join(commands) + "\nexit\n")
        return run([BINARY, "-silent", "-noconfig", "-conf", conf, "-nomenu", "-nogui"], cwd=self.root, env=env)

    def log(self, name):
        return (self.drive / name).read_text(errors="replace")

    def test_avi_start_stop_and_real_audio_video(self):
        path = self.root / "recording with spaces.avi"
        self.dos([f'capture start --output "{path}" --quality 90 > START.TXT',
                  "capture status > ACTIVE.TXT", "WAIT.COM", "capture stop > STOP.TXT"])
        self.assertIn("started", self.log("START.TXT"))
        self.assertIn("Recording AVI", self.log("ACTIVE.TXT"))
        self.assertIn("Stopped AVI", self.log("STOP.TXT"))
        # Entering/leaving graphics mode must rotate files, never truncate one.
        recordings = sorted(self.root.glob("recording*.avi"))
        self.assertGreaterEqual(len(recordings), 2)
        graphics = [probe(p) for p in recordings if p.stat().st_size > 20000]
        heights = {s["height"] for p in graphics for s in p["streams"] if s["codec_name"] == "zmbv"}
        self.assertTrue({400, 480} <= heights)
        for recording in recordings:
            run(["ffmpeg", "-v", "error", "-i", recording, "-f", "null", "-"])

    def test_avi_time_limit_survives_video_mode_change(self):
        path = self.root / "timed.avi"
        self.dos([f'capture start --output "{path}" --max-time 0.4', "WAIT.COM", "capture status > END.TXT"])
        self.assertIn("maximum recording time", self.log("END.TXT"))
        duration = sum(float(probe(p)["format"].get("duration", 0)) for p in self.root.glob("timed*.avi"))
        self.assertGreater(duration, 0.3)
        self.assertLess(duration, 0.46)

    def test_default_avi_output_and_duplicate_start(self):
        self.dos(["capture start --max-time 0.3 > FIRST.TXT", "capture start > SECOND.TXT",
                  "WAIT.COM", "capture status > END.TXT"])
        self.assertIn("started", self.log("FIRST.TXT"))
        self.assertIn("already running", self.log("SECOND.TXT"))
        self.assertIn("maximum recording time", self.log("END.TXT"))
        self.assertTrue(list((self.root / "capture").glob("*.avi")))

    def test_avi_size_limit_includes_final_indexes(self):
        path = self.root / "limited.avi"
        self.dos([f'capture start --output "{path}" --max-size 128K', "WAIT.COM", "capture status > END.TXT"])
        self.assertIn("maximum file size", self.log("END.TXT"))
        for recording in self.root.glob("limited*.avi"):
            self.assertLessEqual(recording.stat().st_size, 128 * 1024)
            run(["ffmpeg", "-v", "error", "-i", recording, "-f", "null", "-"])

    def test_invalid_options_and_existing_file_do_not_start_or_overwrite(self):
        path = self.root / "existing.avi"
        path.write_bytes(b"keep this")
        self.dos([f'capture start --output "{path}" > EXIST.TXT',
                  "if errorlevel 1 echo failed> ERROR.TXT",
                  "capture start --quality 101 > QUALITY.TXT", "capture start --max-time nan > TIME.TXT",
                  "capture start --max-size 18446744073709551616G > SIZE.TXT",
                  "capture start --hls-type fake > TYPE.TXT", "capture start --output > MISSING.TXT",
                  "capture start --bogus > UNKNOWN.TXT", "capture status > END.TXT"])
        self.assertEqual(path.read_bytes(), b"keep this")
        self.assertIn("failed", self.log("ERROR.TXT"))
        self.assertIn("already exists", self.log("EXIST.TXT"))
        for name in ("QUALITY", "TIME", "SIZE", "TYPE", "MISSING", "UNKNOWN"):
            self.assertIn("CAPTURE:", self.log(name + ".TXT"))
        self.assertIn("Stopped", self.log("END.TXT"))

    def test_hls_privacy_masks_text_without_hiding_graphics(self):
        # BIOS wait in the current text mode gives capture real prompt frames.
        textwait = bytes.fromhex("b80086b90100ba a086 cd15 b8004ccd21")
        (self.drive / "TEXTWAIT.COM").write_bytes(textwait)
        for hide in [False, True]:
            target = self.root / ("private" if hide else "visible") / "index.m3u8"
            privacy = " --hide-commands" if hide else " --show-commands"
            self.dos([f'capture start --hls-type short --output "{target}"{privacy}',
                      "echo PRIVACY-SENTINEL-MOUNT-PATH", "TEXTWAIT.COM", "WAIT.COM", "capture stop"])
            pixels = run(["ffmpeg", "-v", "error", "-i", target, "-frames:v", "1", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"]).stdout
            self.assertTrue(pixels)
            if hide:
                self.assertLess(sum(pixels) / len(pixels), 2)
            else:
                self.assertGreater(sum(pixels) / len(pixels), 2)
            all_pixels = run(["ffmpeg", "-v", "error", "-i", target, "-pix_fmt", "rgb24", "-f", "rawvideo", "-"]).stdout
            self.assertGreater(max(all_pixels), 100, "graphics must remain visible")

    def test_hls_from_dos_command_and_automatic_stop(self):
        path = self.root / "dos-hls/index.m3u8"
        self.dos([f'capture start --hls-type ll --output "{path}" --max-time 0.7 > START.TXT',
                  "WAIT.COM", "capture status > END.TXT"])
        self.assertIn("started", self.log("START.TXT"))
        self.assertIn("maximum recording time", self.log("END.TXT"))
        self.check_hls(path, "ll", minimum_duration=0.5)

    def test_hls_finalizes_on_emulator_exit_without_stop(self):
        path = self.root / "shutdown/index.m3u8"
        self.dos([f'capture start --hls-type short --output "{path}"', "WAIT.COM"])
        self.check_hls(path, "short", minimum_duration=1)

    def fixture(self, path, kind, auth="", quality=0, maximum=0, encoder="", rate=25, change=0, env=None, success=True, bpp=0, blue_shift=0, headers=()):
        result = subprocess.run([str(self.helper), str(path), kind, auth, str(quality), str(maximum), encoder, str(rate), str(change), str(bpp), str(blue_shift), *headers],
                                capture_output=True, timeout=35, env=env)
        if success:
            self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        else:
            self.assertNotEqual(result.returncode, 0)
        return result

    def check_hls(self, path, kind, minimum_duration=7.8):
        manifest = path.read_text()
        self.assertTrue(manifest.startswith("#EXTM3U\n"))
        self.assertIn("#EXT-X-ENDLIST", manifest)
        info = probe(path)
        self.assertEqual({s["codec_name"] for s in info["streams"]}, {"av1", "aac"})
        self.assertGreater(float(info["format"]["duration"]), minimum_duration)
        run(["ffmpeg", "-v", "error", "-i", path, "-f", "null", "-"])
        if kind == "ll":
            self.assertIn("#EXT-X-PART:", manifest)
            target = float(re.search(r"PART-TARGET=([\d.]+)", manifest)[1])
            part_lines = [x for x in manifest.splitlines() if x.startswith("#EXT-X-PART:")]
            for line in part_lines:
                self.assertLessEqual(float(re.search(r"DURATION=([\d.]+)", line)[1]), target + 0.000001)
            # Parts themselves must contain playable CMAF fragments, not just
            # cosmetic playlist tags pointing at ordinary full segments.
            first = next(x for x in part_lines if "INDEPENDENT=YES" in x)
            part = path.parent / re.search(r'URI="([^"]+)"', first)[1]
            init = path.parent / re.search(r'#EXT-X-MAP:URI="([^"]+)"', manifest)[1]
            self.assertIn(b"cmfc", init.read_bytes()[:64])
            combined = self.root / "part.mp4"
            combined.write_bytes(init.read_bytes() + part.read_bytes())
            run(["ffmpeg", "-v", "error", "-i", combined, "-f", "null", "-"])
        else:
            self.assertNotIn("#EXT-X-PART:", manifest)
        durations = [float(x) for x in re.findall(r"#EXTINF:([\d.]+)", manifest)]
        expected = 6 if kind == "standard" else 1 if kind == "short" else 2
        if minimum_duration > expected:
            self.assertAlmostEqual(durations[0], expected, delta=0.15)
        return manifest

    def test_all_hls_types_decode_and_ll_parts_are_real(self):
        for kind in ("standard", "short", "ll"):
            with self.subTest(kind=kind):
                path = self.root / kind / "index.m3u8"
                self.fixture(path, kind)
                self.check_hls(path, kind)

    def test_hls_mode_and_refresh_change_keep_audio_video_and_canvas(self):
        path = self.root / "modes/index.m3u8"
        self.fixture(path, "ll", rate=70, change=1)
        self.check_hls(path, "ll")
        video = next(s for s in probe(path)["streams"] if s["codec_type"] == "video")
        self.assertEqual((video["width"], video["height"]), (320, 200))

    def test_hls_quality_changes_encoded_output_size(self):
        sizes = []
        for quality in (10, 95):
            path = self.root / str(quality) / "index.m3u8"
            self.fixture(path, "short", quality=quality)
            self.check_hls(path, "short")
            sizes.append(sum(p.stat().st_size for p in path.parent.glob("*.m4s")))
        self.assertGreater(sizes[1], sizes[0])

    def test_hls_rgb_and_bgr_pixel_formats_keep_colors(self):
        for bpp in (15, 16, 32):
            for blue_shift in (0, 16):
                with self.subTest(bpp=bpp, blue_shift=blue_shift):
                    path = self.root / f"pixels-{bpp}-{blue_shift}/index.m3u8"
                    self.fixture(path, "short", bpp=bpp, blue_shift=blue_shift)
                    rgb = run(["ffmpeg", "-v", "error", "-i", path, "-map", "0:v:0", "-frames:v", "1",
                               "-pix_fmt", "rgb24", "-f", "rawvideo", "-"]).stdout
                    red, green, blue = rgb[:3]
                    self.assertGreater(red, 200)
                    self.assertLess(green, 50)
                    self.assertLess(blue, 50)

    def test_hls_errors_stop_cleanly(self):
        result = self.fixture(self.root / "missing/index.m3u8", "ll", encoder="/no/such/ffmpeg", success=False)
        self.assertIn(b"Cannot start FFmpeg", result.stderr)
        result = self.fixture(self.root / "size/index.m3u8", "standard", maximum=24576, success=False)
        self.assertIn(b"max-size", result.stderr)
        self.assertTrue(all(p.stat().st_size <= 24576 for p in (self.root / "size").iterdir()))

    def test_closed_and_stalled_encoders_stop_without_sigpipe_or_hanging(self):
        result = self.fixture(self.root / "closed/index.m3u8", "ll", encoder="/bin/false", success=False)
        self.assertEqual(result.returncode, 2, "broken pipes must not kill the emulator with SIGPIPE")
        encoder = self.root / "stalled encoder"
        pidfile = self.root / "encoder.pid"
        encoder.write_text("#!/usr/bin/env python3\nimport os,time\n"
                           f"open({str(pidfile)!r},'w').write(str(os.getpid()))\ntime.sleep(60)\n")
        encoder.chmod(0o755)
        result = self.fixture(self.root / "stalled/index.m3u8", "ll", encoder=str(encoder), success=False)
        self.assertIn(b"cannot keep up", result.stderr)
        with self.assertRaises(ProcessLookupError):
            os.kill(int(pidfile.read_text()), 0)

    @contextmanager
    def uploads(self, tls=False, reject=False, redirect=False, expected_headers=None):
        destination = self.root / ("https" if tls else "http")
        destination.mkdir(exist_ok=True)
        requests = []
        expected_auth = "Basic " + base64.b64encode(b"viewer:secret").decode()
        expected_headers = expected_headers or {}
        expected_auth = expected_headers.get("Authorization", expected_auth)

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_PUT(self):
                name = Path(urlsplit(self.path).path).name
                if self.headers.get("Transfer-Encoding", "").lower() == "chunked":
                    body = bytearray()
                    while True:
                        length = int(self.rfile.readline().split(b";", 1)[0].strip(), 16)
                        if not length:
                            self.rfile.readline()
                            break
                        body.extend(self.rfile.read(length))
                        self.rfile.read(2)
                else:
                    body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
                auth = self.headers.get("Authorization")
                requests.append((name, auth, bytes(body)))
                if redirect:
                    self.send_response(307)
                    self.send_header("Location", "/another-upload-endpoint/")
                elif reject or auth != expected_auth or any(self.headers.get(k) != v for k, v in expected_headers.items()):
                    self.send_response(401)
                    self.send_header("WWW-Authenticate", 'Basic realm="capture"')
                else:
                    (destination / name).write_bytes(body)
                    self.send_response(201)
                self.send_header("Content-Length", "0")
                self.end_headers()

        class Server(http.server.ThreadingHTTPServer):
            def handle_error(self, request, client_address):
                # The untrusted-certificate test deliberately aborts TLS.
                if not isinstance(sys.exc_info()[1], (ConnectionResetError, BrokenPipeError, ssl.SSLError)):
                    super().handle_error(request, client_address)

        server = Server(("127.0.0.1", 0), Handler)
        env = dict(os.environ)
        if tls:
            cert, key = self.root / "cert.pem", self.root / "key.pem"
            run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", cert,
                 "-days", "1", "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost"])
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(cert, key)
            server.socket = context.wrap_socket(server.socket, server_side=True)
            env["CURL_CA_BUNDLE"] = str(cert)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield f'{"https" if tls else "http"}://localhost:{server.server_port}/live/index.m3u8', destination, requests, env
        finally:
            server.shutdown()
            server.server_close()
            thread.join()

    def test_http_and_https_basic_auth_upload_every_object_and_publish_live(self):
        for tls in (False, True):
            with self.subTest(tls=tls), self.uploads(tls=tls) as (url, destination, requests, env):
                self.fixture(url, "ll", auth="viewer:secret", env=env)
                self.check_hls(destination / "index.m3u8", "ll")
                self.assertTrue(all(auth and auth.startswith("Basic ") for _, auth, _ in requests))
                live = [data for name, _, data in requests if name == "index.m3u8" and b"#EXT-X-ENDLIST" not in data]
                self.assertTrue(any(b"#EXT-X-PART:" in data and b"#EXTINF:" not in data for data in live),
                                "LL parts must be published before the first full segment")
                available = set()
                targets = set()
                for name, _, data in requests:
                    if name == "index.m3u8":
                        text = data.decode()
                        targets.add(re.search(r"#EXT-X-TARGETDURATION:(\d+)", text)[1])
                        references = re.findall(r'URI="([^"]+)"', text)
                        references += [x for x in text.splitlines() if x and not x.startswith("#")]
                        self.assertTrue(set(references) <= available, "manifest published before its media")
                    else:
                        available.add(name)
                self.assertEqual(len(targets), 1, "TARGETDURATION must not change during a stream")

    def test_failed_auth_does_not_publish_or_expose_credentials(self):
        with self.uploads(reject=True) as (url, destination, _, env):
            result = self.fixture(url, "ll", auth="viewer:secret", env=env, success=False)
            self.assertIn(b"PUT failed", result.stderr)
            self.assertNotIn(b"secret", result.stderr)
            self.assertEqual(list(destination.iterdir()), [])

    def test_dos_command_uploads_hls_with_basic_auth_over_http_and_https(self):
        for tls in (False, True):
            with self.subTest(tls=tls), self.uploads(tls=tls) as (url, destination, requests, env):
                result = self.dos([f'capture start --hls-type ll --output "{url}" --auth "viewer:secret" --max-time 0.6 > START.TXT',
                                   "WAIT.COM", "capture status > END.TXT"], env=env)
                self.assertIn("started", self.log("START.TXT"))
                self.assertIn("maximum recording time", self.log("END.TXT"))
                self.check_hls(destination / "index.m3u8", "ll", minimum_duration=0.5)
                self.assertTrue(requests)
                self.assertNotIn(b"viewer:secret", result.stderr)

    def test_https_rejects_an_untrusted_certificate(self):
        with self.uploads(tls=True) as (url, destination, requests, env):
            env.pop("CURL_CA_BUNDLE", None)
            result = self.fixture(url, "ll", auth="viewer:secret", env=env, success=False)
            self.assertIn(b"TLS trust", result.stderr)
            self.assertEqual(requests, [])
            self.assertEqual(list(destination.iterdir()), [])

    def test_upload_redirect_is_not_reported_as_success(self):
        with self.uploads(redirect=True) as (url, destination, _, env):
            result = self.fixture(url, "ll", auth="viewer:secret", env=env, success=False)
            self.assertIn(b"PUT failed", result.stderr)
            self.assertEqual(list(destination.iterdir()), [])

    def test_dos_repeated_headers_and_bearer_auth_reach_every_hls_upload(self):
        for tls in (False, True):
            expected = {"Authorization": "Bearer capture-secret", "X-Upload-Key": "key: with spaces"}
            with self.subTest(tls=tls), self.uploads(tls=tls, expected_headers=expected) as (url, destination, requests, env):
                result = self.dos([f'capture start --hls-type ll --output "{url}" --header "Authorization: Bearer capture-secret" --header "X-Upload-Key: key: with spaces" --max-time 0.6 > START.TXT',
                                   "WAIT.COM", "capture status > END.TXT"], env=env)
                self.assertIn("started", self.log("START.TXT"))
                self.assertIn("maximum recording time", self.log("END.TXT"))
                self.check_hls(destination / "index.m3u8", "ll", minimum_duration=0.5)
                self.assertTrue(requests)
                self.assertTrue(all(auth == expected["Authorization"] for _, auth, _ in requests))
                self.assertNotIn(b"capture-secret", result.stderr)
                self.assertNotIn("capture-secret", self.log("END.TXT"))

    def test_explicit_authorization_header_overrides_basic_auth(self):
        expected = {"Authorization": "Bearer capture-secret", "X-Upload-Key": "another-key"}
        with self.uploads(expected_headers=expected) as (url, destination, _, env):
            self.fixture(url, "ll", auth="viewer:secret", env=env,
                         headers=["Authorization: Bearer capture-secret", "X-Upload-Key: another-key"])
            self.check_hls(destination / "index.m3u8", "ll")

    def test_invalid_upload_headers_are_rejected_without_exposing_values(self):
        with self.uploads() as (url, destination, requests, env):
            for header in ("Missing-Colon", ": no-name", "Bad Name: capture-secret", "@filename: secret",
                           "Authorization: Bearer capture-secret\r\nX-Injected: yes", "X-Test: value\x01"):
                with self.subTest(header=repr(header)):
                    result = self.fixture(url, "ll", env=env, headers=[header], success=False)
                    self.assertIn(b"Invalid --header", result.stderr)
                    self.assertNotIn(b"capture-secret", result.stderr)
            self.assertEqual(requests, [])
            self.assertEqual(list(destination.iterdir()), [])
        self.dos(['capture start --header "X-Test: value" > HEADER.TXT',
                  'capture start --hls-type ll --output "http://localhost:1/live/" --header "Bad Name: secret" > NAME.TXT',
                  "capture status > END.TXT"])
        self.assertIn("requires an HTTP or HTTPS HLS output", self.log("HEADER.TXT"))
        self.assertIn("Invalid --header", self.log("NAME.TXT"))
        self.assertIn("Stopped", self.log("END.TXT"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=Path, default=BINARY)
    args, remainder = parser.parse_known_args()
    BINARY = args.binary.resolve()
    unittest.main(argv=[__file__] + remainder)
