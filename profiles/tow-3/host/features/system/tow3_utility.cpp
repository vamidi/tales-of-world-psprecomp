#include "tow3_utility.hpp"

#include "tow3_env.hpp"
#include "psprecomp/common.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace tow3::features::utility {

void UtilityFeature::register_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("sceUtility", 0x2A2B3DE0u, // sceUtilityLoadModule
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0xE49BFE92u, // sceUtilityUnloadModule
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0xA5DA2406u, // sceUtilityGetSystemParamInt
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_system_param_int(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x34B78343u, // sceUtilityGetSystemParamString
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_system_param_string(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x50C4CD57u, // sceUtilitySavedataInitStart
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            start_savedata(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x8874DBE0u, // sceUtilitySavedataGetStatus
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            savedata_status(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0xD4B95FFBu, // sceUtilitySavedataUpdate
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            finish_savedata(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x9790B33Cu, // sceUtilitySavedataShutdownStart
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            finish_savedata(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0xF6269B82u, // sceUtilityOskInitStart
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            start_osk(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x4B85C861u, // sceUtilityOskUpdate
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            update_osk(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0xF3F76017u, // sceUtilityOskGetStatus
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            osk_status(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x3DFAEBA9u, // sceUtilityOskShutdownStart
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            shutdown_osk(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x5D5FCB91u, // sceUtilityOskGetSize
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });

    // Message dialogs complete immediately: there is no host modal.
    runtime.register_hle("sceUtility", 0x2AD8E239u, // sceUtilityMsgDialogInitStart
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            start_message_dialog(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x95FC253Bu, // sceUtilityMsgDialogUpdate
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            msgdialog_status_ = 4; // PSP_UTILITY_DIALOG_FINISHED
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x9A1C91D7u, // sceUtilityMsgDialogGetStatus
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            message_dialog_status(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x67AF3428u, // sceUtilityMsgDialogShutdownStart
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            msgdialog_status_ = 0;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x4928BD96u, // sceUtilityMsgDialogAbort
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            msgdialog_status_ = 0;
            ctx.set_gpr(2, 0u);
        });

    // Optional utility front-ends: answer completion/status with zero.
    for (const std::uint32_t nid : {0x05AFB9E4u, // HtmlViewerUpdate
                                    0xBDA7D894u, // HtmlViewerGetStatus
                                    0xF5CE1134u, // HtmlViewerShutdownStart
                                    0x24AC31EBu, // GamedataInstallInitStart
                                    0x32E32DCBu, // GamedataInstallShutdownStart
                                    0x4AECD179u, // GamedataInstallUpdate
                                    0xB57E95D9u, // GamedataInstallGetStatus
                                    0x6332AA39u, // NetconfGetStatus
                                    0x91E70E35u, // NetconfUpdate
                                    0xF88155F6u}) { // NetconfShutdownStart
        runtime.register_hle("sceUtility", nid,
            [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
                ctx.set_gpr(2, 0u);
            });
    }
    runtime.register_hle("sceUtility", 0x4DB1E739u, // sceUtilityNetconfInitStart
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
}

void UtilityFeature::get_system_param_int(psprecomp::Runtime &runtime,
                                          psprecomp::AllegrexContext &ctx) {
    const std::uint32_t id = ctx.gpr[4];
    const std::uint32_t destination = ctx.gpr[5];
    std::int32_t value = 0;
    switch (id) {
    case 1: value = 1; break; // language: English
    case 2: value = 0; break; // button preference
    case 3: value = 0; break;
    case 4: value = 0; break; // parental level
    case 5: value = 1; break; // 24h time
    case 6: value = 2; break; // DD/MM/YYYY
    case 7: value = 0; break; // timezone
    case 8: value = 0; break; // standard time
    case 9: value = 0; break; // adhoc channel
    case 10: value = 0; break; // WLAN power save
    default:
        ctx.set_gpr(2, 0x80110103u);
        return;
    }
    if (destination == 0u || !runtime.memory().contains(destination, 4u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    runtime.memory().store32(destination, static_cast<std::uint32_t>(value));
    ctx.set_gpr(2, 0u);
}

void UtilityFeature::get_system_param_string(psprecomp::Runtime &runtime,
                                             psprecomp::AllegrexContext &ctx) {
    const std::uint32_t id = ctx.gpr[4];
    const std::uint32_t destination = ctx.gpr[5];
    const std::uint32_t size = ctx.gpr[6];
    if (id != 1u) {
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

void UtilityFeature::start_savedata(psprecomp::Runtime &,
                                    psprecomp::AllegrexContext &ctx) {
    // The loader treats SHUTDOWN (3) as the completed-dialog state.
    savedata_status_ = 3;
    ctx.set_gpr(2, 0u);
}

void UtilityFeature::savedata_status(psprecomp::Runtime &,
                                     psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, static_cast<std::uint32_t>(savedata_status_));
}

void UtilityFeature::finish_savedata(psprecomp::Runtime &,
                                     psprecomp::AllegrexContext &ctx) {
    savedata_status_ = 0;
    ctx.set_gpr(2, 0u);
}

void UtilityFeature::start_osk(psprecomp::Runtime &runtime,
                               psprecomp::AllegrexContext &ctx) {
    osk_params_ = ctx.gpr[4];
    osk_status_ = 2; // PSP_UTILITY_DIALOG_VISIBLE
    if (osk_params_ != 0u && runtime.memory().contains(osk_params_, 0x40u)) {
        auto &memory = runtime.memory();
        memory.store32(osk_params_ + 0x1Cu, 0u); // base.result
        memory.store32(osk_params_ + 0x38u, 3u); // visible
        const std::uint32_t data = memory.load32(osk_params_ + 0x34u);
        if (data != 0u && memory.contains(data, 0x34u)) {
            const std::uint32_t initial = memory.load32(data + 32u);
            const std::uint32_t output = memory.load32(data + 40u);
            const std::uint32_t limit = memory.load32(data + 48u);
            std::uint32_t length = 0u;
            if (initial != 0u && memory.contains(initial, 2u)) {
                while (length < 31u && memory.contains(initial + length * 2u, 2u) &&
                       memory.load16(initial + length * 2u) != 0u)
                    ++length;
            }
            if (length == 0u) {
                const char default_name[] = "Radiant";
                if (output != 0u && limit > 0u &&
                    memory.contains(output, static_cast<std::size_t>(limit) * 2u)) {
                    const std::uint32_t count = std::min<std::uint32_t>(
                        limit - 1u, sizeof(default_name) - 1u);
                    for (std::uint32_t index = 0u; index < count; ++index)
                        memory.store16(output + index * 2u,
                                       static_cast<std::uint16_t>(default_name[index]));
                    memory.store16(output + count * 2u, 0u);
                }
            } else if (output != 0u && limit > 0u &&
                       memory.contains(output, static_cast<std::size_t>(limit) * 2u)) {
                length = std::min(length, limit - 1u);
                for (std::uint32_t index = 0u; index < length; ++index)
                    memory.store16(output + index * 2u,
                                   memory.load16(initial + index * 2u));
                memory.store16(output + length * 2u, 0u);
            }
            memory.store32(data + 44u, 2u); // OSK_RESULT_CHANGED
        }
    }
    if (tow3::env_present("PSPRECOMP_TOW3_OSK_DIAG"))
        std::cerr << "[tow3-osk] init params="
                  << psprecomp::hex32(osk_params_) << " -> visible\n";
    ctx.set_gpr(2, 0u);
}

void UtilityFeature::update_osk(psprecomp::Runtime &runtime,
                                psprecomp::AllegrexContext &ctx) {
    // The game's OSK loop handles QUIT (3), then ShutdownStart, then NONE (0).
    osk_status_ = 3;
    if (osk_params_ != 0u && runtime.memory().contains(osk_params_, 0x40u))
        runtime.memory().store32(osk_params_ + 0x38u, 4u); // quit
    if (tow3::env_present("PSPRECOMP_TOW3_OSK_DIAG"))
        std::cerr << "[tow3-osk] update -> quit\n";
    ctx.set_gpr(2, 0u);
}

void UtilityFeature::osk_status(psprecomp::Runtime &,
                                psprecomp::AllegrexContext &ctx) {
    if (tow3::env_present("PSPRECOMP_TOW3_OSK_DIAG")) {
        static std::uint32_t gets = 0u;
        if (gets++ < 32u)
            std::cerr << "[tow3-osk] status -> " << osk_status_ << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(osk_status_));
}

void UtilityFeature::start_message_dialog(psprecomp::Runtime &runtime,
                                          psprecomp::AllegrexContext &ctx) {
    msgdialog_status_ = 4; // PSP_UTILITY_DIALOG_FINISHED
    const std::uint32_t params = ctx.gpr[4];
    if (params != 0u && runtime.memory().contains(params, 0x20u)) {
        runtime.memory().store32(params + 0x1Cu, 0u); // base.result
    }
    ctx.set_gpr(2, 0u);
}

void UtilityFeature::message_dialog_status(psprecomp::Runtime &,
                                           psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, static_cast<std::uint32_t>(msgdialog_status_));
}

void UtilityFeature::shutdown_osk(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx) {
    if (osk_params_ != 0u && runtime.memory().contains(osk_params_, 0x40u))
        runtime.memory().store32(osk_params_ + 0x38u, 5u); // finished
    osk_status_ = 0;
    if (tow3::env_present("PSPRECOMP_TOW3_OSK_DIAG"))
        std::cerr << "[tow3-osk] shutdown\n";
    ctx.set_gpr(2, 0u);
}

} // namespace tow3::features::utility
