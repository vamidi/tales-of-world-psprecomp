// Windows output backend for tow3::audio (waveOut, 44100 Hz stereo s16).
#include "tow3_audio.hpp"

#if defined(_WIN32)

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace tow3::audio {
namespace {

constexpr std::size_t kFrames = 1024; // ~23 ms at 44100 Hz
constexpr std::size_t kBuffers = 4;

std::mutex g_start_mutex;
std::atomic<bool> g_active{false};
bool g_started = false;
int g_rate = 44100;
std::thread g_thread;

// waveOut keeps pointers to these for the lifetime of the device, so they are
// stable namespace objects rather than locals.
std::array<WAVEHDR, kBuffers> g_headers{};
std::array<std::vector<std::int16_t>, kBuffers> g_storage;

void fill_buffer(WAVEHDR &header) {
    auto *pcm = reinterpret_cast<std::int16_t *>(header.lpData);
    detail::mixer_pull(pcm, kFrames);
    header.dwBufferLength = static_cast<DWORD>(kFrames * 4u);
    header.dwFlags &= ~WHDR_DONE;
}

void device_loop(int rate) {
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 2;
    format.nSamplesPerSec = static_cast<DWORD>(rate);
    format.wBitsPerSample = 16;
    format.nBlockAlign = 4;
    format.nAvgBytesPerSec = static_cast<DWORD>(rate) * 4u;
    format.cbSize = 0;

    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HWAVEOUT device = nullptr;
    const MMRESULT opened = event != nullptr
        ? waveOutOpen(&device, WAVE_MAPPER, &format,
                      reinterpret_cast<DWORD_PTR>(event), 0, CALLBACK_EVENT)
        : MMSYSERR_ERROR;

    if (opened != MMSYSERR_NOERROR || device == nullptr) {
        std::fprintf(stderr,
                     "[tow3-audio] waveOut unavailable (0x%lx); dump-only mode\n",
                     static_cast<unsigned long>(opened));
        // Still consume the mixer in real time so the WAV dump matches the
        // guest timeline even without a device.
        std::vector<std::int16_t> scratch(kFrames * 2u);
        while (g_active.load()) {
            detail::mixer_pull(scratch.data(), kFrames);
            Sleep(11);
        }
        if (event != nullptr) CloseHandle(event);
        return;
    }

    for (std::size_t i = 0; i < kBuffers; ++i) {
        g_storage[i].assign(kFrames * 2u, 0);
        WAVEHDR &header = g_headers[i];
        header = {};
        header.lpData = reinterpret_cast<LPSTR>(g_storage[i].data());
        header.dwBufferLength = static_cast<DWORD>(kFrames * 4u);
        if (waveOutPrepareHeader(device, &header, sizeof(header)) !=
            MMSYSERR_NOERROR) {
            std::fprintf(stderr, "[tow3-audio] waveOutPrepareHeader failed\n");
        }
    }

    // Prime all buffers so playback starts with a small, steady lead.
    std::size_t primed = 0;
    for (; primed < kBuffers; ++primed) {
        fill_buffer(g_headers[primed]);
        if (waveOutWrite(device, &g_headers[primed], sizeof(WAVEHDR)) !=
            MMSYSERR_NOERROR) {
            break;
        }
    }
    std::fprintf(stderr,
                 "[tow3-audio] waveOut rate=%d stereo buffers=%llu frames=%llu\n",
                 rate, static_cast<unsigned long long>(kBuffers),
                 static_cast<unsigned long long>(kFrames));

    while (g_active.load()) {
        WaitForSingleObject(event, 50);
        for (std::size_t i = 0; i < kBuffers; ++i) {
            WAVEHDR &header = g_headers[i];
            if ((header.dwFlags & WHDR_DONE) == 0u) continue;
            fill_buffer(header);
            if (waveOutWrite(device, &header, sizeof(WAVEHDR)) !=
                MMSYSERR_NOERROR) {
                std::fprintf(stderr, "[tow3-audio] waveOutWrite failed\n");
            }
        }
    }

    waveOutReset(device);
    for (std::size_t i = 0; i < kBuffers; ++i)
        waveOutUnprepareHeader(device, &g_headers[i], sizeof(WAVEHDR));
    waveOutClose(device);
    if (event != nullptr) CloseHandle(event);
}

} // namespace

bool start(int sample_rate, int channels) {
    (void)channels;
    std::lock_guard<std::mutex> lock(g_start_mutex);
    if (g_started) return true;
    g_rate = sample_rate > 0 ? sample_rate : 44100;
    detail::mixer_init(g_rate);
    g_started = true;
    g_active.store(true);
    g_thread = std::thread(device_loop, g_rate);
    return true;
}

void stop() {
    std::lock_guard<std::mutex> lock(g_start_mutex);
    if (!g_started) return;
    g_active.store(false);
    if (g_thread.joinable()) g_thread.join();
    detail::mixer_shutdown();
    g_started = false;
}

bool running() {
    std::lock_guard<std::mutex> lock(g_start_mutex);
    return g_started;
}

} // namespace tow3::audio

#endif // _WIN32
