// Intro-movie host implementation and sceMpeg HLE contract for ToW1.
//
// See tow1_intro_movie.hpp for the feature overview, guest memory layouts and
// environment knobs. The comments here explain the guest-side structures and
// the reason behind each emulated field so the movie path can be maintained
// without a disassembler open.
#include "tow1_intro_movie.hpp"

#include "tow1_env.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tow1::features::intro_movie {
namespace {

// PSMF header stores big-endian 32-bit words; guest code reads them through
// its own byte-swapping helper, so the host query imports mirror that.
std::uint32_t byte_swap32(std::uint32_t value) {
    return ((value & 0x000000FFu) << 24u) |
           ((value & 0x0000FF00u) << 8u) |
           ((value & 0x00FF0000u) >> 8u) |
           ((value & 0xFF000000u) >> 24u);
}

} // namespace

IntroMovieFeature::~IntroMovieFeature() = default;

// Diagnostic switch: PSPRECOMP_TOW1_MPEG_DIAG=1 prints every movie HLE call.
bool IntroMovieFeature::diag_enabled() {
    static const bool enabled = tow1::env_present("PSPRECOMP_TOW1_MPEG_DIAG");
    return enabled;
}

std::uint64_t IntroMovieFeature::now_us() const {
    return callbacks_.now_us != nullptr ? callbacks_.now_us() : 0u;
}

std::uint32_t IntroMovieFeature::pad_buttons() const {
    return callbacks_.pad_buttons != nullptr ? callbacks_.pad_buttons() : 0u;
}

// Resolve either the guest MPEG object address or its work-buffer handle.
IntroMovieFeature::MpegState *IntroMovieFeature::mpeg_state_for(
    psprecomp::Runtime &runtime, std::uint32_t address) {
    if (address == 0u || !runtime.memory().contains(address, 4u)) return nullptr;
    const std::uint32_t handle = runtime.memory().load32(address);
    if (auto found = states_.find(handle); found != states_.end())
        return &found->second;
    if (auto found = states_.find(address); found != states_.end())
        return &found->second;
    return nullptr;
}

// Current used packet count from the guest ringbuffer control block. Layout is
// documented in tow1_intro_movie.hpp (+12 is the used count).
std::uint32_t IntroMovieFeature::ringbuffer_used(psprecomp::Runtime &runtime,
                                                std::uint32_t mpeg) {
    MpegState *state = mpeg_state_for(runtime, mpeg);
    if (state == nullptr || state->ringbuffer == 0u) return 0u;
    const std::uint32_t ringbuffer = state->ringbuffer;
    if (!runtime.memory().contains(ringbuffer, 48u)) return 0u;
    return runtime.memory().load32(ringbuffer + 12u);
}

// Release every buffered ringbuffer packet at once (used when the host stream
// has already ended and the guest is draining the buffered remainder).
void IntroMovieFeature::ringbuffer_drain_all(psprecomp::Runtime &runtime,
                                             std::uint32_t mpeg) {
    MpegState *state = mpeg_state_for(runtime, mpeg);
    if (state == nullptr || state->ringbuffer == 0u) return;
    const std::uint32_t ringbuffer = state->ringbuffer;
    if (!runtime.memory().contains(ringbuffer, 48u)) return;
    const std::uint32_t used = runtime.memory().load32(ringbuffer + 12u);
    runtime.memory().store32(ringbuffer + 12u, 0u);
    runtime.memory().store32(ringbuffer + 4u,
                             runtime.memory().load32(ringbuffer + 4u) + used);
}

// Mark one guest ringbuffer packet as consumed. The title throttles its movie
// loop on sceMpegRingbufferAvailableSize, so keeping the used count at capacity
// stalls the post-movie transition forever.
void IntroMovieFeature::ringbuffer_consume_au(psprecomp::Runtime &runtime,
                                              std::uint32_t mpeg) {
    MpegState *state = mpeg_state_for(runtime, mpeg);
    if (state == nullptr || state->ringbuffer == 0u) return;
    const std::uint32_t ringbuffer = state->ringbuffer;
    if (!runtime.memory().contains(ringbuffer, 48u)) return;
    const std::uint32_t used = runtime.memory().load32(ringbuffer + 12u);
    if (used != 0u) runtime.memory().store32(ringbuffer + 12u, used - 1u);
    runtime.memory().store32(ringbuffer + 4u,
                             runtime.memory().load32(ringbuffer + 4u) + 1u);
}

