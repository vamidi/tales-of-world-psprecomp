#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>
#include <string>

// GE + display HLE feature for ToW1.
//
// What this module owns
// ---------------------
// The sceGe_user and sceDisplay HLE imports that sit above tow1_ge.cpp (the
// display-list executor) and ge/ge_renderer.cpp (the rasterizer):
//   * sceGe_user: EDRAM address/size (0x04000000 / 2 MiB), list enqueue
//     (head/tail) forwarding to ge_enqueue()/ge_enqueue_head(), list sync and
//     draw sync forwarding to ge_sync()/ge_draw_sync(), stall-address updates
//     to ge_update_stall(), and callback/break/continue no-ops;
//   * sceDisplay: mode selection, framebuffer selection (forwards to
//     ge_set_framebuffer(), which flushes pending lists and presents through
//     tow1_window.cpp), vblank waits, the vblank wait tick, frame count,
//     59.94 fps constant and framebuffer query;
//   * the optional GE list dump diagnostic gated by PSPRECOMP_GE_DIAG;
//   * the vblank accounting state used by sceDisplayGetVcount.
//
// Guest state interpreted here
// ----------------------------
//   0x08DB61D0  title object pointer: when sceDisplayWaitVblankStartCB sees
//               the video EOF marker and this pointer is 0, it wakes the
//               ModuleDispatcher thread (movie->title queue pump handoff).
//   0x08E0E3C8   title/init state word logged by WAIT_DIAG.
//   0x08E0E3CC   next-state word logged by WAIT_DIAG.
//   Framebuffer address/stride/format are host state mirroring the last
//   sceDisplaySetFrameBuf call and returned by sceDisplayGetFrameBuf.
//
// Environment knobs
// -----------------
//   PSPRECOMP_GE_DIAG=1
//       Log framebuffer selections and the first 40 GE list enqueue dumps.
//   PSPRECOMP_TOW1_GE_STALL_DIAG=1
//       Log the first 24 sceGeListUpdateStallAddr calls.
//   PSPRECOMP_TOW1_VBLANK_DIAG=1
//       Log vblank frame/time/AVC-call deltas on frame buffer presents.
//   PSPRECOMP_TOW1_WAIT_DIAG=1
//       Log vblank wait and vcount diagnostics (PC/RA/title/state/now).
//   PSPRECOMP_TOW1_NO_WAIT_TIME=1
//       Do not advance the virtual guest clock in the vblank wait tick.
//   PSPRECOMP_TOW1_VCOUNT_TICK=N
//       Every N sceDisplayGetVcount calls without a real vblank wait, advance
//       time one frame and signal SleepSema (default 1000).
//   PSPRECOMP_TOW1_WALL_CLOCK=1 (Switch only)
//       Drive the cooperative guest clock from wall time on each present and
//       yield at the present boundary.
namespace tow1::features::ge_hle {

class GeHleFeature {
public:
    // Host services the GE/display handlers need from scheduler/movie.
    struct Callbacks {
        // Guest scheduler clock in microseconds.
        std::uint64_t (*now_us)() = nullptr;
        // Sets the guest scheduler clock in microseconds.
        void (*set_now_us)(std::uint64_t value) = nullptr;
        // Delays the current guest thread for `microseconds`.
        void (*delay_current_thread)(psprecomp::Runtime &,
                                     psprecomp::AllegrexContext &,
                                     std::uint32_t microseconds) = nullptr;
        // Wakes a sleeping guest thread by name (v0=0), true if found.
        bool (*wake_thread_by_name)(const char *name) = nullptr;
        // Aligns the scheduler's next modeled vblank edge to now+16683.
        void (*reschedule_next_vblank)() = nullptr;
        // Signals the guest SleepSema semaphore once.
        void (*signal_sleep_semaphore_for_vblank)() = nullptr;
        // True once the intro movie video stream reached EOF.
        bool (*movie_video_eof)() = nullptr;
        // Number of sceMpegAvcDecode calls (VBLANK_DIAG delta).
        std::uint64_t (*movie_avc_decode_calls)() = nullptr;
        // Current guest thread uid/name for the GE list diagnostic.
        std::int32_t (*current_uid)() = nullptr;
        std::string (*current_thread_name)() = nullptr;
    };

    GeHleFeature() = default;
    GeHleFeature(const GeHleFeature &) = delete;
    GeHleFeature &operator=(const GeHleFeature &) = delete;

    // Registers all sceGe_user and sceDisplay NID handlers. Must be called
    // once before runtime.run().
    void register_hle(psprecomp::Runtime &runtime, const Callbacks &callbacks);

private:
    // Logs one GE display list enqueue (first 40 lists, first prim list details)
    // under PSPRECOMP_GE_DIAG.
    void dump_ge_list(psprecomp::Runtime &runtime, std::uint32_t address,
                      std::uint32_t stall, std::uint32_t callback,
                      const char *kind);

    // Advances the virtual guest clock one 59.94 Hz frame (16683 us) unless
    // PSPRECOMP_TOW1_NO_WAIT_TIME is set, and records a real wait generation.
    void display_wait_tick();

    Callbacks callbacks_{};

    // Last sceDisplaySetMode arguments (host mirror for diagnostics).
    std::uint32_t display_mode_ = 0u;
    std::uint32_t display_width_ = 480u;
    std::uint32_t display_height_ = 272u;

    // Last sceDisplaySetFrameBuf arguments; returned by GetFrameBuf and passed
    // to ge_set_framebuffer().
    std::uint32_t framebuffer_ = 0u;
    std::uint32_t framebuffer_stride_ = 0u;
    std::uint32_t framebuffer_format_ = 0u;

    // GE list diagnostic counters (cap logging to 40 enqueue lists / 4 prim
    // list detail dumps).
    std::uint32_t ge_diag_lists_ = 0u;
    std::uint32_t ge_diag_prim_lists_ = 0u;

    // Vblank accounting: display_wait_tick advances the wait generation; the
    // GetVcount tick advances time only when no real wait happened this frame
    // (wait_generation == tick_generation).
    std::uint64_t vblank_wait_generation_ = 0u;
    std::uint64_t vblank_tick_generation_ = 0u;
};

} // namespace tow1::features::ge_hle
