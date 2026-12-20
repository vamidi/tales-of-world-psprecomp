#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace tow1 {

// Decodes the private Atrac stream embedded in the title's PSMF container.
// The guest receives interleaved 16-bit stereo PCM through sceMpegAtracDecode.
class AtracPlayer {
public:
    AtracPlayer();
    ~AtracPlayer();

    AtracPlayer(const AtracPlayer &) = delete;
    AtracPlayer &operator=(const AtracPlayer &) = delete;

    // Opens the PSMF container at `path` and selects its ATRAC3+ audio stream;
    // fills `error` when FFmpeg cannot open or decode the stream.
    bool open(const std::string &path, std::string &error);
    // Releases the FFmpeg contexts.
    void close();
    // True while the container/decoder are open.
    [[nodiscard]] bool is_open() const;
    // Number of ATRAC frames decoded so far (used to detect soft audio EOF).
    [[nodiscard]] std::uint64_t decoded_frames() const;

    // Copies up to `bytes` bytes of PCM. Missing data is zero-filled so the
    // guest's fixed-size PCM buffer is always fully defined.
    std::size_t read_pcm(std::uint8_t *destination, std::size_t bytes);

private:
    // Opaque FFmpeg state (container, codec, resampler, frame/packet buffers).
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tow1
