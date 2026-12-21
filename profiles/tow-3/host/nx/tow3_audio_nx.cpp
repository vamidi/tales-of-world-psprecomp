// Nintendo Switch output backend for tow3::audio (libnx audout).
//
// audout runs at 48000 Hz stereo while the PSP mix is 44100 Hz, so the output
// thread linearly resamples the mixed stream.  Four 10 ms buffers are kept in
// rotation; the guest thread only appends to the mixer ring.
#include "tow3_audio.hpp"

#if defined(__SWITCH__)

#include <switch.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace tow3::audio {
namespace {

constexpr u32 kFrames = 960; // 20 ms at 48000 Hz
constexpr u32 kBuffers = 4;
constexpr std::size_t kBufferBytes = ((kFrames * 4u) + 0xFFFu) & ~std::size_t(0xFFFu);

std::mutex g_start_mutex;
std::atomic<bool> g_active{false};
bool g_started = false;
int g_rate = 44100;
std::thread g_thread;

class Resampler {
public:
    Resampler(int source_rate, int device_rate)
        : source_rate_(source_rate > 0 ? source_rate : 44100),
          device_rate_(device_rate > 0 ? device_rate : 48000) {
        source_.reserve(4096);
    }

    void fill(std::int16_t *out, std::size_t frames) {
        const double step =
            static_cast<double>(source_rate_) / static_cast<double>(device_rate_);
        for (std::size_t i = 0; i < frames; ++i) {
            while (position_ + 1.0 >= static_cast<double>(source_frames()))
                pull_more();
            const std::size_t index = static_cast<std::size_t>(position_);
            const double fraction = position_ - static_cast<double>(index);
            const std::int16_t left0 = source_[index * 2u];
            const std::int16_t right0 = source_[index * 2u + 1u];
            const std::int16_t left1 = source_[(index + 1u) * 2u];
            const std::int16_t right1 = source_[(index + 1u) * 2u + 1u];
            out[i * 2u] = static_cast<std::int16_t>(
                static_cast<double>(left0) +
                (static_cast<double>(left1) - static_cast<double>(left0)) *
                    fraction);
            out[i * 2u + 1u] = static_cast<std::int16_t>(
                static_cast<double>(right0) +
                (static_cast<double>(right1) - static_cast<double>(right0)) *
                    fraction);
            position_ += step;
        }
        const std::size_t drop = static_cast<std::size_t>(position_);
        if (drop != 0u) {
            source_.erase(source_.begin(),
                          source_.begin() + static_cast<std::ptrdiff_t>(drop * 2u));
            position_ -= static_cast<double>(drop);
        }
    }

private:
    std::size_t source_frames() const { return source_.size() / 2u; }

    void pull_more() {
        std::int16_t chunk[512 * 2];
        detail::mixer_pull(chunk, 512);
        source_.insert(source_.end(), chunk, chunk + 512 * 2);
    }

    int source_rate_;
    int device_rate_;
    std::vector<std::int16_t> source_;
    double position_ = 0.0;
};

void fill_silence(void *memory, std::size_t bytes) {
    std::memset(memory, 0, bytes);
}

void device_loop(int rate) {
    Result rc = audoutInitialize();
    const bool initialized = R_SUCCEEDED(rc);
    if (initialized) rc = audoutStartAudioOut();
    if (R_FAILED(rc)) {
        if (initialized) audoutExit();
        std::fprintf(stderr,
                     "[tow3-audio] audout unavailable (0x%x); dump-only mode\n",
                     rc);
        std::vector<std::int16_t> scratch(kFrames * 2u);
        while (g_active.load()) {
            detail::mixer_pull(scratch.data(), kFrames);
            svcSleepThread(10'000'000ull);
        }
        return;
    }

    const int device_rate = static_cast<int>(audoutGetSampleRate());
    const int device_channels = static_cast<int>(audoutGetChannelCount());
    std::fprintf(stderr,
                 "[tow3-audio] audout rate=%d channels=%d buffers=%u frames=%u "
                 "source=%d\n",
                 device_rate, device_channels, kBuffers, kFrames, rate);
    if (device_channels != 2) {
        std::fprintf(stderr,
                     "[tow3-audio] audout reports %d channels; writing stereo "
                     "anyway\n",
                     device_channels);
    }

    static AudioOutBuffer buffers[kBuffers]{};
    void *memory[kBuffers]{};
    for (u32 i = 0; i < kBuffers; ++i) {
        memory[i] = aligned_alloc(0x1000, kBufferBytes);
        if (memory[i] == nullptr) {
            std::fprintf(stderr, "[tow3-audio] buffer allocation failed\n");
            for (u32 j = 0; j < i; ++j) std::free(memory[j]);
            audoutStopAudioOut();
            audoutExit();
            g_active.store(false);
            return;
        }
        fill_silence(memory[i], kBufferBytes);
        buffers[i].next = nullptr;
        buffers[i].buffer = memory[i];
        buffers[i].buffer_size = kBufferBytes;
        buffers[i].data_size = kFrames * 4u;
        buffers[i].data_offset = 0;
    }

    Resampler resampler(rate, device_rate);
    // Prime all four buffers so the first audible block does not underrun.
    for (u32 i = 0; i < kBuffers; ++i) {
        resampler.fill(static_cast<std::int16_t *>(buffers[i].buffer), kFrames);
        audoutAppendAudioOutBuffer(&buffers[i]);
    }

    while (g_active.load()) {
        AudioOutBuffer *done = nullptr;
        u32 count = 0;
        const Result wait = audoutWaitPlayFinish(&done, &count, 100'000'000ull);
        if (R_FAILED(wait) || done == nullptr) continue;
        AudioOutBuffer *buffer = done;
        for (u32 i = 0; i < count && buffer != nullptr; ++i) {
            AudioOutBuffer *next = buffer->next;
            resampler.fill(static_cast<std::int16_t *>(buffer->buffer), kFrames);
            buffer->next = nullptr;
            audoutAppendAudioOutBuffer(buffer);
            buffer = next;
        }
    }

    audoutStopAudioOut();
    audoutExit();
    for (u32 i = 0; i < kBuffers; ++i) std::free(memory[i]);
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

#endif // __SWITCH__
