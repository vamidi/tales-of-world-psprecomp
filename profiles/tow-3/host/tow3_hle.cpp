// ToW3 HLE composition root.
//
// This translation unit owns the feature instances and wires them together.
// Every guest contract lives in its own feature class:
//
//   kernel/tow3_kernel.{hpp,cpp}              KernelCore: MemoryPartitions,
//                                             Scheduler, KernelObjects and
//                                             SysMem/ThreadMan HLE.
//   features/system/tow3_display.{hpp,cpp}    sceDisplay framebuffer/vblank.
//   features/system/tow3_ge_hle.{hpp,cpp}     sceGe_user queue/sync/callback.
//   features/system/tow3_system_services.*    SysMem misc, Utils, Power,
//                                             Stdio, Suspend, PSID, LoadExec.
//   features/system/tow3_utility.*            sceUtility dialogs/system params.
//   features/input/tow3_pad_input.*           sceCtrl reads and input scripts.
//   features/audio/tow3_audio.*               sceAudio/SAS/Atrac3plus.
//   features/io/tow3_io.*                     IoFileMgr/ModuleMgr/UMD.
//   features/gameplay/tow3_intro_movie.*      sceMpeg and the movie path.
//   features/gameplay/tow3_title_screen.*     title archive/handoff state.
//   features/gameplay/tow3_character_creation.* charmake archive/object state.
//   features/gameplay/tow3_field.*            per-frame field models.
//   features/gameplay/tow3_skit.*             per-frame skit pacing.
//   features/diagnostics/tow3_diagnostics.*   opt-in RE traces and probes.
//   tow3_libfont.{hpp,cpp}                    sceLibFont host glyphs.
//
// Adding a new guest contract means adding it to the owning feature class and
// registering that feature here; no handler logic belongs in this file.
#include "tow3_hle.h"

#include "tow3_game_config.hpp"
#include "tow3_isolated_aot.hpp"

#include "kernel/tow3_kernel.hpp"
#include "features/system/tow3_display.hpp"
#include "features/system/tow3_ge_hle.hpp"
#include "features/system/tow3_system_services.hpp"
#include "features/system/tow3_rtc.hpp"
#include "features/system/tow3_utility.hpp"
#include "features/input/tow3_pad_input.hpp"
#include "features/audio/tow3_audio.hpp"
#include "features/io/tow3_io.hpp"
#include "features/gameplay/tow3_intro_movie.hpp"
#include "features/gameplay/tow3_title_screen.hpp"
#include "features/gameplay/tow3_character_creation.hpp"
#include "features/gameplay/tow3_field.hpp"
#include "features/gameplay/tow3_skit.hpp"
#include "features/diagnostics/tow3_diagnostics.hpp"
#include "tow3_libfont.hpp"

#include <cstdint>
#include <iostream>
#include <string>

