#pragma once

#include <cstdint>

// Shared host audio output seam for the ToW1 audio feature modules.
//
// The three sce* audio libraries own their own guest state, but they share two
// host-side concerns:
//   * whether the host output device is disabled (PSPRECOMP_TOW1_AUDIO_DISABLE)
//     and the one-time start of the output thread at the guest mix rate;
//   * queue-aware pacing: the guest's audio clock is virtual, so a blocking
//     output call is slowed by a virtual delay derived from the frames just
//     submitted and the current mixer backlog. Below the target prebuffer the
//     guest yields briefly; above it the delay grows (capped by
//     PSPRECOMP_TOW1_AUDIO_MAX_DELAY_US) so the sound thread runs and the
//     device catches up instead of overflowing or starving.
//
// SceAudioFeature owns the reported mix rate (sceAudioSetFrequency) and calls
// set_rate(); SceSasFeature shares the same rate for its pacing computation and
// the initial output-thread start. Keeping these fields here avoids either
// module reaching into the other and keeps tow1_hle.cpp free of audio state.
namespace tow1::features::audio_common {

class AudioHost {
public:
    AudioHost();
    AudioHost(const AudioHost &) = delete;
    AudioHost &operator=(const AudioHost &) = delete;

    // True when PSPRECOMP_TOW1_AUDIO_DISABLE is present: run the guest audio
    // state machine without touching the host device and without pacing.
    [[nodiscard]] bool disabled() const;

    // Starts the host audio output thread once at the current guest rate,
    // unless host audio is disabled. Safe to call repeatedly.
    void ensure_started();

    // Updates the guest mix rate used for future starts and pacing. Callers
    // validate the range before calling (sceAudio accepts 8000..192000 Hz).
    void set_rate(std::uint32_t rate);

    // Current guest mix rate in Hz (default 44100).
    [[nodiscard]] std::uint32_t rate() const;

    // Computes the virtual delay in microseconds for one blocking/synth call
    // on `port` after `frames` samples, targeting a `target_ms` queue depth.
    [[nodiscard]] std::uint32_t pacing_us(int port, std::uint32_t frames,
                                          std::uint32_t target_ms) const;

private:
    bool disabled_;                 // cached AUDIO_DISABLE presence
    bool started_ = false;          // host output thread start attempted
    std::uint32_t rate_ = 44100u;   // guest mix rate in Hz
    std::uint32_t max_delay_us_;    // cached AUDIO_MAX_DELAY_US (default 250000)
};

} // namespace tow1::features::audio_common
