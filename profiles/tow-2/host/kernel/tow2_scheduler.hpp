#pragma once

#include "psprecomp/runtime.hpp"
#include "tow2_memory_partitions.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

// Cooperative PSP thread scheduler for the tow-2 profile.
//
// The class owns all runnable/blocked thread state, the ready queue, delay
// deadlines, thread-end waiters and the virtual microsecond clock. It performs
// the PSP ThreadManForUser operations that manage threads directly; kernel
// object waits (semaphores, event flags, mutexes, mailboxes) live in
// KernelObjects and use the small wait/preempt helpers here.
//
// Thread stacks grow downward from the top of PSP user RAM, while
// MemoryPartitions grows upward; the scheduler checks the partition arena's
// current bump pointer before carving a stack so the two never overlap.
namespace tow2 {

class Scheduler {
public:
    // PSP thread lifecycle as modeled by the scheduler:
    //   Created  - CreateThread done, not started (dormant)
    //   Ready    - runnable in the ready queue
    //   Running  - currently dispatched thread
    //   Delayed  - waiting for time >= delay_until_us
    //   Waiting  - blocked on a kernel object or WaitThreadEnd
    //   Sleeping - SleepThread (woken by WakeupThread)
    //   Completed- exited; kept until waiters are served/deleted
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
        bool interrupts_suspended{};     // sceKernelCpuSuspendIntr critical section
        std::uint32_t exit_status{};     // value passed to ExitThread/DeleteThread
        psprecomp::AllegrexContext context{};
        std::uint64_t delay_until_us{};  // wake-up time for Delayed threads
        std::uint64_t delay_sequence{};  // FIFO tie-breaker among equal deadlines
    };

    // A runnable thread in the ready queue. `sequence` preserves round-robin
    // order among equal priorities.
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

    using ThreadMap = std::unordered_map<std::int32_t, ThreadRecord>;

    explicit Scheduler(MemoryPartitions &partitions);
    Scheduler(const Scheduler &) = delete;
    Scheduler &operator=(const Scheduler &) = delete;

    // Reset all scheduler state and register the module_start thread (uid 0)
    // plus the address-0 thread-return trampoline.
    void initialize(psprecomp::Runtime &runtime);

    // Virtual guest clock (microseconds) and scheduling accessors.
    std::uint64_t now_us() const { return now_us_; }
    void set_now_us(std::uint64_t now_us) { now_us_ = now_us; }
    void advance_time(std::uint64_t delta_us) { now_us_ += delta_us; }
    std::int32_t current_uid() const { return current_uid_; }
    std::uint32_t next_stack_top() const { return next_stack_top_; }
    const ThreadMap &threads() const { return threads_; }
    ThreadRecord *find_thread(std::int32_t uid);
    const ThreadRecord *find_thread(std::int32_t uid) const;
    const std::vector<ReadyEntry> &ready() const { return ready_; }
    std::uint32_t priority_of(std::int32_t uid) const;
    bool has_ready() const { return !ready_.empty(); }

    // Put a thread back on the runnable queue with a saved context,
    // preserving its FIFO slot if it is already queued.
    void enqueue_thread(std::int32_t uid, const psprecomp::AllegrexContext &context);

    // Pick the highest-priority (numerically lowest) ready thread, advance
    // virtual time to the next delayed deadline when needed, and switch the
    // active context. Returns false when no thread can run.
    bool activate_next_thread(psprecomp::AllegrexContext &ctx, const char *reason);

    // Mark the current thread completed, wake WaitThreadEnd waiters, and
    // switch to the next runnable thread (stopping the runtime if none).
    void complete_current_thread(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx);

    // Suspend the calling thread into Waiting state with a HLE-return context
    // (v0=0, pc=ra). Returns false and sets v0=UNKNOWN_THID when there is no
    // current thread.
    bool begin_wait_current(psprecomp::AllegrexContext &ctx,
                            psprecomp::AllegrexContext &suspended);

    // Remove a thread from the scheduler: drop it from the ready queue, wake
    // anyone waiting for its exit, and erase the thread record. Returns false
    // when the uid does not exist.
    bool remove_thread(psprecomp::Runtime &runtime, std::int32_t uid);

    // Timeslice preemption hook: put the running thread back on the ready
    // queue and switch to the next runnable one.
    void preempt_current(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

    // CPU interrupt masking behind sceKernelCpuSuspendIntr / ResumeIntr.
    // Suspend returns the previous state token (0 = interrupts enabled,
    // 1 = already suspended) and masks interrupts on the running thread;
    // resume restores the saved token. The timeslice hook must not switch
    // threads while the running thread has interrupts masked.
    std::uint32_t suspend_interrupts();
    void resume_interrupts(std::uint32_t state);
    bool interrupts_suspended() const;

    // ThreadManForUser HLE operations (thin wrappers around ctx.gpr[]).
    void hle_create_thread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_start_thread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void hle_delay_current_thread(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx,
                                  std::uint32_t microseconds);
    void hle_wait_thread_end(psprecomp::Runtime &runtime,
                             psprecomp::AllegrexContext &ctx);
    void hle_sleep_thread(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx);
    void hle_wakeup_thread(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx);

    // Direct helpers for features that spawn preset threads or hold user_main
    // during a title mount probe.
    std::int32_t create_guest_thread(psprecomp::Runtime &runtime,
                                     std::uint32_t entry,
                                     std::uint32_t priority,
                                     std::uint32_t stack_size);
    void start_guest_thread(psprecomp::Runtime &runtime, std::int32_t uid);
    void hold_user_main_for_mount();

    // PSPRECOMP_TOW2_TIMESLICE (microseconds; default 20000, 0 disables).
    static std::uint64_t timeslice_interval();

    // Human-readable name for a ThreadState (diagnostics).
    static const char *thread_state_name(ThreadState state);

private:
    bool allocate_thread_stack(psprecomp::Runtime &runtime, std::uint32_t size,
                               std::uint32_t &top, std::uint32_t &bottom);
    void promote_expired_delays();
    std::vector<ReadyEntry>::iterator best_ready_thread();
    static void thread_return_trampoline(psprecomp::Runtime &runtime,
                                         psprecomp::AllegrexContext &ctx);

    MemoryPartitions &partitions_;
    ThreadMap threads_;
    std::vector<ReadyEntry> ready_;
    std::unordered_map<std::int32_t, std::vector<ThreadWaiter>> end_waiters_;
    std::int32_t current_uid_{0};
    std::int32_t next_uid_{1};
    std::uint32_t next_stack_top_{};
    std::uint64_t now_us_{0};
    std::uint64_t next_sequence_{1};
    static Scheduler *s_active_;
};

} // namespace tow2
