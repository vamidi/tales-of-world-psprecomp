#pragma once

#include "psprecomp/runtime.hpp"
#include "tow2_scheduler.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

// PSP kernel synchronization objects for the tow-2 profile.
//
// Owns semaphores, mutexes, event flags, mailboxes and callbacks, their UID
// allocation, the SleepSema/vblank wakeup model and the semaphore diagnostic
// trace ring. Every blocking operation saves the calling thread through the
// Scheduler passed in at construction and wakes highest-priority waiters via
// Scheduler::enqueue_thread.
//
// Game-specific diagnostics that only affect stderr (movie EOF checks in event
// flag traces, title mount ordering in semaphore traces) are passed explicitly
// as parameters by the HLE core, keeping this class free of feature-module
// coupling.
namespace tow2 {

class KernelObjects {
public:
    explicit KernelObjects(Scheduler &scheduler);
    KernelObjects(const KernelObjects &) = delete;
    KernelObjects &operator=(const KernelObjects &) = delete;

    // Reset all object tables, UID counters, the SleepSema UID and the vblank
    // deadline. Called once from register_hle before the runtime starts.
    void reset();

    // Named event flag helpers used by game models (e.g. cOnMediaStream reset
    // at video EOF). Return true when a matching flag existed.
    bool signal_named_event_flag(psprecomp::Runtime &runtime,
                                 const std::string &name, std::uint32_t bits);
    bool reset_named_event_flag(psprecomp::Runtime &runtime,
                                const std::string &name, std::uint32_t pattern);

    // Event flag HLE operations. `movie_video_eof` feeds sound diagnostics only.
    void hle_create_event_flag(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_set_event_flag(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
                            bool movie_video_eof);
    void hle_clear_event_flag(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
                              bool movie_video_eof);
    void hle_wait_event_flag(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
                             bool movie_video_eof);
    void hle_poll_event_flag(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
                             bool movie_video_eof);
    void hle_refer_event_flag_status(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_delete_event_flag(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

    // Mailbox HLE operations.
    void hle_create_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_send_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_receive_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_poll_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_delete_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

    // Mutex HLE operations.
    void hle_create_mutex(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_lock_mutex(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_unlock_mutex(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_delete_mutex(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

    // Callback HLE operations.
    void hle_create_callback(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_delete_callback(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

    // Semaphore HLE operations. `title_mount_thread_uid` is used only by the
    // PSPRECOMP_TOW2_HOLD_MAIN_SEMA diagnostic ordering.
    void hle_create_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_wait_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_signal_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
                              std::int32_t title_mount_thread_uid);
    void hle_poll_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_delete_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

    // Vblank model for the title's SleepSema: when the scheduler clock passes
    // the next 16683 us deadline, wake the highest-priority SleepSema waiter
    // (skipping user_main while the title mount is held, if requested).
    void handle_vblank_tick(Scheduler &scheduler, std::int32_t title_mount_thread_uid);

    // Diagnostic dump used by report_threads at shutdown.
    void report_state() const;

private:
    struct SemaphoreWaiter {
        std::int32_t uid{};
        std::int32_t count{};
        psprecomp::AllegrexContext context{};
    };

    struct SemaphoreRecord {
        std::string name;
        std::int32_t value{};
        std::int32_t maximum{};
        std::vector<SemaphoreWaiter> waiters;
    };

    struct CallbackRecord {
        std::string name;
        std::uint32_t function{};  // guest callback address
        std::uint32_t argument{};  // guest argument passed as a1
        std::int32_t owner_uid{};  // creating thread uid
    };

    struct MutexWaiter {
        std::int32_t uid{};
        std::int32_t count{};
        psprecomp::AllegrexContext context{};
    };

    struct MutexRecord {
        std::string name;
        std::int32_t owner{-1};
        std::int32_t count{};
        std::vector<MutexWaiter> waiters;
    };

    struct EventFlagWaiter {
        std::int32_t uid{};
        std::uint32_t bits{};
        std::uint32_t mode{};
        std::uint32_t output_pointer{};
        psprecomp::AllegrexContext context{};
    };

    struct EventFlagRecord {
        std::string name;
        std::uint32_t pattern{};
        std::vector<EventFlagWaiter> waiters;
    };

    struct MbxWaiter {
        std::int32_t uid{};
        std::uint32_t output_pointer{};
        psprecomp::AllegrexContext context{};
    };

    struct MbxRecord {
        std::string name;
        std::deque<std::uint32_t> messages;
        std::vector<MbxWaiter> waiters;
    };

    struct SemaEventRecord {
        bool wait{};
        std::int32_t sema{};
        std::int32_t thread{};
        std::int32_t count{};
        std::int32_t value{};
        std::size_t waiters{};
        std::uint32_t ra{};
    };

    bool event_flag_satisfied(std::uint32_t pattern,
                              const EventFlagWaiter &waiter) const;
    void wake_event_flag_waiters(psprecomp::Runtime &runtime, EventFlagRecord &flag);
    void evf_log(const char *op, std::uint32_t uid, const EventFlagRecord &flag,
                 std::uint32_t bits, std::uint32_t mode, bool movie_video_eof) const;
    void record_sema_event(bool wait, std::int32_t sema, std::int32_t count,
                           std::uint32_t ra);

    Scheduler &scheduler_;

    std::unordered_map<std::int32_t, SemaphoreRecord> semaphores_;
    std::int32_t next_semaphore_uid_ = 0x200;
    std::int32_t sleep_semaphore_uid_ = -1;
    std::uint64_t next_vblank_us_ = 16683u;

    std::unordered_map<std::int32_t, CallbackRecord> callbacks_;
    std::int32_t next_callback_uid_ = 0x300;

    std::unordered_map<std::int32_t, MutexRecord> mutexes_;
    std::int32_t next_mutex_uid_ = 0x400;

    std::unordered_map<std::int32_t, EventFlagRecord> event_flags_;
    std::int32_t next_event_flag_uid_ = 0x500;

    std::unordered_map<std::int32_t, MbxRecord> mbxs_;
    std::int32_t next_mbx_uid_ = 0x600;

    std::array<SemaEventRecord, 256> sema_events_{};
    std::size_t sema_event_count_ = 0u;
};

} // namespace tow2
