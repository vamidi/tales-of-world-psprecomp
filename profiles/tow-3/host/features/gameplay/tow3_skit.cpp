#include "tow3_skit.hpp"

namespace tow3::features::skit {

SkitFeature::SkitFeature(Scheduler &scheduler, const std::uint64_t &present_count)
    : scheduler_(scheduler), present_count_(present_count) {}

void SkitFeature::on_frame(psprecomp::Runtime &) {
    // Tow-3 skit pacing is added here once its guest objects are verified.
}

} // namespace tow3::features::skit
