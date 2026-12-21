#include "tow3_system_services.hpp"

#include "tow3_env.hpp"
#include "psprecomp/common.hpp"

#include <cstdint>
#include <iostream>

namespace tow3::features::system {

SystemServicesFeature::SystemServicesFeature(Scheduler &scheduler)
    : scheduler_(scheduler) {}

void SystemServicesFeature::register_hle(psprecomp::Runtime &runtime) {
    register_sysmem_misc(runtime);
    register_utils(runtime);
    register_power(runtime);
    register_stdio(runtime);
    register_suspend(runtime);
    register_open_psid(runtime);
    register_load_exec(runtime);
}

void SystemServicesFeature::register_sysmem_misc(psprecomp::Runtime &runtime) {
    runtime.register_hle("SysMemUserForUser", 0x7591C7DBu, // sceKernelSetCompiledSdkVersion
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("SysMemUserForUser", 0xEBD5C3E6u, // sceKernelSetCompiledSdkVersion395
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("SysMemUserForUser", 0xF77D77CBu, // sceKernelSetCompilerVersion
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("SysMemUserForUser", 0x1B4217BCu, // sceKernelSetCompiledSdkVersion630_650
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("SysMemUserForUser", 0x13A5ABEFu, // sceKernelPrintf
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            print_guest_printf(rt, ctx);
        });
}

void SystemServicesFeature::print_guest_printf(psprecomp::Runtime &runtime,
                                               psprecomp::AllegrexContext &ctx) {
    const std::uint32_t format_pointer = ctx.gpr[4];
    if (format_pointer != 0u && runtime.memory().contains(format_pointer, 1u)) {
        std::cerr << "[guest printf] "
                  << runtime.memory().read_c_string(format_pointer, 512u) << "\n";
    }
    ctx.set_gpr(2, 0u);
}

void SystemServicesFeature::register_utils(psprecomp::Runtime &runtime) {
    for (const std::uint32_t nid : {0x79D1C3FAu, 0xB435DEC5u, 0xBFA98062u,
                                    0x34B9FA9Eu, 0x3EE30821u}) {
        // Coherent host memory makes cache maintenance a no-op.
        runtime.register_hle("UtilsForUser", nid,
            [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
                ctx.set_gpr(2, 0u);
            });
    }
    runtime.register_hle("UtilsForUser", 0x6AD345D7u, // sceKernelSetGPO
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("UtilsForUser", 0x37FB5C42u, // sceKernelGetGPI
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("UtilsForUser", 0x91E4F6A7u, // sceKernelLibcClock
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(scheduler_.now_us()));
        });
    runtime.register_hle("UtilsForUser", 0x27CC57F0u, // sceKernelLibcTime
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t seconds =
                static_cast<std::uint32_t>(scheduler_.now_us() / 1'000'000u);
            if (ctx.gpr[4] != 0u && rt.memory().contains(ctx.gpr[4], 4u))
                rt.memory().store32(ctx.gpr[4], seconds);
            ctx.set_gpr(2, seconds);
        });
    runtime.register_hle("UtilsForUser", 0x71EC4271u, // sceKernelLibcGettimeofday
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_time_of_day(rt, ctx);
        });
}

void SystemServicesFeature::get_time_of_day(psprecomp::Runtime &runtime,
                                            psprecomp::AllegrexContext &ctx) {
    const std::uint32_t seconds =
        static_cast<std::uint32_t>(scheduler_.now_us() / 1'000'000u);
    const std::uint32_t microseconds =
        static_cast<std::uint32_t>(scheduler_.now_us() % 1'000'000u);
    if (ctx.gpr[4] != 0u && runtime.memory().contains(ctx.gpr[4], 8u)) {
        runtime.memory().store32(ctx.gpr[4], seconds);
        runtime.memory().store32(ctx.gpr[4] + 4u, microseconds);
    }
    ctx.set_gpr(2, 0u);
}

void SystemServicesFeature::register_power(psprecomp::Runtime &runtime) {
    runtime.register_hle("scePower", 0xEBD177D6u, // scePower_EBD177D6
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x87440F5Eu, // scePowerIsPowerOnline
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("scePower", 0x0AFD0D8Bu, // scePowerIsBatteryExist
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("scePower", 0x0AFD0D8Fu, // scePowerIsBatteryExist (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("scePower", 0x1E490401u, // scePowerIsBatteryCharging
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x2085D15Du, // scePowerGetBatteryLifePercent
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 100u); });
    runtime.register_hle("scePower", 0x8EFB3FA2u, // scePowerGetBatteryLifeTime
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0xFFFFu); });
    runtime.register_hle("scePower", 0xBD0F34C1u, // scePowerGetBatteryLifeTime (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0xFFFFu); });
    runtime.register_hle("scePower", 0x28E12023u, // scePowerGetBatteryTemp
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 25u); });
    runtime.register_hle("scePower", 0x7E0FC088u, // scePowerGetBatteryTemp (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 25u); });
    runtime.register_hle("scePower", 0x483CE86Bu, // scePowerGetBatteryVolt
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 4000u); });
    runtime.register_hle("scePower", 0x28626C43u, // scePowerGetBatteryVolt (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 4000u); });
    runtime.register_hle("scePower", 0xD3075926u, // scePowerIsLowBattery
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x94F5A53Fu, // scePowerGetBatteryRemainCapacity
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1800u); });
    runtime.register_hle("scePower", 0xFD18A0FFu, // scePowerGetBatteryFullCapacity
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1800u); });
    runtime.register_hle("scePower", 0x862AE1A6u, // scePowerGetBatteryElec
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x954A5C9Bu, // scePowerGetBatteryChargeStatus
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xB4432BC8u, // scePowerGetBatteryChargingStatus
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x0442D852u, // scePowerRequestColdReset
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x78A1A796u, // scePowerIsSuspendRequired
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xFDB5BFE9u, // scePowerGetCpuClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 333u); });
    runtime.register_hle("scePower", 0x478FE6F5u, // scePowerGetBusClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 166u); });
    runtime.register_hle("scePower", 0x342061E5u, // scePowerGetCpuClockFrequencyInt
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 333u); });
    runtime.register_hle("scePower", 0x9A26D2C4u, // scePowerGetBusClockFrequencyInt
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 166u); });
    runtime.register_hle("scePower", 0xADAC1E50u, // scePowerSetClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x469989ADu, // scePowerSetClockFrequency630
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x737486F2u, // scePowerSetClockFrequency (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x843FBF43u, // scePowerSetCpuClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xB8D7B2E2u, // scePowerSetBusClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x04B7766Eu, // scePowerRegisterCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xDFA8BAF8u, // scePowerUnregisterCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
}

