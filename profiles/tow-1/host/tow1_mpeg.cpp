#include "tow1_mpeg.hpp"
#include "tow1_env.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libswscale/swscale.h>
}

namespace tow1 {
namespace {

std::string av_error_string(int error) {
    char buffer[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(error, buffer, sizeof(buffer));
    return buffer;
}

} // namespace

struct MpegPlayer::Impl {
    AVFormatContext *format{};
    AVCodecContext *codec{};
    SwsContext *scale{};
    AVPacket *packet{};
    AVFrame *frame{};
    int video_stream = -1;
    int width = 0;
    int height = 0;
    AVPixelFormat source_format = AV_PIX_FMT_NONE;
    bool eof = false;
    bool skip_requested = false;
    bool pending_packet = false;
    std::uint64_t frames = 0;

    void release() {
        if (scale != nullptr) {
            sws_freeContext(scale);
            scale = nullptr;
        }
        if (frame != nullptr) {
            av_frame_free(&frame);
        }
        if (packet != nullptr) {
            av_packet_free(&packet);
        }
        if (codec != nullptr) {
            avcodec_free_context(&codec);
        }
        if (format != nullptr) {
            avformat_close_input(&format);
        }
        video_stream = -1;
        width = 0;
        height = 0;
        source_format = AV_PIX_FMT_NONE;
        eof = false;
        skip_requested = false;
        pending_packet = false;
        frames = 0;
    }