namespace tow3 {
namespace {

KernelCore g_kernel_core;

features::display::DisplayFeature g_display(g_kernel_core.scheduler());
features::pad_input::PadInputFeature g_pad_input(
    g_kernel_core.scheduler(), g_display.present_count_ref());
features::intro_movie::IntroMovieFeature g_intro_movie;
features::title_screen::TitleScreenFeature g_title_screen(
    g_kernel_core.scheduler(), g_kernel_core.partitions());
features::character_creation::CharacterCreationFeature g_character_creation(
    g_kernel_core.scheduler());
features::io::IoFeature g_io(g_kernel_core.scheduler(), g_intro_movie,
                             g_character_creation, g_title_screen);
features::field::FieldFeature g_field(
    g_kernel_core.scheduler(), g_display.present_count_ref(), g_character_creation);
features::diagnostics::DiagnosticsFeature g_diagnostics(
    g_kernel_core.scheduler(), g_kernel_core.objects(),
    g_display.present_count_ref());
features::skit::SkitFeature g_skit(g_kernel_core.scheduler(),
                                   g_display.present_count_ref());
features::audio::AudioFeature g_audio(
    g_kernel_core.scheduler(), g_display.present_count_ref(),
    kGameAddresses.sound_manager_global);
features::system::SystemServicesFeature g_system(g_kernel_core.scheduler());
features::system::RtcFeature g_rtc(g_kernel_core.scheduler());
features::utility::UtilityFeature g_utility;
features::ge_hle::GeHleFeature g_ge_hle;
LibFontFeature g_libfont(g_kernel_core.scheduler());

KernelCore::Callbacks make_kernel_callbacks() {
    KernelCore::Callbacks callbacks;
    callbacks.pump_schedule_ra = kGameAddresses.pump_sleep_cb_return_address;
    callbacks.movie_video_eof = [] { return g_intro_movie.video_eof(); };
    callbacks.note_thread_deleted =
        [](psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
           const std::string &name) {
            g_intro_movie.note_thread_deleted(runtime, ctx, name);
        };
    callbacks.on_sound_thread_deleted =
        [](psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
            return g_title_screen.on_sound_thread_deleted(runtime, ctx);
        };
    callbacks.title_mount_thread_uid = [] {
        return g_title_screen.mount_thread_uid();
    };
    return callbacks;
}

features::intro_movie::IntroMovieFeature::Callbacks make_movie_callbacks() {
    features::intro_movie::IntroMovieFeature::Callbacks callbacks;
    callbacks.present_count = [] {
        return static_cast<std::uint32_t>(g_display.present_count());
    };
    callbacks.reset_event_flag =
        [](psprecomp::Runtime &runtime, const std::string &name,
           std::uint32_t pattern) {
            return g_kernel_core.objects().reset_named_event_flag(runtime, name,
                                                                  pattern);
        };
    return callbacks;
}

features::display::DisplayCallbacks make_display_callbacks() {
    features::display::DisplayCallbacks callbacks;
    callbacks.on_present = [](psprecomp::Runtime &runtime) {
        g_diagnostics.on_frame(runtime);
        g_audio.on_frame(runtime);
        g_skit.on_frame(runtime);
    };
    callbacks.on_present_with_context =
        [](psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
            g_field.on_frame(runtime, ctx);
        };
    callbacks.on_vcount =
        [](psprecomp::Runtime &runtime, const psprecomp::AllegrexContext &ctx,
           std::uint32_t vcount) {
            g_intro_movie.observe_vcount(runtime, ctx, vcount);
        };
    return callbacks;
}

} // namespace

void report_threads() {
    g_diagnostics.report_threads();
}

void register_overrides(psprecomp::Runtime &runtime) {
    g_character_creation.register_overrides(runtime);
    g_diagnostics.register_overrides(runtime);
}

void register_hle(psprecomp::Runtime &runtime, std::uint32_t user_arena_start) {
    g_diagnostics.register_hooks();
    g_title_screen.register_hle(runtime);
    g_kernel_core.partitions().reset(user_arena_start);
    g_io.set_module_end(user_arena_start);
    g_diagnostics.run_startup_probes(runtime, user_arena_start);
    g_kernel_core.initialize_runtime(runtime);

    g_system.register_hle(runtime);
    g_rtc.register_hle(runtime);
    g_kernel_core.register_hle(runtime, make_kernel_callbacks());

    g_intro_movie.set_profile_addresses(
        features::intro_movie::IntroMovieFeature::ProfileAddresses{
            kGameAddresses.movie_loop_ra_begin,
            kGameAddresses.movie_loop_ra_end,
            kGameAddresses.movie_task_state_global_a,
            kGameAddresses.movie_task_state_global_b});
    g_intro_movie.register_hle(runtime, make_movie_callbacks());

    g_ge_hle.register_hle(runtime);
    g_display.register_hle(runtime, make_display_callbacks());
    g_pad_input.register_hle(runtime);
    g_io.register_hle(runtime);
    g_audio.register_hle(runtime);
    g_utility.register_hle(runtime);
    g_libfont.register_hle(runtime);

    const std::uint64_t interval = g_kernel_core.install_starvation_hook();
    std::cout << "[tow3] scheduler and kernel objects initialized"
              << " (timeslice=" << interval << ")\n";
}

} // namespace tow3