void SystemServicesFeature::register_stdio(psprecomp::Runtime &runtime) {
    runtime.register_hle("StdioForUser", 0x172D316Eu, // sceKernelStdout
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("StdioForUser", 0xA6BAB2E9u, // sceKernelStderr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 2u); });
    runtime.register_hle("StdioForUser", 0xF78BA90Au, // sceKernelStdin
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("StdioForUser", 0xBDBE0D60u, // sceKernelStdin (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
}

void SystemServicesFeature::register_suspend(psprecomp::Runtime &runtime) {
    runtime.register_hle("sceSuspendForUser", 0xEADB1BD7u, // sceKernelPowerLock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, ctx.gpr[4] == 0u ? 0u : 0x80000107u);
        });
    runtime.register_hle("sceSuspendForUser", 0x3AEE7261u, // sceKernelPowerUnlock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, ctx.gpr[4] == 0u ? 0u : 0x80000107u);
        });
    runtime.register_hle("sceSuspendForUser", 0x090CCB3Fu, // sceKernelPowerTick
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSuspendForUser", 0x3E0271D3u, // sceKernelVolatileMemLock
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            lock_volatile_memory(rt, ctx);
        });
    runtime.register_hle("sceSuspendForUser", 0xA569E425u, // sceKernelVolatileMemUnlock
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            unlock_volatile_memory(rt, ctx);
        });
}

void SystemServicesFeature::lock_volatile_memory(psprecomp::Runtime &runtime,
                                                 psprecomp::AllegrexContext &ctx) {
    constexpr std::uint32_t kVolatileBase = 0x08400000u;
    constexpr std::uint32_t kVolatileSize = 0x00400000u;
    if (ctx.gpr[4] != 0u) {
        ctx.set_gpr(2, 0x80000107u);
        return;
    }
    if (volatile_memory_locked_) {
        ctx.set_gpr(2, 0x80000021u);
        return;
    }
    if (!runtime.memory().contains(kVolatileBase, kVolatileSize) ||
        !runtime.memory().contains(ctx.gpr[5], 4u) ||
        !runtime.memory().contains(ctx.gpr[6], 4u)) {
        ctx.set_gpr(2, 0x800200D3u);
        return;
    }
    runtime.memory().store32(ctx.gpr[5], kVolatileBase);
    runtime.memory().store32(ctx.gpr[6], kVolatileSize);
    runtime.memory().zero(kVolatileBase, kVolatileSize);
    volatile_memory_locked_ = true;
    ctx.set_gpr(2, 0u);
}

void SystemServicesFeature::unlock_volatile_memory(psprecomp::Runtime &,
                                                   psprecomp::AllegrexContext &ctx) {
    if (ctx.gpr[4] != 0u) {
        ctx.set_gpr(2, 0x80000107u);
        return;
    }
    if (!volatile_memory_locked_) {
        ctx.set_gpr(2, 0x800201AEu);
        return;
    }
    volatile_memory_locked_ = false;
    ctx.set_gpr(2, 0u);
}

void SystemServicesFeature::register_open_psid(psprecomp::Runtime &runtime) {
    runtime.register_hle("sceOpenPSID", 0xC69BEBCEu, // sceOpenPSIDGetOpenPSID
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t pointer = ctx.gpr[4];
            if (pointer != 0u && rt.memory().contains(pointer, 16u))
                rt.memory().zero(pointer, 16u);
            ctx.set_gpr(2, 0u);
        });
}

void SystemServicesFeature::register_load_exec(psprecomp::Runtime &runtime) {
    runtime.register_hle("LoadExecForUser", 0x4AC57943u, // sceKernelRegisterExitCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("LoadExecForUser", 0x05572A5Fu, // sceKernelExitGame
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &) {
            rt.stop("sceKernelExitGame");
        });
    runtime.register_hle("LoadExecForUser", 0xBD2F1094u, // sceKernelLoadExec
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });

    runtime.register_hle("sceGameUpdate", 0xCBE69FB3u, // sceGameUpdateInit
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGameUpdate", 0xBB4B68DEu, // sceGameUpdateTerm
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceImpose", 0x36AA6E91u, // sceImposeSetLanguageMode
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
}

} // namespace tow3::features::system
