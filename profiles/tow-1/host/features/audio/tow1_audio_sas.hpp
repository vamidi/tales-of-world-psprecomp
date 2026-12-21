#pragma once

#include "psprecomp/runtime.hpp"
#include "tow1_audio_common.hpp"

#include <array>
#include <cstdint>
#include <vector>

// sceSasCore feature for ToW1.
//
// What the game does here
// -----------------------
// The game drives title/menu BGM and SFX through the PSP SAS synth (a 32-voice
// sample/ADSR mixer). This feature is a real software implementation:
//   * VAG (PS-ADPCM) sample decoding with loop markers and pitch/volume;
//   * per-voice ADSR envelopes (linear, bent, exponential and direct curves)
//     plus noise voices (LFSR);
//   * __sceSasCore / __sceSasCoreWithMix rendering into stereo interleaved or
//     4-planar guest output buffers, with global mix gains;
//   * host output submission on mixer port 8 and queue-aware pacing.
//
// When the guest forwards the SAS output buffer through sceAudio, sceAudio
// calls observe_sce_audio_buffer(); the matching recent SAS output sets the
// guest_outputs_ flag so SAS does not also submit the same buffer to the host
// (avoiding double playback).
//
// Guest memory this feature writes
// --------------------------------
//   __sceSasCore output buffer (a1 / gpr[5]): `frames * 4` bytes (stereo
//   interleaved) or `frames * 8` bytes (4-plane output mode=1).
//   VAG sample data is read through GuestMemory at address `addr` for `size`
//   bytes passed to __sceSasSetVoice.
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW1_SAS_DIAG=1
//       Log init, set-voice, key-on/off, pitch/volume/ADSR, render details.
//   PSPRECOMP_TOW1_SAS_DUMP=<path>
//       Dump up to the first four decoded VAG inputs to <path>.<n>.vag.
//   PSPRECOMP_TOW1_AUDIO_DISABLE / AUDIO_MAX_DELAY_US
//       Shared host start/pacing controls (AudioHost).
namespace tow1::features::audio_sas {

namespace detail {

// SAS envelope full scale (30-bit fixed point) and volume full scale (0x1000).
constexpr std::uint32_t kEnvelopeMax = 0x40000000u;
constexpr std::uint32_t kVolumeMax = 0x1000u;

// One sceSasCore synth voice. Envelope curve types:
//   0 linear+, 1 linear-, 2 bent, 3 exp-, 4 exp+, 5 direct.
struct SasVoice {
    std::uint32_t vag_addr{};          // guest VAG source address (diagnostics)
    std::uint32_t vag_size{};          // guest VAG byte size (diagnostics)
    bool loop{};                       // loop requested/resolved by VAG markers
    bool keyed{};                      // voice currently keyed on
    bool releasing{};                  // release phase active
    bool paused{};                     // __sceSasSetPause mask bit
    bool configured{};                 // ADSR/SL configured (starts at envelope 0)
    bool noise{};                      // noise generator instead of sample
    int pitch{0x1000};                 // pitch in 1/4096 units (0x1000 = 1.0)
    int volume_l{static_cast<int>(kVolumeMax)}; // left volume 0..0x1000
    int volume_r{static_cast<int>(kVolumeMax)}; // right volume 0..0x1000
    std::uint32_t attack_rate{0x40000000u};  // envelope step rates
    std::uint32_t decay_rate{0x40000000u};
    std::uint32_t sustain_rate{0u};
    std::uint32_t release_rate{0x40000000u};
    std::uint32_t attack_type{0u};     // 0 linear+, 1 linear-, 2 bent, 3 exp-, 4 exp+, 5 direct
    std::uint32_t decay_type{1u};
    std::uint32_t sustain_type{1u};
    std::uint32_t release_type{1u};
    std::uint32_t sustain_level{kEnvelopeMax}; // sustain level 0..0x40000000
    int noise_clock{};                 // noise clock 0..0x3F (0 = off)
    std::uint32_t lfsr{0x1234567u};    // noise LFSR state
    double envelope{0.0};              // current envelope 0..kEnvelopeMax
    int envelope_state{};              // 0 off, 1 attack, 2 decay, 3 sustain, 4 release
    int warmup{};                      // key-on click-suppression samples left
    std::vector<std::int16_t> samples; // decoded PCM samples
    std::size_t loop_start{};          // loop start sample index
    std::size_t loop_end{};            // loop end sample index (exclusive)
    double position{0.0};              // fractional sample playback position
};

// Global sceSasCore core state: one core object with up to 32 voices, grain
// size, output mode (0 stereo interleaved / 1 four-planar), sample rate and
// keyed/ended/paused voice bitmasks.
struct SasState {
    std::uint32_t core{};            // guest core struct address (Init arg0)
    std::int32_t grain{256};         // samples rendered per call
    std::int32_t max_voices{32};     // voices enabled by Init
    std::int32_t output_mode{0};     // 0 = stereo interleaved, 1 = 4 planar
    std::int32_t sample_rate{44100}; // rate from Init
    std::uint32_t voice_mask{};      // bit i set while voice i is keyed
    std::uint32_t end_mask{};        // bit i set when voice i has finished
    std::uint32_t pause_mask{};      // bit i set while voice i is paused
    std::array<SasVoice, 32> voices{};
};

} // namespace detail

class SasAudioFeature {
public:
    // Host services the SAS handlers need.
    struct Callbacks {
        // Shared host output start/rate/pacing helper (non-null after setup).
        audio_common::AudioHost *host = nullptr;
        // Scheduler delay used after each rendered grain.
        void (*delay_current_thread)(psprecomp::Runtime &,
                                     psprecomp::AllegrexContext &,
                                     std::uint32_t microseconds) = nullptr;
    };

