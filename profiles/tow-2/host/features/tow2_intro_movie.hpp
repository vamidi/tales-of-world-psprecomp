#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>
#include <string>

// Intro-movie feature for Tales of the World: Radiant Mythology 2.
//
// The game opens `disc0:/PSP_GAME/USRDIR/title/title.pmf` (PSMF container with
// H.264 video and ATRAC3+ audio) during boot, streams it through sceMpeg, and
// finishes when the video decoder reaches EOF. This module owns everything
// that makes that work in the native host:
//
//   * the guest-visible sceMpeg lifecycle (ringbuffer, AU, AVC/ATRAC decode),
//   * the two FFmpeg-backed host decoders (MpegPlayer / AtracPlayer),
//   * the projected memory model of the guest's ringbuffer/AU structures,
//   * the "movie ended" marker (`video_eof`) that other HLE paths consult,
//   * the optional 512x272 movie-buffer DMA present until the GE blitter is
//     complete, and
//   * its diagnostics (PSPRECOMP_TOW2_MPEG_DIAG / MOVIE_STOP / COUNTERS).
//
// Diagnostics are printed only to stderr; the module has no other file output.
namespace tow2::features::intro_movie {

// Host services the movie feature needs from the HLE scheduler core, which is
// private to tow2_hle.cpp. Passing them in keeps the feature free to move.
struct Callbacks {
    // Number of guest frames presented so far (used only in stderr traces).
    std::uint32_t (*present_count)() = nullptr;

    // Sets/resets the named guest event flag (used at video EOF to publish
    // cOnMediaStream = 0x0F so the file reader can finish draining).
    bool (*reset_event_flag)(psprecomp::Runtime &, const std::string &name,
                             std::uint32_t pattern) = nullptr;
};

// Registers all movie HLE imports (sceMpeg + movie-path sceDmacMemcpy) and
// remembers the runtime memory for the shutdown report. Must be called once
// from register_hle before the runtime starts.
void register_hle(psprecomp::Runtime &runtime, const Callbacks &callbacks);

// Called when the guest opens a .pmf file through IoFileMgr. Records the host
// path of the source file and its packet count (file size / 2048 bytes) so
// the decoders open the same file and the ringbuffer model stops exactly at
// the stream end instead of overshooting the player's exit state.
void note_pmf_source(const std::string &host_path, std::uint32_t packet_count);

// True once sceMpegAvcDecode has seen the end of the H.264 stream. Cleared
// only when a new sceMpegCreate stream is created.
bool video_eof();

// Guest memory previously handed to register_hle, or nullptr before that.
const psprecomp::GuestMemory *memory();

// Called from sceDisplayGetVcount. Under PSPRECOMP_TOW2_MOVIE_STOP or
// PSPRECOMP_TOW2_MOVIE_COUNTERS, samples the movie task's stack frame (fp) at
// guest PCs 0x08A63C00..0x08A63CFF to help diagnose stalls in the movie loop.
void observe_vcount(psprecomp::Runtime &runtime,
                    const psprecomp::AllegrexContext &ctx,
                    std::uint32_t vcount);

// Called when sceKernelDeleteThread removes a thread. Under
// PSPRECOMP_TOW2_MOVIE_RESULT, logs the movie result word at [fp+0x2C] when
// the movie's "soundThread" is deleted.
void note_thread_deleted(psprecomp::Runtime &runtime,
                         const psprecomp::AllegrexContext &ctx,
                         const std::string &thread_name);

// Prints the end-of-run movie summary when PSPRECOMP_TOW2_MOVIE_STOP is set.
void report_state();

} // namespace tow2::features::intro_movie
