#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>
#include <deque>
#include <iosfwd>
#include <string>
#include <unordered_map>
#include <vector>

// Kernel object tables for ToW1.
//
// What this module owns
// ---------------------
// All host-side PSP kernel objects and their ThreadMan/SysMem/sceSuspend HLE
// imports, independent of the thread scheduler:
//   * memory partitions (sceKernelAllocPartitionMemory / GetBlockHeadAddr /
//     FreePartitionMemory / MaxFreeMemSize) growing upward from the loaded
//     image end;
//   * fixed-size pools (FPL create/allocate/try/free/delete) carved from the
//     same upward arena;
//   * counting semaphores (create/wait/signal/poll/delete and WaitSemaCB),
//     including the special "SleepSema" uid driven by the vblank signal;
//   * recursive mutexes (create/lock/unlock/delete);
//   * event flags (create/set/clear/wait/refer-status/delete) with AND/OR
//     wait modes and optional clear-on-wake;
//   * message mailboxes (create/send/receive/poll/delete) with zero-timeout
//     fast paths;
//   * kernel callbacks (create/delete/count/check no-op);
//   * SysMemUserForUser identity/printf/partition imports;
//   * the 4 MiB volatile memory region (base 0x08400000, size 0x00400000)
//     handed out once by sceKernelVolatileMemLock and zeroed.
//
// Dependency seam
// ---------------
// Waiting/blocking operations never touch scheduler internals directly. They
// build a waiter record and call Callbacks::current_uid/current_thread_exists,
// enqueue_thread, suspend_current_thread and read next_stack_top() for arena
// bounds; SchedulerFeature supplies those callbacks. The SleepSema vblank
// signal arrives through signal_sleep_semaphore_for_vblank(), called by the
// scheduler starvation tick or display vcount model.
//
// Environment knobs
// -----------------
//   PSPRECOMP_THREAD_DIAG=1
//       Log created semaphores/mutexes/mailboxes/callbacks.
//   PSPRECOMP_PARTITION_DIAG=1
//       Log every partition allocation with address/size/next/stack top.
//   PSPRECOMP_TOW1_OWNED_MUTEX=1
//       Restore strict PSP ownership semantics for mutex creation with a
//       non-zero initial count (default treats initCount as an available
//       count so ToW1's MemoryMutex does not deadlock ModuleDispatcher).
//   PSPRECOMP_TOW1_HEAP_DIAG=1
//       Callback invokes the HLE heap dump on partition allocations.
namespace tow1::features::kernel_objects {

class KernelObjectsFeature {
public:
    // Host services kernel objects need from the scheduler/core.
    struct Callbacks {
        // UID of the currently executing thread.
        std::int32_t (*current_uid)() = nullptr;
        // True when the current thread still has a scheduler record.
        bool (*current_thread_exists)() = nullptr;
        // Marks a waiting thread Ready with its resumed context.
        void (*enqueue_thread)(std::int32_t uid,
                               const psprecomp::AllegrexContext &context) = nullptr;
        // Suspends the current thread in Waiting state and switches to the
        // next ready thread; `deadlock_message` is passed to runtime.stop()
        // when no thread can run.
        void (*suspend_current_thread)(psprecomp::Runtime &runtime,
                                       psprecomp::AllegrexContext &ctx,
                                       const psprecomp::AllegrexContext &suspended,
                                       const char *reason,
                                       const char *deadlock_message) = nullptr;
        // Current scheduler downward stack bump pointer (arena upper bound).
        std::uint32_t (*next_stack_top)() = nullptr;
        // Optional heap diagnostic callback invoked on partition allocation
        // with the aligned allocation size.
        void (*on_partition_alloc)(psprecomp::Runtime &runtime,
                                   std::uint32_t size) = nullptr;
    };

    KernelObjectsFeature() = default;
    KernelObjectsFeature(const KernelObjectsFeature &) = delete;
    KernelObjectsFeature &operator=(const KernelObjectsFeature &) = delete;

    // Stores callbacks; call before initialize()/register_hle().
    void set_callbacks(const Callbacks &callbacks);

    // Resets all kernel object tables and seeds the partition arena from the
    // 256-byte-aligned end of the loaded ELF image.
    void initialize(std::uint32_t user_arena_start);

    // Registers all kernel-object HLE imports. Must be called once before
    // runtime.run().
    void register_hle(psprecomp::Runtime &runtime);

    // Marks the arena next-free address (used by the scheduler stack allocator
    // to keep downward stacks above the upward partition arena).
    [[nodiscard]] std::uint32_t next_partition_address() const;

    // Signals the guest "SleepSema" (pops one waiter and marks it ready with
    // v0=0). Called by the scheduler's vblank tick and display vcount model.
    void signal_sleep_semaphore_for_vblank();

    // Prints the semaphore/mutex/mailbox sections of the shutdown report.
    void report_state(std::ostream &out) const;

private:
    // One guest memory allocation from sceKernelAllocPartitionMemory.
    struct PartitionBlock {
        std::string name;        // allocation name passed to the import
        std::uint32_t address{}; // guest base address of the block
        std::uint32_t size{};    // aligned byte size
    };

