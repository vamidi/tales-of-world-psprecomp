#pragma once

#include "psprecomp/runtime.hpp"
#include "kernel/tow3_memory_partitions.hpp"
#include "kernel/tow3_scheduler.hpp"
#include "kernel/tow3_kernel_objects.hpp"

#include <cstdint>
#include <functional>
#include <string>

// Kernel core for Tales of the World: Radiant Mythology 3.
//
// Aggregates the three kernel subsystem classes (MemoryPartitions, Scheduler
// and KernelObjects) into one owned object and registers their guest HLE
// contracts:
//
//   * SysMemUserForUser partition/memory-block allocation and Kernel_Library
//     interrupt stubs;
//   * ThreadManForUser clocks, sleep/wakeup, thread lifecycle, priorities,
//     attributes, mailboxes, event flags, mutexes, semaphores and callbacks;
//   * the starvation/vblank preemption hook and the SleepThreadCB title-mount
//     model.
//
// Game-flow handoffs are explicit callbacks so the kernel core stays free of
// feature-module dependencies: thread deletion notifies IntroMovieFeature and
// the title/field handoff; event-flag diagnostics query IntroMovieFeature's
// video-EOF flag; SleepThreadCB and semaphore diagnostics query the title
// mount thread UID.
//
// Environment knobs
// -----------------
//   PSPRECOMP_THREAD_DIAG=1              log partition allocations/thread diag
//   PSPRECOMP_PARTITION_DIAG=1           log partition allocations
//   PSPRECOMP_TOW3_TIMESLICE=<us>        scheduler preemption interval
//   PSPRECOMP_TOW3_NO_CLOCK_HOOK=1       disable execution-driven guest time
//   PSPRECOMP_TOW3_MOUNT_SPIN=1          spin the title mount thread in SleepCB
//   PSPRECOMP_TOW3_SLEEP_CB_NOW=1        SleepThreadCB delays 1000 us
//   PSPRECOMP_TOW3_SLEEP_CB_INFINITE=1   keep true SleepThreadCB sleep
namespace tow3 {

class KernelCore {
public:
    struct Callbacks {
        // Returns IntroMovieFeature's video-EOF flag for event-flag traces.
        std::function<bool()> movie_video_eof;
        // Forwards a deleted thread name to IntroMovieFeature.
        std::function<void(psprecomp::Runtime &, psprecomp::AllegrexContext &,
                           const std::string &)>
            note_thread_deleted;
        // Title soundThread handoff; returns true when the mount thread starts.
        std::function<bool(psprecomp::Runtime &, psprecomp::AllegrexContext &)>
            on_sound_thread_deleted;
        // Arms the field container-drive diagnostic after the title mount.
        std::function<void()> on_title_mount_started;
        // Title mount thread UID (-1 when not created).
        std::function<std::int32_t()> title_mount_thread_uid;
        // Return address of the module-pump SleepThreadCB caller that yields
        // for one vblank. 0 disables the model until the address is verified.
        std::uint32_t pump_schedule_ra = 0u;
    };

    KernelCore();
    KernelCore(const KernelCore &) = delete;
    KernelCore &operator=(const KernelCore &) = delete;

    MemoryPartitions &partitions() { return partitions_; }
    const MemoryPartitions &partitions() const { return partitions_; }
    Scheduler &scheduler() { return scheduler_; }
    const Scheduler &scheduler() const { return scheduler_; }
    KernelObjects &objects() { return objects_; }
    const KernelObjects &objects() const { return objects_; }

    // Resets the scheduler and kernel-object tables once register_hle has
    // finished loading the secondary module.
    void initialize_runtime(psprecomp::Runtime &runtime);

    // Installs SysMemUserForUser, Kernel_Library and ThreadManForUser HLE
    // contracts.
    void register_hle(psprecomp::Runtime &runtime, const Callbacks &callbacks);

    // Installs the starvation preemption hook (when a timeslice is configured)
    // and returns the configured interval in microseconds.
    std::uint64_t install_starvation_hook();

private:
    bool thread_diag() const { return thread_diag_; }
    bool partition_diag() const { return partition_diag_; }
    bool movie_video_eof() const;
    std::int32_t title_mount_thread_uid() const;

    void register_memory_hle(psprecomp::Runtime &runtime);
    void register_thread_hle(psprecomp::Runtime &runtime);
    void register_sync_hle(psprecomp::Runtime &runtime);

    void starvation_preempt(psprecomp::Runtime &runtime,
                            psprecomp::AllegrexContext &ctx);
    static void starvation_preempt_entry(psprecomp::Runtime &runtime,
                                         psprecomp::AllegrexContext &ctx);
    void delete_thread(psprecomp::Runtime &runtime,
                       psprecomp::AllegrexContext &ctx);

    MemoryPartitions partitions_;
    Scheduler scheduler_{partitions_};
    KernelObjects objects_{scheduler_};
    Callbacks callbacks_{};

    bool thread_diag_ = false;
    bool partition_diag_ = false;
    bool clock_hook_enabled_ = true;
    std::uint64_t preempt_interval_ = 0u;

    static KernelCore *s_active_;
};

} // namespace tow3
