// Platform-neutral part of the ToW2 host audio backend: port rings, mixing,
// the WAV verification dump and diagnostics.  The platform files only own the
// device and its output thread.
#include "tow2_audio.hpp"
#include "tow2_env.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

namespace tow2::audio {
namespace {

constexpr int kPortCount = 32;
// Two seconds of slack: the guest is paced by blocking audio calls, but a
// fast-forward run or a stalled device must not drop sound immediately.
constexpr int kRingSeconds = 2;

struct Port {
    int index = -1;
    std::vector<std::int16_t> ring; // interleaved stereo
    std::size_t capacity = 0;       // frames
    std::size_t head = 0;
    std::size_t size = 0;
    std::uint64_t submitted = 0;
    std::uint64_t dropped = 0;
};

std::array<Port, kPortCount> g_ports;
std::mutex g_mutex;
bool g_initialized = false;
int g_rate = 44100;

bool g_diag = false;
std::uint64_t g_submit_count = 0;
std::uint64_t g_mixed_frames = 0;
std::uint64_t g_empty_frames = 0;
std::uint64_t g_last_starve_log = 0;

std::ofstream g_wav;
std::string g_wav_path;
std::uint64_t g_wav_frames = 0;
std::uint64_t g_wav_header_frames = 0;

bool env_enabled(const char *name) {
    const char *value = tow2::env_value(name);
    return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
}

void put16(std::ofstream &out, std::uint16_t value) {
    const char bytes[2] = {static_cast<char>(value & 0xFFu),
                           static_cast<char>((value >> 8u) & 0xFFu)};
    out.write(bytes, 2);
}

void put32(std::ofstream &out, std::uint32_t value) {
    const char bytes[4] = {static_cast<char>(value & 0xFFu),
                           static_cast<char>((value >> 8u) & 0xFFu),
                           static_cast<char>((value >> 16u) & 0xFFu),
                           static_cast<char>((value >> 24u) & 0xFFu)};
    out.write(bytes, 4);
}

void write_wav_header() {
    if (!g_wav.is_open()) return;
    const std::uint64_t data_bytes_64 = g_wav_frames * 4u;
    const std::uint64_t limit =
        static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) - 36u;
    const std::uint32_t data_bytes = static_cast<std::uint32_t>(
        std::min(data_bytes_64, limit));
    g_wav.seekp(0, std::ios::beg);
    g_wav.write("RIFF", 4);
    put32(g_wav, 36u + data_bytes);
    g_wav.write("WAVE", 4);
    g_wav.write("fmt ", 4);
    put32(g_wav, 16u);
    put16(g_wav, 1u); // PCM
    put16(g_wav, 2u); // stereo
    put32(g_wav, static_cast<std::uint32_t>(g_rate));
    put32(g_wav, static_cast<std::uint32_t>(g_rate) * 4u);
    put16(g_wav, 4u);  // block align
    put16(g_wav, 16u); // bits per sample
    g_wav.write("data", 4);
    put32(g_wav, data_bytes);
    g_wav.seekp(0, std::ios::end);
    g_wav.flush();
    g_wav_header_frames = g_wav_frames;
}

void ensure_port(Port &port) {
    if (!port.ring.empty()) return;
    port.capacity = static_cast<std::size_t>(
        std::max(1024, g_rate * kRingSeconds));
    port.ring.assign(port.capacity * 2u, 0);
    port.head = 0;
    port.size = 0;
}

void push_frame(Port &port, std::int16_t left, std::int16_t right) {
    const std::size_t at = (port.head + port.size) % port.capacity;
    port.ring[at * 2u] = left;
    port.ring[at * 2u + 1u] = right;
    ++port.size;
}

std::int16_t clamp_sample(std::int32_t value) {
    if (value > 32767) return 32767;
    if (value < -32768) return -32768;
    return static_cast<std::int16_t>(value);
}

} // namespace

namespace detail {

void mixer_init(int sample_rate) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_initialized) return;
    g_rate = sample_rate > 0 ? sample_rate : 44100;
    for (Port &port : g_ports) {
        port.index = static_cast<int>(&port - &g_ports[0]);
        port.ring.clear();
        port.capacity = 0;
        port.head = 0;
        port.size = 0;
        port.submitted = 0;
        port.dropped = 0;
    }
    g_submit_count = 0;
    g_mixed_frames = 0;
    g_empty_frames = 0;
    g_last_starve_log = 0;
    g_wav_frames = 0;
    g_wav_header_frames = 0;
    g_diag = env_enabled("PSPRECOMP_TOW2_AUDIO_DIAG");

    const char *dump = tow2::env_value("PSPRECOMP_TOW2_AUDIO_DUMP");
    g_wav_path.clear();
    if (dump != nullptr && *dump != '\0') {
        g_wav_path = dump;
        g_wav.open(g_wav_path, std::ios::binary | std::ios::trunc);
        if (g_wav.is_open()) {
            const char zeros[44] = {};
            g_wav.write(zeros, 44);
            write_wav_header();
        } else {
            std::fprintf(stderr, "[tow2-audio] cannot open dump: %s\n", dump);
        }
    }
    if (g_diag) {
        std::fprintf(stderr, "[tow2-audio] mixer rate=%d dump=%s\n", g_rate,
                     g_wav_path.empty() ? "(none)" : g_wav_path.c_str());
    }
    g_initialized = true;
}

