#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>

// Character creation + on-screen keyboard (OSK) feature for ToW1.
//
// What the game does here
// -----------------------
// After the title screen the player starts a new game and enters a character
// name through the PSP OSK (sceUtility*Osk*). This port has no host modal
// dialog, so the OSK handlers complete the dialog immediately:
//   * OskInitStart copies the supplied initial name (or the default "Radiant"
//     when the initial string is empty) into the output buffer, sets
//     OSK_RESULT_CHANGED (2) and enters the visible state;
//   * OskUpdate follows the game's own loop by moving to QUIT (3), which makes
//     the guest call OskShutdownStart;
//   * OskShutdownStart finishes the dialog (status NONE/0) and fires the
//     post-OSK handoff callbacks used by window capture, pad auto input and
//     GE post-OSK diagnostics.
// The same feature owns the sceUtility system parameter queries the game uses
// during character creation (language, date/time format, nickname).
//
// Guest memory this feature interprets
// -----------------------------------
//   OSK params (SceUtilityOskParams, 0x40 bytes at a0 of OskInitStart):
//     +0x1C base.result (written 0)
//     +0x34 pointer to SceUtilityOskData
//     +0x38 OSK dialog state word: 3 visible, 4 quit, 5 finished
//   SceUtilityOskData (0x34 bytes at params+0x34):
//     +32 initial UTF-16LE string pointer
//     +40 output UTF-16LE string pointer
//     +44 result word (written 2 = OSK_RESULT_CHANGED)
//     +48 maximum output length in UTF-16 code units
//   System parameter queries:
//     int  a0=id, a1=destination word (language=1 English, button pref ids
//          2/3, parental 4, time format 5=24h, date format 6=DD/MM/YYYY,
//          timezone 7, DST 8, adhoc 9, WLAN save 10)
//     string a0=id (1 = nickname), a1=destination, a2=size in bytes
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW1_OSK_DIAG=1
//       Log OSK init/update/status/shutdown transitions.
//   PSPRECOMP_TOW1_POST_OSK_FRAME=<path>
//       Arm the first post-OSK frame capture (handled by the window layer).
//   PSPRECOMP_TOW1_GE_POST_OSK_DIAG=1
//       Enable GE post-OSK enqueue/sync tracing after OSK shutdown.
//   Post-OSK input variables (POST_OSK_BUTTON, POST_OSK_INPUT_*,
//   AUTO_STOP_AFTER_OSK) are read by PadInputFeature::on_osk_shutdown().
namespace tow1::features::character_creation {

class CharacterCreationFeature {
public:
    // Host services the OSK handlers need from the HLE core/window/pad/GE
    // layers, supplied as plain callbacks so this module stays independent.
    struct Callbacks {
        // Current guest scheduler clock (for PadInputFeature's post-OSK state).
        std::uint64_t (*now_us)() = nullptr;
        // Marks the current presenter count as the post-OSK gameplay clock.
        void (*mark_post_osk)() = nullptr;
        // Hands the post-OSK transition to the pad input feature.
        void (*on_osk_shutdown)(std::uint64_t now_us) = nullptr;
        // Arms an optional one-shot post-OSK frame capture path.
        void (*arm_post_osk_capture)(const char *path) = nullptr;
        // Enables optional GE post-OSK diagnostic tracing.
        void (*set_ge_post_osk)(bool active) = nullptr;
    };

    CharacterCreationFeature() = default;
    CharacterCreationFeature(const CharacterCreationFeature &) = delete;
    CharacterCreationFeature &operator=(const CharacterCreationFeature &) = delete;

    // Registers the sceUtility OSK and system-parameter handlers. Must be
    // called once before Runtime::run.
    void register_hle(psprecomp::Runtime &runtime, const Callbacks &callbacks);

private:
    // sceUtilityGetSystemParamInt (id=a0, destination=a1).
    static void get_system_param_int(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx);
    // sceUtilityGetSystemParamString (id=a0, destination=a1, size=a2).
    static void get_system_param_string(psprecomp::Runtime &runtime,
                                        psprecomp::AllegrexContext &ctx);
    // Handles the common OskInitStart payload copy and result publication.
    void init_osk(psprecomp::Runtime &runtime, std::uint32_t params);
    // Applies the ShutdownStart dialog state and fires post-OSK callbacks.
    void finish_osk(psprecomp::Runtime &runtime, std::uint32_t params);

    Callbacks callbacks_{};

    // Current OSK dialog state (PSP_UTILITY_DIALOG_*): 0 NONE, 2 VISIBLE,
    // 3 QUIT. Written by Init/Update/ShutdownStart and read by GetStatus.
    std::int32_t osk_status_ = 0;
    // Guest SceUtilityOskParams pointer saved by InitStart so Update and
    // ShutdownStart can write the state word at params+0x38.
    std::uint32_t osk_params_ = 0u;
};

} // namespace tow1::features::character_creation
