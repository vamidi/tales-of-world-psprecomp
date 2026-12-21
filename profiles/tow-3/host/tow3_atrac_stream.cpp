#include "tow3_atrac_stream.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
}

namespace tow3 {
namespace {

constexpr std::size_t kMaxStreamBytes = 64u * 1024u * 1024u;
constexpr int kIoBufferBytes = 4096;

std::uint16_t load16(const std::uint8_t *at) {
    return static_cast<std::uint16_t>(at[0] | (static_cast<std::uint16_t>(at[1]) << 8u));
}

std::uint32_t load32(const std::uint8_t *at) {
    return static_cast<std::uint32_t>(at[0]) |
           (static_cast<std::uint32_t>(at[1]) << 8u) |
           (static_cast<std::uint32_t>(at[2]) << 16u) |
           (static_cast<std::uint32_t>(at[3]) << 24u);
}

bool fourcc(const std::uint8_t *at, const char *name) {
    return std::memcmp(at, name, 4) == 0;
}

struct MemoryReader {
    const std::uint8_t *data = nullptr;
    std::size_t size = 0;
    std::size_t position = 0;
};

int read_memory(void *opaque, std::uint8_t *buffer, int bytes) {
    auto *reader = static_cast<MemoryReader *>(opaque);
    if (reader == nullptr || bytes <= 0) return 0;
    const std::size_t left = reader->size - std::min(reader->position, reader->size);
    const std::size_t count = std::min<std::size_t>(left, static_cast<std::size_t>(bytes));
    if (count == 0u) return AVERROR_EOF;
    std::memcpy(buffer, reader->data + reader->position, count);
    reader->position += count;
    return static_cast<int>(count);
}

std::int64_t seek_memory(void *opaque, std::int64_t offset, int whence) {
    auto *reader = static_cast<MemoryReader *>(opaque);
    if (reader == nullptr) return -1;
    if ((whence & AVSEEK_SIZE) != 0) return static_cast<std::int64_t>(reader->size);
    whence &= ~AVSEEK_FORCE;
    std::int64_t target = offset;
    if (whence == SEEK_CUR)
        target = static_cast<std::int64_t>(reader->position) + offset;
    else if (whence == SEEK_END)
        target = static_cast<std::int64_t>(reader->size) + offset;
    else if (whence != SEEK_SET)
        return -1;
    if (target < 0) target = 0;
    if (target > static_cast<std::int64_t>(reader->size))
        target = static_cast<std::int64_t>(reader->size);
    reader->position = static_cast<std::size_t>(target);
    return target;
}

std::int16_t to_s16(float value) {
    if (value > 1.0f) value = 1.0f;
    if (value < -1.0f) value = -1.0f;
    return static_cast<std::int16_t>(std::lrintf(value * 32767.0f));
}

std::int16_t to_s16_from_s32(std::int32_t value) {
    if (value > 32767) value = 32767;
    if (value < -32768) value = -32768;
    return static_cast<std::int16_t>(value);
}

} // namespace

struct Atrac3Stream::Impl {
    std::vector<std::uint8_t> bytes;
    MemoryReader reader;
    AVIOContext *io = nullptr;
    AVFormatContext *format = nullptr;
    AVCodecContext *codec = nullptr;
    AVPacket *packet = nullptr;
    AVFrame *frame = nullptr;
    int stream_index = -1;
    bool demux_eof = false;
    bool flush_sent = false;
    bool ended = false;

    std::vector<std::int16_t> pending; // interleaved stereo
    std::size_t pending_position = 0;

    int total_samples = 0;
    int loop_start = -1;
    int loop_end = -1;
    int loops_remaining = 0;
    std::uint64_t decoded_frames = 0;
    std::uint64_t position_samples = 0;

    ~Impl() { release_decoder(); }

    std::size_t pending_frames() const { return pending.size() / 2u; }

    void release_decoder() {
        if (frame != nullptr) av_frame_free(&frame);
        if (packet != nullptr) av_packet_free(&packet);
        if (codec != nullptr) avcodec_free_context(&codec);
        if (format != nullptr) avformat_close_input(&format);
        if (io != nullptr) {
            av_freep(&io->buffer);
            avio_context_free(&io);
        }
        stream_index = -1;
        demux_eof = false;
        flush_sent = false;
        ended = false;
        pending.clear();
        pending_position = 0;
    }

