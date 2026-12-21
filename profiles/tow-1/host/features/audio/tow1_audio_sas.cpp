// sceSasCore VAG/ADSR synth feature for ToW1.
//
// See tow1_audio_sas.hpp for the voice state, guest output layout, callback
// seams and environment knobs.
#include "tow1_audio_sas.hpp"

#include "tow1_audio.hpp"
#include "tow1_env.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace tow1::features::audio_sas {
namespace {

std::uint32_t read_be32(const std::uint8_t *at) {
    return (static_cast<std::uint32_t>(at[0]) << 24u) |
           (static_cast<std::uint32_t>(at[1]) << 16u) |
           (static_cast<std::uint32_t>(at[2]) << 8u) |
           static_cast<std::uint32_t>(at[3]);
}

} // namespace

bool SasAudioFeature::diag_enabled() {
    static const bool enabled = tow1::env_present("PSPRECOMP_TOW1_SAS_DIAG");
    return enabled;
}

std::uint32_t SasAudioFeature::last_output() const {
    return last_output_;
}

void SasAudioFeature::observe_sce_audio_buffer(std::uint32_t buffer) {
    for (const std::uint32_t recent : output_history_) {
        if (recent != 0u && recent == buffer) {
            // The guest is submitting a buffer that __sceSasCore just mixed;
            // let this sceAudio call be the single playback path.
            guest_outputs_ = true;
            break;
        }
    }
}

