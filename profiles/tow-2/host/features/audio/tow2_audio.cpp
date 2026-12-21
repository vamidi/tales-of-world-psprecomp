// Audio HLE for ToW2 (sceAudio, sceSasCore, sceAtrac3plus). See
// tow2_audio.hpp for the owned state and environment switches.
#include "tow2_audio.hpp"

#include "tow2_env.hpp"

#include "../../tow2_audio.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace tow2::features::audio {
namespace {

std::uint32_t read_be32(const std::uint8_t *at) {
    return (static_cast<std::uint32_t>(at[0]) << 24u) |
           (static_cast<std::uint32_t>(at[1]) << 16u) |
           (static_cast<std::uint32_t>(at[2]) << 8u) |
           static_cast<std::uint32_t>(at[3]);
}

} // namespace

AudioFeature::AudioFeature(Scheduler &scheduler,
                           const std::uint64_t &present_count)
    : scheduler_(scheduler), present_count_(present_count) {
    audio_disabled_ = tow2::env_present("PSPRECOMP_TOW2_AUDIO_DISABLE");
    audio_diag_ = tow2::env_present("PSPRECOMP_TOW2_AUDIO_DIAG");
    sas_diag_ = tow2::env_present("PSPRECOMP_TOW2_SAS_DIAG");
    atrac_diag_ = tow2::env_present("PSPRECOMP_TOW2_ATRAC_DIAG");
    if (const char *text = tow2::env_value("PSPRECOMP_TOW2_AUDIO_MAX_DELAY_US");
        text != nullptr && *text != '\0') {
        max_audio_delay_us_ = static_cast<std::uint32_t>(std::strtoul(text, nullptr, 0));
    }
    if (const char *dump = tow2::env_value("PSPRECOMP_TOW2_SAS_DUMP");
        dump != nullptr && *dump != '\0') {
        vag_dump_path_ = dump;
    }
}

void AudioFeature::register_hle(psprecomp::Runtime &runtime) {
    register_atrac_hle(runtime);
    register_sce_audio_hle(runtime);
    register_sas_hle(runtime);
}

