#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow3_scheduler.hpp"
#include "tow3_atrac_stream.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// Audio HLE for Tales of the World: Radiant Mythology 3.
//
// Owns the three guest audio contracts on top of the host audio backend
// (tow3_audio_mix.cpp / tow3_audio_win32.cpp / tow3_audio_nx.cpp):
//
//   * sceAudio: eight hardware output channels (reserve/release, format,
//     buffer length, volume, frequency, blocking/non-blocking output);
//   * sceSasCore: the VAG (PS-ADPCM) voice decoder, 32-voice mixer, pitch,
//     volume, loop points, noise generator and ADSR envelope state machine;
//   * sceAtrac3plus: in-memory ATRAC3/ATRAC3+ streams decoded through
//     tow3_atrac_stream (FFmpeg) and exposed through the 26 imported NIDs.
//
// When a sound-manager global address is configured (tow3_game_config.hpp),
// the feature also retires the embedded cSoundMusic task state on each
// displayed frame: the host does not run the guest music mixer, so a
// running->idle transition is modeled unless PSPRECOMP_TOW3_SOUND_WAIT=1 keeps
// the true wait.
//
// Environment knobs
// -----------------
//   PSPRECOMP_TOW3_AUDIO_DISABLE=1       run audio state machines without device
//   PSPRECOMP_TOW3_AUDIO_DIAG=1          log sceAudio submissions
//   PSPRECOMP_TOW3_AUDIO_DUMP=<wav>      handled by the host mixer
//   PSPRECOMP_TOW3_AUDIO_MAX_DELAY_US=   pacing cap (default 250000)
//   PSPRECOMP_TOW3_SAS_DIAG=1            log sceSasCore mixer events
//   PSPRECOMP_TOW3_SAS_DUMP=<prefix>     dump up to 4 guest VAG samples
//   PSPRECOMP_TOW3_ATRAC_DIAG=1          log sceAtrac3plus stream events
//   PSPRECOMP_TOW3_SOUND_DIAG=1          kernel event-flag sound trace (kernel)
//   PSPRECOMP_TOW3_SOUND_WAIT=1          keep the real music-task wait
namespace tow3::features::audio {

class AudioFeature {
public:
    AudioFeature(Scheduler &scheduler, const std::uint64_t &present_count,
                 std::uint32_t sound_manager_global = 0u);
    AudioFeature(const AudioFeature &) = delete;
    AudioFeature &operator=(const AudioFeature &) = delete;

    // Installs all sceAudio, sceSasCore and sceAtrac3plus NID handlers. Must
    // be called once from register_hle before the runtime starts.
    void register_hle(psprecomp::Runtime &runtime);

    // Called once per displayed frame from sceDisplaySetFrameBuf to retire the
    // silent cSoundMusic task when it is in the running->idle wait.
    void on_frame(psprecomp::Runtime &runtime);

private:
    static constexpr std::uint32_t kSasEnvelopeMax = 0x40000000u;
    static constexpr std::uint32_t kSasVolumeMax = 0x1000u;

    // One sceSasCore voice (32 voices per core). The host decodes VAG PS-ADPCM
    // into `samples` on SetVoice and runs the ADSR envelope state machine per
    // audio sample; the guest only sees handles/parameters and the result PCM.
    struct SasVoice {
        std::uint32_t vag_addr{};       // guest VAG/PS-ADPCM sample address
        std::uint32_t vag_size{};       // guest sample buffer size in bytes
        bool loop{};                    // VAG loop flag (block flag 0x07/0x06)
        bool keyed{};                   // voice currently playing (key-on)
        bool releasing{};               // key-off release phase active
        bool paused{};                  // sceSasSetPause state
        bool configured{};              // ADSR/envelope parameters were set
        bool noise{};                   // noise generator enabled (SetNoise)
        int pitch{0x1000};              // 0x1000 = 1.0x sample rate
        int volume_l{static_cast<int>(kSasVolumeMax)};
        int volume_r{static_cast<int>(kSasVolumeMax)};
        // Envelope rates are in the game's 30-bit fixed-step form. Types are
        // 0 linear+, 1 linear-, 2 bent, 3 exp-, 4 exp+, 5 direct.
        std::uint32_t attack_rate{0x40000000u};
        std::uint32_t decay_rate{0x40000000u};
        std::uint32_t sustain_rate{0u};
        std::uint32_t release_rate{0x40000000u};
        std::uint32_t attack_type{0u};
        std::uint32_t decay_type{1u};
        std::uint32_t sustain_type{1u};
        std::uint32_t release_type{1u};
        std::uint32_t sustain_level{kSasEnvelopeMax};
        int noise_clock{};              // noise frequency selector (0..0x3F)
        std::uint32_t lfsr{0x1234567u}; // noise LFSR state
        double envelope{0.0};           // current envelope level
        int envelope_state{};           // 0 off, 1 attack, 2 decay, 3 sustain, 4 release
        int warmup{};                   // pitch-scaled silence after key-on
        std::vector<std::int16_t> samples; // decoded mono samples (host copy)
        std::size_t loop_start{};       // decoded loop start sample index
        std::size_t loop_end{};         // decoded loop end sample index
        double position{0.0};           // fractional sample cursor
    };

