#pragma once

#include "psprecomp/runtime.hpp"
#include "tow3_atrac.hpp"
#include "tow3_mpeg.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// Intro-movie feature for Tales of the World: Radiant Mythology 3.
//
// The game opens `disc0:/PSP_GAME/USRDIR/title/title.pmf` (PSMF container with
// H.264 video and ATRAC3+ audio) during boot, streams it through sceMpeg, and
// finishes when the video decoder reaches EOF. IntroMovieFeature owns
// everything that makes that work in the native host:
//
//   * the guest-visible sceMpeg lifecycle (ringbuffer, AU, AVC/ATRAC decode),
//   * the two FFmpeg-backed host decoders (MpegPlayer / AtracPlayer),
//   * the projected memory model of the guest's ringbuffer/AU structures,
//   * the "movie ended" marker (`video_eof`) that other HLE paths consult,
//   * the optional 512x272 movie-buffer DMA present until the GE blitter is
//     complete, and
//   * its diagnostics (PSPRECOMP_TOW3_MPEG_DIAG / MOVIE_STOP / COUNTERS).
//
// The instance must outlive the Runtime it registers handlers on because all
// sceMpeg HLE lambdas capture `this`.
namespace tow3::features::intro_movie {

class IntroMovieFeature {
public:
    // Host services the movie feature needs from the HLE scheduler core, which
    // is private to tow3_hle.cpp. Passing them in keeps the feature independent.
    struct Callbacks {
        // Number of guest frames presented so far (used only in stderr traces).
        std::uint32_t (*present_count)() = nullptr;

        // Sets/resets the named guest event flag (used at video EOF to publish
        // cOnMediaStream = 0x0F so the file reader can finish draining).
        bool (*reset_event_flag)(psprecomp::Runtime &, const std::string &name,
                                 std::uint32_t pattern) = nullptr;
    };

    // Tow-3-specific addresses used only by the opt-in movie diagnostics.
    // Zero values disable the corresponding probe.
    struct ProfileAddresses {
        std::uint32_t movie_loop_ra_begin = 0u;
        std::uint32_t movie_loop_ra_end = 0u;
        std::uint32_t task_state_global_a = 0u;
        std::uint32_t task_state_global_b = 0u;
    };

    IntroMovieFeature() = default;
    ~IntroMovieFeature();
    IntroMovieFeature(const IntroMovieFeature &) = delete;
    IntroMovieFeature &operator=(const IntroMovieFeature &) = delete;

    // Registers all movie HLE imports (sceMpeg + movie-path sceDmacMemcpy) and
    // records the runtime memory for the shutdown report. Must be called once
    // before the runtime starts.
    void register_hle(psprecomp::Runtime &runtime, const Callbacks &callbacks);

    void set_profile_addresses(const ProfileAddresses &addresses) {
        profile_ = addresses;
    }

    // Called when the guest opens a .pmf file through IoFileMgr. Records the
    // host path of the source file and its packet count (file size / 2048
    // bytes) so the decoders open the same file and the ringbuffer model stops
    // exactly at the stream end instead of overshooting the player's exit
    // state.
    void note_pmf_source(const std::string &host_path,
                         std::uint32_t packet_count);

    // True once sceMpegAvcDecode has seen the end of the H.264 stream. Cleared
    // only when a new sceMpegCreate stream is created.
    bool video_eof() const;

    // Guest memory passed to register_hle, or nullptr before that.
    const psprecomp::GuestMemory *memory() const;

    // Called from sceDisplayGetVcount. Under PSPRECOMP_TOW3_MOVIE_STOP or
    // PSPRECOMP_TOW3_MOVIE_COUNTERS, samples the movie task's stack frame (fp)
    // when the return address is inside ProfileAddresses::movie_loop_ra_*.
    void observe_vcount(psprecomp::Runtime &runtime,
                        const psprecomp::AllegrexContext &ctx,
                        std::uint32_t vcount);

    // Called when sceKernelDeleteThread removes a thread. Under
    // PSPRECOMP_TOW3_MOVIE_RESULT, logs the movie result word at [fp+0x2C] when
    // the movie's "soundThread" is deleted.
    void note_thread_deleted(psprecomp::Runtime &runtime,
                             const psprecomp::AllegrexContext &ctx,
                             const std::string &thread_name);

    // Prints the end-of-run movie summary when PSPRECOMP_TOW3_MOVIE_STOP is set.
    void report_state() const;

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
        std::uint32_t video_aus{};     // AVC access units handed to the guest
        std::uint32_t last_status{};   // last status reported to the guest
        std::uint32_t pixel_mode{3u};  // 3=ABGR8888, 0/1/2=16-bit modes
        std::uint32_t es_buffer{};     // optional guest elementary-stream buffer
    };

    // Diagnostic switch: PSPRECOMP_TOW3_MPEG_DIAG=1.
    static bool mpeg_diag();

    std::uint32_t present_count() const;
    bool reset_media_event_flag(psprecomp::Runtime &runtime, std::uint32_t pattern);

    // Resolve either the guest MPEG object address or its work-buffer handle.
    MpegState *mpeg_state_for(psprecomp::Runtime &runtime, std::uint32_t address);

    // Mark guest ringbuffer packets as consumed (layout documented in cpp).
    void consume_mpeg_packets(psprecomp::Runtime &runtime, std::uint32_t mpeg,
                              std::uint32_t count);

    // Lazily open the FFmpeg-backed host decoders on the recorded .pmf file.
    bool ensure_atrac_player(psprecomp::Runtime &runtime, std::string &error);
    bool ensure_mpeg_player(psprecomp::Runtime &runtime, std::string &error);

    // Convert one decoded RGBA8 frame into the guest's output pixel format.
    bool write_mpeg_frame(psprecomp::Runtime &runtime, std::uint32_t destination,
                          std::uint32_t frame_width, std::uint32_t pixel_mode,
                          const std::vector<std::uint8_t> &rgba,
                          int width, int height);

    Callbacks callbacks_{};
    ProfileAddresses profile_{};
    const psprecomp::GuestMemory *memory_ = nullptr;

    // The movie can have more than one handle alias: the guest address and the
    // work-buffer handle both resolve to the same stream record.
    std::unordered_map<std::uint32_t, MpegState> states_;
    std::unique_ptr<tow3::MpegPlayer> mpeg_player_;   // H.264/AVC decoder
    std::unique_ptr<tow3::AtracPlayer> atrac_player_; // ATRAC3+ decoder
    std::vector<std::uint8_t> frame_;                 // RGBA scratch frame
    bool video_eof_ = false;                          // stream end marker

    // The .pmf file the guest opened; decoders read the same file. packet_count
    // = file_size / 2048 (PSMF packets are 2048 bytes including the header).
    std::string pmf_host_path_;
    std::uint32_t pmf_packet_count_ = 0u;

    // Diagnostics for PSPRECOMP_TOW3_MOVIE_STOP / MOVIE_COUNTERS: captured
    // movie task frame (fp, $30) and counters at +0x18/+0x1C/+0x30/+0x34.
    std::uint32_t movie_fp_ = 0u;
    std::uint32_t movie_vcount_ = 0u;
    std::uint32_t movie_counter_18_ = 0u;
    std::uint32_t movie_counter_1c_ = 0u;
    std::uint32_t movie_counter_30_ = 0u;
    std::uint32_t movie_counter_34_ = 0u;
};

} // namespace tow3::features::intro_movie
