/* GPL-2.0-or-later: real frames/audio for the HLS integration tests. */
#include "capture_video.h"
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

int main(int argc, char **argv) {
    if (argc < 3) return 64;
    CaptureVideoOptions options;
    options.hls = true; options.output = argv[1]; options.hls_type = argv[2];
    if (argc > 3) options.auth = argv[3];
    if (argc > 4) options.quality = (unsigned)std::atoi(argv[4]);
    if (argc > 5) options.max_bytes = std::strtoull(argv[5], nullptr, 10);
    if (argc > 6 && argv[6][0]) options.ffmpeg = argv[6];
    const unsigned rate = argc > 7 ? (unsigned)std::atoi(argv[7]) : 25;
    const bool mode_change = argc > 8 && std::atoi(argv[8]);
    const unsigned pixel_format = argc > 9 ? (unsigned)std::atoi(argv[9]) : 0;
    const unsigned blue_shift = argc > 10 ? (unsigned)std::atoi(argv[10]) : 0;
    for (int i = 11; i < argc; ++i) options.headers.push_back(argv[i]);
    std::string error;
    if (!CAPTURE_HLSStart(options, error)) { std::cerr << error; return 1; }
    std::vector<uint8_t> pixels(640 * 400 * 4), palette(1024);
    palette[4] = 255; palette[9] = 255;
    unsigned long long audio_samples = 0;
    double elapsed = 0;
    for (unsigned frame = 0; frame < rate * 8; ++frame) {
        const unsigned width = mode_change && frame > rate * 4 ? 640 : 320;
        const unsigned height = width == 640 ? 400 : 200;
        const unsigned bpp = pixel_format ? pixel_format : width == 640 ? 32 : 8;
        for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < width; ++x) {
            const bool red = (x + frame) % width < width / 2;
            if (bpp == 8) pixels[y * width + x] = red ? 1 : 2;
            else if (bpp == 15 || bpp == 16) {
                const uint16_t pixel = red ? (blue_shift ? 31 : uint16_t(31 << (bpp == 16 ? 11 : 10))) : uint16_t((bpp == 16 ? 63 : 31) << 5);
                std::memcpy(&pixels[(y * width + x) * 2], &pixel, 2);
            } else {
                const auto p = (y * width + x) * 4;
                pixels[p] = blue_shift && red ? 255 : 0; pixels[p + 1] = red ? 0 : 255;
                pixels[p + 2] = !blue_shift && red ? 255 : 0; pixels[p + 3] = 0;
            }
        }
        const unsigned current_rate = mode_change && frame > rate * 4 ? rate / 2 : rate;
        elapsed += 1.0 / current_rate;
        const unsigned long long needed = (unsigned long long)std::lround(elapsed * 44100);
        std::vector<int16_t> audio((size_t)(needed - audio_samples) * 2);
        for (size_t i = 0; i < audio.size(); ++i) audio[i] = (int16_t)(std::sin((audio_samples + i / 2) * 6.28318530718 * 440 / 44100) * 4000);
        audio_samples = needed;
        CAPTURE_HLSAudio(44100, (unsigned)audio.size() / 2, audio.data());
        if (!CAPTURE_HLSImage(width, height, bpp, width * ((bpp + 7) / 8), 0, current_rate, pixels.data(), palette.data(), blue_shift)) break;
        // Run faster than real time while allowing the bounded encoder queue
        // to drain. Upload error tests exercise the real subprocess path too.
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CAPTURE_HLSStop(); error = CAPTURE_HLSError();
    if (!error.empty()) { std::cerr << error; return 2; }
    return 0;
}
