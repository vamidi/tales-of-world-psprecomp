// sceAtrac3plus in-game stream feature for ToW1.
//
// See tow1_audio_atrac3plus.hpp for the guest API mapping and env knob.
#include "tow1_audio_atrac3plus.hpp"

#include "tow1_env.hpp"

#include "psprecomp/common.hpp"

#include <cstdint>
#include <iostream>
#include <memory>
#include <string>

namespace tow1::features::audio_atrac3plus {

bool Atrac3PlusFeature::diag_enabled() {
    static const bool enabled = tow1::env_present("PSPRECOMP_TOW1_ATRAC_DIAG");
    return enabled;
}

void Atrac3PlusFeature::register_hle(psprecomp::Runtime &runtime) {
    auto atrac_diag = [] { return diag_enabled(); };

    runtime.register_hle("sceAtrac3plus", 0x7A20E7AFu, // sceAtracSetDataAndGetID
        [this, atrac_diag](psprecomp::Runtime &rt,
                           psprecomp::AllegrexContext &ctx) {
            const std::uint32_t address = ctx.gpr[4];
            const std::uint32_t size = ctx.gpr[5];
            auto stream = std::make_unique<tow1::Atrac3Stream>();
            std::string error;
            const std::uint8_t *data =
                size >= 16u && rt.memory().contains(address, size)
                ? rt.memory().raw_pointer(address, size)
                : nullptr;
            if (data == nullptr || !stream->open(data, size, error)) {
                if (atrac_diag()) {
                    std::cerr << "[tow1-atrac3] set-data failed addr=0x"
                              << std::hex << address << std::dec
                              << " size=" << size << " error=\"" << error
                              << "\"\n";
                }
                ctx.set_gpr(2, 0x80630003u);
                return;
            }
            const std::int32_t id = next_id_++;
            AtracSlot slot;
            slot.stream = std::move(stream);
            streams_[id] = std::move(slot);
            if (atrac_diag()) {
                const tow1::Atrac3Stream &opened = *streams_[id].stream;
                std::cerr << "[tow1-atrac3] set-data id=" << id
                          << " addr=0x" << std::hex << address << std::dec
                          << " size=" << size
                          << " rate=" << opened.sample_rate()
                          << " channels=" << opened.channels()
                          << " samples=" << opened.total_samples()
                          << " loop=[" << opened.loop_start_sample() << ","
                          << opened.loop_end_sample() << ")\n";
            }
            ctx.set_gpr(2, static_cast<std::uint32_t>(id));
        });
    runtime.register_hle("sceAtrac3plus", 0x6A8C3CD5u, // sceAtracDecodeData
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const auto slot = streams_.find(
                static_cast<std::int32_t>(ctx.gpr[4]));
            if (slot == streams_.end()) {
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
            constexpr std::size_t kMaxBytes =
                kMaxFrames * 2u * sizeof(std::int16_t);
            std::int16_t scratch[kMaxFrames * 2u]{};
            std::int16_t *destination = scratch;
            const std::uint32_t output = ctx.gpr[5];
            if (output != 0u && rt.memory().contains(output, kMaxBytes)) {
                auto *pointer = reinterpret_cast<std::int16_t *>(
                    rt.memory().raw_pointer(output, kMaxBytes));
                if (pointer != nullptr) destination = pointer;
            }
            const auto decoded =
                slot->second.stream->decode(destination, kMaxFrames);
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(
                    ctx.gpr[6], static_cast<std::uint32_t>(decoded.samples));
            if (ctx.gpr[7] != 0u && rt.memory().contains(ctx.gpr[7], 4u))
                rt.memory().store32(ctx.gpr[7], decoded.end ? 1u : 0u);
            // The whole AT3 image is resident, matching PSP_ATRAC_ALLDATA_IS_ON_MEMORY.
            if (ctx.gpr[8] != 0u && rt.memory().contains(ctx.gpr[8], 4u))
                rt.memory().store32(ctx.gpr[8], 0xFFFFFFFFu);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xA2BBA8BEu, // sceAtracGetSoundSample
        [this, atrac_diag](psprecomp::Runtime &rt,
                           psprecomp::AllegrexContext &ctx) {
            const auto slot = streams_.find(
                static_cast<std::int32_t>(ctx.gpr[4]));
            if (slot == streams_.end()) {
                ctx.set_gpr(2, 0x80630003u);
                return;
            }
            const tow1::Atrac3Stream &stream = *slot->second.stream;
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(
                    ctx.gpr[5], static_cast<std::uint32_t>(stream.total_samples()));
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(
                    ctx.gpr[6],
                    static_cast<std::uint32_t>(stream.loop_start_sample()));
            if (ctx.gpr[7] != 0u && rt.memory().contains(ctx.gpr[7], 4u))
                rt.memory().store32(
                    ctx.gpr[7],
                    static_cast<std::uint32_t>(stream.loop_end_sample()));
            if (atrac_diag()) {
                std::cerr << "[tow1-atrac3] sound-sample id=" << ctx.gpr[4]
                          << " end=" << stream.total_samples()
                          << " loop=[" << stream.loop_start_sample() << ","
                          << stream.loop_end_sample() << ")\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x868120B5u, // sceAtracSetLoopNum
        [this, atrac_diag](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto slot = streams_.find(
                static_cast<std::int32_t>(ctx.gpr[4]));
            if (slot != streams_.end()) {
                const int loops = static_cast<int>(ctx.gpr[5]);
                slot->second.stream->set_loop_count(loops);
                if (atrac_diag()) {
                    std::cerr << "[tow1-atrac3] loop-num id=" << ctx.gpr[4]
                              << " loops=" << loops << "\n";
                }
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x61EB33F5u, // sceAtracReleaseAtracID
        [this, atrac_diag](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto erased = streams_.erase(
                static_cast<std::int32_t>(ctx.gpr[4]));
            if (atrac_diag()) {
                std::cerr << "[tow1-atrac3] release id=" << ctx.gpr[4]
                          << " found=" << (erased != 0u) << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
}

} // namespace tow1::features::audio_atrac3plus
