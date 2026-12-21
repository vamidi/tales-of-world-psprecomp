#include "tow3_rtc.hpp"

#include <cstdint>
#include <ctime>

namespace tow3::features::system {
namespace {

// Seconds from 0001-01-01 to 1970-01-01 (proleptic Gregorian).
constexpr std::int64_t kRtcBaseSeconds = 62'135'596'800ll;
constexpr std::uint64_t kTicksPerSecond = 1'000'000ull;
constexpr std::uint64_t kRtcBaseTicks =
    static_cast<std::uint64_t>(kRtcBaseSeconds) * kTicksPerSecond;

void civil_from_days(std::int64_t days, int &year, int &month, int &day) {
    days += 719468;
    const std::int64_t era =
        (days >= 0 ? days : days - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(days - era * 146097);
    const unsigned yoe =
        (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    const std::int64_t y = static_cast<std::int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const unsigned mp = (5u * doy + 2u) / 153u;
    const unsigned d = doy - (153u * mp + 2u) / 5u + 1u;
    const int m = static_cast<int>(mp) + (mp < 10u ? 3 : -9);
    year = static_cast<int>(y + (m <= 2 ? 1 : 0));
    month = m;
    day = static_cast<int>(d);
}

} // namespace

RtcFeature::RtcFeature(Scheduler &scheduler) : scheduler_(scheduler) {}

void RtcFeature::register_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("sceRtc", 0x3F7AD767u, // sceRtcGetCurrentTick
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_current_tick(rt, ctx);
        });
    runtime.register_hle("sceRtc", 0x27C4594Cu, // sceRtcGetTime_t
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_time_t(rt, ctx);
        });
    runtime.register_hle("sceRtc", 0x4CFA57B0u, // sceRtcGetCurrentClock
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_current_clock(rt, ctx);
        });
    runtime.register_hle("sceRtc", 0xE7C27D1Bu, // sceRtcGetCurrentClockLocalTime
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_current_clock_local(rt, ctx);
        });
}

RtcFeature::DateTime RtcFeature::from_epoch_seconds(std::int64_t seconds,
                                                    std::uint32_t microsecond) {
    std::int64_t days = seconds / 86400;
    std::int64_t remainder = seconds % 86400;
    if (remainder < 0) {
        remainder += 86400;
        --days;
    }
    DateTime value{};
    int year = 0;
    int month = 0;
    int day = 0;
    civil_from_days(days, year, month, day);
    value.year = static_cast<std::uint16_t>(year);
    value.month = static_cast<std::uint16_t>(month);
    value.day = static_cast<std::uint16_t>(day);
    value.hour = static_cast<std::uint16_t>(remainder / 3600);
    value.minute = static_cast<std::uint16_t>((remainder % 3600) / 60);
    value.second = static_cast<std::uint16_t>(remainder % 60);
    value.microsecond = microsecond;
    return value;
}

void RtcFeature::write_datetime(psprecomp::GuestMemory &memory,
                                std::uint32_t pointer,
                                const DateTime &value) const {
    if (pointer == 0u || !memory.contains(pointer, 16u)) return;
    memory.store16(pointer + 0u, value.year);
    memory.store16(pointer + 2u, value.month);
    memory.store16(pointer + 4u, value.day);
    memory.store16(pointer + 6u, value.hour);
    memory.store16(pointer + 8u, value.minute);
    memory.store16(pointer + 10u, value.second);
    memory.store32(pointer + 12u, value.microsecond);
}

void RtcFeature::get_current_tick(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx) {
    const std::uint32_t pointer = ctx.gpr[4];
    const std::uint64_t tick = kRtcBaseTicks + scheduler_.now_us();
    if (pointer != 0u && runtime.memory().contains(pointer, 8u)) {
        runtime.memory().store32(pointer, static_cast<std::uint32_t>(tick));
        runtime.memory().store32(pointer + 4u,
                                 static_cast<std::uint32_t>(tick >> 32u));
    }
    ctx.set_gpr(2, 0u);
}

void RtcFeature::get_time_t(psprecomp::Runtime &runtime,
                            psprecomp::AllegrexContext &ctx) {
    const std::uint32_t time_pointer = ctx.gpr[4];
    const std::uint32_t output_pointer = ctx.gpr[5];
    if (time_pointer == 0u || !runtime.memory().contains(time_pointer, 16u)) {
        ctx.set_gpr(2, 0x80550005u);
        return;
    }
    const std::int64_t year = runtime.memory().load16(time_pointer + 0u);
    const std::int64_t month = runtime.memory().load16(time_pointer + 2u);
    const std::int64_t day = runtime.memory().load16(time_pointer + 4u);
    const std::int64_t hour = runtime.memory().load16(time_pointer + 6u);
    const std::int64_t minute = runtime.memory().load16(time_pointer + 8u);
    const std::int64_t second = runtime.memory().load16(time_pointer + 10u);

    // Days since 1970-01-01 for a proleptic Gregorian date.
    const std::int64_t y = year - (month <= 2 ? 1 : 0);
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const std::int64_t yoe = y - era * 400;
    const std::int64_t mp = month + (month > 2 ? -3 : 9);
    const std::int64_t doy = (153 * mp + 2) / 5 + day - 1;
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const std::int64_t days = era * 146097 + doe - 719468;
    const std::int64_t seconds =
        days * 86400 + hour * 3600 + minute * 60 + second;
    if (output_pointer != 0u && runtime.memory().contains(output_pointer, 4u)) {
        runtime.memory().store32(output_pointer,
                                 static_cast<std::uint32_t>(seconds));
    }
    ctx.set_gpr(2, 0u);
}

void RtcFeature::get_current_clock(psprecomp::Runtime &runtime,
                                   psprecomp::AllegrexContext &ctx) {
    const std::uint32_t pointer = ctx.gpr[4];
    const std::int32_t timezone_minutes = static_cast<std::int32_t>(ctx.gpr[5]);
    const std::int64_t now_seconds =
        static_cast<std::int64_t>(std::time(nullptr)) +
        static_cast<std::int64_t>(timezone_minutes) * 60;
    write_datetime(runtime.memory(), pointer,
                   from_epoch_seconds(now_seconds, 0u));
    ctx.set_gpr(2, 0u);
}

void RtcFeature::get_current_clock_local(psprecomp::Runtime &runtime,
                                         psprecomp::AllegrexContext &ctx) {
    get_current_clock(runtime, ctx);
}

} // namespace tow3::features::system