void AudioFeature::register_atrac_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("sceAtrac3plus", 0x780F88D1u, // sceAtracGetAtracID
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::int32_t id = next_atrac_id_++;
            AtracSlot slot;
            atrac_streams_[id] = std::move(slot);
            if (atrac_diag())
                std::cerr << "[tow2-atrac3] get-id id=" << id
                          << " codec=" << ctx.gpr[4] << "\n";
            ctx.set_gpr(2, static_cast<std::uint32_t>(id));
        });
    runtime.register_hle("sceAtrac3plus", 0x7A20E7AFu, // sceAtracSetDataAndGetID
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            std::uint32_t id = 0u;
            const std::uint32_t result =
                open_atrac(rt, ctx.gpr[4], ctx.gpr[5], -1, &id);
            ctx.set_gpr(2, result != 0u ? result : id);
        });
    runtime.register_hle("sceAtrac3plus", 0x6A8C3CD5u, // sceAtracDecodeData
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow2::Atrac3Stream *stream = find_atrac(ctx.gpr[4]);
            if (stream == nullptr) {
                if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                    rt.memory().store32(ctx.gpr[6], 0u);
                if (ctx.gpr[7] != 0u && rt.memory().contains(ctx.gpr[7], 4u))
                    rt.memory().store32(ctx.gpr[7], 1u);
                if (ctx.gpr[8] != 0u && rt.memory().contains(ctx.gpr[8], 4u))
                    rt.memory().store32(ctx.gpr[8], 0xFFFFFFFFu);
                ctx.set_gpr(2, 0x80630003u);
                return;
            }
            constexpr std::size_t kMaxFrames = 2048;
            std::int16_t scratch[kMaxFrames * 2u]{};
            const auto decoded = stream->decode(scratch, kMaxFrames);
            const std::uint32_t output = ctx.gpr[5];
            if (output != 0u && decoded.samples != 0u) {
                const bool stereo = stream->channels() > 1;
                const std::size_t frames = decoded.samples;
                if (stereo) {
                    const std::size_t bytes = frames * 4u;
                    auto *pointer = rt.memory().contains(output, bytes)
                        ? reinterpret_cast<std::int16_t *>(
                              rt.memory().raw_pointer(output, bytes))
                        : nullptr;
                    if (pointer != nullptr)
                        std::memcpy(pointer, scratch, bytes);
                } else {
                    const std::size_t bytes = frames * 2u;
                    auto *pointer = rt.memory().contains(output, bytes)
                        ? reinterpret_cast<std::int16_t *>(
                              rt.memory().raw_pointer(output, bytes))
                        : nullptr;
                    if (pointer != nullptr) {
                        for (std::size_t i = 0; i < frames; ++i)
                            pointer[i] = scratch[i * 2u];
                    }
                }
            }
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(
                    ctx.gpr[6], static_cast<std::uint32_t>(decoded.samples));
            if (ctx.gpr[7] != 0u && rt.memory().contains(ctx.gpr[7], 4u))
                rt.memory().store32(ctx.gpr[7], decoded.end ? 1u : 0u);
            // The whole AT3 image is resident (PSP_ATRAC_ALLDATA_IS_ON_MEMORY),
            // so the guest never has to stream more data into the buffer.
            if (ctx.gpr[8] != 0u && rt.memory().contains(ctx.gpr[8], 4u))
                rt.memory().store32(ctx.gpr[8], 0xFFFFFFFFu);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xA2BBA8BEu, // sceAtracGetSoundSample
        [this](psprecomp::Runtime &rt,
                                 psprecomp::AllegrexContext &ctx) {
            tow2::Atrac3Stream *stream = find_atrac(ctx.gpr[4]);
            if (stream == nullptr) {
                ctx.set_gpr(2, 0x80630003u);
                return;
            }
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5],
                                    static_cast<std::uint32_t>(stream->total_samples()));
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(
                    ctx.gpr[6], static_cast<std::uint32_t>(stream->loop_start_sample()));
            if (ctx.gpr[7] != 0u && rt.memory().contains(ctx.gpr[7], 4u))
                rt.memory().store32(
                    ctx.gpr[7], static_cast<std::uint32_t>(stream->loop_end_sample()));
            if (atrac_diag()) {
                std::cerr << "[tow2-atrac3] sound-sample id=" << ctx.gpr[4]
                          << " end=" << stream->total_samples()
                          << " loop=[" << stream->loop_start_sample() << ","
                          << stream->loop_end_sample() << ")\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x868120B5u, // sceAtracSetLoopNum
        [this](psprecomp::Runtime &,
                                 psprecomp::AllegrexContext &ctx) {
            if (tow2::Atrac3Stream *stream = find_atrac(ctx.gpr[4])) {
                const int loops = static_cast<int>(ctx.gpr[5]);
                stream->set_loop_count(loops);
                if (atrac_diag()) {
                    std::cerr << "[tow2-atrac3] loop-num id=" << ctx.gpr[4]
                              << " loops=" << loops << "\n";
                }
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x61EB33F5u, // sceAtracReleaseAtracID
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto erased = atrac_streams_.erase(
                static_cast<std::int32_t>(ctx.gpr[4]));
            if (atrac_diag()) {
                std::cerr << "[tow2-atrac3] release id=" << ctx.gpr[4]
                          << " found=" << (erased != 0u) << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x9AE849A7u, // sceAtracGetRemainFrame
        [this](psprecomp::Runtime &rt,
                                 psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], atrac_remaining_frames(ctx.gpr[4]));
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x36FAABFBu, // sceAtracGetNextSample
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t samples = find_atrac(ctx.gpr[4]) != nullptr ? 2048u : 0u;
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], samples);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xD6A5F2F7u, // sceAtracGetMaxSample
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], 2048u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x31668BAAu, // sceAtracGetChannel
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow2::Atrac3Stream *stream = find_atrac(ctx.gpr[4]);
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(
                    ctx.gpr[5],
                    static_cast<std::uint32_t>(stream != nullptr ? stream->channels() : 0));
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xA554A158u, // sceAtracGetBitrate
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xFAA4F89Bu, // sceAtracGetLoopStatus
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow2::Atrac3Stream *stream = find_atrac(ctx.gpr[4]);
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(
                    ctx.gpr[5],
                    static_cast<std::uint32_t>(stream != nullptr ? stream->loop_count() : 0));
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(ctx.gpr[6], 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xE23E3A35u, // sceAtracGetNextDecodePosition
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow2::Atrac3Stream *stream = find_atrac(ctx.gpr[4]);
            if (stream == nullptr) {
                ctx.set_gpr(2, 0x80630003u);
                return;
            }
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(
                    ctx.gpr[5],
                    static_cast<std::uint32_t>(stream->position_samples()));
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xCA3CA3D2u, // sceAtracGetBufferInfoForReseting
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 16u))
                rt.memory().zero(ctx.gpr[6], 16u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x2DD3E298u, // ...ForResetting alias
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 16u))
                rt.memory().zero(ctx.gpr[6], 16u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x644E5607u, // sceAtracResetPlayPosition
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (atrac_diag()) {
                std::cerr << "[tow2-atrac3] reset-position id=" << ctx.gpr[4]
                          << " sample=" << ctx.gpr[5] << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xE88F759Bu, // sceAtracGetInternalErrorInfo
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x5D268707u, // sceAtracGetStreamDataInfo
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            // Everything is already resident: no writable window, offset 0.
            for (int index = 5; index <= 7; ++index) {
                if (ctx.gpr[index] != 0u && rt.memory().contains(ctx.gpr[index], 4u))
                    rt.memory().store32(ctx.gpr[index], 0u);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x7DB31251u, // sceAtracAddStreamData
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x83E85EA0u, // sceAtracGetSecondBufferInfo
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], 0u);
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(ctx.gpr[6], 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x83BF7AFDu, // sceAtracSetSecondBuffer
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x0E2A73ABu, // sceAtracSetData
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            std::uint32_t ignored = 0u;
            ctx.set_gpr(2, open_atrac(rt, ctx.gpr[5], ctx.gpr[6], static_cast<std::int32_t>(ctx.gpr[4]), &ignored));
        });
    runtime.register_hle("sceAtrac3plus", 0x3F6E26B5u, // sceAtracSetHalfwayBuffer
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            std::uint32_t ignored = 0u;
            ctx.set_gpr(2, open_atrac(rt, ctx.gpr[5], ctx.gpr[6], static_cast<std::int32_t>(ctx.gpr[4]), &ignored));
        });
    runtime.register_hle("sceAtrac3plus", 0x0FAE370Eu, // sceAtracSetHalfwayBufferAndGetID
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            std::uint32_t id = 0u;
            const std::uint32_t result =
                open_atrac(rt, ctx.gpr[4], ctx.gpr[5], -1, &id);
            ctx.set_gpr(2, result != 0u ? result : id);
        });
    runtime.register_hle("sceAtrac3plus", 0xD1F59FDBu, // sceAtracStartEntry
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xD5C28CC0u, // sceAtracReleaseResources
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
}