    bool prepare_scale() {
        const int frame_width = frame->width;
        const int frame_height = frame->height;
        if (frame_width <= 0 || frame_height <= 0) return false;
        if (scale == nullptr || width != frame_width || height != frame_height ||
            source_format != frame->format) {
            scale = sws_getCachedContext(
                scale, frame_width, frame_height,
                static_cast<AVPixelFormat>(frame->format),
                frame_width, frame_height, AV_PIX_FMT_RGBA,
                SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (scale == nullptr) return false;
            width = frame_width;
            height = frame_height;
            source_format = static_cast<AVPixelFormat>(frame->format);
        }
        return true;
    }
};

MpegPlayer::MpegPlayer() : impl_(std::make_unique<Impl>()) {}

MpegPlayer::~MpegPlayer() {
    close();
}

bool MpegPlayer::open(const std::string &path, std::string &error) {
    close();
    // FFmpeg parses "sdmc:/..." as protocol "sdmc", so a non-Windows path must
    // go through the file protocol explicitly.  Windows paths (C:\...) are
    // detected natively by FFmpeg and stay untouched.
    std::string url = path;
#if !defined(_WIN32)
    if (url.rfind("file:", 0u) != 0u) url = "file:" + url;
#endif
    int result = avformat_open_input(&impl_->format, url.c_str(), nullptr, nullptr);
    if (result < 0) {
        error = "avformat_open_input: " + av_error_string(result);
        impl_->release();
        return false;
    }
    result = avformat_find_stream_info(impl_->format, nullptr);
    if (result < 0) {
        error = "avformat_find_stream_info: " + av_error_string(result);
        impl_->release();
        return false;
    }

    // FFmpeg 4.x (devkitPro portlibs) still takes a non-const decoder pointer.
#if LIBAVCODEC_VERSION_MAJOR >= 59
    const AVCodec *decoder = nullptr;
#else
    AVCodec *decoder = nullptr;
#endif
    impl_->video_stream = av_find_best_stream(
        impl_->format, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
    if (impl_->video_stream < 0 || decoder == nullptr) {
        error = "no H.264 video stream";
        impl_->release();
        return false;
    }

    impl_->codec = avcodec_alloc_context3(decoder);
    if (impl_->codec == nullptr) {
        error = "avcodec_alloc_context3 failed";
        impl_->release();
        return false;
    }
    result = avcodec_parameters_to_context(
        impl_->codec, impl_->format->streams[impl_->video_stream]->codecpar);
    if (result < 0) {
        error = "avcodec_parameters_to_context: " + av_error_string(result);
        impl_->release();
        return false;
    }
    // Single-threaded decode: it costs ~1 ms/frame and keeping guest-adjacent
    // threads off the other cores avoids the presenter/framebuffer race.  The
    // env override remains for experiments.
    impl_->codec->thread_count = 1;
    if (const char *threads = env_value("PSPRECOMP_TOW1_MPEG_THREADS");
        threads != nullptr && *threads != '\0') {
        const long value = std::strtol(threads, nullptr, 0);
        if (value >= 1 && value <= 8) {
            impl_->codec->thread_count = static_cast<int>(value);
            if (value > 1) impl_->codec->thread_type = FF_THREAD_FRAME;
        }
    }
    result = avcodec_open2(impl_->codec, decoder, nullptr);
    if (result < 0) {
        error = "avcodec_open2: " + av_error_string(result);
        impl_->release();
        return false;
    }

    impl_->packet = av_packet_alloc();
    impl_->frame = av_frame_alloc();
    if (impl_->packet == nullptr || impl_->frame == nullptr) {
        error = "FFmpeg frame/packet allocation failed";
        impl_->release();
        return false;
    }
    impl_->eof = false;
    impl_->skip_requested = false;
    impl_->pending_packet = false;
    return true;
}

void MpegPlayer::close() {
    if (impl_ != nullptr) impl_->release();
}

bool MpegPlayer::is_open() const {
    return impl_ != nullptr && impl_->format != nullptr;
}

std::uint64_t MpegPlayer::decoded_frames() const {
    return impl_ != nullptr ? impl_->frames : 0u;
}

void MpegPlayer::skip_to_end() {
    if (impl_ != nullptr) impl_->skip_requested = true;
}

bool MpegPlayer::decode_next(std::vector<std::uint8_t> &rgba, int &width, int &height) {
    if (!is_open() || impl_->skip_requested) return false;

    static const bool time_diag =
        env_present("PSPRECOMP_TOW1_MPEG_TIME_DIAG");
    const auto entry = std::chrono::steady_clock::now();

    bool have_packet = impl_->pending_packet;
    while (true) {
        const int receive = avcodec_receive_frame(impl_->codec, impl_->frame);
        if (receive == 0) {
            const auto decode_done = std::chrono::steady_clock::now();
            if (!impl_->prepare_scale()) return false;
            rgba.resize(static_cast<std::size_t>(impl_->width) *
                        static_cast<std::size_t>(impl_->height) * 4u);
            std::uint8_t *destination[4] = {rgba.data(), nullptr, nullptr, nullptr};
            const int destination_stride[4] = {impl_->width * 4, 0, 0, 0};
            const auto scale_start = std::chrono::steady_clock::now();
            sws_scale(impl_->scale, impl_->frame->data, impl_->frame->linesize, 0,
                      impl_->height, destination, destination_stride);
            if (time_diag) {
                const auto scale_done = std::chrono::steady_clock::now();
                static double decode_window = 0.0;
                static double scale_window = 0.0;
                static unsigned window_frames = 0;
                decode_window += std::chrono::duration<double, std::milli>(
                    decode_done - entry).count();
                scale_window += std::chrono::duration<double, std::milli>(
                    scale_done - scale_start).count();
                if (++window_frames == 30u) {
                    std::fprintf(stderr,
                                 "[tow1-mpeg-time] frames=30 decode_ms=%.2f "
                                 "scale_ms=%.2f threads=%d\n",
                                 decode_window / 30.0, scale_window / 30.0,
                                 impl_->codec->thread_count);
                    decode_window = 0.0;
                    scale_window = 0.0;
                    window_frames = 0u;
                }
            }
            width = impl_->width;
            height = impl_->height;
            ++impl_->frames;
            av_frame_unref(impl_->frame);
            return true;
        }
        if (receive == AVERROR_EOF) return false;
        if (receive != AVERROR(EAGAIN)) return false;
        if (impl_->eof) return false;

        if (!have_packet) {
            int read = 0;
            do {
                read = av_read_frame(impl_->format, impl_->packet);
                if (read < 0) {
                    impl_->eof = true;
                    avcodec_send_packet(impl_->codec, nullptr);
                    break;
                }
                if (impl_->packet->stream_index == impl_->video_stream) {
                    have_packet = true;
                    impl_->pending_packet = true;
                    break;
                }
                av_packet_unref(impl_->packet);
            } while (true);
            if (!have_packet) continue;
        }

        const int sent = avcodec_send_packet(impl_->codec, impl_->packet);
        if (sent == 0) {
            av_packet_unref(impl_->packet);
            have_packet = false;
            impl_->pending_packet = false;
        } else if (sent != AVERROR(EAGAIN)) {
            return false;
        } else {
            // Decoder full: keep the packet for the next call instead of
            // silently dropping it (dropped packets corrupt/flicker video).
            impl_->pending_packet = true;
            have_packet = true;
        }
    }
}

} // namespace tow1