// Lazily open the host ATRAC player on the .pmf file. Falls back to the
// profile's expected title/title.pmf path when the guest opened the file
// through a path the host did not record.
bool IntroMovieFeature::ensure_atrac_player(psprecomp::Runtime &runtime,
                                            std::string &error) {
    if (atrac_player_ && atrac_player_->is_open()) return true;
    std::string path = pmf_host_path_;
    if (path.empty()) {
        path = (runtime.game_root() / "PSP_GAME" / "USRDIR" / "title" / "title.pmf").string();
    }
    std::error_code filesystem_error;
    if (!std::filesystem::is_regular_file(path, filesystem_error)) {
        error = "Atrac source not found: " + path;
        return false;
    }
    auto player = std::make_unique<tow1::AtracPlayer>();
    if (!player->open(path, error)) return false;
    atrac_player_ = std::move(player);
    atrac_eof_ = false;
    if (diag_enabled())
        std::cerr << "[tow1-mpeg] opened Atrac stream, frames="
                  << atrac_player_->decoded_frames() << "\n";
    return true;
}

// Lazily open the host H.264/MPEG player on the .pmf file.
bool IntroMovieFeature::ensure_mpeg_player(psprecomp::Runtime &runtime,
                                           std::string &error) {
    if (mpeg_player_ && mpeg_player_->is_open()) return true;
    std::string path = pmf_host_path_;
    if (path.empty()) {
        path = (runtime.game_root() / "PSP_GAME" / "USRDIR" / "title" / "title.pmf").string();
    }
    std::error_code filesystem_error;
    if (!std::filesystem::is_regular_file(path, filesystem_error)) {
        error = "PMF source not found: " + path;
        return false;
    }
    auto player = std::make_unique<tow1::MpegPlayer>();
    if (!player->open(path, error)) return false;
    mpeg_player_ = std::move(player);
    if (diag_enabled())
        std::cerr << "[tow1-mpeg] opened host stream \"" << path << "\"\n";
    return true;
}

// Convert one decoded RGBA8 frame into the guest's output pixel format and
// write it into guest memory at `destination`.
//   mode 3: 32-bit ABGR8888 (r in byte0, g in byte1, b in byte2, alpha 0)
//   mode 0: 16-bit RGB565 (r bits 11..15, g bits 5..10, b bits 0..4)
//   mode 1: 16-bit packed (b bits 11..15, g bits 6..10, r bits 1..5, bit0=1)
//   mode 2: 16-bit packed (b bits 12..15, g bits 8..11, r bits 4..7)
// `frame_width` is the guest row stride in pixels (<=2048), and width/height
// are the decoded frame dimensions.
bool IntroMovieFeature::write_mpeg_frame(psprecomp::Runtime &runtime,
                                         std::uint32_t destination,
                                         std::uint32_t frame_width,
                                         std::uint32_t pixel_mode,
                                         const std::vector<std::uint8_t> &rgba,
                                         int width, int height) {
    if (destination == 0u || width <= 0 || height <= 0 ||
        frame_width == 0u || frame_width > 2048u) return false;
    const std::uint32_t copy_width = std::min<std::uint32_t>(
        static_cast<std::uint32_t>(width), frame_width);
    const std::uint32_t bytes_per_pixel = pixel_mode == 3u ? 4u : 2u;
    const std::uint64_t required = static_cast<std::uint64_t>(frame_width) *
                                   static_cast<std::uint64_t>(height) * bytes_per_pixel;
    if (required > 0x10000000u ||
        !runtime.memory().contains(destination, static_cast<std::size_t>(required))) {
        return false;
    }
    // Fast path: write the converted pixels straight into guest memory instead
    // of one bounds-checked store32/store16 per fragment. This is the movie
    // hot path (480x272 every frame).
    std::uint8_t *const direct = runtime.memory().raw_pointer(
        destination, static_cast<std::size_t>(required));
    for (int y = 0; y < height; ++y) {
        const std::uint8_t *source = rgba.data() +
            static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4u;
        const std::uint32_t row = destination + static_cast<std::uint32_t>(y) *
            frame_width * bytes_per_pixel;
        std::uint8_t *direct_row = direct != nullptr
            ? direct + static_cast<std::size_t>(y) * frame_width * bytes_per_pixel
            : nullptr;
        for (std::uint32_t x = 0; x < copy_width; ++x) {
            const std::uint8_t r = source[x * 4u + 0u];
            const std::uint8_t g = source[x * 4u + 1u];
            const std::uint8_t b = source[x * 4u + 2u];
            if (pixel_mode == 3u) {
                const std::uint32_t value =
                    static_cast<std::uint32_t>(r) |
                    (static_cast<std::uint32_t>(g) << 8u) |
                    (static_cast<std::uint32_t>(b) << 16u);
                if (direct_row != nullptr)
                    std::memcpy(direct_row + x * 4u, &value, sizeof(value));
                else
                    runtime.memory().store32(row + x * 4u, value);
            } else if (pixel_mode == 0u) {
                const std::uint16_t value = static_cast<std::uint16_t>(
                    ((r >> 3u) << 11u) | ((g >> 2u) << 5u) | (b >> 3u));
                if (direct_row != nullptr)
                    std::memcpy(direct_row + x * 2u, &value, sizeof(value));
                else
                    runtime.memory().store16(row + x * 2u, value);
            } else if (pixel_mode == 1u) {
                const std::uint16_t value = static_cast<std::uint16_t>(
                    ((b >> 3u) << 11u) | ((g >> 3u) << 6u) |
                    ((r >> 3u) << 1u) | 1u);
                if (direct_row != nullptr)
                    std::memcpy(direct_row + x * 2u, &value, sizeof(value));
                else
                    runtime.memory().store16(row + x * 2u, value);
            } else if (pixel_mode == 2u) {
                const std::uint16_t value = static_cast<std::uint16_t>(
                    ((b >> 4u) << 12u) | ((g >> 4u) << 8u) | ((r >> 4u) << 4u));
                if (direct_row != nullptr)
                    std::memcpy(direct_row + x * 2u, &value, sizeof(value));
                else
                    runtime.memory().store16(row + x * 2u, value);
            } else {
                return false;
            }
        }
    }
    return true;
}