void AudioFeature::register_sce_audio_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("sceAudio", 0x5EC81C55u, // sceAudioChReserve
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::int32_t requested = static_cast<std::int32_t>(ctx.gpr[4]);
            std::int32_t channel = requested;
            if (channel < 0) {
                channel = -1;
                for (std::int32_t candidate = 0; candidate < 8; ++candidate) {
                    if (!audio_channel_reserved_[static_cast<std::size_t>(candidate)]) {
                        channel = candidate;
                        break;
                    }
                }
            }
            if (channel < 0 || channel >= 8 ||
                audio_channel_reserved_[static_cast<std::size_t>(channel)]) {
                ctx.set_gpr(2, 0x80260001u);
                return;
            }
            ensure_audio_started();
            audio_channel_reserved_[static_cast<std::size_t>(channel)] = true;
            audio_channel_samples_[static_cast<std::size_t>(channel)] = ctx.gpr[5];
            audio_channel_format_[static_cast<std::size_t>(channel)] =
                ctx.gpr[6];
            audio_channel_volume_l_[static_cast<std::size_t>(channel)] = 0x8000u;
            audio_channel_volume_r_[static_cast<std::size_t>(channel)] = 0x8000u;
            ctx.set_gpr(2, static_cast<std::uint32_t>(channel));
        });
    runtime.register_hle("sceAudio", 0x6FC46853u, // sceAudioChRelease
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t channel = ctx.gpr[4];
            if (channel < 8u) {
                audio_channel_reserved_[channel] = false;
                audio_channel_samples_[channel] = 0u;
                audio_channel_format_[channel] = 0u;
                audio_channel_volume_l_[channel] = 0x8000u;
                audio_channel_volume_r_[channel] = 0x8000u;
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0x136CAF51u, // OutputBlocking
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            audio_output_blocking(rt, ctx);
        });
    runtime.register_hle("sceAudio", 0x13F592BCu, // OutputPannedBlocking
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            audio_output_panned_blocking(rt, ctx);
        });
    runtime.register_hle("sceAudio", 0x8C1009B2u, // Output (non-blocking)
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            ensure_audio_started();
            enqueue_audio(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[5], ctx.gpr[6]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xE2D56B2Du, // OutputPanned (non-blocking)
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            ensure_audio_started();
            enqueue_audio(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6], ctx.gpr[7]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0x95FD0C2Du, // sceAudioChangeChannelConfig
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t channel = ctx.gpr[4];
            if (channel < 8u)
                audio_channel_format_[channel] = ctx.gpr[5];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xCB2E439Eu, // sceAudioSetChannelDataLen
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t channel = ctx.gpr[4];
            if (channel < 8u) audio_channel_samples_[channel] = ctx.gpr[5];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xB7E1D8E7u, // sceAudioChangeChannelVolume
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t channel = ctx.gpr[4];
            if (channel < 8u) {
                audio_channel_volume_l_[channel] =
                    std::min<std::uint32_t>(ctx.gpr[5], 0x8000u);
                audio_channel_volume_r_[channel] =
                    std::min<std::uint32_t>(ctx.gpr[6], 0x8000u);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xB011922Fu, // sceAudioGetChannelRestLength
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xA2BEAA6Cu, // sceAudioSetFrequency
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t rate = ctx.gpr[4];
            if (rate >= 8000u && rate <= 192000u) audio_rate_ = rate;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0x91EF91BDu, // sceAudioGetFrequency
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, audio_rate_);
        });
}

