#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow3_scheduler.hpp"

#include <cstdint>

// Skit pacing feature for Tales of the World: Radiant Mythology 3.
//
// Called once per displayed frame from DisplayFeature; tow-3 skit pacing
// models live here.
namespace tow3::features::skit {

class SkitFeature {
public:
    SkitFeature(Scheduler &scheduler, const std::uint64_t &present_count);
    SkitFeature(const SkitFeature &) = delete;
    SkitFeature &operator=(const SkitFeature &) = delete;

    void on_frame(psprecomp::Runtime &runtime);

private:
    Scheduler &scheduler_;
    const std::uint64_t &present_count_;
};

} // namespace tow3::features::skit
