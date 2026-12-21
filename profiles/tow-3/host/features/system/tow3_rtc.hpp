#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow3_scheduler.hpp"

#include <cstdint>

// sceRtc HLE feature for Tales of the World: Radiant Mythology 3.
//
// Provides a virtual clock anchored to the guest scheduler:
//   * sceRtcGetCurrentTick     (0x3F7AD767)
//   * sceRtcGetTime_t          (0x27C4594C)
//   * sceRtcGetCurrentClock    (0x4CFA57B0)
//   * sceRtcGetCurrentClockLocalTime (0xE7C27D1B)
//
// Ticks use the PSP 1 MHz resolution with the same 0001-01-01 epoch convention
// as the hardware RTC. ScePspDateTime is 16 bytes:
//   u16 year, month, day, hour, minute, second; u32 microsecond.
namespace tow3::features::system {

class RtcFeature {
public:
    explicit RtcFeature(Scheduler &scheduler);
    RtcFeature(const RtcFeature &) = delete;
    RtcFeature &operator=(const RtcFeature &) = delete;

    void register_hle(psprecomp::Runtime &runtime);

private:
    struct DateTime {
        std::uint16_t year{};
        std::uint16_t month{};
        std::uint16_t day{};
        std::uint16_t hour{};
        std::uint16_t minute{};
        std::uint16_t second{};
        std::uint32_t microsecond{};
    };

    static DateTime from_epoch_seconds(std::int64_t seconds, std::uint32_t microsecond);
    void write_datetime(psprecomp::GuestMemory &memory, std::uint32_t pointer,
                        const DateTime &value) const;
    void get_current_tick(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx);
    void get_time_t(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void get_current_clock(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx);
    void get_current_clock_local(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx);

    Scheduler &scheduler_;
};

} // namespace tow3::features::system
