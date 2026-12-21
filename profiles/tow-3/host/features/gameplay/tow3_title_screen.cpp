#include "tow3_title_screen.hpp"

namespace tow3::features::title_screen {

TitleScreenFeature::TitleScreenFeature(Scheduler &scheduler,
                                       MemoryPartitions &partitions)
    : scheduler_(scheduler), partitions_(partitions) {}

void TitleScreenFeature::register_hle(psprecomp::Runtime &) {
    // Tow-3 title transition models are added here after their verified guest
    // addresses are recorded in tow3_game_config.hpp.
}

bool TitleScreenFeature::on_sound_thread_deleted(psprecomp::Runtime &,
                                                 psprecomp::AllegrexContext &) {
    return false;
}

void TitleScreenFeature::note_title_archive_loaded(std::uint32_t buffer,
                                                   std::uint32_t bytes) {
    title_archive_buffer_ = buffer;
    title_archive_bytes_ = bytes;
}

} // namespace tow3::features::title_screen
