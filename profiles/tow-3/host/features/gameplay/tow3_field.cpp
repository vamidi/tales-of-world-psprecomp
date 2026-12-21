#include "tow3_field.hpp"

namespace tow3::features::field {

FieldFeature::FieldFeature(
    Scheduler &scheduler, const std::uint64_t &present_count,
    const character_creation::CharacterCreationFeature &character_creation)
    : scheduler_(scheduler),
      present_count_(present_count),
      character_creation_(character_creation) {}

void FieldFeature::on_frame(psprecomp::Runtime &, psprecomp::AllegrexContext &) {
    // Tow-3 field control/scene models are added here after their guest
    // addresses are verified and recorded in tow3_game_config.hpp.
}

} // namespace tow3::features::field