// Decode a PlayStation 4-bit ADPCM sample. `bytes` is the size the guest
// passed to __sceSasSetVoice; the source may have a 0x30-byte VAGp header.
bool SasAudioFeature::decode_vag_sample(const psprecomp::GuestMemory &memory,
                                        std::uint32_t address,
                                        std::uint32_t bytes,
                                        detail::SasVoice &voice) {
    static const int kFilter[5][2] = {
        {0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
    voice.samples.clear();
    voice.loop_start = 0;
    voice.loop_end = 0;
    if (address == 0u || bytes < 16u) return false;
    if (!memory.contains(address, bytes)) return false;
    const std::uint8_t *base = memory.raw_pointer(address, bytes);
    if (base == nullptr) return false;
    if (const char *dump_path = tow1::env_value("PSPRECOMP_TOW1_SAS_DUMP");
        dump_path != nullptr && *dump_path != '\0') {
        static int dump_index = 0;
        if (dump_index < 4) {
            std::ofstream dump(std::string(dump_path) + "." +
                                   std::to_string(dump_index) + ".vag",
                               std::ios::binary | std::ios::trunc);
            dump.write(reinterpret_cast<const char *>(base),
                       static_cast<std::streamsize>(bytes));
            ++dump_index;
        }
    }

    std::size_t offset = 0;
    std::size_t data_size = bytes;
    if (bytes >= 0x30u && std::memcmp(base, "VAGp", 4) == 0) {
        const std::uint32_t declared = read_be32(base + 0x0Cu);
        offset = 0x30u;
        if (declared != 0u && declared <= bytes - offset)
            data_size = declared;
        else
            data_size = bytes - offset;
    }

    std::size_t blocks = data_size / 16u;
    if (blocks == 0u) return false;
    // 64K blocks ~= 1.8M samples ~= 3.6 MB of decoded PCM. Anything larger is
    // not an SAS voice on this platform.
    if (blocks > 65536u) blocks = 65536u;

    const bool loop_requested = voice.loop;
    voice.samples.resize(blocks * 28u);
    std::int32_t previous1 = 0;
    std::int32_t previous2 = 0;
    bool loop_start_found = false;
    bool loop_end_found = false;
    std::size_t out = 0;
    for (std::size_t block_index = 0; block_index < blocks; ++block_index) {
        const std::uint8_t *block = base + offset + block_index * 16u;
        const std::uint8_t header = block[0];
        const std::uint8_t flags = block[1];
        // PlayStation VAG block flags: 0x07 = end, 0x06 = loop start marker,
        // 0x03 = loop end marker. 0x01/0x02 in bank data are not loop points.
        if (flags == 0x07u) break;
        if (flags == 0x06u) {
            voice.loop_start = (block_index + 1u) * 28u;
            loop_start_found = true;
        }
        if (flags == 0x03u) {
            voice.loop_end = (block_index + 1u) * 28u;
            loop_end_found = true;
        }
        int shift = header & 0x0Fu;
        int filter = (header >> 4u) & 0x0Fu;
        if (shift > 12) shift = 12;
        if (filter > 4) filter = 0;
        for (int index = 0; index < 28; ++index) {
            const std::uint8_t byte = block[2u + static_cast<std::size_t>(index) / 2u];
            int nibble = (index & 1) != 0 ? (byte >> 4u) : (byte & 0x0Fu);
            if (nibble >= 8) nibble -= 16;
            std::int32_t sample = nibble << 12;
            sample >>= shift;
            sample += (previous1 * kFilter[filter][0] +
                       previous2 * kFilter[filter][1] + 32) >> 6;
            if (sample > 32767) sample = 32767;
            if (sample < -32768) sample = -32768;
            previous2 = previous1;
            previous1 = sample;
            voice.samples[out++] = static_cast<std::int16_t>(sample);
        }
    }
    voice.samples.resize(out);
    if (voice.samples.empty()) return false;
    if (!loop_start_found) voice.loop_start = 0;
    if (!loop_end_found || voice.loop_end <= voice.loop_start)
        voice.loop_end = voice.samples.size();
    voice.loop = loop_requested && loop_start_found && loop_end_found &&
                 voice.loop_start < voice.loop_end;
    if (voice.loop && voice.loop_end < voice.samples.size())
        voice.samples.resize(voice.loop_end);
    return true;
}

std::uint32_t SasAudioFeature::simple_rate(int value) {
    value &= 0x7F;
    if (value == 0x7F) return 0u;
    const int rate = ((7 - (value & 3)) << 26) >> (value >> 2);
    return rate == 0 ? 1u : static_cast<std::uint32_t>(rate);
}

std::uint32_t SasAudioFeature::exponent_rate(int value) {
    value &= 0x7F;
    if (value == 0x7F) return 0u;
    const int rate = ((7 - (value & 3)) << 24) >> (value >> 2);
    return rate == 0 ? 1u : static_cast<std::uint32_t>(rate);
}

std::uint32_t SasAudioFeature::release_rate(std::uint32_t envelope2) {
    const std::uint32_t n = envelope2 & 0x1Fu;
    const bool linear = (envelope2 & 0x20u) == 0u;
    if (n == 31u) return 0u;
    if (linear) {
        if (n == 30u) return 0x40000000u;
        if (n == 29u) return 1u;
        return 0x10000000u >> n;
    }
    if (n == 0u) return 0x7FFFFFFFu;
    return 0x80000000u >> n;
}

std::uint32_t SasAudioFeature::decay_rate(std::uint32_t level) {
    return level == 0u ? 0x7FFFFFFFu : (0x80000000u >> level);
}

std::uint32_t SasAudioFeature::simple_sustain_rate(std::uint32_t envelope2) {
    const std::uint32_t type = (envelope2 >> 14u) & 3u;
    if (type == 3u) return exponent_rate(static_cast<int>(envelope2 >> 6u));
    return simple_rate(static_cast<int>(envelope2 >> 6u));
}

void SasAudioFeature::finish_voice(std::size_t index) {
    detail::SasVoice &voice = state_.voices[index];
    voice.keyed = false;
    voice.releasing = false;
    voice.envelope = 0.0;
    voice.envelope_state = 0;
    state_.voice_mask &= ~(1u << index);
    state_.end_mask |= 1u << index;
}

void SasAudioFeature::start_voice(std::size_t index) {
    detail::SasVoice &voice = state_.voices[index];
    voice.keyed = true;
    voice.releasing = false;
    voice.position = 0.0; // play the intro, then wrap at the loop end
    if (voice.samples.empty() && !voice.noise) {
        finish_voice(index);
        return;
    }
    state_.voice_mask |= 1u << index;
    state_.end_mask &= ~(1u << index);
    voice.envelope = voice.configured ? 0.0
                                      : static_cast<double>(detail::kEnvelopeMax);
    voice.envelope_state = voice.configured ? 1 : 3;
    // The PSP inserts a short pitch-scaled silence at key-on so the first
    // decoded sample does not click.
    voice.warmup = (32 * voice.pitch >> 12) + 1;
}

void SasAudioFeature::key_off_voice(std::size_t index) {
    detail::SasVoice &voice = state_.voices[index];
    if (voice.samples.empty() && !voice.noise) {
        finish_voice(index);
        return;
    }
    if (!voice.keyed) return;
    voice.releasing = true;
    voice.envelope_state = 4;
    if (voice.envelope <= 0.0) finish_voice(index);
}

void SasAudioFeature::walk_curve(detail::SasVoice &voice, std::uint32_t type,
                                 std::uint32_t rate) {
    const std::int64_t maximum =
        static_cast<std::int64_t>(detail::kEnvelopeMax);
    const std::int64_t step = static_cast<std::int64_t>(rate);
    std::int64_t height = static_cast<std::int64_t>(voice.envelope);
    switch (type) {
    case 0: // linear increase
        height += step;
        break;
    case 1: // linear decrease
        height -= step;
        break;
    case 2: // linear bent
        height += height <= maximum * 3 / 4 ? step : step / 4;
        break;
    case 3: { // exponential decrease
        std::int64_t delta = height - maximum;
        delta += ((-delta) * step) >> 32;
        height = delta + maximum - (step + 3) / 4;
        break;
    }
    case 4: { // exponential increase
        std::int64_t delta = height - maximum;
        delta += ((-delta) * step) >> 32;
        height = delta + 0x4000 + maximum;
        break;
    }
    default: // direct
        height = step;
        break;
    }
    voice.envelope = static_cast<double>(
        std::clamp<std::int64_t>(height, 0, maximum));
}

void SasAudioFeature::advance_envelope(detail::SasVoice &voice) {
    switch (voice.envelope_state) {
    case 1: // attack
        if (voice.attack_rate == 0u) {
            voice.envelope = static_cast<double>(detail::kEnvelopeMax);
            voice.envelope_state = 2;
            break;
        }
        walk_curve(voice, voice.attack_type, voice.attack_rate);
        if (voice.envelope >= static_cast<double>(detail::kEnvelopeMax))
            voice.envelope_state = 2;
        break;
    case 2: // decay
        walk_curve(voice, voice.decay_type, voice.decay_rate);
        if (voice.envelope <= static_cast<double>(voice.sustain_level))
            voice.envelope_state = 3;
        break;
    case 3: // sustain
        walk_curve(voice, voice.sustain_type, voice.sustain_rate);
        if (voice.envelope <= 0.0) {
            voice.envelope = 0.0;
            voice.envelope_state = 4;
        }
        break;
    case 4: // release
        if (voice.release_rate == 0u) {
            voice.envelope = 0.0;
            voice.envelope_state = 0;
            break;
        }
        walk_curve(voice, voice.release_type, voice.release_rate);
        if (voice.envelope <= 0.0) {
            voice.envelope = 0.0;
            voice.envelope_state = 0;
        }
        break;
    default:
        voice.envelope = 0.0;
        break;
    }
}

void SasAudioFeature::render(psprecomp::Runtime &rt,
                             psprecomp::AllegrexContext &ctx, bool with_mix) {
    if (callbacks_.host != nullptr) callbacks_.host->ensure_started();
    int grain = state_.grain > 0 ? state_.grain : 256;
    if (grain > 2048) grain = 2048;
    const std::size_t frames = static_cast<std::size_t>(grain);
    const bool stereo_output = state_.output_mode == 0;
    if (diag_enabled() && state_.voice_mask != 0u) {
        static std::uint64_t render_log = 0;
        if (render_log++ < 12u) {
            std::cerr << "[tow1-sas] core mix=" << (with_mix ? 1 : 0)
                      << " out=0x" << std::hex << ctx.gpr[5] << std::dec
                      << " grain=" << frames << " keyed=0x" << std::hex
                      << state_.voice_mask << std::dec;
            for (std::size_t i = 0; i < state_.voices.size(); ++i) {
                const detail::SasVoice &voice = state_.voices[i];
                if (!voice.keyed) continue;
                std::cerr << " v" << i << "[pitch=0x" << std::hex
                          << voice.pitch << std::dec << " vol="
                          << voice.volume_l << "/" << voice.volume_r
                          << " env=" << static_cast<long long>(voice.envelope)
                          << " state=" << voice.envelope_state << " pos="
                          << static_cast<long long>(voice.position) << "/"
                          << voice.samples.size() << " loop="
                          << voice.loop_start << "-" << voice.loop_end << "]";
            }
            std::cerr << "\n";
        }
    }

    static thread_local std::vector<float> mix;
    mix.assign(frames * 2u, 0.0f);

    for (std::size_t voice_index = 0; voice_index < state_.voices.size();
         ++voice_index) {
        detail::SasVoice &voice = state_.voices[voice_index];
        if (!voice.keyed || voice.paused) continue;
        const bool have_samples = !voice.samples.empty();
        if (!have_samples && !voice.noise) continue;
        const std::size_t total = voice.samples.size();
        const double step =
            static_cast<double>(std::clamp(voice.pitch, 1, 0x4000)) / 4096.0;
        const double gain_l = static_cast<double>(voice.volume_l) /
                              static_cast<double>(detail::kVolumeMax);
        const double gain_r = static_cast<double>(voice.volume_r) /
                              static_cast<double>(detail::kVolumeMax);
        for (std::size_t frame = 0; frame < frames; ++frame) {
            if (voice.warmup > 0) {
                --voice.warmup;
                advance_envelope(voice);
                if (voice.envelope_state == 0) {
                    finish_voice(voice_index);
                    break;
                }
                continue;
            }
            const std::size_t boundary = voice.loop ? voice.loop_end : total;
            double sample = 0.0;
            if (!voice.noise && have_samples) {
                if (voice.position >= static_cast<double>(boundary)) {
                    if (voice.loop) {
                        const double region =
                            static_cast<double>(voice.loop_end) -
                            static_cast<double>(voice.loop_start);
                        if (region <= 0.0) {
                            finish_voice(voice_index);
                            break;
                        }
                        voice.position =
                            static_cast<double>(voice.loop_start) +
                            std::fmod(voice.position -
                                          static_cast<double>(voice.loop_end),
                                      region);
                    } else {
                        finish_voice(voice_index);
                        break;
                    }
                }
                const std::size_t index = std::min<std::size_t>(
                    static_cast<std::size_t>(voice.position), total - 1u);
                const double fraction =
                    voice.position - static_cast<double>(index);
                std::size_t next = index + 1u;
                if (voice.loop && next >= voice.loop_end)
                    next = voice.loop_start;
                if (next >= total) next = total - 1u;
                sample = static_cast<double>(voice.samples[index]) +
                    (static_cast<double>(voice.samples[next]) -
                     static_cast<double>(voice.samples[index])) * fraction;
            }
            if (voice.noise) {
                const int period =
                    voice.noise_clock > 0
                        ? std::max(1, 64 - voice.noise_clock) : 1;
                if (frame % static_cast<std::size_t>(period) == 0u) {
                    const std::uint32_t bit = voice.lfsr & 1u;
                    voice.lfsr >>= 1u;
                    if (bit != 0u) voice.lfsr ^= 0x80200003u;
                }
                sample = static_cast<double>(voice.lfsr & 0xFFFFu) - 32768.0;
            }
            const double envelope =
                voice.envelope / static_cast<double>(detail::kEnvelopeMax);
            mix[frame * 2u] += static_cast<float>(sample * gain_l * envelope);
            mix[frame * 2u + 1u] +=
                static_cast<float>(sample * gain_r * envelope);
            if (!voice.noise && have_samples) voice.position += step;
            advance_envelope(voice);
            if (voice.envelope_state == 0) {
                finish_voice(voice_index);
                break;
            }
        }
    }

    const float global_l = with_mix
        ? static_cast<float>(std::min<std::uint32_t>(ctx.gpr[6], 0x1000u)) /
              4096.0f
        : 1.0f;
    const float global_r = with_mix
        ? static_cast<float>(std::min<std::uint32_t>(ctx.gpr[7], 0x1000u)) /
              4096.0f
        : 1.0f;
    static thread_local std::vector<std::int16_t> pcm;
    pcm.resize(frames * 2u);
    for (std::size_t i = 0; i < frames * 2u; ++i) {
        float value = mix[i] * (i % 2u == 0u ? global_l : global_r);
        value = std::clamp(value, -32768.0f, 32767.0f);
        pcm[i] = static_cast<std::int16_t>(value);
    }

    const std::uint32_t output = ctx.gpr[5];
    last_output_ = output;
    if (output != 0u) {
        output_history_[output_history_index_] = output;
        output_history_index_ =
            (output_history_index_ + 1u) % output_history_.size();
    }
    const std::size_t bytes = frames * (stereo_output ? 4u : 8u);
    if (output != 0u && rt.memory().contains(output, bytes)) {
        auto *destination = reinterpret_cast<std::int16_t *>(
            rt.memory().raw_pointer(output, bytes));
        if (destination != nullptr) {
            if (stereo_output) {
                if (with_mix) {
                    for (std::size_t i = 0; i < frames * 2u; ++i) {
                        const std::int32_t sum = destination[i] + pcm[i];
                        destination[i] = static_cast<std::int16_t>(
                            std::clamp<std::int32_t>(sum, -32768, 32767));
                    }
                } else {
                    std::memcpy(destination, pcm.data(), bytes);
                }
            } else {
                for (std::size_t i = 0; i < frames; ++i) {
                    destination[i] = pcm[i * 2u];
                    destination[frames + i] = pcm[i * 2u + 1u];
                    if (!with_mix) {
                        destination[frames * 2u + i] = 0;
                        destination[frames * 3u + i] = 0;
                    }
                }
            }
        }
    }

    if (!guest_outputs_) {
        if (callbacks_.host != nullptr && !callbacks_.host->disabled())
            tow1::audio::submit(8, pcm.data(), frames, true, 1.0f, 1.0f);
    }

    // Model the grain duration so the sound thread yields instead of spinning
    // and starving the file/title threads. The queue-aware variant slows the
    // guest when it has already outrun the device.
    const std::uint32_t delay = callbacks_.host != nullptr
        ? callbacks_.host->pacing_us(8, static_cast<std::uint32_t>(frames), 80u)
        : 0u;
    if (callbacks_.delay_current_thread != nullptr)
        callbacks_.delay_current_thread(rt, ctx, delay);
    ctx.set_gpr(2, 0u);
}

void SasAudioFeature::register_hle(psprecomp::Runtime &runtime,
                                   const Callbacks &callbacks) {
    callbacks_ = callbacks;

    runtime.register_hle("sceSasCore", 0x42778A9Fu, // __sceSasInit
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (callbacks_.host != nullptr) callbacks_.host->ensure_started();
            state_.core = ctx.gpr[4];
            state_.grain = static_cast<std::int32_t>(ctx.gpr[5]);
            state_.max_voices = static_cast<std::int32_t>(ctx.gpr[6]);
            state_.output_mode = static_cast<std::int32_t>(ctx.gpr[7]);
            state_.sample_rate = static_cast<std::int32_t>(ctx.gpr[8]);
            if (diag_enabled()) {
                std::cerr << "[tow1-sas] init grain=" << state_.grain
                          << " max_voices=" << state_.max_voices
                          << " mode=" << state_.output_mode
                          << " rate=" << state_.sample_rate << "\n";
            }
            for (detail::SasVoice &voice : state_.voices)
                voice = detail::SasVoice{};
            state_.voice_mask = 0u;
            state_.end_mask = 0u;
            state_.pause_mask = 0u;
            guest_outputs_ = false;
            last_output_ = 0u;
            output_history_.fill(0u);
            output_history_index_ = 0u;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xA3589D81u, // __sceSasCore
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            render(rt, ctx, false);
        });
    runtime.register_hle("sceSasCore", 0x50A14DFCu, // __sceSasCoreWithMix
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            render(rt, ctx, true);
        });
    runtime.register_hle("sceSasCore", 0xBD11B7C2u, // __sceSasGetGrain
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(state_.grain));
        });
    runtime.register_hle("sceSasCore", 0xD1E0A01Eu, // __sceSasSetGrain
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            state_.grain = static_cast<std::int32_t>(ctx.gpr[5]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xE175EF66u, // __sceSasGetOutputmode
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(state_.output_mode));
        });
    runtime.register_hle("sceSasCore", 0xE855BF76u, // __sceSasSetOutputmode
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            state_.output_mode = static_cast<std::int32_t>(ctx.gpr[5]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x68A46B95u, // __sceSasGetEndFlag
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, state_.end_mask);
        });
    runtime.register_hle("sceSasCore", 0x2C8E6AB3u, // __sceSasGetPauseFlag
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, state_.pause_mask);
        });
    runtime.register_hle("sceSasCore", 0x74AE582Au, // __sceSasGetEnvelopeHeight
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const double height = state_.voices[voice].envelope;
            ctx.set_gpr(2, static_cast<std::uint32_t>(
                std::clamp(height, 0.0,
                           static_cast<double>(detail::kEnvelopeMax))));
        });
    runtime.register_hle("sceSasCore", 0x76F01ACAu, // __sceSasSetKeyOn
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (diag_enabled()) {
                static std::uint64_t log = 0;
                if (log++ < 64u)
                    std::cerr << "[tow1-sas] key-on voice="
                              << (ctx.gpr[5] & 31u) << "\n";
            }
            start_voice(ctx.gpr[5] & 31u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xA0CF2FA4u, // __sceSasSetKeyOff
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (diag_enabled()) {
                static std::uint64_t log = 0;
                if (log++ < 64u)
                    std::cerr << "[tow1-sas] key-off voice="
                              << (ctx.gpr[5] & 31u) << "\n";
            }
            key_off_voice(ctx.gpr[5] & 31u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x99944089u, // __sceSasSetVoice
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice_index = ctx.gpr[5] & 31u;
            const std::uint32_t address = ctx.gpr[6];
            const std::uint32_t size = ctx.gpr[7];
            detail::SasVoice &voice = state_.voices[voice_index];
            voice.vag_addr = address;
            voice.vag_size = size;
            voice.loop = ctx.gpr[8] != 0u;
            const bool ok = decode_vag_sample(rt.memory(), address, size, voice);
            static std::uint64_t voice_log = 0;
            if (diag_enabled() && voice_log++ < 64u) {
                std::cerr << "[tow1-sas] set-voice index=" << voice_index
                          << " addr=0x" << std::hex << address << std::dec
                          << " size=" << size << " loop=" << voice.loop
                          << " samples=" << voice.samples.size()
                          << " loop=[" << voice.loop_start << ","
                          << voice.loop_end << ") ok=" << ok << "\n";
            }
            ctx.set_gpr(2, ok ? 0u : 0x80420014u);
        });
    runtime.register_hle("sceSasCore", 0xAD84D37Fu, // __sceSasSetPitch
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const int pitch = static_cast<int>(ctx.gpr[6]);
            state_.voices[voice].pitch = std::clamp(pitch, 1, 0x4000);
            if (diag_enabled()) {
                static std::uint64_t log = 0;
                if (log++ < 64u)
                    std::cerr << "[tow1-sas] pitch voice=" << voice
                              << " value=0x" << std::hex << ctx.gpr[6]
                              << std::dec << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x440CA7D8u, // __sceSasSetVolume
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            state_.voices[voice].volume_l = static_cast<int>(
                std::min<std::uint32_t>(ctx.gpr[6], detail::kVolumeMax));
            state_.voices[voice].volume_r = static_cast<int>(
                std::min<std::uint32_t>(ctx.gpr[7], detail::kVolumeMax));
            if (diag_enabled()) {
                static std::uint64_t log = 0;
                if (log++ < 64u)
                    std::cerr << "[tow1-sas] volume voice=" << voice
                              << " l=" << ctx.gpr[6] << " r=" << ctx.gpr[7]
                              << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x9EC3676Au, // __sceSasSetADSRmode
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const std::uint32_t mask = ctx.gpr[6];
            detail::SasVoice &target = state_.voices[voice];
            if ((mask & 0x01u) != 0u) target.attack_type = ctx.gpr[7];
            if ((mask & 0x02u) != 0u) target.decay_type = ctx.gpr[8];
            if ((mask & 0x04u) != 0u) target.sustain_type = ctx.gpr[9];
            if ((mask & 0x08u) != 0u) target.release_type = ctx.gpr[10];
            target.configured = true;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x019B25EBu, // __sceSasSetADSR
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const std::uint32_t mask = ctx.gpr[6];
            detail::SasVoice &target = state_.voices[voice];
            if ((mask & 0x01u) != 0u)
                target.attack_rate = ctx.gpr[7] & 0x7FFFFFFFu;
            if ((mask & 0x02u) != 0u)
                target.decay_rate = ctx.gpr[8] & 0x7FFFFFFFu;
            if ((mask & 0x04u) != 0u)
                target.sustain_rate = ctx.gpr[9] & 0x7FFFFFFFu;
            if ((mask & 0x08u) != 0u)
                target.release_rate = ctx.gpr[10] & 0x7FFFFFFFu;
            target.configured = true;
            if (diag_enabled()) {
                static std::uint64_t log = 0;
                if (log++ < 40u)
                    std::cerr << "[tow1-sas] adsr voice=" << voice
                              << " mask=" << mask << " rates=" << ctx.gpr[7]
                              << "," << ctx.gpr[8] << "," << ctx.gpr[9]
                              << "," << ctx.gpr[10] << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xCBCD4F79u, // __sceSasSetSimpleADSR
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const std::uint32_t envelope1 = ctx.gpr[6];
            const std::uint32_t envelope2 = ctx.gpr[7];
            detail::SasVoice &target = state_.voices[voice];
            const int attack = static_cast<int>((envelope1 >> 8u) & 0x7Fu);
            const int decay = static_cast<int>((envelope1 >> 4u) & 0x0Fu);
            const int sustain = static_cast<int>(envelope1 & 0x0Fu);
            const int release = static_cast<int>(envelope2 & 0x1Fu);
            target.attack_rate = simple_rate(static_cast<int>(envelope1 >> 8u));
            target.attack_type = (envelope1 & 0x8000u) == 0u ? 0u : 2u;
            target.decay_rate = decay_rate((envelope1 >> 4u) & 0x0Fu);
            target.decay_type = 3u; // exponential decrease
            target.sustain_rate = simple_sustain_rate(envelope2);
            target.sustain_type = (envelope2 >> 14u) & 3u;
            target.release_rate = release_rate(envelope2);
            target.release_type = (envelope2 & 0x20u) == 0u ? 1u : 3u;
            target.sustain_level = std::min<std::uint32_t>(
                ((envelope1 & 0x0Fu) + 1u) << 26u, detail::kEnvelopeMax);
            target.configured = true;
            if (diag_enabled()) {
                static std::uint64_t log = 0;
                if (log++ < 40u)
                    std::cerr << "[tow1-sas] simple-adsr voice=" << voice
                              << " env1=0x" << std::hex << envelope1
                              << " env2=0x" << envelope2 << std::dec
                              << " attack=" << attack << " decay=" << decay
                              << " sustain=" << sustain << " release=" << release
                              << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x5F9529F6u, // __sceSasSetSL
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            state_.voices[voice].sustain_level =
                std::min<std::uint32_t>(ctx.gpr[6], detail::kEnvelopeMax);
            state_.voices[voice].configured = true;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xB7660A23u, // __sceSasSetNoise
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const std::uint32_t clock =
                std::min<std::uint32_t>(ctx.gpr[6], 0x3Fu);
            state_.voices[voice].noise = clock != 0u;
            state_.voices[voice].noise_clock = static_cast<int>(clock);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x787D04D5u, // __sceSasSetPause
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t mask = ctx.gpr[5];
            const bool pause = ctx.gpr[6] != 0u;
            for (std::size_t index = 0; index < state_.voices.size(); ++index) {
                if ((mask & (1u << index)) == 0u) continue;
                state_.voices[index].paused = pause;
                if (pause)
                    state_.pause_mask |= 1u << index;
                else
                    state_.pause_mask &= ~(1u << index);
            }
            ctx.set_gpr(2, 0u);
        });
    for (const std::uint32_t nid : {0x33D4AB37u, 0x267A6DD2u, 0xF983B186u,
                                    0xD5A229C9u}) {
        runtime.register_hle("sceSasCore", nid, // reverb type/param/send
            [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
                ctx.set_gpr(2, 0u);
            });
    }
}

} // namespace tow1::features::audio_sas
