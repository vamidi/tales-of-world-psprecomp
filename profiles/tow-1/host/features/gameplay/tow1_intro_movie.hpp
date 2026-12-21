#pragma once

#include "psprecomp/runtime.hpp"
#include "tow1_atrac.hpp"
#include "tow1_mpeg.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// Intro-movie feature for Tales of the World: Radiant Mythology (tow-1).
//
// What the game does here
// -----------------------
// During boot the game opens `disc0:/PSP_GAME/USRDIR/title/title.pmf` (PSMF
// container with H.264 video + ATRAC3+ audio), streams it through the sceMpeg
// imports, and ends the movie when the video decoder reaches EOF. The host
// decodes the same file with FFmpeg through MpegPlayer/AtracPlayer instead of
// emulating the PSP hardware codecs.
//
// IntroMovieFeature owns everything that makes that path work:
//   * the guest-visible sceMpeg lifecycle (ringbuffer, AU, AVC/ATRAC decode),
//   * the two FFmpeg-backed host decoders (MpegPlayer / AtracPlayer),
//   * the projected guest ringbuffer/AU structures,
//   * the "movie ended" marker (video_eof / atrac_eof) consulted by the HLE
//     scheduler, display wait, and title handoff paths,
//   * the optional host-side skip shortcut (any pad button or SKIP_MOVIE),
//   * the 2:2 pulldown frame duplication and 3-pending-frame AvcDecodeStop
//     teardown model, and
//   * its diagnostics (PSPRECOMP_TOW1_MPEG_DIAG / SKIP_MOVIE / MPEG_UNPACED).
//
// Guest memory this feature interprets
// -----------------------------------
//   SceMpeg ringbuffer control block (48 bytes at `ringbuffer`):
//     +0  packets (capacity)       +4  read index (consumed)
//     +8  written packet count     +12 used count
//     +16 packet size (2048)       +20 data pointer
//     +24 read callback            +28 callback argument
//     +32 data upper bound         +36..40 spare/zero
//     +44 guest vtable/end marker 0x08DBA950
//   The guest movie pump stops once its byte counter reaches the PSMF stream
//   size and the ringbuffer has drained, so Put/GetAvcAu/GetAtracAu must keep
//   this packet accounting exact.
//
//   MPEG handle block at `work + 0x30` (0x40 bytes, registered in states_):
//     +0  "LIBMPEG\0" signature    +8  "001\0" version
//     +12 0xFFFFFFFF               +16 ringbuffer address
//     +20 ringbuffer data upper bound
//   The guest passes either the MPEG object address or the handle address to
//   later calls; mpeg_state_for() resolves both.
//
//   Guest SceMpegAccessUnit (0x18 bytes at the `au` argument):
//     +0x00 pts low, +0x04 pts high, +0x08 dts low, +0x0C dts high,
//     +0x10 esBuffer, +0x14 esSize (AVC 2048, ATRAC 2112).
//
//   PSMF header (16 bytes at QueryStreamOffset/Size buffer):
//     +0  magic "PSMF" (0x464D5350 little-endian load)
//     +8  big-endian stream data offset, +0x0C big-endian stream byte size.
//
//   SceMpegAvcDecodeDetail (36 bytes at `detail`):
//     +0 frames available (1 while active, 0 at EOF),
//     +4 decoded frame counter, +8 width (480), +12 height (272),
//     +32 stream-active flag (same 0/1 as +0).
//
//   Movie frame pixel modes written by write_mpeg_frame():
//     3 = 32-bit ABGR8888 (r byte0, g byte1, b byte2, alpha 0)
//     0 = 16-bit RGB565 (r bits 11..15, g bits 5..10, b bits 0..4)
//     1 = 16-bit packed (b bits 11..15, g bits 6..10, r bits 1..5, bit0=1)
//     2 = 16-bit packed (b bits 12..15, g bits 8..11, r bits 4..7)
//   The destination row stride is the Create/frame_width argument (<=2048).
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW1_MPEG_DIAG=1
//       Log every sceMpeg call, stream query and decode result.
//   PSPRECOMP_TOW1_SKIP_MOVIE=1
//       Host-side skip: after 5 s of guest time, jump the host decoder to the
//       end. The guest's own Start/Select skip path is separate (guest code
//       calls sceMpegAvcDecodeFlush).
//   PSPRECOMP_TOW1_MPEG_UNPACED=1
//       Disable the 33366 us (2-vblank) video decode pacing model and decode
//       as fast as the guest asks.
//   PSPRECOMP_TOW1_MPEG_THREADS / PSPRECOMP_TOW1_MPEG_TIME_DIAG
//       FFmpeg decoder thread count override and decode/scale timing report
//       owned by tow1_mpeg.cpp.
//
// The instance must outlive the Runtime it registers handlers on because all
// sceMpeg/sceDmac HLE lambdas capture `this`.
namespace tow1::features::intro_movie {

class IntroMovieFeature {
public:
    // Host services the movie feature needs from the HLE scheduler core,
    // which is private to tow1_hle.cpp. Passing them in keeps the feature
    // independent of the scheduler globals.
    struct Callbacks {
        // Current guest scheduler clock in microseconds (used for the 5 s
        // SKIP_MOVIE threshold and trace timestamps).
        std::uint64_t (*now_us)() = nullptr;

        // Live window buttons OR-ed with PAD_SCRIPT events (no title auto
        // press). Any non-zero mask skips the movie host-side once at least
        // one video frame has decoded.
        std::uint32_t (*pad_buttons)() = nullptr;
    };

    IntroMovieFeature() = default;
    ~IntroMovieFeature();
    IntroMovieFeature(const IntroMovieFeature &) = delete;
    IntroMovieFeature &operator=(const IntroMovieFeature &) = delete;

