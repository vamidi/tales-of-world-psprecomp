// Intro-movie host implementation and sceMpeg HLE contract for ToW3.
//
// See tow3_intro_movie.hpp for the feature overview. The comments in this
// file describe the guest-side layouts and the reason behind each emulated
// field so the movie path can be maintained without a disassembler open.
#include "tow3_intro_movie.hpp"

#include "tow3_env.hpp"
#include "tow3_window.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace tow3::features::intro_movie {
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

// Diagnostic switch: PSPRECOMP_TOW3_MPEG_DIAG=1 prints every movie HLE call.
bool IntroMovieFeature::mpeg_diag() {
    static const bool enabled = tow3::env_present("PSPRECOMP_TOW3_MPEG_DIAG");
    return enabled;
}

// Current presented-frame count exposed to traces (0 before registration).
std::uint32_t IntroMovieFeature::present_count() const {
    return callbacks_.present_count != nullptr ? callbacks_.present_count() : 0u;
}

// Publish the movie-completion event flag through the HLE core callback.
bool IntroMovieFeature::reset_media_event_flag(psprecomp::Runtime &runtime,
                                               std::uint32_t pattern) {
    if (callbacks_.reset_event_flag == nullptr) return false;
    return callbacks_.reset_event_flag(runtime, "cOnMediaStream", pattern);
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

// Mark one guest ringbuffer packet as consumed. The title throttles its movie
// loop on sceMpegRingbufferAvailableSize, so keeping the used count at capacity
// stalls the post-movie transition forever. Ringbuffer block layout (48 bytes):
//   +0  packets (capacity)   +4  read index (consumed)
//   +8  written count        +12 used count
//   +16 packet size (2048)   +20 data pointer
//   +24 callback             +28 callback arg
//   +32 data upper bound     +36..44 spare (left zero)
void IntroMovieFeature::consume_mpeg_packets(psprecomp::Runtime &runtime,
                                             std::uint32_t mpeg,
                                             std::uint32_t count) {
    MpegState *state = mpeg_state_for(runtime, mpeg);
    if (state == nullptr || state->ringbuffer == 0u ||
        !runtime.memory().contains(state->ringbuffer, 48u) || count == 0u) {
        return;
    }
    const std::uint32_t used = runtime.memory().load32(state->ringbuffer + 12u);
    runtime.memory().store32(state->ringbuffer + 12u,
                             used > count ? used - count : 0u);
    const std::uint32_t read = runtime.memory().load32(state->ringbuffer + 4u);
    runtime.memory().store32(state->ringbuffer + 4u, read + count);
}

// Lazily open the host ATRAC player on the .pmf file. Falls back to the
// profile's expected title/title.pmf path when the guest opened the file
// through a path the host did not record (e.g. a direct UMD read).
bool IntroMovieFeature::ensure_atrac_player(psprecomp::Runtime &runtime,
                                           std::string &error) {
    if (atrac_player_ && atrac_player_->is_open()) return true;
    std::string path = pmf_host_path_;
    std::error_code filesystem_error;
    if (path.empty()) {
        const std::filesystem::path candidates[] = {
            runtime.game_root() / "PSP_GAME" / "USRDIR" / "title" / "title.pmf",
            runtime.game_root() / "PSP_GAME" / "USRDIR" / "movie" / "title.pmf",
        };
        for (const auto &candidate : candidates) {
            if (std::filesystem::is_regular_file(candidate, filesystem_error)) {
                path = candidate.string();
                break;
            }
        }
    }
    if (path.empty() || !std::filesystem::is_regular_file(path, filesystem_error)) {
        error = "Atrac source not found: " + path;
        return false;
    }
    auto player = std::make_unique<tow3::AtracPlayer>();
    if (!player->open(path, error)) return false;
    atrac_player_ = std::move(player);
    if (mpeg_diag())
        std::cerr << "[tow3-mpeg] opened Atrac stream, frames="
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
    auto player = std::make_unique<tow3::MpegPlayer>();
    if (!player->open(path, error)) return false;
    mpeg_player_ = std::move(player);
    if (mpeg_diag()) std::cerr << "[tow3-mpeg] opened host stream \"" << path << "\"\n";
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
                      std::uint32_t frame_width, std::uint32_t pixel_mode,
                      const std::vector<std::uint8_t> &rgba, int width, int height) {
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
    for (int y = 0; y < height; ++y) {
        const std::uint8_t *source = rgba.data() +
            static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4u;
        const std::uint32_t row = destination + static_cast<std::uint32_t>(y) *
            frame_width * bytes_per_pixel;
        for (std::uint32_t x = 0; x < copy_width; ++x) {
            const std::uint8_t r = source[x * 4u + 0u];
            const std::uint8_t g = source[x * 4u + 1u];
            const std::uint8_t b = source[x * 4u + 2u];
            if (pixel_mode == 3u) {
                runtime.memory().store32(row + x * 4u,
                    static_cast<std::uint32_t>(r) |
                    (static_cast<std::uint32_t>(g) << 8u) |
                    (static_cast<std::uint32_t>(b) << 16u));
            } else if (pixel_mode == 0u) {
                runtime.memory().store16(row + x * 2u,
                    static_cast<std::uint16_t>(((r >> 3u) << 11u) |
                                               ((g >> 2u) << 5u) |
                                               (b >> 3u)));
            } else if (pixel_mode == 1u) {
                runtime.memory().store16(row + x * 2u,
                    static_cast<std::uint16_t>(((b >> 3u) << 11u) |
                                               ((g >> 3u) << 6u) |
                                               ((r >> 3u) << 1u) | 1u));
            } else if (pixel_mode == 2u) {
                runtime.memory().store16(row + x * 2u,
                    static_cast<std::uint16_t>(((b >> 4u) << 12u) |
                                               ((g >> 4u) << 8u) |
                                               ((r >> 4u) << 4u)));
            } else {
                return false;
            }
        }
    }
    return true;
}

void IntroMovieFeature::note_pmf_source(const std::string &host_path, std::uint32_t packet_count) {
    pmf_host_path_ = host_path;
    pmf_packet_count_ = packet_count;
}

bool IntroMovieFeature::video_eof() const {
    return video_eof_;
}

const psprecomp::GuestMemory *IntroMovieFeature::memory() const {
    return memory_;
}

void IntroMovieFeature::register_hle(psprecomp::Runtime &runtime, const Callbacks &callbacks) {
    callbacks_ = callbacks;
    memory_ = &runtime.memory();

    // -----------------------------------------------------------------------
    // sceDmacMemcpy: the movie path uses DMA to copy 512x272 ABGR8888 frames
    // into VRAM before the GE blits them to the 16-bit display buffer. Until
    // the GE blitter path is complete, present those buffers directly so the
    // decoded opening movie is visible. Other DMA users get an ordinary copy.
    // -----------------------------------------------------------------------
    runtime.register_hle("sceDmac", 0x617F3FE6u, // sceDmacMemcpy
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t destination = ctx.gpr[4];
            const std::uint32_t source = ctx.gpr[5];
            const std::uint32_t size = ctx.gpr[6];
            if (mpeg_diag()) {
                std::cerr << "[tow3-mpeg] dma dst=" << psprecomp::hex32(destination)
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
            if ((destination == 0x04088000u || destination == 0x04110000u) &&
                size == 557056u) {
                window_present(rt.memory(), destination, 512u, 3u);
            }
            ctx.set_gpr(2, 0u);
        });

    // -----------------------------------------------------------------------
    // sceMpeg lifecycle and stream queries.
    // -----------------------------------------------------------------------
    runtime.register_hle("sceMpeg", 0x682A619Bu, // sceMpegInit
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (mpeg_diag()) std::cerr << "[tow3-mpeg] init\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x13407F13u, // sceMpegRingbufferDestruct
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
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
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x874624D6u, // sceMpegFinish
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (mpeg_player_) mpeg_player_->close();
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xD7A29F46u, // sceMpegRingbufferQueryMemSize
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            // One MPEG packet is 2048 bytes plus the 104-byte descriptor.
            ctx.set_gpr(2, ctx.gpr[4] * 2152u);
        });
    runtime.register_hle("sceMpeg", 0xC132E22Fu, // sceMpegQueryMemSize
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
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
            if (mpeg_diag()) {
                std::cerr << "[tow3-mpeg] ringbuffer-construct ring=" << psprecomp::hex32(ringbuffer)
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
            // Fields are documented at consume_mpeg_packet().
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
            rt.memory().store32(ringbuffer + 44u, 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xD8C5F121u, // sceMpegCreate
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t mpeg_address = ctx.gpr[4];
            const std::uint32_t work = ctx.gpr[5];
            const std::uint32_t size = ctx.gpr[6];
            const std::uint32_t ringbuffer = ctx.gpr[7];
            const std::uint32_t frame_width = ctx.gpr[8];
            if (mpeg_diag()) {
                std::cerr << "[tow3-mpeg] create mpeg=" << psprecomp::hex32(mpeg_address)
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
            // The MPEG handle lives in the caller's work buffer. The guest's
            // MPEG object at `mpeg_address` stores the handle pointer; the
            // handle block starts with the "LIBMPEG/001" signature that the
            // game validates, then fields used by query/decode calls.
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
            if (mpeg_diag()) {
                std::cerr << "[tow3-mpeg] query-offset mpeg=" << psprecomp::hex32(ctx.gpr[4])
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
            if (mpeg_diag()) {
                std::cerr << "[tow3-mpeg] regist mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " type=" << ctx.gpr[5] << " num=" << ctx.gpr[6] << "\n";
            }
            ctx.set_gpr(2, next_stream++);
        });
    runtime.register_hle("sceMpeg", 0x591A4AA2u, // sceMpegUnRegistStream
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xA780CF7Eu, // sceMpegMallocAvcEsBuf
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 1u);
        });
    runtime.register_hle("sceMpeg", 0xCEB870B1u, // sceMpegFreeAvcEsBuf
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x167AFD9Eu, // sceMpegInitAu
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t buffer = ctx.gpr[5];
            const std::uint32_t au = ctx.gpr[6];
            if (au == 0u || !rt.memory().contains(au, 0x18u)) {
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            // Guest SceMpegAccessUnit layout (0x18 bytes):
            //   +0x00/+0x04 pts low/high, +0x08/+0x0C dts low/high,
            //   +0x10 esBuffer, +0x14 esSize.
            // AVC E.S. size is 2048; ATRAC E.S. size is 2112.
            const bool avc = buffer == 1u || buffer == 2u;
            rt.memory().store32(au + 0x00u, 0u);
            rt.memory().store32(au + 0x04u, 0u);
            rt.memory().store32(au + 0x08u, avc ? 0u : 0xFFFFFFFFu);
            rt.memory().store32(au + 0x0Cu, avc ? 0u : 0xFFFFFFFFu);
            rt.memory().store32(au + 0x10u, 0u);
            rt.memory().store32(au + 0x14u, avc ? 2048u : 2112u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xB240A59Eu, // sceMpegRingbufferPut
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t ringbuffer = ctx.gpr[4];
            if (ringbuffer == 0u || !rt.memory().contains(ringbuffer, 48u)) {
                ctx.set_gpr(2, 0x80020005u);
                return;
            }
            // Decoding is driven directly from the host stream; the guest
            // ringbuffer still needs plausible packet counts for its loop.
            if (mpeg_diag()) {
                std::cerr << "[tow3-mpeg] ringbuffer-put ring=" << psprecomp::hex32(ringbuffer)
                          << " num=" << ctx.gpr[5] << " avail=" << ctx.gpr[6] << "\n";
            }
            const std::uint32_t packets = rt.memory().load32(ringbuffer + 0u);
            const std::uint32_t written = rt.memory().load32(ringbuffer + 8u);
            const std::uint32_t used = rt.memory().load32(ringbuffer + 12u);
            const std::uint32_t requested = ctx.gpr[5];
            const std::uint32_t available = ctx.gpr[6];
            const std::uint32_t room = packets > used ? packets - used : 0u;
            // Put only as many packets as requested, available and fitting in
            // the ring (real sceMpegRingbufferPut semantics). Reporting more
            // lets the movie worker's byte counter run ahead of consumption
            // and finish the stream after roughly one ring's worth of frames.
            std::uint32_t num = std::min({requested, available, room});
            // The PMF's first 2048-byte packet is the PSMF header; stop at the
            // remaining data packets so the byte counter never overshoots.
            if (pmf_packet_count_ > 1u) {
                const std::uint32_t cap = pmf_packet_count_ - 1u;
                const std::uint32_t remaining = written < cap ? cap - written : 0u;
                num = std::min(num, remaining);
            }
            rt.memory().store32(ringbuffer + 8u, written + num);
            rt.memory().store32(ringbuffer + 12u, used + num);
            ctx.set_gpr(2, num);
        });
    runtime.register_hle("sceMpeg", 0x800C44DFu, // sceMpegAtracDecode
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t init = ctx.gpr[7];
            if (mpeg_diag()) {
                std::cerr << "[tow3-mpeg] atrac-decode mpeg=" << psprecomp::hex32(ctx.gpr[4])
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
                    if (mpeg_diag()) {
                        static std::uint32_t reads = 0u;
                        if (reads < 8u) {
                            ++reads;
                            std::cerr << "[tow3-mpeg] atrac-pcm bytes="
                                      << decoded_bytes << " frames="
                                      << atrac_player_->decoded_frames() << "\n";
                        }
                    }
                    rt.memory().copy_in(audio_buffer,
                        std::span<const std::uint8_t>(pcm.data(), pcm.size()));
                } else {
                    if (mpeg_diag()) std::cerr << "[tow3-mpeg] " << error << "\n";
                    rt.memory().zero(audio_buffer, 8192u);
                }
            }
            if (init != 0u && rt.memory().contains(init, 4u))
                rt.memory().store32(init, decoded_bytes != 0u ? 1u : 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xFE246728u, // sceMpegGetAvcAu
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t au = ctx.gpr[6];
            const std::uint32_t attr = ctx.gpr[7];
            if (mpeg_diag()) {
                std::cerr << "[tow3-mpeg] get-avc mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " stream=" << psprecomp::hex32(ctx.gpr[5])
                          << " au=" << psprecomp::hex32(au) << " attr=" << psprecomp::hex32(attr) << "\n";
            }
            if (au != 0u && rt.memory().contains(au, 0x18u)) {
                rt.memory().zero(au, 0x18u);
                rt.memory().store32(au + 0x14u, 2048u);
            }
            if (attr != 0u && rt.memory().contains(attr, 4u))
                rt.memory().store32(attr, 0u);
            if (video_eof_) {
                ctx.set_gpr(2, 0x80618001u); // SCE_MPEG_ERROR_NO_DATA
                return;
            }
            // One PSMF sector (2048 bytes) holds either video or audio PES
            // data; the real ringbuffer frees sectors as AUs are assembled.
            // Distribute the stream's data sectors across the video AUs so the
            // guest's "all bytes put" counter drains over the whole movie.
            std::uint32_t packets = 1u;
            if (MpegState *state = mpeg_state_for(rt, ctx.gpr[4]); state != nullptr) {
                std::string error;
                const std::uint32_t frames =
                    ensure_mpeg_player(rt, error) && mpeg_player_
                        ? mpeg_player_->estimated_frame_count() : 0u;
                const std::uint32_t total =
                    pmf_packet_count_ > 1u ? pmf_packet_count_ - 1u : 0u;
                if (frames > 0u && total > 0u) {
                    const std::uint64_t before =
                        static_cast<std::uint64_t>(state->video_aus) * total / frames;
                    const std::uint64_t after =
                        static_cast<std::uint64_t>(state->video_aus + 1u) * total / frames;
                    packets = static_cast<std::uint32_t>(
                        after > before ? after - before : 1u);
                }
                ++state->video_aus;
            }
            consume_mpeg_packets(rt, ctx.gpr[4], packets);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xE1CE83A7u, // sceMpegGetAtracAu
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t au = ctx.gpr[6];
            const std::uint32_t attr = ctx.gpr[7];
            if (mpeg_diag()) {
                std::cerr << "[tow3-mpeg] get-atrac mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " stream=" << psprecomp::hex32(ctx.gpr[5])
                          << " au=" << psprecomp::hex32(au) << "\n";
            }
            if (au != 0u && rt.memory().contains(au, 0x18u)) {
                rt.memory().zero(au, 0x18u);
                rt.memory().store32(au + 0x14u, 0u);
            }
            if (attr != 0u && rt.memory().contains(attr, 4u))
                rt.memory().store32(attr, 0u);
            if (video_eof_) {
                ctx.set_gpr(2, 0x80618001u); // SCE_MPEG_ERROR_NO_DATA
                return;
            }
            // The ATRAC stream is decoded from its own host stream; its sectors
            // are already accounted for in the video AU packet schedule.
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x0E3C2E9Du, // sceMpegAvcDecode
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t init = ctx.gpr[8];
            const std::uint32_t buffer_ptr = ctx.gpr[7];
            if (mpeg_diag()) {
                std::cerr << "[tow3-mpeg] avc-decode mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " au=" << psprecomp::hex32(ctx.gpr[5])
                          << " width=" << ctx.gpr[6]
                          << " buffer_ptr=" << psprecomp::hex32(buffer_ptr)
                          << " init=" << psprecomp::hex32(init)
                          << " frame=" << present_count()
                          << " dest=" << (buffer_ptr != 0u && rt.memory().contains(buffer_ptr, 4u)
                                               ? psprecomp::hex32(rt.memory().load32(buffer_ptr)) : "?")
                          << "\n";
            }
            std::string error;
            if (!ensure_mpeg_player(rt, error)) {
                if (mpeg_diag()) std::cerr << "[tow3-mpeg] " << error << "\n";
                if (init != 0u && rt.memory().contains(init, 4u))
                    rt.memory().store32(init, 0u);
                ctx.set_gpr(2, 1u);
                return;
            }
            int decoded_width = 0;
            int decoded_height = 0;
            const bool decoded = mpeg_player_->decode_next(
                frame_, decoded_width, decoded_height);
            if (!decoded) {
                video_eof_ = true;
                if (mpeg_diag()) {
                    std::cerr << "[tow3-mpeg] end of video stream\n";
                    if (MpegState *eof_state = mpeg_state_for(rt, ctx.gpr[4]);
                        eof_state != nullptr && eof_state->ringbuffer != 0u &&
                        rt.memory().contains(eof_state->ringbuffer, 48u)) {
                        std::cerr << "[tow3-mpeg] eof ring packets="
                                  << rt.memory().load32(eof_state->ringbuffer + 0u)
                                  << " read=" << rt.memory().load32(eof_state->ringbuffer + 4u)
                                  << " written=" << rt.memory().load32(eof_state->ringbuffer + 8u)
                                  << " used=" << rt.memory().load32(eof_state->ringbuffer + 12u)
                                  << "\n";
                    }
                }
                if (init != 0u && rt.memory().contains(init, 4u))
                    rt.memory().store32(init, 0u);
                // Clear the stale "stream active" bit and publish the
                // completion event once so the file reader can drain.
                reset_media_event_flag(rt, 0x0Fu);
                // PPSSPP A/B: the real movie task ends with [fp+0x2C] == 0.
                // Treat end-of-stream as a successful no-frame decode.
                ctx.set_gpr(2, 0u);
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
                if (mpeg_diag()) {
                    std::cerr << "[tow3-mpeg] write failed dest="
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
                // Detail layout used by the game's movie pump:
                //   +0  frames available (0 at EOF, 1 otherwise)
                //   +4  decoded frame counter
                //   +8  width (480), +12 height (272)
                //   +32 stream active flag (same 0/1 as +0)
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
            if (status != 0u && rt.memory().contains(status, 4u))
                rt.memory().store32(status, 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xBE45C5A6u, // sceMpegAvcDecodeMode
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (mpeg_diag() && ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 8u)) {
                std::cerr << "[tow3-mpeg] decode-mode mpeg=" << psprecomp::hex32(ctx.gpr[4])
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
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xF8DCB679u, // sceMpegQueryAtracEsSize
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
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

void IntroMovieFeature::observe_vcount(psprecomp::Runtime &runtime,
                    const psprecomp::AllegrexContext &ctx,
                    std::uint32_t vcount) {
    // The movie pump's task frame is the stack frame (fp = $30) of code inside
    // the configured return-address window. Under PSPRECOMP_TOW3_MOVIE_STOP or
    // PSPRECOMP_TOW3_MOVIE_COUNTERS sample it so a stalled loop is visible.
    const bool in_movie_loop =
        profile_.movie_loop_ra_end != 0u &&
        ctx.gpr[31] >= profile_.movie_loop_ra_begin &&
        ctx.gpr[31] < profile_.movie_loop_ra_end;
    if ((tow3::env_present("PSPRECOMP_TOW3_MOVIE_STOP") ||
         tow3::env_present("PSPRECOMP_TOW3_MOVIE_COUNTERS")) &&
        in_movie_loop) {
        movie_vcount_ = vcount;
        movie_fp_ = ctx.gpr[30];
        if (movie_fp_ != 0u && runtime.memory().contains(movie_fp_, 0x38u)) {
            // Frame fields printed by report_state(): +0x18, +0x1C, +0x30,
            // +0x34 are movie-progress counters (requested vs done).
            movie_counter_18_ = runtime.memory().load32(movie_fp_ + 0x18u);
            movie_counter_1c_ = runtime.memory().load32(movie_fp_ + 0x1Cu);
            movie_counter_30_ = runtime.memory().load32(movie_fp_ + 0x30u);
            movie_counter_34_ = runtime.memory().load32(movie_fp_ + 0x34u);
        }
    }
    if (tow3::env_present("PSPRECOMP_TOW3_MOVIE_COUNTERS") &&
        in_movie_loop) {
        static std::uint32_t last_vcount = 0xFFFFFFFFu;
        static std::uint32_t logs = 0u;
        if (vcount != last_vcount && logs < 240u) {
            const std::uint32_t fp = ctx.gpr[30];
            if (fp != 0u && runtime.memory().contains(fp, 0x34u)) {
                std::cerr << "[movie-counters] ra="
                          << psprecomp::hex32(ctx.gpr[31])
                          << " fp=" << psprecomp::hex32(fp)
                          << " +18=" << psprecomp::hex32(
                                 runtime.memory().load32(fp + 0x18u))
                          << " +1C=" << psprecomp::hex32(
                                 runtime.memory().load32(fp + 0x1Cu))
                          << " +30=" << psprecomp::hex32(
                                 runtime.memory().load32(fp + 0x30u))
                          << " vcount=" << vcount << "\n";
                last_vcount = vcount;
                ++logs;
            }
        }
    }
}

void IntroMovieFeature::note_thread_deleted(psprecomp::Runtime &runtime,
                         const psprecomp::AllegrexContext &ctx,
                         const std::string &thread_name) {
    // PSPRECOMP_TOW3_MOVIE_RESULT=1: when the movie's soundThread is deleted,
    // its frame pointer is still in $30 and [fp+0x2C] holds the movie task
    // result (0 = finished normally, non-zero = aborted/error).
    if (tow3::env_present("PSPRECOMP_TOW3_MOVIE_RESULT") &&
        thread_name == "soundThread" && ctx.gpr[30] != 0u &&
        runtime.memory().contains(ctx.gpr[30] + 0x2Cu, 4u)) {
        std::cerr << "[tow3] movie result="
                  << psprecomp::hex32(runtime.memory().load32(ctx.gpr[30] + 0x2Cu))
                  << " fp=" << psprecomp::hex32(ctx.gpr[30]) << "\n";
    }
}

void IntroMovieFeature::report_state() const {
    if (!tow3::env_present("PSPRECOMP_TOW3_MOVIE_STOP")) return;
    const std::uint64_t decoded =
        mpeg_player_ != nullptr ? mpeg_player_->decoded_frames() : 0u;
    std::cerr << "[tow3-movie-stop] video_eof=" << (video_eof_ ? 1 : 0)
              << " decoded_frames=" << decoded
              << " vcount=" << movie_vcount_
              << " fp=" << psprecomp::hex32(movie_fp_)
              << " +18=" << psprecomp::hex32(movie_counter_18_)
              << " +1C=" << psprecomp::hex32(movie_counter_1c_)
              << " +30=" << psprecomp::hex32(movie_counter_30_)
              << " +34=" << psprecomp::hex32(movie_counter_34_);
    if (memory_ != nullptr && profile_.task_state_global_a != 0u &&
        profile_.task_state_global_b != 0u &&
        memory_->contains(profile_.task_state_global_a, 4u) &&
        memory_->contains(profile_.task_state_global_b, 4u)) {
        // Task state globals polled by the movie code at shutdown.
        std::cerr << " task_state_a="
                  << psprecomp::hex32(
                         memory_->load32(profile_.task_state_global_a))
                  << " task_state_b="
                  << psprecomp::hex32(
                         memory_->load32(profile_.task_state_global_b));
    }
    std::cerr << "\n";
    // Dump every distinct guest ringbuffer once (handle + address alias share).
    std::vector<std::uint32_t> seen;
    for (const auto &[key, state] : states_) {
        (void)key;
        const std::uint32_t ringbuffer = state.ringbuffer;
        if (ringbuffer == 0u ||
            std::find(seen.begin(), seen.end(), ringbuffer) != seen.end()) {
            continue;
        }
        seen.push_back(ringbuffer);
        if (memory_ == nullptr ||
            !memory_->contains(ringbuffer, 48u)) {
            continue;
        }
        std::cerr << "[tow3-movie-stop] ring=" << psprecomp::hex32(ringbuffer)
                  << " packets=" << psprecomp::hex32(
                         memory_->load32(ringbuffer + 0u))
                  << " read=" << psprecomp::hex32(
                         memory_->load32(ringbuffer + 4u))
                  << " written=" << psprecomp::hex32(
                         memory_->load32(ringbuffer + 8u))
                  << " used=" << psprecomp::hex32(
                         memory_->load32(ringbuffer + 12u)) << "\n";
    }
}

} // namespace tow3::features::intro_movie