void IntroMovieFeature::note_pmf_source(const std::string &host_path) {
    pmf_host_path_ = host_path;
    stream_size_ = 0u;
    bytes_fed_ = 0u;
}

bool IntroMovieFeature::video_eof() const {
    return video_eof_;
}

bool IntroMovieFeature::has_mpeg_player() const {
    return mpeg_player_ != nullptr;
}

std::uint64_t IntroMovieFeature::decoded_frames() const {
    return mpeg_player_ != nullptr ? mpeg_player_->decoded_frames() : 0u;
}

std::uint64_t IntroMovieFeature::avc_decode_calls() const {
    return avc_decode_calls_;
}

void IntroMovieFeature::register_hle(psprecomp::Runtime &runtime,
                                     const Callbacks &callbacks) {
    callbacks_ = callbacks;

    // -----------------------------------------------------------------------
    // sceDmacMemcpy: the movie path uses DMA to copy frames between guest
    // buffers. This port keeps the ordinary bounds-checked copy contract; the
    // movie renderer reads the decoded frames from the buffers written here.
    // -----------------------------------------------------------------------
    runtime.register_hle("sceDmac", 0x617F3FE6u, // sceDmacMemcpy
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t destination = ctx.gpr[4];
            const std::uint32_t source = ctx.gpr[5];
            const std::uint32_t size = ctx.gpr[6];
            if (diag_enabled()) {
                std::cerr << "[tow1-mpeg] dma dst=" << psprecomp::hex32(destination)
                          << " src=" << psprecomp::hex32(source)
                          << " size=" << size << "\n";
            }
            if (size == 0u) {
                ctx.set_gpr(2, 0u);
                return;
            }
            if (!rt.memory().contains(source, size) ||
                !rt.memory().contains(destination, size)) {
                ctx.set_gpr(2, 0x80020005u);
                return;
            }
            std::vector<std::uint8_t> copy(size);
            rt.memory().copy_out(source, std::span<std::uint8_t>(copy.data(), copy.size()));
            rt.memory().copy_in(destination,
                                std::span<const std::uint8_t>(copy.data(), copy.size()));
            ctx.set_gpr(2, 0u);
        });

    // -----------------------------------------------------------------------
    // sceMpeg lifecycle and stream queries.
    // -----------------------------------------------------------------------
    runtime.register_hle("sceMpeg", 0x682A619Bu, // sceMpegInit
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (diag_enabled()) std::cerr << "[tow1-mpeg] init\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x13407F13u, // sceMpegRingbufferDestruct
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x606A4649u, // sceMpegDelete
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (MpegState *state = mpeg_state_for(rt, ctx.gpr[4]); state != nullptr) {
                const std::uint32_t address = state->address;
                const std::uint32_t handle = state->work + 0x30u;
                states_.erase(address);
                states_.erase(handle);
            }
            if (mpeg_player_) mpeg_player_->close();
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x707B7629u, // sceMpegFlushAllStream
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x874624D6u, // sceMpegFinish
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (mpeg_player_) mpeg_player_->close();
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xD7A29F46u, // sceMpegRingbufferQueryMemSize
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            // One MPEG packet is 2048 bytes plus the 104-byte descriptor.
            ctx.set_gpr(2, ctx.gpr[4] * 2152u);
        });
    runtime.register_hle("sceMpeg", 0xC132E22Fu, // sceMpegQueryMemSize
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            // MPEG library 0x0105 and later require 64 KiB of work memory.
            ctx.set_gpr(2, 0x10000u);
        });
    runtime.register_hle("sceMpeg", 0x37295ED8u, // sceMpegRingbufferConstruct
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t ringbuffer = ctx.gpr[4];
            const std::uint32_t packets = ctx.gpr[5];
            const std::uint32_t data = ctx.gpr[6];
            const std::uint32_t size = ctx.gpr[7];
            const std::uint32_t callback = ctx.gpr[8];
            const std::uint32_t callback_arg = ctx.gpr[9];
            if (diag_enabled()) {
                std::cerr << "[tow1-mpeg] ringbuffer-construct ring=" << psprecomp::hex32(ringbuffer)
                          << " packets=" << packets << " data=" << psprecomp::hex32(data)
                          << " size=" << size << " cb=" << psprecomp::hex32(callback)
                          << " arg=" << psprecomp::hex32(callback_arg) << "\n";
            }
            if (ringbuffer == 0u || !rt.memory().contains(ringbuffer, 48u)) {
                ctx.set_gpr(2, 0x80020005u);
                return;
            }
            if (size < packets * 2152u) {
                ctx.set_gpr(2, 0x80020005u);
                return;
            }
            // Ringbuffer fields are documented in tow1_intro_movie.hpp.
            rt.memory().zero(ringbuffer, 48u);
            rt.memory().store32(ringbuffer + 0u, packets);
            rt.memory().store32(ringbuffer + 4u, 0u);
            rt.memory().store32(ringbuffer + 8u, 0u);
            rt.memory().store32(ringbuffer + 12u, 0u);
            rt.memory().store32(ringbuffer + 16u, 2048u);
            rt.memory().store32(ringbuffer + 20u, data);
            rt.memory().store32(ringbuffer + 24u, callback);
            rt.memory().store32(ringbuffer + 28u, callback_arg);
            rt.memory().store32(ringbuffer + 32u, data + packets * 2048u);
            rt.memory().store32(ringbuffer + 36u, 0u);
            rt.memory().store32(ringbuffer + 40u, 0u);
            rt.memory().store32(ringbuffer + 44u, 0x08DBA950u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xD8C5F121u, // sceMpegCreate
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t mpeg_address = ctx.gpr[4];
            const std::uint32_t work = ctx.gpr[5];
            const std::uint32_t size = ctx.gpr[6];
            const std::uint32_t ringbuffer = ctx.gpr[7];
            const std::uint32_t frame_width = ctx.gpr[8];
            if (diag_enabled()) {
                std::cerr << "[tow1-mpeg] create mpeg=" << psprecomp::hex32(mpeg_address)
                          << " work=" << psprecomp::hex32(work) << " size=" << size
                          << " ring=" << psprecomp::hex32(ringbuffer)
                          << " width=" << frame_width << " mode=" << ctx.gpr[9]
                          << " ddr=" << ctx.gpr[10] << "\n";
            }
            if (mpeg_address == 0u || work == 0u || size < 0x10000u) {
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            const std::uint32_t handle = work + 0x30u;
            if (!rt.memory().contains(handle, 0x40u)) {
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            // The MPEG handle lives in the caller's work buffer. Store it back
            // through the caller's handle slot so later calls can find it.
            rt.memory().store32(mpeg_address, handle);
            rt.memory().zero(handle, 0x40u);
            rt.memory().copy_in(handle, std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t *>("LIBMPEG\0"), 8u));
            rt.memory().copy_in(handle + 8u, std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t *>("001\0"), 4u));
            rt.memory().store32(handle + 12u, 0xFFFFFFFFu);
            rt.memory().store32(handle + 16u, ringbuffer);
            const std::uint32_t upper_bound =
                ringbuffer != 0u && rt.memory().contains(ringbuffer, 48u)
                    ? rt.memory().load32(ringbuffer + 32u) : 0u;
            rt.memory().store32(handle + 20u, upper_bound);
            video_eof_ = false;
            atrac_eof_ = false;
            avc_stop_pending_ = 0u;
            avc_drain_frame_ = false;
            atrac_drain_frame_ = false;
            MpegState state{};
            state.address = mpeg_address;
            state.work = work;
            state.ringbuffer = ringbuffer;
            state.frame_width = frame_width;
            states_[handle] = state;
            states_[mpeg_address] = state;
            if (ringbuffer != 0u && rt.memory().contains(ringbuffer, 48u))
                rt.memory().store32(ringbuffer + 40u, mpeg_address);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x21FF80E4u, // sceMpegQueryStreamOffset
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t buffer = ctx.gpr[5];
            const std::uint32_t out = ctx.gpr[6];
            if (diag_enabled()) {
                std::cerr << "[tow1-mpeg] query-offset mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " buf=" << psprecomp::hex32(buffer)
                          << " out=" << psprecomp::hex32(out) << "\n";
            }
            if (buffer == 0u || out == 0u ||
                !rt.memory().contains(buffer, 16u) ||
                !rt.memory().contains(out, 4u)) {
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            // PSMF magic "PSMF" (0x50534D46 stored little-endian) at +0;
            // stream data offset is big-endian at +8.
            if (rt.memory().load32(buffer) != 0x464D5350u) {
                rt.memory().store32(out, 0u);
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            const std::uint32_t offset = byte_swap32(rt.memory().load32(buffer + 8u));
            rt.memory().store32(out, offset);
            if (MpegState *state = mpeg_state_for(rt, ctx.gpr[4]); state != nullptr)
                state->stream_offset = offset;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x611E9E11u, // sceMpegQueryStreamSize
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t buffer = ctx.gpr[4];
            const std::uint32_t out = ctx.gpr[5];
            if (buffer == 0u || out == 0u ||
                !rt.memory().contains(buffer, 16u) ||
                !rt.memory().contains(out, 4u)) {
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            if (rt.memory().load32(buffer) != 0x464D5350u) {
                rt.memory().store32(out, 0u);
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            // Stream byte size is big-endian at PSMF header +0x0C.
            const std::uint32_t size = byte_swap32(rt.memory().load32(buffer + 0x0Cu));
            rt.memory().store32(out, size);
            stream_size_ = size;
            bytes_fed_ = 0u;
            if (diag_enabled())
                std::cerr << "[tow1-mpeg] stream-size=" << size << "\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xB5F6DC87u, // sceMpegRingbufferAvailableSize
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t ringbuffer = ctx.gpr[4];
            if (ringbuffer == 0u || !rt.memory().contains(ringbuffer, 48u)) {
                ctx.set_gpr(2, 0x80020005u);
                return;
            }
            const std::uint32_t packets = rt.memory().load32(ringbuffer + 0u);
            const std::uint32_t used = rt.memory().load32(ringbuffer + 12u);
            ctx.set_gpr(2, packets > used ? packets - used : 0u);
        });
    runtime.register_hle("sceMpeg", 0x42560F23u, // sceMpegRegistStream
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            static std::uint32_t next_stream = 1u;
            if (diag_enabled()) {
                std::cerr << "[tow1-mpeg] regist mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " type=" << ctx.gpr[5] << " num=" << ctx.gpr[6] << "\n";
            }
            ctx.set_gpr(2, next_stream++);
        });
    runtime.register_hle("sceMpeg", 0x591A4AA2u, // sceMpegUnRegistStream
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xA780CF7Eu, // sceMpegMallocAvcEsBuf
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 1u);
        });
    runtime.register_hle("sceMpeg", 0xCEB870B1u, // sceMpegFreeAvcEsBuf
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x167AFD9Eu, // sceMpegInitAu
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t buffer = ctx.gpr[5];
            const std::uint32_t au = ctx.gpr[6];
            if (au == 0u || !rt.memory().contains(au, 0x18u)) {
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            // Guest SceMpegAccessUnit layout is documented in the header.
            // AVC E.S. size is 2048; ATRAC E.S. size is 2112.
            const bool avc = buffer == 1u || buffer == 2u;
            rt.memory().store32(au + 0x00u, 0u); // pts low
            rt.memory().store32(au + 0x04u, 0u); // pts high
            rt.memory().store32(au + 0x08u, avc ? 0u : 0xFFFFFFFFu); // dts low
            rt.memory().store32(au + 0x0Cu, avc ? 0u : 0xFFFFFFFFu); // dts high
            rt.memory().store32(au + 0x10u, 0u); // esBuffer
            rt.memory().store32(au + 0x14u, avc ? 2048u : 2112u); // esSize
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xB240A59Eu, // sceMpegRingbufferPut
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t ringbuffer = ctx.gpr[4];
            if (ringbuffer == 0u || !rt.memory().contains(ringbuffer, 48u)) {
                ctx.set_gpr(2, 0x80020005u);
                return;
            }
            if (diag_enabled()) {
                std::cerr << "[tow1-mpeg] ringbuffer-put ring=" << psprecomp::hex32(ringbuffer)
                          << " num=" << ctx.gpr[5] << " avail=" << ctx.gpr[6] << "\n";
            }
            const std::uint32_t packets = rt.memory().load32(ringbuffer + 0u);
            const std::uint32_t used = rt.memory().load32(ringbuffer + 12u);
            const std::uint32_t available = packets > used ? packets - used : 0u;
            std::uint32_t granted = ctx.gpr[5];
            if (granted > available) granted = available;
            if (stream_size_ != 0u) {
                const std::uint64_t remaining =
                    stream_size_ > bytes_fed_ ? stream_size_ - bytes_fed_ : 0u;
                const std::uint64_t remaining_packets =
                    (remaining + 2047u) / 2048u;
                if (remaining_packets == 0u) {
                    // End of the PMF stream: the real read callback returns 0
                    // so the guest's pump can converge on s2 == s3.
                    granted = 0u;
                } else if (static_cast<std::uint64_t>(granted) > remaining_packets) {
                    granted = static_cast<std::uint32_t>(remaining_packets);
                }
            }
            bytes_fed_ += static_cast<std::uint64_t>(granted) * 2048u;
            if (stream_size_ != 0u && bytes_fed_ > stream_size_)
                bytes_fed_ = stream_size_;
            rt.memory().store32(ringbuffer + 8u,
                                rt.memory().load32(ringbuffer + 8u) + granted);
            rt.memory().store32(ringbuffer + 12u, used + granted);
            ctx.set_gpr(2, granted);
        });
    runtime.register_hle("sceMpeg", 0x800C44DFu, // sceMpegAtracDecode
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t init = ctx.gpr[7];
            if (atrac_drain_frame_) {
                atrac_drain_frame_ = false;
                if (init != 0u && rt.memory().contains(init, 4u))
                    rt.memory().store32(init, 1u);
                ctx.set_gpr(2, 0u);
                return;
            }
            if (diag_enabled()) {
                std::cerr << "[tow1-mpeg] atrac-decode mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " au=" << psprecomp::hex32(ctx.gpr[5])
                          << " buffer=" << psprecomp::hex32(ctx.gpr[6])
                          << " init=" << psprecomp::hex32(init) << "\n";
            }
            const std::uint32_t audio_buffer = ctx.gpr[6];
            std::size_t decoded_bytes = 0u;
            if (audio_buffer != 0u && rt.memory().contains(audio_buffer, 8192u)) {
                std::string error;
                if (ensure_atrac_player(rt, error)) {
                    std::vector<std::uint8_t> pcm(8192u);
                    decoded_bytes = atrac_player_->read_pcm(pcm.data(), pcm.size());
                    if (decoded_bytes == 0u && atrac_player_->decoded_frames() > 0u) {
                        // The movie's Atrac track is exhausted. The PSP API
                        // signals this through a final, empty decode rather
                        // than a hard error; returning 0x80618001 here wedged
                        // the guest sound thread. Keep the successful return
                        // and remember the soft EOF so the audio "frame
                        // ready" flag stays asserted for the movie teardown.
                        atrac_eof_ = true;
                        if (diag_enabled()) {
                            static bool logged = false;
                            if (!logged) {
                                logged = true;
                                std::cerr << "[tow1-mpeg] soft audio EOF frames="
                                          << atrac_player_->decoded_frames() << "\n";
                            }
                        }
                    }
                    if (diag_enabled()) {
                        static std::uint32_t reads = 0u;
                        if (reads < 8u) {
                            ++reads;
                            std::cerr << "[tow1-mpeg] atrac-pcm bytes="
                                      << decoded_bytes << " frames="
                                      << atrac_player_->decoded_frames() << "\n";
                        }
                    }
                    rt.memory().copy_in(audio_buffer,
                        std::span<const std::uint8_t>(pcm.data(), pcm.size()));
                } else {
                    if (diag_enabled()) std::cerr << "[tow1-mpeg] " << error << "\n";
                    rt.memory().zero(audio_buffer, 8192u);
                }
            }
            if (init != 0u && rt.memory().contains(init, 4u))
                rt.memory().store32(init,
                    (decoded_bytes != 0u || atrac_eof_) ? 1u : 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xFE246728u, // sceMpegGetAvcAu
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t au = ctx.gpr[6];
            const std::uint32_t attr = ctx.gpr[7];
            if (video_eof_ && ringbuffer_used(rt, ctx.gpr[4]) == 0u) {
                if (au != 0u && rt.memory().contains(au, 0x18u))
                    rt.memory().zero(au, 0x18u);
                if (attr != 0u && rt.memory().contains(attr, 4u))
                    rt.memory().store32(attr, 0u);
                ctx.set_gpr(2, 0x80618001u); // end of video stream
                return;
            }
            if (diag_enabled()) {
                std::cerr << "[tow1-mpeg] get-avc mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " stream=" << psprecomp::hex32(ctx.gpr[5])
                          << " au=" << psprecomp::hex32(au) << " attr=" << psprecomp::hex32(attr) << "\n";
            }
            if (au != 0u && rt.memory().contains(au, 0x18u)) {
                rt.memory().zero(au, 0x18u);
                rt.memory().store32(au + 0x14u, 2048u);
            }
            if (attr != 0u && rt.memory().contains(attr, 4u))
                rt.memory().store32(attr, 0u);
            // After the host stream ends the guest still expects to drain the
            // AUs already sitting in its ringbuffer. The host decoder has no
            // more frames, so release the buffered remainder in one go; the
            // guest only observes it through AvailableSize.
            avc_drain_frame_ = video_eof_;
            if (video_eof_)
                ringbuffer_drain_all(rt, ctx.gpr[4]);
            else
                ringbuffer_consume_au(rt, ctx.gpr[4]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xE1CE83A7u, // sceMpegGetAtracAu
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t au = ctx.gpr[6];
            const std::uint32_t attr = ctx.gpr[7];
            const bool atrac_ended = atrac_eof_ || video_eof_;
            if (atrac_ended && ringbuffer_used(rt, ctx.gpr[4]) == 0u) {
                if (au != 0u && rt.memory().contains(au, 0x18u))
                    rt.memory().zero(au, 0x18u);
                if (attr != 0u && rt.memory().contains(attr, 4u))
                    rt.memory().store32(attr, 0u);
                ctx.set_gpr(2, 0x80618001u); // end of audio stream
                return;
            }
            if (diag_enabled()) {
                std::cerr << "[tow1-mpeg] get-atrac mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " stream=" << psprecomp::hex32(ctx.gpr[5])
                          << " au=" << psprecomp::hex32(au) << "\n";
            }
            if (au != 0u && rt.memory().contains(au, 0x18u)) {
                rt.memory().zero(au, 0x18u);
                rt.memory().store32(au + 0x14u, 0u);
            }
            if (attr != 0u && rt.memory().contains(attr, 4u))
                rt.memory().store32(attr, 0u);
            atrac_drain_frame_ = atrac_ended;
            if (atrac_ended)
                ringbuffer_drain_all(rt, ctx.gpr[4]);
            else
                ringbuffer_consume_au(rt, ctx.gpr[4]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x0E3C2E9Du, // sceMpegAvcDecode
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            ++avc_decode_calls_;
            if (avc_drain_frame_) {
                // Draining an AU that was already buffered when the host
                // stream ended: report a decoded frame so the guest's ring
                // empties, but don't run the host decoder again.
                avc_drain_frame_ = false;
                const std::uint32_t init = ctx.gpr[8];
                if (init != 0u && rt.memory().contains(init, 4u))
                    rt.memory().store32(init, 1u);
                ctx.set_gpr(2, 0u);
                return;
            }
            if (!tow1::env_present("PSPRECOMP_TOW1_MPEG_UNPACED")) {
                using video_clock = std::chrono::steady_clock;
                static video_clock::time_point next_video = video_clock::now();
                const video_clock::time_point now = video_clock::now();
                if (now < next_video) {
                    // No new frame is due yet. Keep the guest's frame-ready
                    // contract intact (its movie wrapper 0x08B1D1C4 advances
                    // its display-buffer queue on flag=1), but re-blit the
                    // last decoded frame into the destination buffer the guest
                    // is about to present. Returning flag=1 without writing
                    // left that buffer with an older frame: the guest
                    // alternates decode buffers, so every other 60 Hz vblank
                    // presented a stale frame (flicker/stutter). Duplicating
                    // the last frame here gives proper 2:2 pulldown.
                    const std::uint32_t init = ctx.gpr[8];
                    bool ready = false;
                    if (mpeg_player_ && mpeg_player_->decoded_frames() > 0u &&
                        !frame_.empty()) {
                        const std::uint32_t buffer_ptr = ctx.gpr[7];
                        const std::uint32_t destination =
                            buffer_ptr != 0u && rt.memory().contains(buffer_ptr, 4u)
                                ? rt.memory().load32(buffer_ptr) : 0u;
                        MpegState *state = mpeg_state_for(rt, ctx.gpr[4]);
                        const std::uint32_t width = ctx.gpr[6] != 0u ? ctx.gpr[6]
                            : (state != nullptr && state->frame_width != 0u
                                   ? state->frame_width : 480u);
                        const std::uint32_t pixel_mode =
                            state != nullptr ? state->pixel_mode : 3u;
                        ready = write_mpeg_frame(
                            rt, destination, width, pixel_mode, frame_,
                            frame_width_, frame_height_);
                    }
                    if (init != 0u && rt.memory().contains(init, 4u))
                        rt.memory().store32(init, ready ? 1u : 0u);
                    ctx.set_gpr(2, 0u);
                    return;
                }
                next_video += std::chrono::microseconds(33366);
                if (next_video <= now)
                    next_video = now + std::chrono::microseconds(33366);
            }
            const std::uint32_t init = ctx.gpr[8];
            const std::uint32_t buffer_ptr = ctx.gpr[7];
            if (diag_enabled()) {
                std::cerr << "[tow1-mpeg] avc-decode mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " au=" << psprecomp::hex32(ctx.gpr[5])
                          << " width=" << ctx.gpr[6]
                          << " buffer_ptr=" << psprecomp::hex32(buffer_ptr)
                          << " init=" << psprecomp::hex32(init)
                          << " dest=" << (buffer_ptr != 0u && rt.memory().contains(buffer_ptr, 4u)
                                               ? psprecomp::hex32(rt.memory().load32(buffer_ptr)) : "?")
                          << "\n";
            }
            std::string error;
            if (!ensure_mpeg_player(rt, error)) {
                if (diag_enabled()) std::cerr << "[tow1-mpeg] " << error << "\n";
                if (init != 0u && rt.memory().contains(init, 4u))
                    rt.memory().store32(init, 0u);
                ctx.set_gpr(2, 1u);
                return;
            }
            const bool skip_by_env =
                tow1::env_present("PSPRECOMP_TOW1_SKIP_MOVIE") &&
                now_us() >= 5000000u;
            // The opening movie is unskippable in the guest (playMovie sets
            // flag 0xE94A4=1, so FUN_08b1ad88 bypasses its own pad read). The
            // host shortcut therefore accepts any button; Select/Start are the
            // guest's event-movie skip buttons, not this movie's.
            const std::uint32_t skip_buttons = pad_buttons();
            if (!video_eof_ &&
                (skip_buttons != 0u || skip_by_env) &&
                mpeg_player_->decoded_frames() > 0u) {
                if (diag_enabled()) std::cerr << "[tow1-mpeg] skip requested by pad\n";
                mpeg_player_->skip_to_end();
            }
            int decoded_width = 0;
            int decoded_height = 0;
            const bool decoded = mpeg_player_->decode_next(
                frame_, decoded_width, decoded_height);
            if (decoded) {
                frame_width_ = decoded_width;
                frame_height_ = decoded_height;
            }
            if (!decoded) {
                video_eof_ = true;
                // A real PSP keeps a few decoded frames in the AVC display
                // buffer after the last AU; the guest drains those via
                // sceMpegAvcDecodeStop before it can finish the movie.
                avc_stop_pending_ = 3u;
                if (diag_enabled()) std::cerr << "[tow1-mpeg] end of video stream\n";
                if (init != 0u && rt.memory().contains(init, 4u))
                    rt.memory().store32(init, 0u);
                ctx.set_gpr(2, 0x80618001u); // end of video stream
                return;
            }
            const std::uint32_t destination =
                buffer_ptr != 0u && rt.memory().contains(buffer_ptr, 4u)
                    ? rt.memory().load32(buffer_ptr) : 0u;
            MpegState *state = mpeg_state_for(rt, ctx.gpr[4]);
            const std::uint32_t width = ctx.gpr[6] != 0u ? ctx.gpr[6]
                : (state != nullptr && state->frame_width != 0u ? state->frame_width : 480u);
            const std::uint32_t pixel_mode = state != nullptr ? state->pixel_mode : 3u;
            const bool wrote = write_mpeg_frame(
                rt, destination, width, pixel_mode, frame_,
                decoded_width, decoded_height);
            if (!wrote) {
                if (diag_enabled()) {
                    std::cerr << "[tow1-mpeg] write failed dest="
                              << psprecomp::hex32(destination) << " width=" << width
                              << " pixel=" << pixel_mode << "\n";
                }
                if (init != 0u && rt.memory().contains(init, 4u))
                    rt.memory().store32(init, 0u);
                ctx.set_gpr(2, 1u);
                return;
            }
            if (state != nullptr) ++state->video_frames;
            if (init != 0u && rt.memory().contains(init, 4u))
                rt.memory().store32(init, 1u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x0F6C18D7u, // sceMpegAvcDecodeDetail
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t detail = ctx.gpr[5];
            if (detail != 0u && rt.memory().contains(detail, 36u)) {
                rt.memory().zero(detail, 36u);
                MpegState *state = mpeg_state_for(rt, ctx.gpr[4]);
                // Detail fields are documented in tow1_intro_movie.hpp.
                rt.memory().store32(detail + 0u, video_eof_ ? 0u : 1u);
                rt.memory().store32(detail + 4u, state != nullptr ? state->video_frames : 0u);
                rt.memory().store32(detail + 8u, 480u);
                rt.memory().store32(detail + 12u, 272u);
                rt.memory().store32(detail + 32u, video_eof_ ? 0u : 1u);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x740FCCD1u, // sceMpegAvcDecodeStop
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t status = ctx.gpr[7];
            std::uint32_t pending = 0u;
            if (avc_stop_pending_ != 0u) {
                pending = 1u;
                --avc_stop_pending_;
            }
            if (status != 0u && rt.memory().contains(status, 4u))
                rt.memory().store32(status, pending);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xBE45C5A6u, // sceMpegAvcDecodeMode
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (diag_enabled() && ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 8u)) {
                std::cerr << "[tow1-mpeg] decode-mode mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " mode=" << rt.memory().load32(ctx.gpr[5])
                          << " pixel=" << rt.memory().load32(ctx.gpr[5] + 4u) << "\n";
            }
            if (MpegState *state = mpeg_state_for(rt, ctx.gpr[4]); state != nullptr &&
                ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 8u)) {
                state->pixel_mode = rt.memory().load32(ctx.gpr[5] + 4u);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x4571CC64u, // sceMpegAvcDecodeFlush
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            // The guest's own Start/Select skip path (0x08B1B140) sets skip
            // state then calls AvcDecodeFlush before leaving the movie pump.
            // Mark both streams ended so the post-movie title handoff follows
            // the same path as a natural or host-initiated skip.
            if (mpeg_player_) mpeg_player_->skip_to_end();
            video_eof_ = true;
            atrac_eof_ = true;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xF8DCB679u, // sceMpegQueryAtracEsSize
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t size_out = ctx.gpr[5];
            const std::uint32_t output_out = ctx.gpr[6];
            // E.S. buffer size 2112 bytes; decoded PCM output buffer 8192 bytes.
            if (size_out != 0u && rt.memory().contains(size_out, 4u))
                rt.memory().store32(size_out, 2112u);
            if (output_out != 0u && rt.memory().contains(output_out, 4u))
                rt.memory().store32(output_out, 8192u);
            ctx.set_gpr(2, 0u);
        });
}

} // namespace tow1::features::intro_movie
