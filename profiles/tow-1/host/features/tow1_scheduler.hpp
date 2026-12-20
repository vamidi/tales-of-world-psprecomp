#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>
#include <iosfwd>
#include <string>
#include <unordered_map>
#include <vector>

// Thread scheduler feature for ToW1.
//
// What this module owns
// ---------------------
// The cooperative PSP thread scheduler:
//   * thread records (name, entry, priority, stack range, kernel context,
//     saved CPU context, delay deadline/sequence, exit status);
//   * the ready queue ordered by PSP priority (lower number first) then FIFO
//     sequence, and delayed-thread promotion;
//   * thread lifecycle HLE imports (create/start/delete/exit/delay/sleep/wake/
//     wait-thread-end/attribute/priority/get-id) and UtilsForUser clock
//     queries;
//   * the optional execution-driven starvation preemption tick that models the
//     SleepSema vblank signal (opt out with PSPRECOMP_TOW1_NO_VBLANK_SEMA=1).
//
// Kernel objects (semaphores, mutexes, event flags, mailboxes, callbacks,
// partitions, fixed pools, volatile memory) live in KernelObjectsFeature and
// reach the scheduler through the explicit Callbacks below.
//
// Guest stack / kernel-context conventions
// ----------------------------------------
//   * User RAM top is 0x0A000000. Upward partition arena starts at the image
//     end; downward thread stacks must stay above partition_next_address().
//   * module_start owns 64 KiB at the top of user RAM; its kernel context is
//     stack_top-0x100.
//   * create_thread zeroes the stack and stores:
//       stack_bottom + 0            thread uid
//       kernel_context + 0xC0       thread uid
//       kernel_context + 0xC8       stack_bottom
//       kernel_context + 0xF8/0xFC  0xFFFFFFFF sentinels
//   * start_thread copies the argument block below the kernel context, sets
//     $k0 (gpr[26]) = kernel_context, propagates the module-info pointer from
//     caller [k0+4] into [new_kc+4] (newlib _getreent), preserves $gp, and
//     enters thread.entry with $ra = 0 (thread-return trampoline at address 0).
//   * The movie->title module queue pump at guest PC 0x08B17FD8 can be parked
//     in a short 1 ms delay after video EOF instead of sleeping indefinitely.
//
// Environment knobs
// -----------------
//   PSPRECOMP_THREAD_DIAG=1
//       Log thread switches, create/start, kernel object create calls.
//   PSPRECOMP_TOW1_EXIT_DIAG=1
//       Log non-current thread deletions from sceKernelDeleteThread.
//   PSPRECOMP_TOW1_NO_VBLANK_SEMA=1
//       Disable the execution-driven SleepSema vblank signal model.
//   PSPRECOMP_TOW1_TIMESLICE=N
//       Re-enable starvation preemption at N dispatches (default 0 =
//       cooperative; the startup/title module queue requires cooperative
//       scheduling by default).
namespace tow1::features::scheduler {

class SchedulerFeature {
public:
    // Host services the scheduler needs from the rest of the HLE core.
    struct Callbacks {
        // Current partition arena next free address (thread stacks must not
        // descend below it). Wired to KernelObjectsFeature::next_partition_address.
        std::uint32_t (*partition_next_address)() = nullptr;
        // True once the intro movie video stream reached EOF (sleep_thread
        // pump special case).
        bool (*movie_video_eof)() = nullptr;
        // True once the host movie player object exists (ModuleDispatcher
        // wakeup handoff check).
        bool (*movie_player_present)() = nullptr;
        // Signals the guest's "SleepSema" semaphore once per modeled vblank in
        // starvation_preempt. Wired to KernelObjectsFeature.
        void (*signal_sleep_semaphore_for_vblank)() = nullptr;
    };

    SchedulerFeature() = default;
    SchedulerFeature(const SchedulerFeature &) = delete;
    SchedulerFeature &operator=(const SchedulerFeature &) = delete;

    // Stores callbacks; call before initialize()/register_hle().
    void set_callbacks(const Callbacks &callbacks);

    // Resets the scheduler to the boot state, creates the module_start thread
    // (uid 0, priority 32, 64 KiB stack) and registers the thread-return
    // trampoline at address 0. Must be called once before runtime.run().
    void initialize(psprecomp::Runtime &runtime);

    // Registers all scheduler-owned HLE imports (ThreadMan thread lifecycle,
    // UtilsForUser clock queries, Kernel_Library interrupt no-ops) and arms
    // the optional starvation hook at the end of register_hle. Must be called
    // once before runtime.run().
    void register_hle(psprecomp::Runtime &runtime);

    // Virtual guest clock in microseconds. reschedule_next_vblank() aligns the
    // next modeled vblank edge to 16683 us from the current clock (the display
    // vcount model calls it after advancing time a full frame).
    [[nodiscard]] std::uint64_t now_us() const;
    void set_now_us(std::uint64_t value);
    void add_now_us(std::uint64_t delta);
    void reschedule_next_vblank();

    // UID of the currently executing guest thread (0 = module_start).
    [[nodiscard]] std::int32_t current_uid() const;
    // Name of a thread uid, or "?" when the uid is not live.
    [[nodiscard]] std::string thread_name(std::int32_t uid) const;
    // Name of the current thread.
    [[nodiscard]] std::string current_thread_name() const;
    // True when the current uid still has a ThreadRecord.
    [[nodiscard]] bool current_thread_exists() const;
    // Current thread stack bump pointer (stacks grow downward from here).
    [[nodiscard]] std::uint32_t next_stack_top() const;