    void parse_riff() {
        if (bytes.size() < 12u || !fourcc(bytes.data(), "RIFF") ||
            !fourcc(bytes.data() + 8u, "WAVE"))
            return;
        std::size_t at = 12u;
        std::uint32_t data_size = 0;
        std::uint16_t block_align = 0;
        std::uint16_t codec_tag = 0;
        while (at + 8u <= bytes.size()) {
            const std::uint8_t *chunk = bytes.data() + at;
            const std::uint32_t size = load32(chunk + 4u);
            const std::size_t body = at + 8u;
            const std::size_t next = body + size + (size & 1u);
            if (fourcc(chunk, "fmt ") && size >= 16u && body + 16u <= bytes.size()) {
                codec_tag = load16(bytes.data() + body);
                block_align = load16(bytes.data() + body + 12u);
            } else if (fourcc(chunk, "data")) {
                data_size = static_cast<std::uint32_t>(
                    std::min<std::size_t>(size, bytes.size() - body));
            } else if (fourcc(chunk, "smpl") && size >= 0x24u &&
                       body + 0x24u <= bytes.size()) {
                const std::uint32_t loops = load32(bytes.data() + body + 0x1Cu);
                if (loops != 0u && body + 0x34u <= bytes.size()) {
                    loop_start = static_cast<int>(load32(bytes.data() + body + 0x2Cu));
                    loop_end = static_cast<int>(load32(bytes.data() + body + 0x30u));
                }
            }
            if (next <= at) break;
            at = next;
        }
        if (total_samples == 0 && block_align != 0u && data_size != 0u) {
            const std::uint32_t frames = data_size / block_align;
            const std::uint32_t samples_per_frame =
                (codec_tag == 0xFFFEu || codec_tag == 0x0270u) ? 2048u : 2048u;
            total_samples = static_cast<int>(frames * samples_per_frame);
        }
    }

    bool open_decoder(std::string &error) {
        release_decoder();
        if (bytes.size() < 12u) {
            error = "ATRAC buffer too small";
            return false;
        }
        reader.data = bytes.data();
        reader.size = bytes.size();
        reader.position = 0;

        auto *io_buffer = static_cast<std::uint8_t *>(av_malloc(kIoBufferBytes));
        if (io_buffer == nullptr) {
            error = "AVIO buffer allocation failed";
            return false;
        }
        io = avio_alloc_context(io_buffer, kIoBufferBytes, 0, &reader,
                                read_memory, nullptr, seek_memory);
        if (io == nullptr) {
            av_free(io_buffer);
            error = "AVIO context allocation failed";
            return false;
        }

        format = avformat_alloc_context();
        if (format == nullptr) {
            error = "AVFormat allocation failed";
            release_decoder();
            return false;
        }
        format->pb = io;
        format->flags |= AVFMT_FLAG_CUSTOM_IO;
        if (avformat_open_input(&format, "memory.at3", nullptr, nullptr) < 0) {
            error = "FFmpeg cannot demux the AT3 image";
            release_decoder();
            return false;
        }
        if (avformat_find_stream_info(format, nullptr) < 0) {
            error = "FFmpeg cannot read AT3 stream info";
            release_decoder();
            return false;
        }
        stream_index = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1,
                                           nullptr, 0);
        if (stream_index < 0) {
            error = "no audio stream in the AT3 image";
            release_decoder();
            return false;
        }

        AVStream *stream = format->streams[stream_index];
        const AVCodec *decoder = avcodec_find_decoder(stream->codecpar->codec_id);
        if (decoder == nullptr) {
            error = "FFmpeg has no decoder for this AT3 stream";
            release_decoder();
            return false;
        }
        codec = avcodec_alloc_context3(decoder);
        packet = av_packet_alloc();
        frame = av_frame_alloc();
        if (codec == nullptr || packet == nullptr || frame == nullptr) {
            error = "AT3 decoder allocation failed";
            release_decoder();
            return false;
        }
        if (avcodec_parameters_to_context(codec, stream->codecpar) < 0) {
            error = "AT3 decoder parameters failed";
            release_decoder();
            return false;
        }
        codec->thread_count = 1;
        if (avcodec_open2(codec, decoder, nullptr) < 0) {
            error = "AT3 decoder open failed";
            release_decoder();
            return false;
        }