    // Registers all movie HLE imports (sceMpeg + the movie-path sceDmacMemcpy)
    // and stores the callbacks. Must be called once before the runtime starts.
    void register_hle(psprecomp::Runtime &runtime, const Callbacks &callbacks);

    // Diagnostic switch: PSPRECOMP_TOW1_MPEG_DIAG=1. Also used by the HLE
    // core for wait-thread-end / event-flag / DMA traces.
    [[nodiscard]] static bool diag_enabled();

    // Called when IoFileMgr opens a .pmf file. Records the host path so the
    // decoders open the exact same file and resets the ringbuffer stream
    // byte accounting for the new stream.
    void note_pmf_source(const std::string &host_path);

    // True once sceMpegAvcDecode has seen the end of the H.264 stream (or
    // sceMpegAvcDecodeFlush marked both streams ended). Cleared when a new
    // sceMpegCreate stream is created. The HLE scheduler uses this to wake
    // the module queue pump and to hand off from movie to title.
    [[nodiscard]] bool video_eof() const;

    // True after the host MpegPlayer object has been constructed (matches the
    // old `g_mpeg_player != nullptr` handoff check in wakeup_thread()).
    [[nodiscard]] bool has_mpeg_player() const;

    // Host-decoded video frame count, for the shutdown thread report.
    [[nodiscard]] std::uint64_t decoded_frames() const;

    // Number of sceMpegAvcDecode calls, for the vblank diagnostic delta.
    [[nodiscard]] std::uint64_t avc_decode_calls() const;

private:
    // Guest-side per-stream state, keyed by both the guest's MPEG handle and
    // the MPEG object address (see sceMpegCreate).
    struct MpegState {
        std::uint32_t address{};       // guest MPEG object address (Create arg0)
        std::uint32_t work{};          // guest 64 KiB work buffer (Create arg1)
        std::uint32_t ringbuffer{};    // guest ringbuffer control block address
        std::uint32_t frame_width{};   // output frame stride requested by Create
        std::uint32_t stream_offset{}; // PSMF data offset from the header
        std::uint32_t stream_size{};   // PSMF stream byte size from the header
        std::uint32_t video_frames{};  // number of decoded AVC frames so far
        std::uint32_t last_status{};   // last status reported to the guest
        std::uint32_t pixel_mode{3u};  // 3=ABGR8888, 0/1/2=16-bit modes
        std::uint32_t es_buffer{};     // optional guest elementary-stream buffer
    };

    [[nodiscard]] std::uint64_t now_us() const;
    [[nodiscard]] std::uint32_t pad_buttons() const;

    // Resolve either the guest MPEG object address or its work-buffer handle.
    MpegState *mpeg_state_for(psprecomp::Runtime &runtime, std::uint32_t address);

    // Ringbuffer packet accounting helpers (layout documented above).
    [[nodiscard]] std::uint32_t ringbuffer_used(psprecomp::Runtime &runtime,
                                                std::uint32_t mpeg);
    void ringbuffer_drain_all(psprecomp::Runtime &runtime, std::uint32_t mpeg);
    void ringbuffer_consume_au(psprecomp::Runtime &runtime, std::uint32_t mpeg);

    // Lazily open the FFmpeg-backed host decoders on the recorded .pmf file.
    bool ensure_atrac_player(psprecomp::Runtime &runtime, std::string &error);
    bool ensure_mpeg_player(psprecomp::Runtime &runtime, std::string &error);

    // Convert one decoded RGBA8 frame into the guest's output pixel format.
    bool write_mpeg_frame(psprecomp::Runtime &runtime, std::uint32_t destination,
                          std::uint32_t frame_width, std::uint32_t pixel_mode,
                          const std::vector<std::uint8_t> &rgba,
                          int width, int height);

    Callbacks callbacks_{};

    // Guest stream records (MPEG object address and handle alias both map to
    // the same MpegState).
    std::unordered_map<std::uint32_t, MpegState> states_;
    std::unique_ptr<tow1::MpegPlayer> mpeg_player_;   // H.264/AVC decoder
    std::unique_ptr<tow1::AtracPlayer> atrac_player_; // ATRAC3+ decoder
    std::vector<std::uint8_t> frame_;                 // RGBA scratch frame
    int frame_width_ = 0;                             // last decoded width
    int frame_height_ = 0;                            // last decoded height
    bool video_eof_ = false;                          // video stream ended
    bool atrac_eof_ = false;                          // soft audio stream ended

    // Guest movie pump byte accounting: stream_size_ comes from the PSMF
    // header query, bytes_fed_ counts 2048-byte packets granted by Put.
    std::uint64_t stream_size_ = 0u;                  // PSMF stream byte size
    std::uint64_t bytes_fed_ = 0u;                    // bytes granted so far

    // Movie teardown model: after EOF the guest drains AUs already buffered in
    // its ringbuffer. avc_drain_frame_/atrac_drain_frame_ release one buffered
    // AU on the next Get/Decode call; avc_stop_pending_ starts at 3 because a
    // real PSP keeps a few decoded frames in the AVC display buffers.
    std::uint32_t avc_stop_pending_ = 0u;             // remaining stopped frames
    bool avc_drain_frame_ = false;                    // drain AVC AU next call
    bool atrac_drain_frame_ = false;                  // drain ATRAC AU next call

    std::uint64_t avc_decode_calls_ = 0u;             // sceMpegAvcDecode count

    // The .pmf file the guest opened; decoders read the same file.
    std::string pmf_host_path_;
};

} // namespace tow1::features::intro_movie
