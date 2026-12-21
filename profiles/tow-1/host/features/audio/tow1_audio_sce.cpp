// sceAudio host output feature for ToW1.
//
// See tow1_audio_sce.hpp for the channel model, callback seams and env knobs.
#include "tow1_audio_sce.hpp"

#include "tow1_audio.hpp"
#include "tow1_env.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>

namespace tow1::features::audio_sce {

bool SceAudioFeature::diag_enabled() {
    static const bool enabled = tow1::env_present("PSPRECOMP_TOW1_AUDIO_DIAG");
    return enabled;
}

void SceAudioFeature::enqueue_audio(psprecomp::Runtime &rt,
                                    std::uint32_t channel,
                                    std::uint32_t left_vol,
                                    std::uint32_t right_vol,
                                    std::uint32_t buffer) {
    if (channel >= 8u) return;
    const std::uint32_t frames = samples_[channel];
    if (frames == 0u || buffer == 0u) return;
    const bool stereo = format_[channel] == 0u;
    const std::size_t bytes =
        static_cast<std::size_t>(frames) * (stereo ? 4u : 2u);
    if (!rt.memory().contains(buffer, bytes)) return;
    if (callbacks_.note_output_buffer != nullptr)
        callbacks_.note_output_buffer(buffer);
    const auto *pcm = reinterpret_cast<const std::int16_t *>(
        rt.memory().raw_pointer(buffer, bytes));
    if (pcm == nullptr) return;
    const float gain_l =
        static_cast<float>(std::min<std::uint32_t>(left_vol, 0x8000u)) /
        32768.0f;
    const float gain_r =
        static_cast<float>(std::min<std::uint32_t>(right_vol, 0x8000u)) /
        32768.0f;
    const float channel_l =
        static_cast<float>(volume_l_[channel]) / 32768.0f;
    const float channel_r =
        static_cast<float>(volume_r_[channel]) / 32768.0f;
    if (diag_enabled()) {
        static std::uint64_t probe = 0;
        if (probe++ < 24u) {
            const std::uint32_t sas_last = callbacks_.sas_last_output != nullptr
                ? callbacks_.sas_last_output() : 0u;
            std::cerr << "[tow1-audio] probe channel=" << channel
                      << " frames=" << frames
                      << " stereo=" << (stereo ? 1 : 0)
                      << " buffer=0x" << std::hex << buffer
                      << " sas_last=0x" << sas_last << std::dec
                      << " same=" << (buffer == sas_last ? 1 : 0)
                      << "\n";
        }
    }
    if (callbacks_.host != nullptr && !callbacks_.host->disabled())
        tow1::audio::submit(static_cast<int>(channel), pcm, frames, stereo,
                            gain_l * channel_l, gain_r * channel_r);
}

void SceAudioFeature::output_blocking(psprecomp::Runtime &rt,
                                      psprecomp::AllegrexContext &ctx) {
    if (callbacks_.host != nullptr) callbacks_.host->ensure_started();
    const std::uint32_t channel = ctx.gpr[4];
    const std::uint32_t volume = ctx.gpr[5];
    const std::uint32_t buffer = ctx.gpr[6];
    enqueue_audio(rt, channel, volume, volume, buffer);
    const std::uint32_t frames = channel < 8u ? samples_[channel] : 0u;
    const std::uint32_t delay = callbacks_.host != nullptr
        ? callbacks_.host->pacing_us(
              static_cast<int>(std::min<std::uint32_t>(channel, 31u)),
              frames, 200u)
        : 0u;
    if (callbacks_.delay_current_thread != nullptr)
        callbacks_.delay_current_thread(rt, ctx, delay);
}

void SceAudioFeature::output_panned_blocking(psprecomp::Runtime &rt,
                                             psprecomp::AllegrexContext &ctx) {
    if (callbacks_.host != nullptr) callbacks_.host->ensure_started();
    const std::uint32_t channel = ctx.gpr[4];
    const std::uint32_t left = ctx.gpr[5];
    const std::uint32_t right = ctx.gpr[6];
    const std::uint32_t buffer = ctx.gpr[7];
    enqueue_audio(rt, channel, left, right, buffer);
    const std::uint32_t frames = channel < 8u ? samples_[channel] : 0u;
    const std::uint32_t delay = callbacks_.host != nullptr
        ? callbacks_.host->pacing_us(
              static_cast<int>(std::min<std::uint32_t>(channel, 31u)),
              frames, 200u)
        : 0u;
    if (callbacks_.delay_current_thread != nullptr)
        callbacks_.delay_current_thread(rt, ctx, delay);
}

void SceAudioFeature::register_hle(psprecomp::Runtime &runtime,
                                   const Callbacks &callbacks) {
    callbacks_ = callbacks;

    runtime.register_hle("sceAudio", 0x5EC81C55u, // sceAudioChReserve
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::int32_t requested = static_cast<std::int32_t>(ctx.gpr[4]);
            std::int32_t channel = requested;
            if (channel < 0) {
                channel = -1;
                for (std::int32_t candidate = 0; candidate < 8; ++candidate) {
                    if (!reserved_[static_cast<std::size_t>(candidate)]) {
                        channel = candidate;
                        break;
                    }
                }
            }
            if (channel < 0 || channel >= 8 ||
                reserved_[static_cast<std::size_t>(channel)]) {
                ctx.set_gpr(2, 0x80260001u);
                return;
            }
            if (callbacks_.host != nullptr) callbacks_.host->ensure_started();
            reserved_[static_cast<std::size_t>(channel)] = true;
            samples_[static_cast<std::size_t>(channel)] = ctx.gpr[5];
            format_[static_cast<std::size_t>(channel)] = ctx.gpr[6];
            volume_l_[static_cast<std::size_t>(channel)] = 0x8000u;
            volume_r_[static_cast<std::size_t>(channel)] = 0x8000u;
            ctx.set_gpr(2, static_cast<std::uint32_t>(channel));
        });
    runtime.register_hle("sceAudio", 0x6FC46853u, // sceAudioChRelease
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t channel = ctx.gpr[4];
            if (channel < 8u) {
                reserved_[channel] = false;
                samples_[channel] = 0u;
                format_[channel] = 0u;
                volume_l_[channel] = 0x8000u;
                volume_r_[channel] = 0x8000u;
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0x136CAF51u, // OutputBlocking
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            output_blocking(rt, ctx);
        });
    runtime.register_hle("sceAudio", 0x13F592BCu, // OutputPannedBlocking
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            output_panned_blocking(rt, ctx);
        });
    runtime.register_hle("sceAudio", 0x8C1009B2u, // Output (non-blocking)
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (callbacks_.host != nullptr) callbacks_.host->ensure_started();
            enqueue_audio(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[5], ctx.gpr[6]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xE2D56B2Du, // OutputPanned (non-blocking)
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (callbacks_.host != nullptr) callbacks_.host->ensure_started();
            enqueue_audio(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6], ctx.gpr[7]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0x95FD0C2Du, // sceAudioChangeChannelConfig
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t channel = ctx.gpr[4];
            if (channel < 8u) format_[channel] = ctx.gpr[5];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xCB2E439Eu, // sceAudioSetChannelDataLen
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t channel = ctx.gpr[4];
            if (channel < 8u) samples_[channel] = ctx.gpr[5];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xB7E1D8E7u, // sceAudioChangeChannelVolume
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t channel = ctx.gpr[4];
            if (channel < 8u) {
                volume_l_[channel] =
                    std::min<std::uint32_t>(ctx.gpr[5], 0x8000u);
                volume_r_[channel] =
                    std::min<std::uint32_t>(ctx.gpr[6], 0x8000u);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xB011922Fu, // sceAudioGetChannelRestLength
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xA2BEAA6Cu, // sceAudioSetFrequency
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t rate = ctx.gpr[4];
            if (rate >= 8000u && rate <= 192000u && callbacks_.host != nullptr)
                callbacks_.host->set_rate(rate);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0x91EF91BDu, // sceAudioGetFrequency
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, callbacks_.host != nullptr
                ? callbacks_.host->rate() : 44100u);
        });
}

} // namespace tow1::features::audio_sce