        if (codec->sample_rate <= 0) {
            error = "AT3 stream has no sample rate";
            release_decoder();
            return false;
        }
        if (total_samples == 0 && format->duration != AV_NOPTS_VALUE &&
            format->duration > 0) {
            total_samples = static_cast<int>(av_rescale(
                format->duration, codec->sample_rate, AV_TIME_BASE));
        }
        if (loop_start < 0 || loop_end <= loop_start) {
            if (loop_start >= 0 && loop_end <= loop_start) loop_end = total_samples;
        }
        demux_eof = false;
        flush_sent = false;
        ended = false;
        return true;
    }

    void convert_frame(AVFrame *decoded) {
#if LIBAVCODEC_VERSION_MAJOR >= 59
        const int channels = decoded->ch_layout.nb_channels;
#else
        const int channels = decoded->channels;
#endif
        const int samples = decoded->nb_samples;
        if (samples <= 0 || channels <= 0) return;

        const std::size_t old_size = pending.size();
        pending.resize(old_size + static_cast<std::size_t>(samples) * 2u);
        std::int16_t *out = pending.data() + old_size;

        const auto sample_format = static_cast<AVSampleFormat>(decoded->format);
        const auto *left_float = reinterpret_cast<const float *>(decoded->extended_data[0]);
        const auto *right_float = channels > 1
            ? reinterpret_cast<const float *>(decoded->extended_data[1])
            : left_float;
        const auto *left_s16 = reinterpret_cast<const std::int16_t *>(decoded->extended_data[0]);
        const auto *right_s16 = channels > 1
            ? reinterpret_cast<const std::int16_t *>(decoded->extended_data[1])
            : left_s16;
        const auto *left_s32 = reinterpret_cast<const std::int32_t *>(decoded->extended_data[0]);
        const auto *right_s32 = channels > 1
            ? reinterpret_cast<const std::int32_t *>(decoded->extended_data[1])
            : left_s32;

        for (int i = 0; i < samples; ++i) {
            switch (sample_format) {
            case AV_SAMPLE_FMT_FLTP:
                out[i * 2] = to_s16(left_float[i]);
                out[i * 2 + 1] = to_s16(right_float[i]);
                break;
            case AV_SAMPLE_FMT_S16P:
                out[i * 2] = left_s16[i];
                out[i * 2 + 1] = right_s16[i];
                break;
            case AV_SAMPLE_FMT_S32P:
                out[i * 2] = to_s16_from_s32(left_s32[i] >> 16);
                out[i * 2 + 1] = to_s16_from_s32(right_s32[i] >> 16);
                break;
            case AV_SAMPLE_FMT_FLT:
                out[i * 2] = to_s16(left_float[i * 2]);
                out[i * 2 + 1] = to_s16(left_float[i * 2 + 1]);
                break;
            case AV_SAMPLE_FMT_S16:
                out[i * 2] = left_s16[i * 2];
                out[i * 2 + 1] = left_s16[i * 2 + 1];
                break;
            default:
                out[i * 2] = 0;
                out[i * 2 + 1] = 0;
                break;
            }
        }
        ++decoded_frames;
    }

    void drain_decoder() {
        for (;;) {
            const int received = avcodec_receive_frame(codec, frame);
            if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) return;
            if (received < 0) return;
            convert_frame(frame);
            av_frame_unref(frame);
        }
    }

    bool decode_next() {
        for (;;) {
            if (!pending.empty()) return true;
            if (demux_eof) {
                if (!flush_sent) {
                    avcodec_send_packet(codec, nullptr);
                    flush_sent = true;
                }
                drain_decoder();
                return !pending.empty();
            }
            const int result = av_read_frame(format, packet);
            if (result < 0) {
                demux_eof = true;
                continue;
            }
            if (packet->stream_index != stream_index) {
                av_packet_unref(packet);
                continue;
            }
            const int sent = avcodec_send_packet(codec, packet);
            av_packet_unref(packet);
            if (sent < 0 && sent != AVERROR(EAGAIN)) continue;
            drain_decoder();
        }
    }

    bool restart_for_loop() {
        if (loops_remaining == 0) return false;
        if (loops_remaining > 0) --loops_remaining;
        std::string error;
        if (!open_decoder(error)) {
            ended = true;
            return false;
        }
        pending.clear();
        pending_position = 0;
        ended = false;
        return true;
    }
};