    // --- Scheduler services used by KernelObjectsFeature callbacks ---
    // Marks uid Ready with `context` and appends to the ready queue (FIFO
    // position preserved if already queued).
    void enqueue_thread(std::int32_t uid,
                        const psprecomp::AllegrexContext &context);
    // Suspends the current thread in Waiting state with `suspended` context,
    // then switches to the next ready thread. Calls runtime.stop(deadlock_message)
    // when no thread can run.
    void suspend_current_thread(psprecomp::Runtime &runtime,
                                psprecomp::AllegrexContext &ctx,
                                const psprecomp::AllegrexContext &suspended,
                                const char *reason,
                                const char *deadlock_message);
    // Delays the current thread for `microseconds` of virtual time (or
    // advances time immediately when it is the only runnable thread).
    void delay_current_thread(psprecomp::Runtime &runtime,
                              psprecomp::AllegrexContext &ctx,
                              std::uint32_t microseconds);

    // Prints the thread-state section of the shutdown report.
    void report_state(std::ostream &out) const;

    // Marks the sleeping thread named `name` ready (v0=0) and returns true if
    // one was found. Used by the display vblank CB path to wake the module
    // queue pump ("ModuleDispatcher") after the movie ends.
    bool wake_thread_by_name(const char *name);

private:
    // PSP thread lifecycle as modeled by the scheduler.
    enum class ThreadState {
        Created,
        Ready,
        Running,
        Delayed,
        Waiting,
        Sleeping,
        Completed,
    };

    // One guest PSP thread. `context` is the saved CPU state at its next
    // instruction (or the HLE return context while blocked/waiting).
    struct ThreadRecord {
        std::string name;                // thread name passed to CreateThread
        std::uint32_t entry{};           // thread entry address
        std::uint32_t priority{};        // PSP priority: lower number runs first
        std::uint32_t stack_size{};      // requested stack bytes (rounded to 256)
        std::uint32_t attributes{};      // THREAD_ATTR_* flags
        std::uint32_t stack_top{};       // highest stack address (exclusive)
        std::uint32_t stack_bottom{};    // lowest stack address
        std::uint32_t kernel_context{};  // per-thread kernel context (stack_top-0x100)
        ThreadState state{ThreadState::Created};
        std::uint32_t exit_status{};     // value passed to ExitThread/DeleteThread
        psprecomp::AllegrexContext context{};
        std::uint64_t delay_until_us{};  // wake-up time for Delayed threads
        std::uint64_t delay_sequence{};  // FIFO tie-breaker among equal deadlines
    };

    // A runnable thread in the ready queue.
    struct ReadyEntry {
        std::int32_t uid{};
        std::uint64_t sequence{};
    };

    // A thread blocked in sceKernelWaitThreadEnd on another thread's uid.
    struct ThreadWaiter {
        std::int32_t uid{};
        std::uint32_t status_pointer{};
        psprecomp::AllegrexContext context{};
    };

    // --- Internal scheduler implementation ---
    [[nodiscard]] std::uint32_t priority_of(std::int32_t uid) const;
    void promote_expired_delays();
    [[nodiscard]] std::vector<ReadyEntry>::iterator best_ready_thread();
    bool activate_next_thread(psprecomp::AllegrexContext &ctx,
                              const char *reason);
    void complete_current_thread(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx);
    void delete_thread(psprecomp::Runtime &runtime,
                       psprecomp::AllegrexContext &ctx);
    void thread_return_trampoline(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx);
    void starvation_preempt(psprecomp::Runtime &runtime,
                            psprecomp::AllegrexContext &ctx);
    [[nodiscard]] std::uint64_t timeslice_interval() const;
    bool allocate_thread_stack(psprecomp::Runtime &runtime, std::uint32_t size,
                               std::uint32_t &top, std::uint32_t &bottom);
    void create_thread(psprecomp::Runtime &runtime,
                       psprecomp::AllegrexContext &ctx);
    void start_thread(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx);
    void wait_thread_end(psprecomp::Runtime &runtime,
                         psprecomp::AllegrexContext &ctx);
    void sleep_thread(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx);
    void wakeup_thread(psprecomp::Runtime &runtime,
                       psprecomp::AllegrexContext &ctx);
    [[nodiscard]] bool thread_diag() const;
    [[nodiscard]] const char *thread_state_name(ThreadState state) const;

    // Static adapters for runtime function pointers that need `this`.
    static SchedulerFeature *s_active_;
    static void thread_return_trampoline_entry(psprecomp::Runtime &runtime,
                                               psprecomp::AllegrexContext &ctx);
    static void starvation_preempt_entry(psprecomp::Runtime &runtime,
                                         psprecomp::AllegrexContext &ctx);

    Callbacks callbacks_{};

    // Scheduler state:
    std::unordered_map<std::int32_t, ThreadRecord> threads_; // uid -> thread
    std::vector<ReadyEntry> ready_;                          // runnable queue
    // uid -> threads waiting for that uid to end
    std::unordered_map<std::int32_t, std::vector<ThreadWaiter>> end_waiters_;
    std::int32_t current_uid_{0};    // currently executing thread uid
    std::int32_t next_uid_{1};       // next thread uid to hand out
    std::uint32_t next_stack_top_{0}; // downward stack bump pointer
    std::uint64_t now_us_{0};        // virtual guest time in microseconds
    std::uint64_t next_sequence_{1}; // FIFO tie-breaker for ready/delay
    std::uint64_t next_vblank_us_{16683u}; // next modeled 59.94 Hz vblank edge
};

} // namespace tow1::features::scheduler
