// Character creation + non-interactive OSK implementation for ToW1.
//
// See tow1_character_creation.hpp for the guest structures, state values and
// environment switches. The dialog completes itself so unattended character
// creation can proceed from the name entry screen into the field.
#include "tow1_character_creation.hpp"

#include "tow1_env.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace tow1::features::character_creation {

void CharacterCreationFeature::get_system_param_int(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t id = ctx.gpr[4];
    const std::uint32_t destination = ctx.gpr[5];
    std::int32_t value = 0;
    switch (id) {
    case 1: value = 1; break; // language: English (Europe build)
    case 2: value = 0; break; // button preference: leave the game default
    case 3: value = 0; break; // button preference (alternate id)
    case 4: value = 0; break; // parental level
    case 5: value = 1; break; // time format: 24h
    case 6: value = 2; break; // date format: DD/MM/YYYY
    case 7: value = 0; break; // timezone offset (minutes)
    case 8: value = 0; break; // daylight savings: standard
    case 9: value = 0; break; // adhoc channel: automatic
    case 10: value = 0; break; // WLAN power save: off
    default:
        ctx.set_gpr(2, 0x80110103u); // INVALID_SYSTEM_PARAM_ID
        return;
    }
    if (destination == 0u || !runtime.memory().contains(destination, 4u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    runtime.memory().store32(destination, static_cast<std::uint32_t>(value));
    ctx.set_gpr(2, 0u);
}

void CharacterCreationFeature::get_system_param_string(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t id = ctx.gpr[4];
    const std::uint32_t destination = ctx.gpr[5];
    const std::uint32_t size = ctx.gpr[6];
    if (id != 1u) { // PSP_SYSTEMPARAM_ID_STRING_NICKNAME
        ctx.set_gpr(2, 0x80110103u);
        return;
    }
    if (destination == 0u || size < 2u ||
        !runtime.memory().contains(destination, size)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    const std::string nickname = "Player";
    std::vector<std::uint8_t> bytes(nickname.begin(), nickname.end());
    bytes.push_back(0u);
    if (bytes.size() > size) bytes.resize(size);
    runtime.memory().copy_in(destination, bytes);
    ctx.set_gpr(2, 0u);
}

void CharacterCreationFeature::init_osk(psprecomp::Runtime &runtime,
                                        std::uint32_t params) {
    osk_params_ = params;
    osk_status_ = 2; // PSP_UTILITY_DIALOG_VISIBLE
    auto &memory = runtime.memory();
    if (osk_params_ == 0u || !memory.contains(osk_params_, 0x40u)) return;

    memory.store32(osk_params_ + 0x1Cu, 0u);  // base.result
    memory.store32(osk_params_ + 0x38u, 3u);  // OSK state visible
    const std::uint32_t data = memory.load32(osk_params_ + 0x34u);
    if (data == 0u || !memory.contains(data, 0x34u)) return;

    const std::uint32_t initial = memory.load32(data + 32u);
    const std::uint32_t output = memory.load32(data + 40u);
    const std::uint32_t limit = memory.load32(data + 48u);
    std::uint32_t length = 0u;
    if (initial != 0u && memory.contains(initial, 2u)) {
        while (length < 31u && memory.contains(initial + length * 2u, 2u) &&
               memory.load16(initial + length * 2u) != 0u) {
            ++length;
        }
    }
    if (length == 0u) {
        // Default character name when the guest supplies no initial text.
        const char default_name[] = "Radiant";
        if (output != 0u && limit > 0u &&
            memory.contains(output, static_cast<std::size_t>(limit) * 2u)) {
            const std::uint32_t count = std::min<std::uint32_t>(
                limit - 1u, sizeof(default_name) - 1u);
            for (std::uint32_t index = 0u; index < count; ++index) {
                memory.store16(output + index * 2u,
                               static_cast<std::uint16_t>(default_name[index]));
            }
            memory.store16(output + count * 2u, 0u);
            length = count;
        }
    } else if (output != 0u && limit > 0u &&
               memory.contains(output, static_cast<std::size_t>(limit) * 2u)) {
        length = std::min(length, limit - 1u);
        for (std::uint32_t index = 0u; index < length; ++index) {
            memory.store16(output + index * 2u,
                           memory.load16(initial + index * 2u));
        }
        memory.store16(output + length * 2u, 0u);
    }
    (void)length;
    memory.store32(data + 44u, 2u); // OSK_RESULT_CHANGED
}

void CharacterCreationFeature::finish_osk(psprecomp::Runtime &runtime,
                                          std::uint32_t params) {
    auto &memory = runtime.memory();
    if (params != 0u && memory.contains(params, 0x40u)) {
        memory.store32(params + 0x38u, 5u); // OSK state finished
    }
    osk_status_ = 0;

    // Post-OSK handoff: mark the presenter's gameplay clock, let pad input
    // arm POST_OSK_* schedules, and allow optional capture/GE diagnostics.
    if (callbacks_.mark_post_osk != nullptr) callbacks_.mark_post_osk();
    if (callbacks_.on_osk_shutdown != nullptr) {
        const std::uint64_t now_us =
            callbacks_.now_us != nullptr ? callbacks_.now_us() : 0u;
        callbacks_.on_osk_shutdown(now_us);
    }
    if (const char *frame_path =
            tow1::env_value("PSPRECOMP_TOW1_POST_OSK_FRAME")) {
        if (callbacks_.arm_post_osk_capture != nullptr)
            callbacks_.arm_post_osk_capture(frame_path);
    }
    if (tow1::env_present("PSPRECOMP_TOW1_GE_POST_OSK_DIAG")) {
        if (callbacks_.set_ge_post_osk != nullptr)
            callbacks_.set_ge_post_osk(true);
    }
}

void CharacterCreationFeature::register_hle(psprecomp::Runtime &runtime,
                                            const Callbacks &callbacks) {
    callbacks_ = callbacks;

    runtime.register_hle("sceUtility", 0xA5DA2406u, // sceUtilityGetSystemParamInt
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_system_param_int(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x34B78343u, // sceUtilityGetSystemParamString
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_system_param_string(rt, ctx);
        });

    // On-screen keyboard: this port has no host OSK yet. Complete the dialog
    // immediately with the supplied initial text (or a safe default) so name
    // entry and character creation can continue unattended.
    runtime.register_hle("sceUtility", 0xF6269B82u, // sceUtilityOskInitStart
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            init_osk(rt, ctx.gpr[4]);
            if (tow1::env_present("PSPRECOMP_TOW1_OSK_DIAG")) {
                std::cerr << "[tow1-osk] init params="
                          << psprecomp::hex32(osk_params_) << " -> visible\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x4B85C861u, // sceUtilityOskUpdate
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            // The game's OSK loop handles QUIT (3) by calling ShutdownStart,
            // then observes NONE (0). FINISHED (4) does not advance that loop.
            osk_status_ = 3;
            if (osk_params_ != 0u && rt.memory().contains(osk_params_, 0x40u)) {
                rt.memory().store32(osk_params_ + 0x38u, 4u); // OSK state quit
            }
            if (tow1::env_present("PSPRECOMP_TOW1_OSK_DIAG")) {
                static std::uint32_t updates = 0u;
                if (updates++ < 16u)
                    std::cerr << "[tow1-osk] update -> 3 (quit)\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0xF3F76017u, // sceUtilityOskGetStatus
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (tow1::env_present("PSPRECOMP_TOW1_OSK_DIAG")) {
                static std::uint32_t gets = 0u;
                if (gets++ < 32u)
                    std::cerr << "[tow1-osk] status -> " << osk_status_ << "\n";
            }
            ctx.set_gpr(2, static_cast<std::uint32_t>(osk_status_));
        });
    runtime.register_hle("sceUtility", 0x3DFAEBA9u, // sceUtilityOskShutdownStart
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (tow1::env_present("PSPRECOMP_TOW1_OSK_DIAG"))
                std::cerr << "[tow1-osk] shutdown\n";
            finish_osk(rt, osk_params_);
            ctx.set_gpr(2, 0u);
        });
}

} // namespace tow1::features::character_creation
