#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow3_memory_partitions.hpp"
#include "kernel/tow3_scheduler.hpp"

#include <cstdint>

// Title-screen feature for Tales of the World: Radiant Mythology 3.
//
// The class owns the small amount of title-related state the other features
// exchange today (archive buffer bookkeeping, mount-thread UID and sound-thread
// handoff). Title-specific transition models and probes will be added here once
// their guest addresses are verified for the tow-3 executable; keeping the
// state behind this interface means no HLE handler has to grow for them.
namespace tow3::features::title_screen {

class TitleScreenFeature {
public:
    TitleScreenFeature(Scheduler &scheduler, MemoryPartitions &partitions);
    TitleScreenFeature(const TitleScreenFeature &) = delete;
    TitleScreenFeature &operator=(const TitleScreenFeature &) = delete;

    // Registers any title-specific HLE entries. Must be called once from
    // register_hle before Runtime::run.
    void register_hle(psprecomp::Runtime &runtime);

    // Called when the movie's sound thread is deleted. Returns true when a
    // title mount thread was created and started.
    bool on_sound_thread_deleted(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx);

    // Raw title.arc image captured from a sector-addressed device read.
    void note_title_archive_loaded(std::uint32_t buffer, std::uint32_t bytes);
    std::uint32_t title_archive_buffer() const { return title_archive_buffer_; }
    std::uint32_t title_archive_bytes() const { return title_archive_bytes_; }

    // UID of the title mount thread (-1 when it has not been created).
    std::int32_t mount_thread_uid() const { return mount_thread_uid_; }
    void set_mount_thread_uid(std::int32_t uid) { mount_thread_uid_ = uid; }

private:
    Scheduler &scheduler_;
    MemoryPartitions &partitions_;
    std::uint32_t title_archive_buffer_ = 0u;
    std::uint32_t title_archive_bytes_ = 0u;
    std::int32_t mount_thread_uid_ = -1;
};

} // namespace tow3::features::title_screen
