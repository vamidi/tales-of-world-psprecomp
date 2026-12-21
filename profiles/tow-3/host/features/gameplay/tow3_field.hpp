#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow3_scheduler.hpp"
#include "features/gameplay/tow3_character_creation.hpp"

#include <cstdint>

// Field/scene feature for Tales of the World: Radiant Mythology 3.
//
// Called once per displayed frame from DisplayFeature. Tow-3 field models and
// probes live here, isolated from the HLE core like every other feature.
namespace tow3::features::field {

class FieldFeature {
public:
    FieldFeature(Scheduler &scheduler, const std::uint64_t &present_count,
                 const character_creation::CharacterCreationFeature &character_creation);
    FieldFeature(const FieldFeature &) = delete;
    FieldFeature &operator=(const FieldFeature &) = delete;

    void on_frame(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

private:
    Scheduler &scheduler_;
    const std::uint64_t &present_count_;
    const character_creation::CharacterCreationFeature &character_creation_;
};

} // namespace tow3::features::field