    // Guest memory partition table (UIDs start at 0x100).
    struct PartitionTable {
        std::int32_t next_uid{0x100};
        std::uint32_t next_address{}; // next free upward arena address
        std::unordered_map<std::int32_t, PartitionBlock> blocks;
    };

    // Fixed-size pool created by sceKernelCreateFpl; blocks are carved from
    // the partition arena and `used` tracks which blocks are allocated.
    struct FixedPool {
        std::uint32_t block_size{};
        std::vector<std::uint32_t> blocks;
        std::vector<bool> used;
    };

    // A thread blocked in sceKernelWaitSema for `count` units.
    struct SemaphoreWaiter {
        std::int32_t uid{};
        std::int32_t count{};
        psprecomp::AllegrexContext context{};
    };

    // A PSP counting semaphore: current count, maximum and waiting threads.
    struct SemaphoreRecord {
        std::string name;
        std::int32_t value{};
        std::int32_t maximum{};
        std::vector<SemaphoreWaiter> waiters;
    };

    // Guest callback registered through sceKernelCreateCallback (a null
    // function is legal and behaves as a no-op checkpoint).
    struct CallbackRecord {
        std::string name;
        std::uint32_t function{};
        std::uint32_t argument{};
        std::int32_t owner_uid{};
    };

    // A thread blocked in sceKernelLockMutex.
    struct MutexWaiter {
        std::int32_t uid{};
        std::int32_t count{};
        psprecomp::AllegrexContext context{};
    };

    // A recursive PSP mutex: owner uid (-1 when free), recursion depth, waiters.
    struct MutexRecord {
        std::string name;
        std::int32_t owner{-1};
        std::int32_t count{};
        std::vector<MutexWaiter> waiters;
    };

    // A thread blocked waiting on an event flag pattern. `mode` carries the
    // PSP wait flags: bit0 AND (else OR), bit2 CLEAR (clear matched bits).
    struct EventFlagWaiter {
        std::int32_t uid{};
        std::uint32_t bits{};
        std::uint32_t mode{};
        std::uint32_t output_pointer{};
        psprecomp::AllegrexContext context{};
    };

    // A named PSP event flag with its current 32-bit pattern.
    struct EventFlagRecord {
        std::string name;
        std::uint32_t pattern{};
        std::vector<EventFlagWaiter> waiters;
    };

    // A thread blocked in sceKernelReceiveMbx.
    struct MbxWaiter {
        std::int32_t uid{};
        std::uint32_t output_pointer{};
        psprecomp::AllegrexContext context{};
    };

    // A PSP message mailbox: FIFO of 32-bit message values.
    struct MbxRecord {
        std::string name;
        std::deque<std::uint32_t> messages;
        std::vector<MbxWaiter> waiters;
    };

    [[nodiscard]] static bool thread_diag();

    // Event flag helpers.
    [[nodiscard]] static bool event_flag_satisfied(
        std::uint32_t pattern, const EventFlagWaiter &waiter);
    void wake_event_flag_waiters(psprecomp::Runtime &runtime,
                                 EventFlagRecord &flag);
    void create_event_flag(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx);
    void set_event_flag(psprecomp::Runtime &runtime,
                        psprecomp::AllegrexContext &ctx);
    void clear_event_flag(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx);
    void wait_event_flag(psprecomp::Runtime &runtime,
                         psprecomp::AllegrexContext &ctx);
    void refer_event_flag_status(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx);
    void delete_event_flag(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx);

    // Mailbox helpers.
    void create_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void send_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void receive_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void poll_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void delete_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

    // Mutex helpers.
    void create_mutex(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void lock_mutex(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void unlock_mutex(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void delete_mutex(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

    // Callback helpers.
    void create_callback(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void delete_callback(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

    // Semaphore helpers.
    void create_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void wait_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void signal_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void poll_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);
    void delete_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx);

    Callbacks callbacks_{};

    PartitionTable partitions_;
    std::unordered_map<std::int32_t, FixedPool> fixed_pools_;
    std::int32_t next_fixed_pool_ = 0x2000;

    std::unordered_map<std::int32_t, SemaphoreRecord> semaphores_;
    std::int32_t next_semaphore_uid_ = 0x200;
    // UID of the semaphore named "SleepSema" (or -1); vblank model signals it.
    std::int32_t sleep_semaphore_uid_ = -1;

    std::unordered_map<std::int32_t, CallbackRecord> callbacks_table_;
    std::int32_t next_callback_uid_ = 0x300;

    std::unordered_map<std::int32_t, MutexRecord> mutexes_;
    std::int32_t next_mutex_uid_ = 0x400;

    std::unordered_map<std::int32_t, EventFlagRecord> event_flags_;
    std::int32_t next_event_flag_uid_ = 0x500;

    std::unordered_map<std::int32_t, MbxRecord> mbxs_;
    std::int32_t next_mbx_uid_ = 0x600;

    // sceKernelVolatileMemLock state: the 4 MiB region at 0x08400000 is
    // handed to the guest once and zeroed.
    bool volatile_memory_locked_ = false;
};

} // namespace tow1::features::kernel_objects
