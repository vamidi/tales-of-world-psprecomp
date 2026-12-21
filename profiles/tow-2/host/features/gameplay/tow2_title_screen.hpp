#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow2_memory_partitions.hpp"
#include "kernel/tow2_scheduler.hpp"

#include <cstdint>

// Title-screen feature for Tales of the World: Radiant Mythology 2.
//
// What the game does here
// -----------------------
// After the opening movie, user_main hands the title archive
// (`disc0:/PSP_GAME/USRDIR/title/title.arc`) to the title screen. The title
// screen runs as four small guest threads on top of the engine's scene/task
// loop, and its transition to the next scene is driven by the frame the game
// renders through the GE. In the native port some of that handoff never runs
// because a missing scenario/producer leaves a flag set; TitleScreenFeature
// owns the title-specific emulation and diagnostics that let the title reach
// character creation.
//
// Guest memory this feature interprets
// -----------------------------------
//   0x08D14F2C  pointer to the active scene object (scene id is a u16 at +4)
//   0x08D14F54  pointer to the title state manager passed to 0x08813874
//   0x08D14F10  pointer to the title object (the first field of the group at
//               0x08D14F10..0x08D14F18: title object, pump object, fade object)
//   title+0x4F68  movie-finished flag cleared when the title screen starts
//   title+0x2F00  (12032) embedded asset container; vtable +0x4B08, observed
//               state word at container+1228 (0x4CC), bytes +1232/+1233
//   title+12036  container+4, checked before reading the vtable
//   scene+4      current scene id (u16, valid range 0..27)
//   scene+0x3C80 scene-active byte forced to 1 by PSPRECOMP_TOW2_TITLE_TRIGGER
//   0x08D030D0   0x34-byte GE callback/descriptor area; when mapped, the
//               feature seeds a zeroed GE context pointer at 0x08D03100
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW2_TITLE_TRIGGER=1      enable the title handoff model
//   PSPRECOMP_TOW2_SCAN_TITLE_PTR=1     boot-time pointer probe (bootstrap)
//   PSPRECOMP_TOW2_SCENE_ID=<0..27>     force the scene id when triggering
//   PSPRECOMP_TOW2_SCENE_START=1        run the real scene manager start path
//   PSPRECOMP_TOW2_SCENE_REG=1          also run the scene register routine
//   PSPRECOMP_TOW2_TITLE_ARC_OPEN=1     probe the guest title.arc open
//   PSPRECOMP_TOW2_TITLE_MOUNT=1        probe the title archive mount routine
//   PSPRECOMP_TOW2_TITLE_MOUNT_THREAD=1 run the mount routine as a guest thread
//   PSPRECOMP_TOW2_TITLE_VTABLE=1       dump the container vtable
//   PSPRECOMP_TOW2_GE_DRAW_STUB=1       stub the null-GE-context draw routine
//   PSPRECOMP_TOW2_HOLD_USER_MAIN=1     park user_main while the mount runs
//   PSPRECOMP_TOW2_DRIVE_CONTAINER=1    arm the container-drive probe
//   PSPRECOMP_TOW2_VFS_FIND=1           probe the VFS mount table after mount
//   PSPRECOMP_TOW2_EZBIND_PROBE=1       probe the guest EZBIND open wrapper
//   PSPRECOMP_TOW2_SCAN_FN_PTR=1        scan for relocated 0x08970A00 pointers
//
// The feature never touches game state unless one of these knobs is set or a
// modeled transition requests it, so default runs stay deterministic.
namespace tow2::features::title_screen {

class TitleScreenFeature {
public:
    // The scheduler spawns/holds threads; the partition arena supplies the
    // title's zeroed GE-context scratch block.
    TitleScreenFeature(Scheduler &scheduler, MemoryPartitions &partitions);
    TitleScreenFeature(const TitleScreenFeature &) = delete;
    TitleScreenFeature &operator=(const TitleScreenFeature &) = delete;
    // Registers the reserved title thread entry points (0x0F000000..0x0F000003)
    // and the optional GE draw stub when their environment gates are active.
    // Must be called once from register_hle before Runtime::run.
    void register_hle(psprecomp::Runtime &runtime);

    // Called by sceKernelDeleteThread when the movie's "soundThread" exits.
    // Under PSPRECOMP_TOW2_TITLE_TRIGGER this runs the title handoff: records
    // the title object, clears the movie flag, optionally forces the scene
    // active/id, and spawns the four title threads (or the mount-thread probe).
    // Returns true when the mount-thread probe created and started its thread.
    bool on_sound_thread_deleted(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx);

    // Boot-time diagnostic probe (PSPRECOMP_TOW2_SCAN_TITLE_PTR): logs relocated
    // pointers to the title asset name strings and reads the title state slots.
    static void scan_title_pointers(psprecomp::Runtime &runtime);

    // Title object pointer captured from 0x08D14F10 at the movie handoff.
    std::uint32_t title_object() const;

    // Guest buffer that holds the raw title.arc image, captured from the
    // sector-addressed UMD read (used by the title mount diagnostics).
    void note_title_archive_loaded(std::uint32_t buffer, std::uint32_t bytes);
    std::uint32_t title_archive_buffer() const;
    std::uint32_t title_archive_bytes() const;

    // UID of the title mount thread (-1 when it has not been created). The
    // scheduler consults it for the SleepThreadCB mount spin and for the
    // "hold user_main" semaphore diagnostics.
    std::int32_t mount_thread_uid() const;
    void set_mount_thread_uid(std::int32_t uid);

private:
    // Title thread entry stubs, used as raw function pointers for the reserved
    // kTitle*Thread addresses. They read/write the active instance state via
    // s_active_; only one TitleScreenFeature is registered per process.
    static void title_creator_thread_entry(psprecomp::Runtime &runtime,
                                           psprecomp::AllegrexContext &ctx);
    static void title_state_thread_entry(psprecomp::Runtime &runtime,
                                         psprecomp::AllegrexContext &ctx);
    static void title_thread_creator_entry(psprecomp::Runtime &,
                                           psprecomp::AllegrexContext &ctx);
    static void title_state2_thread_entry(psprecomp::Runtime &runtime,
                                          psprecomp::AllegrexContext &ctx);

    // Diagnostic no-op for the guest GE draw routine 0x08A76ED8 (null GE
    // context in the title path).
    static void ge_draw_stub(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx);

    // Logs the current active scene pointer and id with a title prefix.
    static void log_scene_state(psprecomp::Runtime &runtime, const char *tag);

    // Create and immediately start a guest thread through the scheduler.
    std::int32_t spawn_thread(psprecomp::Runtime &runtime, std::uint32_t entry,
                              std::uint32_t priority, std::uint32_t stack_size);

    // Reserve and publish a zeroed 0x40-byte guest GE context when the GE
    // descriptor area at 0x08D030D0 is mapped.
    void seed_ge_context(psprecomp::Runtime &runtime);

    Scheduler &scheduler_;
    MemoryPartitions &partitions_;
    std::uint32_t title_object_ = 0u;     // captured title object (0x08D14F10)
    std::uint32_t title_archive_buffer_ = 0u; // raw archive guest buffer
    std::uint32_t title_archive_bytes_ = 0u;  // raw archive byte count
    std::int32_t mount_thread_uid_ = -1;  // title mount thread uid or -1
    static TitleScreenFeature *s_active_; // instance serving static entries
};

} // namespace tow2::features::title_screen
