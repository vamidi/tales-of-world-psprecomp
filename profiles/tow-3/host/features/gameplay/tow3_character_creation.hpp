#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow3_scheduler.hpp"

#include <cstddef>
#include <cstdint>

// Character-creation (charmake) feature for Tales of the World: Radiant
// Mythology 3.
//
// Owns the archive-loaded flag and the captured player character object. The
// tow-3 executable does not share the tow-2 function addresses, so the guest
// pump/capture overrides are added here only once their tow-3 addresses are
// verified; until then the feature stays passive.
namespace tow3::features::character_creation {

class CharacterCreationFeature {
public:
    explicit CharacterCreationFeature(Scheduler &scheduler);
    CharacterCreationFeature(const CharacterCreationFeature &) = delete;
    CharacterCreationFeature &operator=(const CharacterCreationFeature &) = delete;

    // Called from the raw device read path with the number of bytes read.
    // A device read of at least 2 MB marks the charmake archive as loaded.
    void note_archive_read(std::size_t bytes);
    bool archive_loaded() const { return archive_loaded_; }

    // The captured player character object, or 0 until it is known.
    std::uint32_t character_object() const { return character_object_; }

    // Installs charmake overrides according to the environment gates. Must be
    // called after the generated function registry exists.
    void register_overrides(psprecomp::Runtime &runtime);

private:
    static constexpr std::size_t kArchiveLoadedThresholdBytes = 2'000'000u;

    Scheduler &scheduler_;
    bool archive_loaded_ = false;
    std::uint32_t character_object_ = 0u;
};

} // namespace tow3::features::character_creation
