// In-memory ATRAC3/ATRAC3+ stream decoder used by the sceAtrac3plus HLE.
//
// FFmpeg demuxes the guest's AT3/RIFF image through an AVIOContext over a host
// copy of the bytes (no temporary files and no dependence on the guest buffer
// staying alive).  The class is game-agnostic and shared across profiles.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace tow3 {

class Atrac3Stream {
public:
    Atrac3Stream();
    ~Atrac3Stream();
    Atrac3Stream(const Atrac3Stream &) = delete;
    Atrac3Stream &operator=(const Atrac3Stream &) = delete;

    bool open(const std::uint8_t *data, std::size_t size, std::string &error);
    void close();
    bool is_open() const;

    struct Decoded {
        std::size_t samples = 0;   // frames written (per channel)
        bool end = false;          // last frame / no more output
    };

    // Writes at most `max_frames` interleaved stereo s16 frames.  Decodes on
    // demand, one AT3+ frame per call in the normal case.
    Decoded decode(std::int16_t *out, std::size_t max_frames);

    int sample_rate() const;
    int channels() const;
    int total_samples() const;
    // Frames already returned by decode() since open() (per channel).
    int position_samples() const;
    int loop_start_sample() const;
    int loop_end_sample() const;

    // -1 = infinite, 0 = play once, >0 = number of extra loops.
    void set_loop_count(int loops);
    int loop_count() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tow3
