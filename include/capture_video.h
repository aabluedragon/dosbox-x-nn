/* Command-controlled video capture. GPL-2.0-or-later. */
#ifndef DOSBOX_CAPTURE_VIDEO_H
#define DOSBOX_CAPTURE_VIDEO_H

#include <cstdint>
#include <string>
#include <vector>

struct CaptureVideoOptions {
    std::string output;
    uint64_t max_bytes = 0;
    double max_seconds = 0;
    unsigned quality = 0; // 0 = codec default; otherwise 1..100
    bool hls = false;
    bool hide_commands = false; // Mask DOS text screens in the outgoing capture only
    std::string hls_type = "standard";
    unsigned max_fps = 0; // HLS: at most about this many frames a second (0 = the video mode's own rate)
    std::string codec = "av1"; // HLS picture format: av1 (FFmpeg's libsvtav1) or hevc (libx265). No H.264.
    std::string auth; // HTTP Basic username:password, never included in status/logs
    std::vector<std::string> headers; // Repeatable HTTP headers, also kept out of logs
    std::string ffmpeg = "ffmpeg";
    std::string curl = "curl";
};

/* nukemnet: started over NukemNet's control channel (its own player's stream), which secure mode does not refuse:
 * secure mode keeps guest programs from host files, and this output is NukemNet's, not the guest's. */
bool CAPTURE_CommandStart(const CaptureVideoOptions &options, std::string &error, bool nukemnet = false);
bool CAPTURE_CommandStop(std::string &error);
std::string CAPTURE_CommandStatus();
void CAPTURE_SetHideCommands(bool hide);

// The HLS encoder runs outside the emulation thread. These functions copy
// bounded input; backpressure stops capture instead of growing memory forever.
bool CAPTURE_HLSStart(const CaptureVideoOptions &options, std::string &error);
void CAPTURE_HLSStop();
bool CAPTURE_HLSImage(unsigned width, unsigned height, unsigned bpp,
                      unsigned pitch, unsigned flags, double fps,
                      const uint8_t *data, const uint8_t *palette,
                      unsigned blue_shift = 0, bool private_frame = false);
void CAPTURE_HLSAudio(unsigned rate, unsigned samples, const int16_t *data);
std::string CAPTURE_HLSError();

#endif