void AudioFeature::register_sas_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("sceSasCore", 0x42778A9Fu, // __sceSasInit
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ensure_audio_started();
            sas_.core = ctx.gpr[4];
            sas_.grain = static_cast<std::int32_t>(ctx.gpr[5]);
            sas_.max_voices = static_cast<std::int32_t>(ctx.gpr[6]);
            sas_.output_mode = static_cast<std::int32_t>(ctx.gpr[7]);
            sas_.sample_rate = static_cast<std::int32_t>(ctx.gpr[8]);
            if (sas_diag()) {
                std::cerr << "[tow2-sas] init grain=" << sas_.grain
                          << " max_voices=" << sas_.max_voices
                          << " mode=" << sas_.output_mode
                          << " rate=" << sas_.sample_rate << "\n";
            }
            for (SasVoice &voice : sas_.voices) voice = SasVoice{};
            sas_.voice_mask = 0u;
            sas_.end_mask = 0u;
            sas_.pause_mask = 0u;
            sas_guest_outputs_ = false;
            sas_last_output_ = 0u;
            sas_output_history_.fill(0u);
            sas_output_history_index_ = 0u;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xA3589D81u, // __sceSasCore
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            sas_render(rt, ctx, false);
        });
    runtime.register_hle("sceSasCore", 0x50A14DFCu, // __sceSasCoreWithMix
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            sas_render(rt, ctx, true);
        });
    runtime.register_hle("sceSasCore", 0xBD11B7C2u, // __sceSasGetGrain
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(sas_.grain));
        });
    runtime.register_hle("sceSasCore", 0xD1E0A01Eu, // __sceSasSetGrain
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            sas_.grain = static_cast<std::int32_t>(ctx.gpr[5]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xE175EF66u, // __sceSasGetOutputmode
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(sas_.output_mode));
        });
    runtime.register_hle("sceSasCore", 0xE855BF76u, // __sceSasSetOutputmode
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            sas_.output_mode = static_cast<std::int32_t>(ctx.gpr[5]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x68A46B95u, // __sceSasGetEndFlag
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, sas_.end_mask);
        });
    runtime.register_hle("sceSasCore", 0x2C8E6AB3u, // __sceSasGetPauseFlag
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, sas_.pause_mask);
        });
    runtime.register_hle("sceSasCore", 0x74AE582Au, // __sceSasGetEnvelopeHeight
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const double height = sas_.voices[voice].envelope;
            ctx.set_gpr(2, static_cast<std::uint32_t>(
                std::clamp(height, 0.0, static_cast<double>(kSasEnvelopeMax))));
        });
    runtime.register_hle("sceSasCore", 0x76F01ACAu, // __sceSasSetKeyOn
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (sas_diag()) {
                if (sas_key_on_logged_++ < 64u)
                    std::cerr << "[tow2-sas] key-on voice=" << (ctx.gpr[5] & 31u)
                              << "\n";
            }
            sas_start_voice(ctx.gpr[5] & 31u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xA0CF2FA4u, // __sceSasSetKeyOff
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (sas_diag()) {
                if (sas_key_off_logged_++ < 64u)
                    std::cerr << "[tow2-sas] key-off voice=" << (ctx.gpr[5] & 31u)
                              << "\n";
            }
            sas_key_off_voice(ctx.gpr[5] & 31u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x99944089u, // __sceSasSetVoice
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice_index = ctx.gpr[5] & 31u;
            const std::uint32_t address = ctx.gpr[6];
            const std::uint32_t size = ctx.gpr[7];
            SasVoice &voice = sas_.voices[voice_index];
            voice.vag_addr = address;
            voice.vag_size = size;
            voice.loop = ctx.gpr[8] != 0u;
            const bool ok = decode_vag_sample(rt.memory(), address, size, voice);
            if (sas_diag() && sas_voice_logged_++ < 64u) {
                std::cerr << "[tow2-sas] set-voice index=" << voice_index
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
            sas_.voices[voice].pitch = std::clamp(pitch, 1, 0x4000);
            if (sas_diag()) {
                if (sas_pitch_logged_++ < 64u)
                    std::cerr << "[tow2-sas] pitch voice=" << voice
                              << " value=0x" << std::hex << ctx.gpr[6] << std::dec
                              << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x440CA7D8u, // __sceSasSetVolume
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            sas_.voices[voice].volume_l = static_cast<int>(
                std::min<std::uint32_t>(ctx.gpr[6], kSasVolumeMax));
            sas_.voices[voice].volume_r = static_cast<int>(
                std::min<std::uint32_t>(ctx.gpr[7], kSasVolumeMax));
            if (sas_diag()) {
                if (sas_volume_logged_++ < 64u)
                    std::cerr << "[tow2-sas] volume voice=" << voice
                              << " l=" << ctx.gpr[6] << " r=" << ctx.gpr[7]
                              << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x9EC3676Au, // __sceSasSetADSRmode
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const std::uint32_t mask = ctx.gpr[6];
            SasVoice &target = sas_.voices[voice];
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
            SasVoice &target = sas_.voices[voice];
            if ((mask & 0x01u) != 0u)
                target.attack_rate = ctx.gpr[7] & 0x7FFFFFFFu;
            if ((mask & 0x02u) != 0u)
                target.decay_rate = ctx.gpr[8] & 0x7FFFFFFFu;
            if ((mask & 0x04u) != 0u)
                target.sustain_rate = ctx.gpr[9] & 0x7FFFFFFFu;
            if ((mask & 0x08u) != 0u)
                target.release_rate = ctx.gpr[10] & 0x7FFFFFFFu;
            target.configured = true;
            if (sas_diag()) {
                if (sas_adsr_logged_++ < 40u)
                    std::cerr << "[tow2-sas] adsr voice=" << voice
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
            SasVoice &target = sas_.voices[voice];
            const int attack = static_cast<int>((envelope1 >> 8u) & 0x7Fu);
            const int decay = static_cast<int>((envelope1 >> 4u) & 0x0Fu);
            const int sustain = static_cast<int>(envelope1 & 0x0Fu);
            const int release = static_cast<int>(envelope2 & 0x1Fu);
            target.attack_rate = sas_simple_rate(static_cast<int>(envelope1 >> 8u));
            target.attack_type = (envelope1 & 0x8000u) == 0u ? 0u : 2u;
            target.decay_rate = sas_decay_rate((envelope1 >> 4u) & 0x0Fu);
            target.decay_type = 3u; // exponential decrease
            target.sustain_rate = sas_simple_sustain_rate(envelope2);
            target.sustain_type = (envelope2 >> 14u) & 3u;
            target.release_rate = sas_release_rate(envelope2);
            target.release_type = (envelope2 & 0x20u) == 0u ? 1u : 3u;
            target.sustain_level = std::min<std::uint32_t>(
                ((envelope1 & 0x0Fu) + 1u) << 26u, kSasEnvelopeMax);
            target.configured = true;
            if (sas_diag()) {
                if (sas_simple_adsr_logged_++ < 40u)
                    std::cerr << "[tow2-sas] simple-adsr voice=" << voice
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
            sas_.voices[voice].sustain_level =
                std::min<std::uint32_t>(ctx.gpr[6], kSasEnvelopeMax);
            sas_.voices[voice].configured = true;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xB7660A23u, // __sceSasSetNoise
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const std::uint32_t clock =
                std::min<std::uint32_t>(ctx.gpr[6], 0x3Fu);
            sas_.voices[voice].noise = clock != 0u;
            sas_.voices[voice].noise_clock = static_cast<int>(clock);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x787D04D5u, // __sceSasSetPause
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t mask = ctx.gpr[5];
            const bool pause = ctx.gpr[6] != 0u;
            for (std::size_t index = 0; index < sas_.voices.size(); ++index) {
                if ((mask & (1u << index)) == 0u) continue;
                sas_.voices[index].paused = pause;
                if (pause)
                    sas_.pause_mask |= 1u << index;
                else
                    sas_.pause_mask &= ~(1u << index);
            }
            ctx.set_gpr(2, 0u);
        });
    for (const std::uint32_t nid : {0x33D4AB37u, 0x267A6DD2u, 0xF983B186u,
                                    0xD5A229C9u}) {
        runtime.register_hle("sceSasCore", nid, // reverb type/param/send
            [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
                ctx.set_gpr(2, 0u);
            });
    }
    runtime.register_hle("sceSasCore", 0x07F58C24u, // __sceSasGetAllEnvelopeHeights
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t pointer = ctx.gpr[5];
            constexpr std::uint32_t kVoicesMax = 32u;
            if (pointer != 0u && rt.memory().contains(pointer, kVoicesMax * 4u)) {
                for (std::uint32_t voice = 0; voice < kVoicesMax; ++voice) {
                    const double height =
                        sas_.voices[voice].envelope;
                    rt.memory().store32(
                        pointer + voice * 4u,
                        static_cast<std::uint32_t>(std::clamp(
                            height, 0.0, static_cast<double>(kSasEnvelopeMax))));
                }
            }
            ctx.set_gpr(2, 0u);
        });
}

void AudioFeature::on_frame(psprecomp::Runtime &runtime) {
    // The audio backend does not run the guest cSoundMusic mixer, so
    // the embedded music task at [0x08D14F10]+0x208 stays in state
    // 0x8000 with a requested target of 0. The title's exit path waits
    // for that transition before the boot loop can replay the intro
    // movie, so a silent port must retire the task. Only the exact
    // running->idle pair is cleared; PSPRECOMP_TOW2_SOUND_WAIT=1 keeps
    // the true wait for audio bring-up.
    if (!tow2::env_present("PSPRECOMP_TOW2_SOUND_WAIT")) {
        auto &memory = runtime.memory();
        if (memory.contains(0x08D14F10u, 4u)) {
            const std::uint32_t manager = memory.load32(0x08D14F10u);
            const std::uint32_t sound = manager + 520u;
            if (manager != 0u && memory.contains(sound + 0x28u, 4u)) {
                const std::uint32_t state = memory.load32(sound + 0x24u);
                const std::uint32_t target = memory.load32(sound + 0x28u);
                if (state == 0x00008000u && target == 0u) {
                    memory.store32(sound + 0x24u, 0u);
                
                    if (music_task_retired_++ < 8u) {
                        std::cerr << "[tow2-sound] retired music task"
                                  << " frame=" << present_count_
                                  << " manager="
                                  << psprecomp::hex32(manager) << "\n";
                    }
                }
            }
        }
    }
}

void AudioFeature::ensure_audio_started() {
    if (audio_started_) return;
    audio_started_ = true;
    // Diagnostic: run the guest audio state machine without the host device or
    // pacing.  Used to isolate real-audout timing on the console.
    if (audio_disabled()) return;
    tow2::audio::start(static_cast<int>(audio_rate_), 2);
}

std::uint32_t AudioFeature::audio_pacing_us(int port, std::uint32_t frames,
                                           std::uint32_t target_ms) const {
    if (audio_disabled()) return 0u;
    const std::uint32_t rate = audio_rate_ != 0u ? audio_rate_ : 44100u;
    const std::uint32_t base = (frames * 1000000u) / rate;
    const std::size_t backlog = tow2::audio::detail::queued(port);
    const std::size_t target =
        (static_cast<std::size_t>(rate) * target_ms) / 1000u;
    if (backlog < target) {
        // Prebuffer: yield briefly, then let the sound thread enqueue ahead.
        return 100u;
    }
    std::uint32_t microseconds = base;
    if (backlog > target) {
        const std::uint64_t extra =
            (static_cast<std::uint64_t>(backlog - target) * 1000000u) / rate;
        microseconds += static_cast<std::uint32_t>(
            std::min<std::uint64_t>(extra, 250000u)); // cap the extra wait
    }
    return std::min(std::max<std::uint32_t>(microseconds, 100u), max_audio_delay_us_);
}

// Decode a PlayStation 4-bit ADPCM sample.  `data` points either at the VAG
// header or directly at the blocks; `bytes` is the size the guest passed to
// __sceSasSetVoice.
bool AudioFeature::decode_vag_sample(const psprecomp::GuestMemory &memory,
                                     std::uint32_t address, std::uint32_t bytes,
                                     SasVoice &voice) {
    static const int kFilter[5][2] = {
        {0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
    voice.samples.clear();
    voice.loop_start = 0;
    voice.loop_end = 0;
    if (address == 0u || bytes < 16u) return false;
    if (!memory.contains(address, bytes)) return false;
    const std::uint8_t *base = memory.raw_pointer(address, bytes);
    if (base == nullptr) return false;
    if (!vag_dump_path_.empty() && vag_dump_index_ < 4u) {
        std::ofstream dump(vag_dump_path_ + "." +
                               std::to_string(vag_dump_index_) + ".vag",
                           std::ios::binary | std::ios::trunc);
        dump.write(reinterpret_cast<const char *>(base),
                   static_cast<std::streamsize>(bytes));
        ++vag_dump_index_;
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
    // 64K blocks ≈ 1.8M samples ≈ 3.6 MB of decoded PCM.  Anything larger is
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
        // 0x03 = loop end marker.  0x01/0x02 appear in bank data and are not
        // loop points.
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

std::uint32_t AudioFeature::sas_simple_rate(int value) {
    value &= 0x7F;
    if (value == 0x7F) return 0u;
    const int rate = ((7 - (value & 3)) << 26) >> (value >> 2);
    return rate == 0 ? 1u : static_cast<std::uint32_t>(rate);
}

std::uint32_t AudioFeature::sas_exponent_rate(int value) {
    value &= 0x7F;
    if (value == 0x7F) return 0u;
    const int rate = ((7 - (value & 3)) << 24) >> (value >> 2);
    return rate == 0 ? 1u : static_cast<std::uint32_t>(rate);
}

std::uint32_t AudioFeature::sas_release_rate(std::uint32_t envelope2) {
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

std::uint32_t AudioFeature::sas_decay_rate(std::uint32_t level) {
    return level == 0u ? 0x7FFFFFFFu : (0x80000000u >> level);
}

std::uint32_t AudioFeature::sas_simple_sustain_rate(std::uint32_t envelope2) {
    const std::uint32_t type = (envelope2 >> 14u) & 3u;
    if (type == 3u) return sas_exponent_rate(static_cast<int>(envelope2 >> 6u));
    return sas_simple_rate(static_cast<int>(envelope2 >> 6u));
}

void AudioFeature::sas_finish_voice(std::size_t index) {
    SasVoice &voice = sas_.voices[index];
    voice.keyed = false;
    voice.releasing = false;
    voice.envelope = 0.0;
    voice.envelope_state = 0;
    sas_.voice_mask &= ~(1u << index);
    sas_.end_mask |= 1u << index;
}

void AudioFeature::sas_start_voice(std::size_t index) {
    SasVoice &voice = sas_.voices[index];
    voice.keyed = true;
    voice.releasing = false;
    voice.position = 0.0; // play the intro, then wrap at the loop end
    if (voice.samples.empty() && !voice.noise) {
        sas_finish_voice(index);
        return;
    }
    sas_.voice_mask |= 1u << index;
    sas_.end_mask &= ~(1u << index);
    voice.envelope = voice.configured ? 0.0
                                      : static_cast<double>(kSasEnvelopeMax);
    voice.envelope_state = voice.configured ? 1 : 3;
    // The PSP inserts a short pitch-scaled silence at key-on so the first
    // decoded sample does not click.
    voice.warmup = (32 * voice.pitch >> 12) + 1;
}

void AudioFeature::sas_key_off_voice(std::size_t index) {
    SasVoice &voice = sas_.voices[index];
    if (voice.samples.empty() && !voice.noise) {
        sas_finish_voice(index);
        return;
    }
    if (!voice.keyed) return;
    voice.releasing = true;
    voice.envelope_state = 4;
    if (voice.envelope <= 0.0) sas_finish_voice(index);
}

void AudioFeature::sas_walk_curve(SasVoice &voice, std::uint32_t type,
                                  std::uint32_t rate) {
    const std::int64_t maximum = static_cast<std::int64_t>(kSasEnvelopeMax);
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

void AudioFeature::sas_advance_envelope(SasVoice &voice) {
    switch (voice.envelope_state) {
    case 1: // attack
        if (voice.attack_rate == 0u) {
            voice.envelope = static_cast<double>(kSasEnvelopeMax);
            voice.envelope_state = 2;
            break;
        }
        sas_walk_curve(voice, voice.attack_type, voice.attack_rate);
        if (voice.envelope >= static_cast<double>(kSasEnvelopeMax))
            voice.envelope_state = 2;
        break;
    case 2: // decay
        sas_walk_curve(voice, voice.decay_type, voice.decay_rate);
        if (voice.envelope <= static_cast<double>(voice.sustain_level))
            voice.envelope_state = 3;
        break;
    case 3: // sustain
        sas_walk_curve(voice, voice.sustain_type, voice.sustain_rate);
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
        sas_walk_curve(voice, voice.release_type, voice.release_rate);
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

Atrac3Stream *AudioFeature::find_atrac(std::uint32_t id) {
    const auto slot = atrac_streams_.find(static_cast<std::int32_t>(id));
    if (slot == atrac_streams_.end() || !slot->second.stream) return nullptr;
    return slot->second.stream.get();
}

std::uint32_t AudioFeature::open_atrac(psprecomp::Runtime &rt,
                                       std::uint32_t address,
                                       std::uint32_t size,
                                       std::int32_t reuse_id,
                                       std::uint32_t *out_id) {
    auto stream = std::make_unique<Atrac3Stream>();
    std::string error;
    const std::uint8_t *data =
        size >= 16u && rt.memory().contains(address, size)
        ? rt.memory().raw_pointer(address, size)
        : nullptr;
    if (data == nullptr || !stream->open(data, size, error)) {
        if (atrac_diag()) {
            std::cerr << "[tow2-atrac3] set-data failed addr=0x"
                      << std::hex << address << std::dec
                      << " size=" << size << " error=\"" << error
                      << "\"\n";
        }
        return 0x80630003u;
    }
    const std::int32_t id = reuse_id >= 0 ? reuse_id : next_atrac_id_++;
    AtracSlot slot;
    slot.stream = std::move(stream);
    atrac_streams_[id] = std::move(slot);
    if (atrac_diag()) {
        const Atrac3Stream &opened = *atrac_streams_[id].stream;
        std::cerr << "[tow2-atrac3] set-data id=" << id
                  << " addr=0x" << std::hex << address << std::dec
                  << " size=" << size
                  << " rate=" << opened.sample_rate()
                  << " channels=" << opened.channels()
                  << " samples=" << opened.total_samples()
                  << " loop=[" << opened.loop_start_sample() << ","
                  << opened.loop_end_sample() << ")\n";
    }
    if (out_id != nullptr) *out_id = static_cast<std::uint32_t>(id);
    return 0u;
}

std::uint32_t AudioFeature::atrac_remaining_frames(std::uint32_t id) {
    Atrac3Stream *stream = find_atrac(id);
    if (stream == nullptr) return 0u;
    const int total = stream->total_samples();
    if (total <= 0) return 0u;
    const int played = stream->position_samples();
    const int remaining = (total - played + 2047) / 2048;
    return static_cast<std::uint32_t>(remaining > 0 ? remaining : 0);
}

void AudioFeature::enqueue_audio(psprecomp::Runtime &rt,
                                 std::uint32_t channel,
                                 std::uint32_t left_vol,
                                 std::uint32_t right_vol,
                                 std::uint32_t buffer) {
        if (channel >= 8u) return;
        const std::uint32_t frames = audio_channel_samples_[channel];
        if (frames == 0u || buffer == 0u) return;
        const bool stereo = audio_channel_format_[channel] == 0u;
        const std::size_t bytes =
            static_cast<std::size_t>(frames) * (stereo ? 4u : 2u);
        if (!rt.memory().contains(buffer, bytes)) return;
        for (const std::uint32_t recent : sas_output_history_) {
            if (recent != 0u && recent == buffer) {
                // The guest is submitting a buffer that __sceSasCore just
                // mixed; let this sceAudio call be the single playback path.
                sas_guest_outputs_ = true;
                break;
            }
        }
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
            static_cast<float>(audio_channel_volume_l_[channel]) / 32768.0f;
        const float channel_r =
            static_cast<float>(audio_channel_volume_r_[channel]) / 32768.0f;
        if (audio_diag()) {
            if (audio_probe_logged_++ < 24u) {
                std::cerr << "[tow2-audio] probe channel=" << channel
                          << " frames=" << frames
                          << " stereo=" << (stereo ? 1 : 0)
                          << " buffer=0x" << std::hex << buffer
                          << " sas_last=0x" << sas_last_output_ << std::dec
                          << " same=" << (buffer == sas_last_output_ ? 1 : 0)
                          << "\n";
            }
        }
        if (!audio_disabled())
            tow2::audio::submit(static_cast<int>(channel), pcm, frames, stereo,
                                gain_l * channel_l, gain_r * channel_r);
}

void AudioFeature::audio_output_blocking(psprecomp::Runtime &rt,
                                          psprecomp::AllegrexContext &ctx) {
        ensure_audio_started();
        const std::uint32_t channel = ctx.gpr[4];
        const std::uint32_t volume = ctx.gpr[5];
        const std::uint32_t buffer = ctx.gpr[6];
        enqueue_audio(rt, channel, volume, volume, buffer);
        const std::uint32_t frames =
            channel < 8u ? audio_channel_samples_[channel] : 0u;
        scheduler_.hle_delay_current_thread(rt, ctx, audio_pacing_us(
            static_cast<int>(std::min<std::uint32_t>(channel, 31u)), frames,
            200u));
}

void AudioFeature::audio_output_panned_blocking(psprecomp::Runtime &rt,
                                                psprecomp::AllegrexContext &ctx) {
        ensure_audio_started();
        const std::uint32_t channel = ctx.gpr[4];
        const std::uint32_t left = ctx.gpr[5];
        const std::uint32_t right = ctx.gpr[6];
        const std::uint32_t buffer = ctx.gpr[7];
        enqueue_audio(rt, channel, left, right, buffer);
        const std::uint32_t frames =
            channel < 8u ? audio_channel_samples_[channel] : 0u;
        scheduler_.hle_delay_current_thread(rt, ctx, audio_pacing_us(
            static_cast<int>(std::min<std::uint32_t>(channel, 31u)), frames,
            200u));
}

void AudioFeature::sas_render(psprecomp::Runtime &rt,
                              psprecomp::AllegrexContext &ctx,
                              bool with_mix) {
        ensure_audio_started();
        int grain = sas_.grain > 0 ? sas_.grain : 256;
        if (grain > 2048) grain = 2048;
        const std::size_t frames = static_cast<std::size_t>(grain);
        const bool stereo_output = sas_.output_mode == 0;
        if (sas_diag() && sas_.voice_mask != 0u) {
            if (sas_render_logged_++ < 12u) {
                std::cerr << "[tow2-sas] core mix=" << (with_mix ? 1 : 0)
                          << " out=0x" << std::hex << ctx.gpr[5] << std::dec
                          << " grain=" << frames << " keyed=0x" << std::hex
                          << sas_.voice_mask << std::dec;
                for (std::size_t i = 0; i < sas_.voices.size(); ++i) {
                    const SasVoice &voice = sas_.voices[i];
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

        sas_mix_.assign(frames * 2u, 0.0f);

        for (std::size_t voice_index = 0; voice_index < sas_.voices.size();
             ++voice_index) {
            SasVoice &voice = sas_.voices[voice_index];
            if (!voice.keyed || voice.paused) continue;
            const bool have_samples = !voice.samples.empty();
            if (!have_samples && !voice.noise) continue;
            const std::size_t total = voice.samples.size();
            const double step =
                static_cast<double>(std::clamp(voice.pitch, 1, 0x4000)) / 4096.0;
            const double gain_l = static_cast<double>(voice.volume_l) /
                                  static_cast<double>(kSasVolumeMax);
            const double gain_r = static_cast<double>(voice.volume_r) /
                                  static_cast<double>(kSasVolumeMax);
            for (std::size_t frame = 0; frame < frames; ++frame) {
                if (voice.warmup > 0) {
                    --voice.warmup;
                    sas_advance_envelope(voice);
                    if (voice.envelope_state == 0) {
                        sas_finish_voice(voice_index);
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
                                sas_finish_voice(voice_index);
                                break;
                            }
                            voice.position = static_cast<double>(voice.loop_start) +
                                std::fmod(voice.position -
                                              static_cast<double>(voice.loop_end),
                                          region);
                        } else {
                            sas_finish_voice(voice_index);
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
                        voice.noise_clock > 0 ? std::max(1, 64 - voice.noise_clock) : 1;
                    if (frame % static_cast<std::size_t>(period) == 0u) {
                        const std::uint32_t bit = voice.lfsr & 1u;
                        voice.lfsr >>= 1u;
                        if (bit != 0u) voice.lfsr ^= 0x80200003u;
                    }
                    sample = static_cast<double>(voice.lfsr & 0xFFFFu) - 32768.0;
                }
                const double envelope =
                    voice.envelope / static_cast<double>(kSasEnvelopeMax);
                sas_mix_[frame * 2u] += static_cast<float>(sample * gain_l * envelope);
                sas_mix_[frame * 2u + 1u] +=
                    static_cast<float>(sample * gain_r * envelope);
                if (!voice.noise && have_samples) voice.position += step;
                sas_advance_envelope(voice);
                if (voice.envelope_state == 0) {
                    sas_finish_voice(voice_index);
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
        sas_pcm_.resize(frames * 2u);
        for (std::size_t i = 0; i < frames * 2u; ++i) {
            float value = sas_mix_[i] * (i % 2u == 0u ? global_l : global_r);
            value = std::clamp(value, -32768.0f, 32767.0f);
            sas_pcm_[i] = static_cast<std::int16_t>(value);
        }

        const std::uint32_t output = ctx.gpr[5];
        sas_last_output_ = output;
        if (output != 0u) {
            sas_output_history_[sas_output_history_index_] = output;
            sas_output_history_index_ =
                (sas_output_history_index_ + 1u) % sas_output_history_.size();
        }
        const std::size_t bytes = frames * (stereo_output ? 4u : 8u);
        if (output != 0u && rt.memory().contains(output, bytes)) {
            auto *destination = reinterpret_cast<std::int16_t *>(
                rt.memory().raw_pointer(output, bytes));
            if (destination != nullptr) {
                if (stereo_output) {
                    if (with_mix) {
                        for (std::size_t i = 0; i < frames * 2u; ++i) {
                            const std::int32_t sum = destination[i] + sas_pcm_[i];
                            destination[i] = static_cast<std::int16_t>(
                                std::clamp<std::int32_t>(sum, -32768, 32767));
                        }
                    } else {
                        std::memcpy(destination, sas_pcm_.data(), bytes);
                    }
                } else {
                    for (std::size_t i = 0; i < frames; ++i) {
                        destination[i] = sas_pcm_[i * 2u];
                        destination[frames + i] = sas_pcm_[i * 2u + 1u];
                        if (!with_mix) {
                            destination[frames * 2u + i] = 0;
                            destination[frames * 3u + i] = 0;
                        }
                    }
                }
            }
        }

        if (!sas_guest_outputs_)
            if (!audio_disabled())
                tow2::audio::submit(8, sas_pcm_.data(), frames, true, 1.0f, 1.0f);

        // Model the grain duration so the sound thread yields instead of
        // spinning and starving the file/title threads.  The queue-aware
        // variant slows the guest when it has already outrun the device.
        scheduler_.hle_delay_current_thread(rt, ctx, audio_pacing_us(
            8, static_cast<std::uint32_t>(frames), 80u));
        ctx.set_gpr(2, 0u);
}

} // namespace tow2::features::audio