    SasAudioFeature() = default;
    SasAudioFeature(const SasAudioFeature &) = delete;
    SasAudioFeature &operator=(const SasAudioFeature &) = delete;

    // Registers all sceSasCore NID handlers. Must be called once before run().
    void register_hle(psprecomp::Runtime &runtime, const Callbacks &callbacks);

    // Called by SceAudioFeature when it submits a guest buffer. If the buffer
    // matches one of the recent SAS output buffers, the guest is forwarding
    // SAS output through sceAudio; suppress SAS's own host submission.
    void observe_sce_audio_buffer(std::uint32_t buffer);

    // Last __sceSasCore output buffer address (for AUDIO_DIAG diagnostics).
    [[nodiscard]] std::uint32_t last_output() const;

private:
    [[nodiscard]] static bool diag_enabled();

    // Voice state helpers.
    void finish_voice(std::size_t index);
    void start_voice(std::size_t index);
    void key_off_voice(std::size_t index);
    void walk_curve(detail::SasVoice &voice, std::uint32_t type,
                    std::uint32_t rate);
    void advance_envelope(detail::SasVoice &voice);

    // Rate decoding helpers for __sceSasSetSimpleADSR.
    [[nodiscard]] static std::uint32_t simple_rate(int value);
    [[nodiscard]] static std::uint32_t exponent_rate(int value);
    [[nodiscard]] static std::uint32_t release_rate(std::uint32_t envelope2);
    [[nodiscard]] static std::uint32_t decay_rate(std::uint32_t level);
    [[nodiscard]] static std::uint32_t simple_sustain_rate(
        std::uint32_t envelope2);

    // Decode one PlayStation 4-bit ADPCM VAG sample into `voice`.
    [[nodiscard]] bool decode_vag_sample(const psprecomp::GuestMemory &memory,
                                         std::uint32_t address,
                                         std::uint32_t bytes,
                                         detail::SasVoice &voice);

    // __sceSasCore / __sceSasCoreWithMix render path.
    void render(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
                bool with_mix);

    Callbacks callbacks_{};
    detail::SasState state_{};

    // Cross-module output coordination with SceAudioFeature.
    bool guest_outputs_ = false;              // guest forwards SAS buffer
    std::uint32_t last_output_ = 0u;          // last output buffer address
    std::array<std::uint32_t, 8> output_history_{}; // recent output addresses
    std::size_t output_history_index_ = 0u;   // ring write index
};

} // namespace tow1::features::audio_sas