void mixer_shutdown() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_initialized) return;
    if (g_wav.is_open()) {
        write_wav_header();
        g_wav.flush();
        g_wav.close();
        if (g_diag) {
            std::fprintf(stderr,
                         "[tow2-audio] dump closed: %s frames=%llu (%.2f s)\n",
                         g_wav_path.c_str(),
                         static_cast<unsigned long long>(g_wav_frames),
                         static_cast<double>(g_wav_frames) / g_rate);
        }
    }
    if (g_diag) {
        std::fprintf(stderr,
                     "[tow2-audio] stopped: submits=%llu mixed_frames=%llu "
                     "empty_frames=%llu\n",
                     static_cast<unsigned long long>(g_submit_count),
                     static_cast<unsigned long long>(g_mixed_frames),
                     static_cast<unsigned long long>(g_empty_frames));
    }
    for (Port &port : g_ports) {
        port.ring.clear();
        port.capacity = 0;
        port.head = 0;
        port.size = 0;
    }
    g_initialized = false;
}

std::size_t queued(int port_index) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (port_index < 0 || port_index >= kPortCount) return 0;
    return g_ports[static_cast<std::size_t>(port_index)].size;
}

void mixer_pull(std::int16_t *interleaved_stereo, std::size_t frames) {
    if (interleaved_stereo == nullptr || frames == 0) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_initialized) {
        std::memset(interleaved_stereo, 0, frames * 4u);
        return;
    }
    for (std::size_t i = 0; i < frames; ++i) {
        std::int32_t sum_left = 0;
        std::int32_t sum_right = 0;
        bool any = false;
        for (Port &port : g_ports) {
            if (port.size == 0) continue;
            any = true;
            const std::size_t at = port.head;
            sum_left += port.ring[at * 2u];
            sum_right += port.ring[at * 2u + 1u];
            port.head = (port.head + 1u) % port.capacity;
            --port.size;
        }
        if (!any) ++g_empty_frames;
        interleaved_stereo[i * 2u] = clamp_sample(sum_left);
        interleaved_stereo[i * 2u + 1u] = clamp_sample(sum_right);
    }
    g_mixed_frames += frames;

    if (g_wav.is_open()) {
        g_wav.write(reinterpret_cast<const char *>(interleaved_stereo),
                    static_cast<std::streamsize>(frames * 4u));
        g_wav_frames += frames;
        if (g_wav_frames - g_wav_header_frames >=
            static_cast<std::uint64_t>(g_rate)) {
            write_wav_header();
        }
    }
    if (g_diag && g_empty_frames - g_last_starve_log >=
                      static_cast<std::uint64_t>(g_rate) * 10u) {
        g_last_starve_log = g_empty_frames;
        std::fprintf(stderr,
                     "[tow2-audio] mixer starved: empty_frames=%llu\n",
                     static_cast<unsigned long long>(g_empty_frames));
    }
}

} // namespace detail

void submit(const std::int16_t *interleaved, std::size_t frames) {
    submit(0, interleaved, frames, true, 1.0f, 1.0f);
}

void submit(int port_index, const std::int16_t *interleaved, std::size_t frames,
            bool stereo, float gain_left, float gain_right) {
    if (interleaved == nullptr || frames == 0) return;
    if (port_index < 0) port_index = 0;
    if (port_index >= kPortCount) port_index = kPortCount - 1;

    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_initialized) return;
    Port &port = g_ports[static_cast<std::size_t>(port_index)];
    ensure_port(port);

    // Never evict audio that is already queued: that is what makes a stream
    // sound chopped.  If the guest runs ahead of the device, reject the newest
    // frames (they are the farthest in the future) and keep playback intact.
    const std::size_t free_frames = port.capacity - port.size;
    const std::size_t accepted = std::min(frames, free_frames);
    if (accepted < frames) {
        const std::uint64_t rejected = frames - accepted;
        const std::uint64_t before = port.dropped / 20000u;
        port.dropped += rejected;
        if (g_diag && port.dropped / 20000u != before) {
            std::fprintf(stderr,
                         "[tow2-audio] ring overflow port=%d dropped=%llu "
                         "queued=%llu rejected=%llu\n",
                         port.index,
                         static_cast<unsigned long long>(port.dropped),
                         static_cast<unsigned long long>(port.size),
                         static_cast<unsigned long long>(rejected));
        }
    }

    // Integer gain avoids a float conversion per sample on the guest thread.
    const float left_scale = gain_left;
    const float right_scale = gain_right;
    for (std::size_t i = 0; i < accepted; ++i) {
        const std::int32_t raw_left =
            stereo ? interleaved[i * 2u] : interleaved[i];
        const std::int32_t raw_right =
            stereo ? interleaved[i * 2u + 1u] : interleaved[i];
        const std::int32_t left =
            static_cast<std::int32_t>(static_cast<float>(raw_left) * left_scale);
        const std::int32_t right =
            static_cast<std::int32_t>(static_cast<float>(raw_right) * right_scale);
        push_frame(port, clamp_sample(left), clamp_sample(right));
    }
    port.submitted += accepted;
    ++g_submit_count;

    if (g_diag) {
        const std::uint64_t n = port.submitted;
        if (n == frames || (n / frames) % 500u == 0u) {
            std::fprintf(stderr,
                         "[tow2-audio] submit port=%d frames=%llu total=%llu "
                         "stereo=%d gain=%.3f/%.3f\n",
                         port_index, static_cast<unsigned long long>(frames),
                         static_cast<unsigned long long>(n), stereo ? 1 : 0,
                         static_cast<double>(gain_left),
                         static_cast<double>(gain_right));
        }
    }
}

} // namespace tow2::audio
