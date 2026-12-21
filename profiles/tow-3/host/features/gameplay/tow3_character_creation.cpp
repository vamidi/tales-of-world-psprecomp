#include "tow3_character_creation.hpp"

namespace tow3::features::character_creation {

CharacterCreationFeature::CharacterCreationFeature(Scheduler &scheduler)
    : scheduler_(scheduler) {}

void CharacterCreationFeature::note_archive_read(std::size_t bytes) {
    if (bytes >= kArchiveLoadedThresholdBytes) archive_loaded_ = true;
}

void CharacterCreationFeature::register_overrides(psprecomp::Runtime &) {
    // Tow-3 charmake overrides are added here after their guest addresses are
    // verified and recorded in tow3_game_config.hpp.
}

} // namespace tow3::features::character_creation
