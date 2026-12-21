#pragma once

#include "psprecomp/runtime.hpp"
#include "tow1_audio_common.hpp"

#include <array>
#include <cstdint>

// sceAudio feature for ToW1.
//
// What the game does here
// -----------------------
// The guest uses the eight PSP sceAudio hardware channels for BGM/SFX/voice
// output. Each reserved channel owns one host mixer port, so several channels
// are summed by the host mixer instead of replacing one another. Blocking
// output calls are paced by AudioHost's queue-aware virtual delay; output
// calls with a channel volume scale by the channel gain times the call gain.
//
// When sceAudio submits the same buffer that __sceSasCore just mixed, the SAS
// module marks that buffer as guest-forwarded so SAS does not also submit it
// directly (which would play it twice). That match is delegated through
// Callbacks::note_output_buffer so the two audio modules stay decoupled.
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW1_AUDIO_DISABLE=1
//       Run the guest state machine without host device/pacing (AudioHost).
//   PSPRECOMP_TOW1_AUDIO_MAX_DELAY_US=N
//       Cap the virtual pacing delay (AudioHost, default 250000 us).
//   PSPRECOMP_TOW1_AUDIO_DIAG=1
//       Log the first 24 audio submissions with channel/frame/buffer details.
//
// Guest state is host-owned only: the eight channel records are indexed by the
// sceAudio channel number (0..7); no guest-visible struct is modified here.
namespace tow1::features::audio_sce {

class SceAudioFeature {
public:
    // Host services the sceAudio handlers need.
    struct Callbacks {
        // Shared host output start/rate/pacing helper (non-null after setup).
        audio_common::AudioHost *host = nullptr;
        // Scheduler delay used by blocking output calls.
        void (*delay_current_thread)(psprecomp::Runtime &,
                                     psprecomp::AllegrexContext &,
                                     std::uint32_t microseconds) = nullptr;
        // Informs the SAS module that this guest buffer was submitted through
        // sceAudio; delegates the recent-SAS-output history check.
        void (*note_output_buffer)(std::uint32_t buffer) = nullptr;
        // Last SAS output buffer address for AUDIO_DIAG (may be null).
        std::uint32_t (*sas_last_output)() = nullptr;
    };

    SceAudioFeature() = default;
    SceAudioFeature(const SceAudioFeature &) = delete;
    SceAudioFeature &operator=(const SceAudioFeature &) = delete;

    // Registers all sceAudio NID handlers. Must be called once before run().
    void register_hle(psprecomp::Runtime &runtime, const Callbacks &callbacks);

private:
    // True when PSPRECOMP_TOW1_AUDIO_DIAG is set.
    [[nodiscard]] static bool diag_enabled();

    // Copies/mixes one channel buffer into the host audio port. Checks the
    // guest channel state, bounds, and optional SAS-forwarded buffer notice.
    void enqueue_audio(psprecomp::Runtime &rt, std::uint32_t channel,
                       std::uint32_t left_vol, std::uint32_t right_vol,
                       std::uint32_t buffer);
    // Blocking Output call: enqueue then delay according to pacing.
    void output_blocking(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx);
    // Blocking OutputPanned call: same with independent L/R volumes.
    void output_panned_blocking(psprecomp::Runtime &rt,
                                psprecomp::AllegrexContext &ctx);

    Callbacks callbacks_{};

    // Per-channel sceAudio state (eight hardware channels):
    //   reserved - channel currently owned by the guest
    //   samples  - frame count per output call
    //   format   - 0 = mono, 1 = stereo
    //   volume_l/r - channel volume in 0..0x8000 (1.0 full scale)
    std::array<bool, 8> reserved_{};
    std::array<std::uint32_t, 8> samples_{};
    std::array<std::uint32_t, 8> format_{};
    std::array<std::uint32_t, 8> volume_l_{};
    std::array<std::uint32_t, 8> volume_r_{};
};

} // namespace tow1::features::audio_sce
