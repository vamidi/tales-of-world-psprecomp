#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace tow1 {

// Host-side PSMF/MPEG playback.  The game owns the MPEG stream and ringbuffer
// bookkeeping; this class only supplies decoded video frames on demand.
class MpegPlayer {
public:
    MpegPlayer();
    ~MpegPlayer();

    MpegPlayer(const MpegPlayer &) = delete;
    MpegPlayer &operator=(const MpegPlayer &) = delete;

    // Opens the H.264 video stream at `path` through FFmpeg; fills `error`
    // with the FFmpeg message when opening or codec setup fails.
    bool open(const std::string &path, std::string &error);
    // Releases the FFmpeg contexts and resets decoded_frames() to 0.
    void close();
    // True while the container/codec are open.
    [[nodiscard]] bool is_open() const;

    // Decodes the next video frame into tightly packed RGBA8 (alpha 255).
    // Returns false at end of stream or on decode failure.
    bool decode_next(std::vector<std::uint8_t> &rgba, int &width, int &height);
    // Drop the rest of the stream; the next decode_next() reports EOF.
    void skip_to_end();

    // Number of frames returned by decode_next() since the last open().
    [[nodiscard]] std::uint64_t decoded_frames() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tow1
