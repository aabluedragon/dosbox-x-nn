/* HLS/CMAF capture and HTTP PUT publishing. GPL-2.0-or-later.
 * FFmpeg encodes a non-seekable AVI pipe into fragmented MP4. We package the
 * fragments ourselves: FFmpeg's HLS muxer does not generate Apple's EXT-X-PART.
 * No command shell is involved in launching either helper.
 */
#include "capture_video.h"
#include "config.h"

#include <cmath>
#if defined(C_EMSCRIPTEN)
#include <emscripten.h>
#include <cstdlib>

EM_JS(int, web_hls_start, (const char *output, const char *type, const char *auth, const char *headers, unsigned quality, double max_bytes, double max_seconds), {
    if (!Module.nnHls) return 0;
    return Module.nnHls.start({output:UTF8ToString(output),type:UTF8ToString(type),auth:UTF8ToString(auth),headers:UTF8ToString(headers).split('\n').filter(Boolean),quality,maxBytes:max_bytes,maxSeconds:max_seconds}) ? 1 : 0;
});
EM_JS(void, web_hls_stop, (), { Module.nnHls?.stop(); });
EM_JS(char *, web_hls_error, (), { return stringToNewUTF8(Module.nnHls?.error || ''); });
EM_JS(int, web_hls_image, (unsigned w,unsigned h,unsigned bpp,unsigned pitch,unsigned flags,double fps,const uint8_t *data,const uint8_t *pal,unsigned blue,int hidden), {
    return Module.nnHls?.image(w,h,bpp,pitch,flags,fps,data,pal,blue,!!hidden) ? 1 : 0;
});

bool CAPTURE_HLSStart(const CaptureVideoOptions &options, std::string &error) {
    std::string headers;
    for (const auto &header : options.headers) {
        if (header.find_first_of("\r\n") != std::string::npos) { error="Invalid HTTP header."; return false; }
        if (!headers.empty()) headers+='\n'; headers+=header;
    }
    if (!web_hls_start(options.output.c_str(),options.hls_type.c_str(),options.auth.c_str(),headers.c_str(),options.quality,double(options.max_bytes),options.max_seconds)) {
        error="Browser HLS could not start. Stop the previous stream first."; return false;
    }
    return true;
}
void CAPTURE_HLSStop() { web_hls_stop(); }
bool CAPTURE_HLSImage(unsigned w,unsigned h,unsigned bpp,unsigned pitch,unsigned flags,double fps,const uint8_t *data,const uint8_t *pal,unsigned blue,bool hidden) {
    return web_hls_image(w,h,bpp,pitch,flags,fps,data,pal,blue,hidden)!=0;
}
// PCM is copied by the existing browser mixer pump, independent of local playback.
void CAPTURE_HLSAudio(unsigned,unsigned,const int16_t *) {}
std::string CAPTURE_HLSError() { char *p=web_hls_error();std::string error(p);std::free(p);return error; }

extern "C" {
EMSCRIPTEN_KEEPALIVE int EMWORKER_CaptureStart(const char *output,const char *type,const char *auth,const char *headers,unsigned quality,double max_bytes,double max_seconds,int hide) {
    CaptureVideoOptions options;options.hls=true;options.output=output;options.hls_type=type;options.auth=auth;
    options.quality=quality;options.hide_commands=hide!=0;
    if(!std::isfinite(max_bytes)||max_bytes<0||max_bytes>9007199254740991.0)return 0;
    options.max_bytes=uint64_t(max_bytes);options.max_seconds=max_seconds;
    std::string lines(headers);size_t pos=0;
    while(pos<lines.size()){auto end=lines.find('\n',pos);options.headers.push_back(lines.substr(pos,end-pos));if(end==std::string::npos)break;pos=end+1;}
    std::string error;return CAPTURE_CommandStart(options,error)?1:0;
}
EMSCRIPTEN_KEEPALIVE int EMWORKER_CaptureStop() { std::string error;return CAPTURE_CommandStop(error)?1:0; }
EMSCRIPTEN_KEEPALIVE void EMWORKER_CapturePrivacy(int hide) { CAPTURE_SetHideCommands(hide!=0); }
EMSCRIPTEN_KEEPALIVE const char *EMWORKER_CaptureStatus() { static std::string status;status=CAPTURE_CommandStatus();return status.c_str(); }
}
#else
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>
#include <sys/stat.h>