Atrac3Stream::Atrac3Stream() : impl_(std::make_unique<Impl>()) {}
Atrac3Stream::~Atrac3Stream() = default;

bool Atrac3Stream::open(const std::uint8_t *data, std::size_t size,
                        std::string &error) {
    if (impl_ == nullptr) impl_ = std::make_unique<Impl>();
    impl_->release_decoder();
    impl_->bytes.clear();
    impl_->total_samples = 0;
    impl_->loop_start = -1;
    impl_->loop_end = -1;
    impl_->loops_remaining = 0;
    impl_->decoded_frames = 0;
    impl_->position_samples = 0;

    if (data == nullptr || size < 16u) {
        error = "empty AT3 buffer";
        return false;
    }
    if (size > kMaxStreamBytes) {
        error = "AT3 buffer is unreasonably large";
        return false;
    }
    impl_->bytes.assign(data, data + size);
    impl_->parse_riff();
    return impl_->open_decoder(error);
}

void Atrac3Stream::close() {
    if (impl_ != nullptr) impl_->release_decoder();
}

bool Atrac3Stream::is_open() const {
    return impl_ != nullptr && impl_->codec != nullptr;
}

Atrac3Stream::Decoded Atrac3Stream::decode(std::int16_t *out,
                                           std::size_t max_frames) {
    Decoded result{};
    if (impl_ == nullptr || impl_->codec == nullptr || out == nullptr ||
        max_frames == 0u) {
        result.end = true;
        return result;
    }

    std::size_t written = 0;
    for (;;) {
        if (impl_->pending_position >= impl_->pending_frames()) {
            impl_->pending.clear();
            impl_->pending_position = 0;
            if (!impl_->decode_next()) {
                if (impl_->restart_for_loop()) continue;
                impl_->ended = true;
                break;
            }
        }
        const std::size_t available =
            impl_->pending_frames() - impl_->pending_position;
        const std::size_t take = std::min(available, max_frames - written);
        std::memcpy(out + written * 2u,
                    impl_->pending.data() + impl_->pending_position * 2u,
                    take * 2u * sizeof(std::int16_t));
        impl_->pending_position += take;
        written += take;
        if (written == max_frames) break;
    }
    impl_->position_samples += written;
    result.samples = written;
    result.end = impl_->ended && written == 0u;
    if (impl_->ended && written != 0u) result.end = true;
    return result;
}

int Atrac3Stream::sample_rate() const {
    return impl_ != nullptr && impl_->codec != nullptr ? impl_->codec->sample_rate : 0;
}

int Atrac3Stream::channels() const {
    if (impl_ == nullptr) return 0;
#if LIBAVCODEC_VERSION_MAJOR >= 59
    return impl_->codec != nullptr ? impl_->codec->ch_layout.nb_channels : 0;
#else
    return impl_->codec != nullptr ? impl_->codec->channels : 0;
#endif
}

int Atrac3Stream::position_samples() const {
    return impl_ != nullptr ? static_cast<int>(impl_->position_samples) : 0;
}

int Atrac3Stream::total_samples() const {
    return impl_ != nullptr ? impl_->total_samples : 0;
}

int Atrac3Stream::loop_start_sample() const {
    return impl_ != nullptr ? impl_->loop_start : -1;
}

int Atrac3Stream::loop_end_sample() const {
    return impl_ != nullptr ? impl_->loop_end : -1;
}

void Atrac3Stream::set_loop_count(int loops) {
    if (impl_ != nullptr) impl_->loops_remaining = loops;
}

int Atrac3Stream::loop_count() const {
    return impl_ != nullptr ? impl_->loops_remaining : 0;
}

} // namespace tow3