    // One sceSasCore instance (the game creates one core and programs voices).
    struct SasState {
        std::uint32_t core{};        // guest SAS core object handle
        std::int32_t grain{256};     // grain size configured by sceSasInit
        std::int32_t max_voices{32}; // voice count (PSP max 32)
        std::int32_t output_mode{0}; // 0 = stereo interleaved, 1 = 4 planar
        std::int32_t sample_rate{44100};
        std::uint32_t voice_mask{};  // bit N = voice N keyed/on
        std::uint32_t end_mask{};    // bit N = voice N finished (end flag)
        std::uint32_t pause_mask{};  // bit N = voice N paused
        std::array<SasVoice, 32> voices{};
    };

    struct AtracSlot {
        std::unique_ptr<Atrac3Stream> stream;
    };

    void register_atrac_hle(psprecomp::Runtime &runtime);
    void register_sce_audio_hle(psprecomp::Runtime &runtime);
    void register_sas_hle(psprecomp::Runtime &runtime);

    bool audio_disabled() const { return audio_disabled_; }
    bool audio_diag() const { return audio_diag_; }
    bool sas_diag() const { return sas_diag_; }
    bool atrac_diag() const { return atrac_diag_; }
    void ensure_audio_started();
    std::uint32_t audio_pacing_us(int port, std::uint32_t frames,
                                  std::uint32_t target_ms) const;

    // VAG decoding and envelope helpers.
    bool decode_vag_sample(const psprecomp::GuestMemory &memory,
                           std::uint32_t address, std::uint32_t bytes,
                           SasVoice &voice);
    static std::uint32_t sas_simple_rate(int value);
    static std::uint32_t sas_exponent_rate(int value);
    static std::uint32_t sas_release_rate(std::uint32_t envelope2);
    static std::uint32_t sas_decay_rate(std::uint32_t level);
    static std::uint32_t sas_simple_sustain_rate(std::uint32_t envelope2);
    void sas_finish_voice(std::size_t index);
    void sas_start_voice(std::size_t index);
    void sas_key_off_voice(std::size_t index);
    static void sas_walk_curve(SasVoice &voice, std::uint32_t type,
                               std::uint32_t rate);
    static void sas_advance_envelope(SasVoice &voice);
    void sas_render(psprecomp::Runtime &runtime,
                    psprecomp::AllegrexContext &ctx, bool with_mix);

    // sceAudio submission/pacing helpers.
    void enqueue_audio(psprecomp::Runtime &runtime, std::uint32_t channel,
                       std::uint32_t left_vol, std::uint32_t right_vol,
                       std::uint32_t buffer);
    void audio_output_blocking(psprecomp::Runtime &runtime,
                               psprecomp::AllegrexContext &ctx);
    void audio_output_panned_blocking(psprecomp::Runtime &runtime,
                                      psprecomp::AllegrexContext &ctx);

    // sceAtrac3plus helpers.
    Atrac3Stream *find_atrac(std::uint32_t id);
    std::uint32_t open_atrac(psprecomp::Runtime &runtime, std::uint32_t address,
                             std::uint32_t size, std::int32_t reuse_id,
                             std::uint32_t *out_id);
    std::uint32_t atrac_remaining_frames(std::uint32_t id);

    Scheduler &scheduler_;
    const std::uint64_t &present_count_;
    std::uint32_t sound_manager_global_ = 0u;

    // Environment configuration.
    bool audio_disabled_ = false;
    bool audio_diag_ = false;
    bool sas_diag_ = false;
    bool atrac_diag_ = false;
    std::uint32_t max_audio_delay_us_ = 250000u;
    std::string vag_dump_path_;

    // sceAudio hardware channels (8 channels as on PSP firmware).
    std::array<bool, 8> audio_channel_reserved_{};
    std::array<std::uint32_t, 8> audio_channel_samples_{};
    std::array<std::uint32_t, 8> audio_channel_format_{}; // 0=mono, 1=stereo
    std::array<std::uint32_t, 8> audio_channel_volume_l_{};
    std::array<std::uint32_t, 8> audio_channel_volume_r_{};
    std::uint32_t audio_rate_ = 44100u; // sceAudioSetFrequency
    bool audio_started_ = false;        // host audio backend start attempted

    // SAS output history diagnostics.
    std::uint32_t sas_last_output_ = 0u;
    bool sas_guest_outputs_ = false;
    std::array<std::uint32_t, 8> sas_output_history_{};
    std::size_t sas_output_history_index_ = 0u;
    SasState sas_{};
    std::vector<float> sas_mix_;        // scratch stereo mix for one grain
    std::vector<std::int16_t> sas_pcm_; // scratch interleaved PCM for one grain

    // sceAtrac3plus stream table.
    std::unordered_map<std::int32_t, AtracSlot> atrac_streams_;
    std::int32_t next_atrac_id_ = 0;

    // Bounded diagnostic counters (formerly function-local statics).
    std::uint32_t music_task_retired_ = 0u;
    std::uint64_t audio_probe_logged_ = 0u;
    std::uint32_t vag_dump_index_ = 0u;
    std::uint64_t sas_render_logged_ = 0u;
    std::uint64_t sas_key_on_logged_ = 0u;
    std::uint64_t sas_key_off_logged_ = 0u;
    std::uint64_t sas_voice_logged_ = 0u;
    std::uint64_t sas_pitch_logged_ = 0u;
    std::uint64_t sas_volume_logged_ = 0u;
    std::uint64_t sas_adsr_logged_ = 0u;
    std::uint64_t sas_simple_adsr_logged_ = 0u;
};

} // namespace tow3::features::audio