#if defined(WIN32)
#include <windows.h>
#elif !defined(C_EMSCRIPTEN) && !defined(C_IOS) && !defined(C_HX_DOS) && !defined(OS2)
#define CAPTURE_POSIX_PROCESS 1
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace {
// The same picture quality as x264 (ultrafast) at a CRF, measured on a 640x480 game in motion (SSIM): SVT-AV1 preset 10
// at CRF + 14 is 57% of its size, x265 superfast at CRF - 1 is 68%.
const int CRF_AV1 = 14, CRF_HEVC = -1;
using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;

// A child with a pipe in each direction and bounded shutdown. The writer and
// reader belong to separate threads so encoding/upload cannot block emulation.
class Process {
#if defined(WIN32)
    HANDLE process = nullptr, input = nullptr, output = nullptr;
    static std::string quote(const std::string &s) {
        std::string out = "\"";
        unsigned slashes = 0;
        for (char c : s) {
            if (c == '\\') { ++slashes; continue; }
            out.append(c == '"' ? 2 * slashes + 1 : slashes, '\\');
            out += c; slashes = 0;
        }
        out.append(2 * slashes, '\\');
        return out + '"';
    }
#elif defined(CAPTURE_POSIX_PROCESS)
    pid_t pid = -1;
    int input = -1, output = -1;
#endif
public:
    ~Process() { finish(0); }
    bool start(const std::vector<std::string> &args) {
#if defined(WIN32)
        SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
        HANDLE in_read = nullptr, out_write = nullptr;
        if (!CreatePipe(&in_read, &input, &sa, 0)) return false;
        if (!CreatePipe(&output, &out_write, &sa, 0)) { CloseHandle(in_read); closeInput(); return false; }
        SetHandleInformation(input, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(output, HANDLE_FLAG_INHERIT, 0);
        HANDLE null = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
        STARTUPINFOA si = {}; si.cb = sizeof(si); si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = in_read; si.hStdOutput = out_write; si.hStdError = null;
        // A bare program name is looked for on the PATH only: CreateProcess would first take one from the current
        // folder, which is the game's, so a game folder could bring its own "ffmpeg.exe" or "curl.exe".
        std::vector<std::string> resolved(args);
        if (!resolved.empty() && resolved[0].find_first_of("\\/:") == std::string::npos) {
            char found[MAX_PATH * 2] = {};
            const char *path = getenv("PATH");
            const DWORD n = path != nullptr ? SearchPathA(path, resolved[0].c_str(), ".exe", sizeof(found), found, nullptr) : 0;
            if (n == 0 || n >= sizeof(found)) { CloseHandle(in_read); CloseHandle(out_write); CloseHandle(null); closeInput(); closeOutput(); return false; }
            resolved[0] = found;
        }
        std::string command;
        for (const auto &arg : resolved) { if (!command.empty()) command += ' '; command += quote(arg); }
        std::vector<char> line(command.begin(), command.end()); line.push_back(0);
        PROCESS_INFORMATION pi = {};
        const bool ok = CreateProcessA(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0;
        CloseHandle(in_read); CloseHandle(out_write); CloseHandle(null);
        if (!ok) { closeInput(); closeOutput(); return false; }
        process = pi.hProcess; CloseHandle(pi.hThread); return true;
#elif defined(CAPTURE_POSIX_PROCESS)
        int in[2], out[2];
        if (pipe(in)) return false;
        if (pipe(out)) { close(in[0]); close(in[1]); return false; }
        for (int fd : {in[0], in[1], out[0], out[1]}) fcntl(fd, F_SETFD, FD_CLOEXEC);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, in[0], STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        std::vector<char *> argv;
        for (const auto &arg : args) argv.push_back(const_cast<char *>(arg.c_str()));
        argv.push_back(nullptr);
        const int result = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        close(in[0]); close(out[1]);
        if (result) { close(in[1]); close(out[0]); pid = -1; return false; }
        input = in[1]; output = out[0]; return true;
#else
        (void)args; return false;
#endif
    }
    bool write(const Bytes &bytes) {
        size_t pos = 0;
        while (pos < bytes.size()) {
#if defined(WIN32)
            DWORD n = 0;
            if (!WriteFile(input, bytes.data() + pos, (DWORD)std::min<size_t>(bytes.size() - pos, 65536), &n, nullptr) || !n) return false;
#elif defined(CAPTURE_POSIX_PROCESS)
            // SIGPIPE is blocked in the owning writer thread, not process-wide.
            const ssize_t n = ::write(input, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
#else
            return false;
#endif
#if defined(WIN32) || defined(CAPTURE_POSIX_PROCESS)
            pos += (size_t)n;
#endif
        }
        return true;
    }
    bool read(uint8_t *data, size_t length) {
        size_t pos = 0;
        while (pos < length) {
#if defined(WIN32)
            DWORD n = 0;
            if (!ReadFile(output, data + pos, (DWORD)std::min<size_t>(length - pos, 65536), &n, nullptr) || !n) return false;
#elif defined(CAPTURE_POSIX_PROCESS)
            const ssize_t n = ::read(output, data + pos, length - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
#else
            return false;
#endif
#if defined(WIN32) || defined(CAPTURE_POSIX_PROCESS)
            pos += (size_t)n;
#endif
        }
        return true;
    }
    void closeInput() {
#if defined(WIN32)
        if (input) { CloseHandle(input); input = nullptr; }
#elif defined(CAPTURE_POSIX_PROCESS)
        if (input >= 0) { close(input); input = -1; }
#endif
    }
    void closeOutput() {
#if defined(WIN32)
        if (output) { CloseHandle(output); output = nullptr; }
#elif defined(CAPTURE_POSIX_PROCESS)
        if (output >= 0) { close(output); output = -1; }
#endif
    }
    void terminate() {
#if defined(WIN32)
        if (process) TerminateProcess(process, 1);
#elif defined(CAPTURE_POSIX_PROCESS)
        if (pid > 0) kill(pid, SIGKILL);
#endif
    }
    bool finish(unsigned milliseconds) {
        closeInput();
        bool ok = false;
#if defined(WIN32)
        if (process) {
            if (WaitForSingleObject(process, milliseconds) != WAIT_OBJECT_0) terminate();
            WaitForSingleObject(process, INFINITE);
            DWORD status = 1; GetExitCodeProcess(process, &status); ok = status == 0;
            CloseHandle(process); process = nullptr;
        }
#elif defined(CAPTURE_POSIX_PROCESS)
        if (pid > 0) {
            const auto deadline = Clock::now() + std::chrono::milliseconds(milliseconds);
            int status = 0; pid_t result;
            do {
                result = waitpid(pid, &status, WNOHANG);
                if (result == pid || (result < 0 && errno != EINTR)) break;
                if (Clock::now() >= deadline) { terminate(); do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR); break; }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            } while (true);
            ok = result == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
            pid = -1;
        }
#endif
        closeOutput(); return ok;
    }
};

void blockPipeSignal() {
#if defined(CAPTURE_POSIX_PROCESS)
    sigset_t set; sigemptyset(&set); sigaddset(&set, SIGPIPE); pthread_sigmask(SIG_BLOCK, &set, nullptr);
#endif
}
void le16(Bytes &b, uint16_t n) { b.push_back(uint8_t(n)); b.push_back(uint8_t(n >> 8)); }
void le32(Bytes &b, uint32_t n) { le16(b, uint16_t(n)); le16(b, uint16_t(n >> 16)); }
uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
void text(Bytes &b, const char *s) { b.insert(b.end(), s, s + 4); }
void chunk(Bytes &out, const char *tag, const Bytes &data) {
    text(out, tag); le32(out, (uint32_t)data.size()); out.insert(out.end(), data.begin(), data.end()); if (data.size() & 1) out.push_back(0);
}
Bytes aviHeader(unsigned width, unsigned height, double fps, unsigned audio_rate) {
    Bytes main, video, audio, fmt, strh, hdrl, out;
    for (uint32_t n : {uint32_t(1000000 / fps), 0u, 0u, 0x100u, 0u, 0u, 2u, 0u, width, height, 0u, 0u, 0u, 0u}) le32(main, n);
    text(video, "strl"); text(strh, "vids"); text(strh, "DIB ");
    for (uint32_t n : {0u, 0u, 0u, 1000000u, uint32_t(fps * 1000000), 0u, 0u, width * height * 3, 0xffffffffu, 0u}) le32(strh, n);
    le16(strh, 0); le16(strh, 0); le16(strh, uint16_t(width)); le16(strh, uint16_t(height)); chunk(video, "strh", strh);
    le32(fmt, 40); le32(fmt, width); le32(fmt, height); le16(fmt, 1); le16(fmt, 24);
    for (uint32_t n : {0u, ((width * 3 + 3) & ~3u) * height, 0u, 0u, 0u, 0u}) le32(fmt, n);
    chunk(video, "strf", fmt); fmt.clear(); strh.clear();
    text(audio, "strl"); text(strh, "auds");
    for (uint32_t n : {0u, 0u, 0u, 0u, 4u, audio_rate * 4, 0u, 0u, 0u, 0xffffffffu, 4u, 0u, 0u}) le32(strh, n);
    chunk(audio, "strh", strh);
    le16(fmt, 1); le16(fmt, 2); le32(fmt, audio_rate); le32(fmt, audio_rate * 4); le16(fmt, 4); le16(fmt, 16); chunk(audio, "strf", fmt);
    text(hdrl, "hdrl"); chunk(hdrl, "avih", main); chunk(hdrl, "LIST", video); chunk(hdrl, "LIST", audio);
    text(out, "RIFF"); le32(out, 0xffffffffu); text(out, "AVI "); chunk(out, "LIST", hdrl);
    text(out, "LIST"); le32(out, 0xffffffffu); text(out, "movi"); return out;
}

struct Box { size_t start, size, header; std::string type; };
std::vector<Box> boxes(const Bytes &b, size_t begin, size_t end) {
    std::vector<Box> result;
    while (begin + 8 <= end) {
        uint64_t size = be32(&b[begin]); size_t header = 8;
        if (size == 1) { if (begin + 16 > end) break; size = uint64_t(be32(&b[begin + 8])) << 32 | be32(&b[begin + 12]); header = 16; }
        if (size < header || size > end - begin) break;
        result.push_back({begin, (size_t)size, header, std::string((const char *)&b[begin + 4], 4)}); begin += (size_t)size;
    }
    return result;
}

class HLS {
    CaptureVideoOptions options;
    Process encoder;
    std::thread writer, reader;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Bytes> queue;
    size_t queued = 0;
    bool ending = false;
    std::atomic<bool> failed{false}, writer_done{false}, reader_done{false};
    std::string error;
    unsigned width = 0, height = 0, audio_rate = 0;
    double fps = 0, elapsed = 0;
    uint64_t frames = 0;
    Bytes pending_audio;
    std::string base, playlist, prefix, query;
    bool remote = false;
    double segment_time = 6, part_time = 0.2;
    uint32_t video_track = 0, timescale = 0, default_duration = 0;
    struct Part { std::string name; double duration; bool independent; };
    struct Segment { std::string name; double duration; std::vector<Part> parts; };
    std::vector<Segment> segments;
    std::vector<Part> parts;
    Bytes segment;
    double duration = 0;
    uint64_t number = 0;
    std::string init_name;

    void fail(const char *message) {
        { std::lock_guard<std::mutex> lock(mutex); if (error.empty()) error = message; failed = true; }
        changed.notify_all(); encoder.terminate();
    }
    bool enqueue(Bytes b) {
        std::lock_guard<std::mutex> lock(mutex);
        if (failed || ending) return false;
        // Room for about 3 seconds of raw frames (at least 32 MiB, at most 512 MiB): AV1 and H.265 encoders take frames
        // in bursts, and a busy computer can hold FFmpeg up for a moment (640x400 at 70 Hz is 54 MB a second).
        const size_t limit = (size_t)std::min<uint64_t>(512u * 1024u * 1024u, std::max<uint64_t>(32u * 1024u * 1024u, (uint64_t)(double(width) * height * 3 * fps * 3)));
        if (queued + b.size() > limit) {
            error = "HLS encoder/upload cannot keep up (3 seconds of frames are waiting)."; failed = true; changed.notify_all(); encoder.terminate(); return false;
        }
        queued += b.size(); queue.push_back(std::move(b)); changed.notify_one(); return true;
    }
    std::string url(const std::string &name) const { return base + name + query; }
    bool publish(const std::string &name, const Bytes &bytes) {
        if (options.max_bytes && bytes.size() > options.max_bytes) { fail("HLS object exceeds --max-size; capture stopped."); return false; }
        if (remote) {
            Process upload;
            std::vector<std::string> args = {options.curl, "--silent", "--fail", "--connect-timeout", "3", "--max-time", "8", "--request", "PUT", "--upload-file", "-", "--header", "Expect:", "--output", "/dev/null"};
#if defined(WIN32)
            args.back() = "NUL";
#endif
            args.push_back("--write-out"); args.push_back("%{http_code}");
            if (!options.auth.empty()) { args.push_back("--basic"); args.push_back("--user"); args.push_back(options.auth); }
            for (const auto &header : options.headers) { args.push_back("--header"); args.push_back(header); }
            args.push_back("--url"); args.push_back(url(name));
            if (!upload.start(args) || !upload.write(bytes)) { fail("HLS HTTP/HTTPS PUT failed (check endpoint, authentication and TLS trust)."); return false; }
            upload.closeInput();
            uint8_t status[3] = {};
            const bool accepted = upload.read(status, sizeof(status)) && status[0] == '2';
            const bool finished = upload.finish(9000);
            // curl considers a non-followed redirect successful; a publisher
            // must receive a 2xx response before referencing the uploaded file.
            if (!accepted || !finished) { fail("HLS HTTP/HTTPS PUT failed (check endpoint, authentication and TLS trust)."); return false; }
            return true;
        }
        const std::string path = base + name, temp = path + ".tmp";
        std::ofstream file(temp, std::ios::binary | std::ios::trunc);
        file.write((const char *)bytes.data(), (std::streamsize)bytes.size()); file.close();
        if (!file) { fail("Could not write HLS output."); return false; }
#if defined(WIN32)
        if (!MoveFileExA(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { fail("Could not publish HLS output."); return false; }
#else
        if (std::rename(temp.c_str(), path.c_str())) { fail("Could not publish HLS output."); return false; }
#endif
        return true;
    }
    bool manifest(bool end) {
        std::ostringstream s; s << std::fixed << std::setprecision(6);
        s << "#EXTM3U\n#EXT-X-VERSION:" << (options.hls_type == "ll" ? 9 : 7)
          << "\n#EXT-X-TARGETDURATION:" << (unsigned)std::ceil(segment_time + 1)
          << "\n#EXT-X-MEDIA-SEQUENCE:0\n#EXT-X-PLAYLIST-TYPE:EVENT\n#EXT-X-MAP:URI=\"" << init_name << "\"\n";
        if (options.hls_type == "ll") {
            s << "#EXT-X-PART-INF:PART-TARGET=" << part_time
              << "\n#EXT-X-SERVER-CONTROL:PART-HOLD-BACK=" << part_time * 3 << "\n";
        }
        const auto append_parts = [&](const std::vector<Part> &list) {
            for (const auto &p : list) s << "#EXT-X-PART:DURATION=" << p.duration << ",URI=\"" << p.name << "\"" << (p.independent ? ",INDEPENDENT=YES" : "") << '\n';
        };
        for (size_t i = 0; i < segments.size(); ++i) {
            const auto &seg = segments[i];
            // Older parts may be omitted once their complete segments exist.
            if (options.hls_type == "ll" && i + 3 >= segments.size()) append_parts(seg.parts);
            s << "#EXTINF:" << seg.duration << ",\n" << seg.name << '\n';
        }
        if (options.hls_type == "ll") append_parts(parts);
        if (end) s << "#EXT-X-ENDLIST\n";
        const auto str = s.str(); return publish(playlist, Bytes(str.begin(), str.end()));
    }
    bool finishSegment() {
        if (segment.empty()) return true;
        const std::string name = prefix + "-s" + std::to_string(number++) + ".m4s";
        if (!publish(name, segment)) return false;
        segments.push_back({name, duration, parts}); segment.clear(); parts.clear(); duration = 0;
        return manifest(false);
    }
    void parseInit(const Bytes &b) {
        for (const auto &moov : boxes(b, 0, b.size())) if (moov.type == "moov") {
            for (const auto &trak : boxes(b, moov.start + moov.header, moov.start + moov.size)) if (trak.type == "trak") {
                uint32_t id = 0, scale = 0; bool video = false;
                for (const auto &t : boxes(b, trak.start + trak.header, trak.start + trak.size)) {
                    const size_t p = t.start + t.header;
                    if (t.type == "tkhd" && t.size >= t.header + 24) id = be32(&b[p + (b[p] ? 20 : 12)]);
                    if (t.type == "mdia") for (const auto &m : boxes(b, p, t.start + t.size)) {
                        const size_t q = m.start + m.header;
                        if (m.type == "mdhd" && m.size >= m.header + 24) scale = be32(&b[q + (b[q] ? 20 : 12)]);
                        if (m.type == "hdlr" && m.size >= m.header + 12) video = !memcmp(&b[q + 8], "vide", 4);
                    }
                }
                if (video) { video_track = id; timescale = scale; }
            }
            for (const auto &mvex : boxes(b, moov.start + moov.header, moov.start + moov.size)) if (mvex.type == "mvex") {
                for (const auto &t : boxes(b, mvex.start + mvex.header, mvex.start + mvex.size)) if (t.type == "trex" && t.size >= t.header + 24 && be32(&b[t.start + t.header + 4]) == video_track)
                    default_duration = be32(&b[t.start + t.header + 12]);
            }
        }
    }
    bool fragmentInfo(const Bytes &b, double &seconds, bool &independent) {
        uint64_t ticks = 0;
        for (const auto &moof : boxes(b, 0, b.size())) if (moof.type == "moof") {
            for (const auto &traf : boxes(b, moof.start + moof.header, moof.start + moof.size)) if (traf.type == "traf") {
                uint32_t track = 0, sample_duration = default_duration, sample_flags = 0;
                for (const auto &t : boxes(b, traf.start + traf.header, traf.start + traf.size)) {
                    size_t p = t.start + t.header, end = t.start + t.size;
                    if (p + 8 > end) continue;
                    const uint32_t flags = be32(&b[p]) & 0xffffffu;
                    if (t.type == "tfhd") {
                        track = be32(&b[p + 4]); p += 8;
                        if (flags & 1) p += 8;
                        if (flags & 2) p += 4;
                        if ((flags & 8) && p + 4 <= end) { sample_duration = be32(&b[p]); p += 4; }
                        if (flags & 16) p += 4;
                        if ((flags & 32) && p + 4 <= end) sample_flags = be32(&b[p]);
                    }
                    if (t.type == "trun" && track == video_track) {
                        const uint32_t count = be32(&b[p + 4]); p += 8;
                        if (flags & 1) p += 4;
                        uint32_t first_flags = sample_flags;
                        if ((flags & 4) && p + 4 <= end) { first_flags = be32(&b[p]); p += 4; }
                        if (count > 100000) return false;
                        for (uint32_t i = 0; i < count; ++i) {
                            uint32_t d = sample_duration, f = i == 0 ? first_flags : sample_flags;
                            if (flags & 0x100) { if (p + 4 > end) return false; d = be32(&b[p]); p += 4; }
                            if (flags & 0x200) p += 4;
                            if (flags & 0x400) { if (p + 4 > end) return false; f = be32(&b[p]); p += 4; }
                            if (flags & 0x800) p += 4;
                            if (p > end) return false;
                            if (!ticks) independent = !(f & 0x10000);
                            ticks += d;
                        }
                    }
                }
            }
        }
        seconds = timescale ? double(ticks) / timescale : 0;
        return seconds > 0 && seconds < 30;
    }
    void readOutput() {
        blockPipeSignal();
        Bytes init, fragment;
        while (!failed) {
            uint8_t header[16];
            if (!encoder.read(header, 8)) break;
            uint64_t size = be32(header); size_t h = 8;
            if (size == 1) { if (!encoder.read(header + 8, 8)) break; size = uint64_t(be32(header + 8)) << 32 | be32(header + 12); h = 16; }
            if (size < h || size > 32u * 1024u * 1024u) { fail("Invalid or oversized MP4 fragment from encoder."); break; }
            Bytes box(header, header + h); box.resize((size_t)size);
            if (!encoder.read(box.data() + h, (size_t)size - h)) { fail("Incomplete MP4 fragment from encoder."); break; }
            const std::string type((const char *)header + 4, 4);
            if (type == "ftyp" || type == "moov") {
                init.insert(init.end(), box.begin(), box.end());
                if (type == "moov") {
                    parseInit(init);
                    if (!video_track || !timescale) { fail("Encoder produced no video track."); break; }
                    if (!publish(init_name, init)) break;
                }
            } else if (type == "moof") fragment = std::move(box);
            else if (type == "mdat" && !fragment.empty()) {
                fragment.insert(fragment.end(), box.begin(), box.end());
                double seconds = 0; bool independent = false;
                if (!fragmentInfo(fragment, seconds, independent)) { fail("Could not determine MP4 fragment duration."); break; }
                if (independent && duration >= segment_time - 0.1 && !finishSegment()) break;
                if (options.hls_type == "ll") {
                    // PART-TARGET cannot change within a playlist. We request
                    // fragments slightly below it to allow frame quantization.
                    if (seconds > part_time + 0.000001) { fail("Encoder exceeded LL-HLS partial segment duration."); break; }
                    const std::string name = prefix + "-p" + std::to_string(number) + "-" + std::to_string(parts.size()) + ".m4s";
                    if (!publish(name, fragment)) break;
                    parts.push_back({name, seconds, independent});
                }
                segment.insert(segment.end(), fragment.begin(), fragment.end()); duration += seconds; fragment.clear();
                if (segment.size() > 32u * 1024u * 1024u) { fail("HLS segment exceeds 32 MiB memory limit."); break; }
                if (options.hls_type == "ll" && !manifest(false)) break;
            }
        }
        if (!failed) {
            if (!fragment.empty()) fail("Encoder ended inside an MP4 fragment.");
            else if (segments.empty() && segment.empty()) fail("Encoder produced no media (FFmpeg needs libsvtav1 for AV1, libx265 for H.265).");
            else if (finishSegment()) manifest(true);
        }
        reader_done = true;
    }
public:
    explicit HLS(const CaptureVideoOptions &o) : options(o) {}
    ~HLS() { stop(); }
    bool prepare(std::string &err) {
#if !defined(WIN32) && !defined(CAPTURE_POSIX_PROCESS)
        err = "HLS helper processes are unavailable on this platform."; return false;
#endif
        std::string path = options.output;
        remote = path.compare(0, 7, "http://") == 0 || path.compare(0, 8, "https://") == 0;
        if (!options.headers.empty() && !remote) { err = "--header requires an HTTP or HTTPS HLS output."; return false; }
        for (const auto &header : options.headers) {
            const auto colon = header.find(':');
            bool valid = colon != std::string::npos && colon != 0;
            for (size_t i = 0; valid && i < header.size(); ++i) {
                const unsigned char c = (unsigned char)header[i];
                if (i < colon) {
                    // HTTP field-name is an ASCII token. In particular, do
                    // not let curl interpret @filename as a header file.
                    valid = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || (c != 0 && strchr("!#$%&'*+-.^_`|~", c) != nullptr);
                } else if (i > colon) valid = (c >= 32 && c != 127) || c == '\t';
            }
            if (!valid) { err = "Invalid --header; use a valid field name followed by ': value', without control characters."; return false; }
        }
        if (remote) {
            const auto q = path.find('?'); if (q != std::string::npos) { query = path.substr(q); path.resize(q); }
            const auto authority = path.find('/', path.find("://") + 3);
            if (authority == std::string::npos) path += '/';
        }
        if (path.empty() || path.back() == '/' || path.back() == '\\') path += "index.m3u8";
        if (path.size() < 5 || path.substr(path.size() - 5) != ".m3u8") path += "/index.m3u8";
        const auto slash = path.find_last_of("/\\");
        base = slash == std::string::npos ? "" : path.substr(0, slash + 1);
        playlist = slash == std::string::npos ? path : path.substr(slash + 1);
        if (playlist.find_first_of("\"\r\n#%") != std::string::npos || playlist.empty()) { err = "HLS playlist name contains unsupported characters."; return false; }
        if (!remote && !base.empty()) {
            // Create nested host directories, without invoking a shell.
            for (size_t i = 1; i <= base.size(); ++i) if (i == base.size() || base[i] == '/' || base[i] == '\\') {
                const std::string dir = base.substr(0, i);
#if defined(WIN32)
                CreateDirectoryA(dir.c_str(), nullptr);
#elif defined(CAPTURE_POSIX_PROCESS)
                mkdir(dir.c_str(), 0755);
#endif
            }
            struct stat st = {};
            if (stat(base.c_str(), &st) || !(st.st_mode & S_IFDIR)) { err = "Cannot create HLS output directory."; return false; }
        }
        if (options.hls_type != "standard") segment_time = options.hls_type == "short" ? 1 : 2;
        // Avoid mixing segments when an output playlist is reused.
        const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
        prefix = "capture-" + std::to_string(stamp);
        init_name = prefix + "-init.mp4";
        return true;
    }
    bool image(unsigned w, unsigned h, unsigned bpp, unsigned pitch, unsigned flags, double rate, const uint8_t *data, const uint8_t *pal, unsigned blue_shift, bool hidden) {
        if (failed || rate <= 0 || w == 0 || h == 0 || w > 4096 || h > 4096) return false;
        if (bpp != 8 && bpp != 15 && bpp != 16 && bpp != 32) { fail("Unsupported HLS source pixel format."); return false; }
        if (!width) {
            // Normalize later video mode changes to this even-sized canvas.
            width = (w * ((flags & 1) ? 2 : 1) + 1) & ~1u;
            height = (h * ((flags & 2) ? 2 : 1) + 1) & ~1u;
            if (width > 4096 || height > 4096 || uint64_t(width) * height * 3 > 24u * 1024u * 1024u) { fail("HLS capture canvas is too large."); return false; }
            // A frame-rate limit keeps every Nth frame (70 Hz with a limit of 30 gives 35, 60 Hz gives 30): half the
            // frames is about 40% less data, and whole steps keep motion even.
            fps = rate;
            if (options.max_fps > 0 && rate > options.max_fps) fps = rate / (std::max)(1L, std::lround(rate / options.max_fps));
            if (!audio_rate) audio_rate = 44100;
            // Quantize fragments to whole video frames. Allow the initial AAC
            // priming offset in PART-TARGET; later parts remain within 85% of
            // that value, except the permitted short last part of a segment.
            const double fragment_time = std::ceil(fps * 0.18) / fps;
            part_time = fragment_time + 1024.0 / audio_rate + 0.001;
            const unsigned gop = (std::max)(1u, (unsigned)std::lround(fps * segment_time));
            // Quality 1..100 on x264's CRF scale (40 down to 10; 23 without one), moved to each encoder's own scale so
            // that the picture looks about the same: x265 CRF + CRF_HEVC, SVT-AV1 CRF + CRF_AV1.
            const int crf = options.quality ? 40 - (int)(options.quality * 30 / 100) : 23;
            const unsigned fragment_us = (unsigned)((options.hls_type == "ll" ? fragment_time : segment_time) * 1000000);
            const std::string keyint = std::to_string(gop);
            // A slower preset makes the same picture about a fifth smaller for twice the processor time (measured on
            // a 320x200 game: SVT-AV1 8 against 10). Only where there are cores to spare beside the emulator.
            const bool strong = std::thread::hardware_concurrency() >= 6;
            std::vector<std::string> args = {
                options.ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin",
                "-probesize", "32", "-analyzeduration", "0", "-f", "avi", "-i", "pipe:0",
                "-map", "0:v:0", "-map", "0:a:0"
            };
            const std::vector<std::string> video = options.codec == "hevc" ? std::vector<std::string>{
                "-c:v", "libx265", "-preset", strong ? "veryfast" : "superfast", "-tune", "zerolatency", "-crf", std::to_string(crf + CRF_HEVC),
                "-tag:v", "hvc1", "-x265-params", "keyint=" + keyint + ":min-keyint=" + keyint + ":scenecut=0:log-level=error"
            } : std::vector<std::string>{
                "-c:v", "libsvtav1", "-preset", strong ? "8" : "10", "-crf", std::to_string(crf + CRF_AV1),
                "-svtav1-params", "tune=0:scd=0:keyint=" + keyint
            };
            args.insert(args.end(), video.begin(), video.end());
            const std::vector<std::string> rest = {
                "-pix_fmt", "yuv420p", "-g", keyint,
                "-c:a", "aac", "-b:a", "64k", "-f", "mp4",
                "-movflags", "empty_moov+default_base_moof+frag_keyframe+skip_trailer+cmaf",
                "-frag_duration", std::to_string(fragment_us), "-flush_packets", "1", "pipe:1"
            };
            args.insert(args.end(), rest.begin(), rest.end());
            if (!encoder.start(args)) { fail("Cannot start FFmpeg; install FFmpeg (on the PATH, or NN_CAPTURE_FFMPEG names it)."); return false; }
            writer = std::thread([this]() {
                blockPipeSignal();
                while (true) {
                    Bytes bytes;
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        changed.wait(lock, [this]() { return failed || ending || !queue.empty(); });
                        if (failed || (ending && queue.empty())) break;
                        bytes = std::move(queue.front()); queue.pop_front(); queued -= bytes.size();
                    }
                    if (!encoder.write(bytes)) { if (!failed) fail("HLS encoder closed its input (FFmpeg needs libsvtav1 for AV1, libx265 for H.265)."); break; }
                }
                encoder.closeInput(); writer_done = true;
            });
            reader = std::thread([this]() { readOutput(); });
            if (!enqueue(aviHeader(width, height, fps, audio_rate))) return false;
        }
        elapsed += 1 / rate;
        const uint64_t needed = (uint64_t)std::floor(elapsed * fps + 0.0001);
        Bytes packet;
        if (!pending_audio.empty()) { chunk(packet, "01wb", pending_audio); pending_audio.clear(); }
        if (needed > frames) {
            const unsigned stride = (width * 3 + 3) & ~3u;
            Bytes rgb((size_t)stride * height);
            for (unsigned y = 0; y < height; ++y) {
                const uint8_t *row = data + (size_t)(uint64_t(y) * h / height) * pitch;
                uint8_t *dest = rgb.data() + (size_t)(height - y - 1) * stride;
                for (unsigned x = 0; x < width; ++x) {
                    const unsigned sx = (unsigned)(uint64_t(x) * w / width);
                    uint8_t r, g, b;
                    if (hidden) { r = g = b = 0; }
                    else if (bpp == 8) { const uint8_t *p = pal + 4 * row[sx]; r = p[0]; g = p[1]; b = p[2]; }
                    else if (bpp == 15 || bpp == 16) {
                        uint16_t p; memcpy(&p, row + sx * 2, 2);
                        b = uint8_t((p & 31) * 255 / 31);
                        g = uint8_t(((p >> 5) & (bpp == 16 ? 63 : 31)) * 255 / (bpp == 16 ? 63 : 31));
                        r = uint8_t(((p >> (bpp == 16 ? 11 : 10)) & 31) * 255 / 31);
                        if (blue_shift != 0) std::swap(r, b);
                    } else { const uint8_t *p = row + sx * 4; b = p[blue_shift == 0 ? 0 : 2]; g = p[1]; r = p[blue_shift == 0 ? 2 : 0]; }
                    dest[x * 3] = b; dest[x * 3 + 1] = g; dest[x * 3 + 2] = r;
                }
            }
            if (needed - frames > 100) { fail("HLS source frame timing changed too far."); return false; }
            while (frames < needed) {
                if (packet.size() + rgb.size() + 8 > 32u * 1024u * 1024u) { fail("HLS frame timing exceeds the packet memory limit."); return false; }
                chunk(packet, "00db", rgb); ++frames;
            }
        }
        return packet.empty() || enqueue(std::move(packet));
    }
    void audio(unsigned rate, unsigned samples, const int16_t *data) {
        if (failed) return;
        if (width && rate != audio_rate) { fail("HLS audio sample rate changed during capture."); return; }
        audio_rate = rate;
        if (pending_audio.size() + (size_t)samples * 4 > 1024u * 1024u) { fail("HLS received audio without video for too long."); return; }
        // AVI PCM is little-endian even on a big-endian host.
        for (size_t i = 0; i < (size_t)samples * 2; ++i) le16(pending_audio, uint16_t(data[i]));
    }
    void stop() {
        if (!writer.joinable()) return;
        Bytes tail; if (!pending_audio.empty()) { chunk(tail, "01wb", pending_audio); pending_audio.clear(); enqueue(std::move(tail)); }
        { std::lock_guard<std::mutex> lock(mutex); ending = true; changed.notify_all(); }
        const auto deadline = Clock::now() + std::chrono::seconds(12);
        while ((!writer_done || !reader_done) && Clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (!writer_done || !reader_done) fail("HLS encoder/upload timed out during shutdown.");
        writer.join(); reader.join();
        if (!encoder.finish(1000) && !failed) { std::lock_guard<std::mutex> lock(mutex); error = "FFmpeg failed to finalize HLS."; failed = true; }
    }
    std::string getError() { std::lock_guard<std::mutex> lock(mutex); return error; }
};

std::unique_ptr<HLS> hls;
std::string last_error;
} // namespace

bool CAPTURE_HLSStart(const CaptureVideoOptions &options, std::string &error) {
    hls.reset(new HLS(options)); last_error.clear();
    if (!hls->prepare(error)) { hls.reset(); return false; }
    return true;
}
void CAPTURE_HLSStop() { if (hls) { hls->stop(); last_error = hls->getError(); hls.reset(); } }
bool CAPTURE_HLSImage(unsigned w, unsigned h, unsigned bpp, unsigned pitch, unsigned flags, double fps, const uint8_t *data, const uint8_t *palette, unsigned blue_shift, bool hidden) {
    return hls && hls->image(w, h, bpp, pitch, flags, fps, data, palette, blue_shift, hidden);
}
void CAPTURE_HLSAudio(unsigned rate, unsigned samples, const int16_t *data) { if (hls) hls->audio(rate, samples, data); }
std::string CAPTURE_HLSError() { return hls ? hls->getError() : last_error; }

#endif // C_EMSCRIPTEN
