// Kernel core for ToW3: SysMem/ThreadMan HLE on top of MemoryPartitions,
// Scheduler and KernelObjects. See tow3_kernel.hpp for callbacks and env knobs.
#include "tow3_kernel.hpp"

#include "../tow3_env.hpp"

#include "psprecomp/common.hpp"

#include <cstdint>
#include <iostream>
#include <span>
#include <string>
#include <vector>

namespace tow3 {

KernelCore *KernelCore::s_active_ = nullptr;

KernelCore::KernelCore()
    : thread_diag_(tow3::env_present("PSPRECOMP_THREAD_DIAG")),
      partition_diag_(tow3::env_present("PSPRECOMP_PARTITION_DIAG")),
      clock_hook_enabled_(!tow3::env_present("PSPRECOMP_TOW3_NO_CLOCK_HOOK")) {
    s_active_ = this;
}

bool KernelCore::movie_video_eof() const {
    return callbacks_.movie_video_eof ? callbacks_.movie_video_eof() : false;
}

std::int32_t KernelCore::title_mount_thread_uid() const {
    return callbacks_.title_mount_thread_uid
               ? callbacks_.title_mount_thread_uid()
               : -1;
}

void KernelCore::initialize_runtime(psprecomp::Runtime &runtime) {
    scheduler_.initialize(runtime);
    objects_.reset();
}

void KernelCore::register_hle(psprecomp::Runtime &runtime,
                              const Callbacks &callbacks) {
    s_active_ = this;
    callbacks_ = callbacks;
    register_memory_hle(runtime);
    register_thread_hle(runtime);
    register_sync_hle(runtime);
}

void KernelCore::register_memory_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("SysMemUserForUser", 0x237DBD4Fu, // sceKernelAllocPartitionMemory
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t name_pointer = ctx.gpr[5];
            const std::uint32_t size = ctx.gpr[7];
            std::string name = "partition";
            if (name_pointer != 0u && rt.memory().contains(name_pointer, 1u)) {
                name = rt.memory().read_c_string(name_pointer, 128u);
            }
            const MemoryPartitions::Allocation alloc = partitions_.allocate(
                rt, size, scheduler_.next_stack_top(), name);
            if (alloc.error != 0u) {
                ctx.set_gpr(2, alloc.error); // NO_MEMORY
                return;
            }
            if (thread_diag() || partition_diag()) {
                std::cerr << "[tow3] partition alloc uid=" << alloc.uid << " name=\"" << name
                          << "\" addr=" << psprecomp::hex32(alloc.address)
                          << " size=" << psprecomp::hex32(alloc.size)
                          << " next=" << psprecomp::hex32(partitions_.next_address())
                          << " stack_top=" << psprecomp::hex32(scheduler_.next_stack_top())
                          << "\n";
            }
            ctx.set_gpr(2, static_cast<std::uint32_t>(alloc.uid));
        });
    runtime.register_hle("SysMemUserForUser", 0x9D9A5BA1u, // sceKernelGetBlockHeadAddr
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            const MemoryPartitions::Block *block = partitions_.find(uid);
            ctx.set_gpr(2, block != nullptr ? block->address : 0u);
        });
    runtime.register_hle("SysMemUserForUser", 0xB6D61D02u, // sceKernelFreePartitionMemory
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            ctx.set_gpr(2, partitions_.free_block(uid) ? 0u : 0x800200CBu);
        });
    runtime.register_hle("SysMemUserForUser", 0xA291F107u, // sceKernelMaxFreeMemSize
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, partitions_.max_free_size(scheduler_.next_stack_top()));
        });

    // Raw block allocator: Alloc returns a UID; GetMemoryBlockAddr writes the
    // guest address to the caller's pointer. The game uses this for its heap.
    runtime.register_hle("SysMemUserForUser", 0xFE707FDFu, // sceKernelAllocMemoryBlock
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t name_pointer = ctx.gpr[4];
            const std::uint32_t size = ctx.gpr[6];
            const std::uint32_t params = ctx.gpr[7];
            if (params != 0u && rt.memory().contains(params, 4u) &&
                rt.memory().load32(params) != 4u) {
                ctx.set_gpr(2, 0x800200D3u);
                return;
            }
            std::string name = "memblock";
            if (name_pointer != 0u && rt.memory().contains(name_pointer, 1u)) {
                name = rt.memory().read_c_string(name_pointer, 128u);
            }
            const MemoryPartitions::Allocation alloc = partitions_.allocate(
                rt, size, scheduler_.next_stack_top(), name);
            if (alloc.error != 0u) {
                ctx.set_gpr(2, alloc.error); // NO_MEMORY
                return;
            }
            if (thread_diag() || partition_diag()) {
                std::cerr << "[tow3] memblock alloc uid=" << alloc.uid << " name=\"" << name
                          << "\" addr=" << psprecomp::hex32(alloc.address)
                          << " size=" << psprecomp::hex32(alloc.size) << "\n";
            }
            ctx.set_gpr(2, static_cast<std::uint32_t>(alloc.uid));
        });
    runtime.register_hle("SysMemUserForUser", 0xDB83A952u, // sceKernelGetMemoryBlockAddr
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            const std::uint32_t out_pointer = ctx.gpr[5];
            const MemoryPartitions::Block *block = partitions_.find(uid);
            if (block == nullptr) {
                ctx.set_gpr(2, 0x800200D3u);
                return;
            }
            if (out_pointer != 0u && rt.memory().contains(out_pointer, 4u)) {
                rt.memory().store32(out_pointer, block->address);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("SysMemUserForUser", 0x50F61D8Au, // sceKernelFreeMemoryBlock
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            ctx.set_gpr(2, partitions_.free_block(uid) ? 0u : 0x800200D3u);
        });

    runtime.register_hle("Kernel_Library", 0x092968F4u, // sceKernelCpuSuspendIntr
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("Kernel_Library", 0x5F10D406u, // sceKernelCpuResumeIntr
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("Kernel_Library", 0x293B45B8u, // sceKernelGetThreadId
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(scheduler_.current_uid()));
        });
    runtime.register_hle("Kernel_Library", 0xA089ECA4u, // sceKernelMemset
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t destination = ctx.gpr[4];
            const std::uint8_t value = static_cast<std::uint8_t>(ctx.gpr[5]);
            const std::uint32_t size = ctx.gpr[6];
            if (size != 0u && rt.memory().contains(destination, size)) {
                for (std::uint32_t i = 0u; i < size; ++i)
                    rt.memory().store8(destination + i, value);
            }
            ctx.set_gpr(2, destination);
        });
    runtime.register_hle("Kernel_Library", 0x1839852Au, // sceKernelMemcpy
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t destination = ctx.gpr[4];
            const std::uint32_t source = ctx.gpr[5];
            const std::uint32_t size = ctx.gpr[6];
            if (size != 0u && rt.memory().contains(destination, size) &&
                rt.memory().contains(source, size)) {
                std::vector<std::uint8_t> bytes(size);
                rt.memory().copy_out(source, bytes);
                rt.memory().copy_in(destination, bytes);
            }
            ctx.set_gpr(2, destination);
        });
    // Lightweight mutexes are uncontended in the cooperative single-process
    // host; lock/unlock are always successful once created.
    runtime.register_hle("Kernel_Library", 0xBEA46419u, // sceKernelLockLwMutex
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("Kernel_Library", 0x15B6446Bu, // sceKernelUnlockLwMutex
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
}

void KernelCore::register_thread_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("ThreadManForUser", 0xE1619D7Cu, // sceKernelSysClock2USecWide
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint64_t clock =
                static_cast<std::uint64_t>(ctx.gpr[4]) |
                (static_cast<std::uint64_t>(ctx.gpr[5]) << 32u);
            const std::uint32_t usec_pointer = ctx.gpr[6];
            const std::uint32_t sec_pointer = ctx.gpr[7];
            if (usec_pointer != 0u && rt.memory().contains(usec_pointer, 4u)) {
                rt.memory().store32(usec_pointer,
                                    static_cast<std::uint32_t>(clock % 1000000u));
            }
            if (sec_pointer != 0u && rt.memory().contains(sec_pointer, 4u)) {
                rt.memory().store32(sec_pointer,
                                    static_cast<std::uint32_t>(clock / 1000000u));
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x110DEC9Au, // sceKernelUSec2SysClock
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, ctx.gpr[4]);
            ctx.set_gpr(3, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x369ED59Du, // sceKernelGetSystemTimeLow
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(scheduler_.now_us()));
        });
    runtime.register_hle("ThreadManForUser", 0x82BC5777u, // sceKernelGetSystemTimeWide
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(scheduler_.now_us()));
            ctx.set_gpr(3, static_cast<std::uint32_t>(scheduler_.now_us() >> 32u));
        });

    runtime.register_hle("ThreadManForUser", 0x9ACE131Eu, // sceKernelSleepThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { scheduler_.hle_sleep_thread(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xD59EAD2Fu, // sceKernelWakeupThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { scheduler_.hle_wakeup_thread(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x82826F70u, // sceKernelSleepThreadCB
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            // Spin only the title mount thread: it is created at the movie
            // handoff, so boot is unaffected. This keeps it runnable (priority
            // 17) and prevents the scheduler from resuming user_main (63)
            // before the mount and its asset dispatch have run.
            if (title_mount_thread_uid() >= 0 &&
                scheduler_.current_uid() == title_mount_thread_uid() &&
                tow3::env_present("PSPRECOMP_TOW3_MOUNT_SPIN")) {
                ctx.set_gpr(2, 0u);
                return;
            }
            if (tow3::env_present("PSPRECOMP_TOW3_SLEEP_CB_NOW")) {
                scheduler_.hle_delay_current_thread(rt, ctx, 1000u);
                return;
            }
            // The module pump signals SleepSema and then calls SleepThreadCB
            // expecting the frame interrupt to resume it. The pump's tow-3
            // return address is configured through Callbacks::pump_schedule_ra
            // once verified; other SleepThreadCB users keep true indefinite
            // sleep semantics.
            if (callbacks_.pump_schedule_ra != 0u &&
                ctx.gpr[31] == callbacks_.pump_schedule_ra &&
                !tow3::env_present("PSPRECOMP_TOW3_SLEEP_CB_INFINITE")) {
                scheduler_.hle_delay_current_thread(rt, ctx, 16683u);
                return;
            }
            scheduler_.hle_sleep_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x446D8DE6u, // sceKernelCreateThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { scheduler_.hle_create_thread(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xF475845Du, // sceKernelStartThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { scheduler_.hle_start_thread(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xAA73C935u, // sceKernelExitThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (Scheduler::ThreadRecord *current =
                    scheduler_.find_thread(scheduler_.current_uid());
                current != nullptr) {
                current->exit_status = ctx.gpr[4];
            }
            scheduler_.complete_current_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x809CE29Bu, // sceKernelExitDeleteThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (Scheduler::ThreadRecord *current =
                    scheduler_.find_thread(scheduler_.current_uid());
                current != nullptr) {
                current->exit_status = ctx.gpr[4];
            }
            scheduler_.complete_current_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x9FA03CD3u, // sceKernelDeleteThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            delete_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x293B45B8u, // sceKernelGetThreadId
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(scheduler_.current_uid()));
        });
    runtime.register_hle("ThreadManForUser", 0xCEADEB47u, // sceKernelDelayThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            scheduler_.hle_delay_current_thread(rt, ctx, ctx.gpr[4]);
        });
    runtime.register_hle("ThreadManForUser", 0x68DA9E36u, // sceKernelDelayThreadCB
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            scheduler_.hle_delay_current_thread(rt, ctx, ctx.gpr[4]);
        });
    runtime.register_hle("ThreadManForUser", 0x278C0DF5u, // sceKernelWaitThreadEnd
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { scheduler_.hle_wait_thread_end(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x840E8133u, // sceKernelWaitThreadEndCB
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { scheduler_.hle_wait_thread_end(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x71BC9871u, // sceKernelChangeThreadPriority
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
            if (uid == 0) uid = scheduler_.current_uid();
            Scheduler::ThreadRecord *thread = scheduler_.find_thread(uid);
            if (thread == nullptr) {
                ctx.set_gpr(2, 0x80020198u);
                return;
            }
            thread->priority = ctx.gpr[5];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x19CFF145u, // sceKernelCreateLwMutex
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t work = ctx.gpr[4];
            if (work != 0u && rt.memory().contains(work, 0x20u))
                rt.memory().zero(work, 0x20u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x60107536u, // sceKernelDeleteLwMutex
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x3B183E26u, // sceKernelGetThreadExitStatus
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
            const std::uint32_t status_pointer = ctx.gpr[5];
            const Scheduler::ThreadRecord *thread = scheduler_.find_thread(uid);
            if (thread == nullptr) {
                ctx.set_gpr(2, 0x80020198u);
                return;
            }
            if (status_pointer != 0u &&
                rt.memory().contains(status_pointer, 4u))
                rt.memory().store32(status_pointer, thread->exit_status);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x2C34E053u, // sceKernelReleaseWaitThread
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
            Scheduler::ThreadRecord *thread = scheduler_.find_thread(uid);
            if (thread == nullptr) {
                ctx.set_gpr(2, 0x80020198u);
                return;
            }
            if (thread->state == Scheduler::ThreadState::Waiting ||
                thread->state == Scheduler::ThreadState::Delayed ||
                thread->state == Scheduler::ThreadState::Sleeping) {
                scheduler_.enqueue_thread(uid, thread->context);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x383F7BCCu, // sceKernelTerminateDeleteThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
            if (uid == scheduler_.current_uid()) {
                scheduler_.complete_current_thread(rt, ctx);
                return;
            }
            ctx.set_gpr(2, scheduler_.remove_thread(rt, uid) ? 0u : 0x80020198u);
        });
    runtime.register_hle("ThreadManForUser", 0xEA748E31u, // sceKernelChangeCurrentThreadAttr
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t attributes = ctx.gpr[4];
            const std::uint32_t mask = ctx.gpr[5];
            Scheduler::ThreadRecord *current =
                scheduler_.find_thread(scheduler_.current_uid());
            if (current != nullptr) {
                current->attributes =
                    (current->attributes & ~mask) | (attributes & mask);
            }
            ctx.set_gpr(2, 0u);
        });
}

void KernelCore::register_sync_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("ThreadManForUser", 0x8125221Du, // sceKernelCreateMbx
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_create_mbx(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xE9B3061Eu, // sceKernelSendMbx
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_send_mbx(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x18260574u, // sceKernelReceiveMbx
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_receive_mbx(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x0D81716Au, // sceKernelPollMbx
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_poll_mbx(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x86255ADAu, // sceKernelDeleteMbx
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_delete_mbx(rt, ctx); });

    runtime.register_hle("ThreadManForUser", 0x55C20A00u, // sceKernelCreateEventFlag
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_create_event_flag(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x1FB15A32u, // sceKernelSetEventFlag
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_set_event_flag(rt, ctx, movie_video_eof()); });
    runtime.register_hle("ThreadManForUser", 0x812346E4u, // sceKernelClearEventFlag
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_clear_event_flag(rt, ctx, movie_video_eof()); });
    runtime.register_hle("ThreadManForUser", 0x402FCF22u, // sceKernelWaitEventFlag
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_wait_event_flag(rt, ctx, movie_video_eof()); });
    runtime.register_hle("ThreadManForUser", 0x30FD48F0u, // sceKernelPollEventFlag
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_poll_event_flag(rt, ctx, movie_video_eof()); });
    runtime.register_hle("ThreadManForUser", 0xA66B0120u, // sceKernelReferEventFlagStatus
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_refer_event_flag_status(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xEF9E4C70u, // sceKernelDeleteEventFlag
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_delete_event_flag(rt, ctx); });

    runtime.register_hle("ThreadManForUser", 0xB7D098C6u, // sceKernelCreateMutex
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_create_mutex(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xB011B11Fu, // sceKernelLockMutex
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_lock_mutex(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x6B30100Fu, // sceKernelUnlockMutex
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_unlock_mutex(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xF8170FBEu, // sceKernelDeleteMutex
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_delete_mutex(rt, ctx); });

    runtime.register_hle("ThreadManForUser", 0xD6DA4BA1u, // sceKernelCreateSema
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_create_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x4E3A1105u, // sceKernelWaitSema
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_wait_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x6D212BACu, // sceKernelWaitSemaCB
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_wait_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x3F53E640u, // sceKernelSignalSema
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_signal_semaphore(rt, ctx, title_mount_thread_uid()); });
    runtime.register_hle("ThreadManForUser", 0x58B1F937u, // sceKernelPollSema
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_poll_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x28B6489Cu, // sceKernelDeleteSema
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_delete_semaphore(rt, ctx); });

    runtime.register_hle("ThreadManForUser", 0xE81CAF8Fu, // sceKernelCreateCallback
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_create_callback(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xEDBA5844u, // sceKernelDeleteCallback
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { objects_.hle_delete_callback(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x2A3D44FFu, // sceKernelGetCallbackCount
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("ThreadManForUser", 0x349D6D6Cu, // sceKernelCheckCallback
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
}

void KernelCore::starvation_preempt_entry(psprecomp::Runtime &runtime,
                                          psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr) s_active_->starvation_preempt(runtime, ctx);
}

std::uint64_t KernelCore::install_starvation_hook() {
    preempt_interval_ = Scheduler::timeslice_interval();
    // Advance the virtual clock from the outer loop even in cooperative mode;
    // only switch threads every `preempt_interval_` dispatches when timeslicing
    // was configured explicitly. One outer dispatch typically chains several
    // hundred guest instructions, roughly 2.5 us at PSP CPU speed, so 5 ms of
    // guest time per 2000 dispatches keeps busy-wait loops (movie pump, vblank
    // waiters) from burning millions of host dispatches per frame.
    constexpr std::uint64_t kClockHookInterval = 2000u;
    const std::uint64_t hook_interval = clock_hook_enabled_ ? kClockHookInterval
                                                            : preempt_interval_;
    if (hook_interval != 0u) {
        psprecomp::set_runtime_starvation_hook(&KernelCore::starvation_preempt_entry,
                                               hook_interval);
    }
    return preempt_interval_;
}

void KernelCore::starvation_preempt(psprecomp::Runtime &runtime,
                                    psprecomp::AllegrexContext &ctx) {
    // Approximate execution-driven guest time. Do not wake kernel-object
    // waiters here: the title's task manager uses SleepSema strictly as a
    // handshake between its scheduler thread and task runners, and a spurious
    // wakeup resumes the scheduler while the current-task pointer is cleared
    // and a runner is still blocked in another kernel wait.
    if (clock_hook_enabled_) scheduler_.advance_time(5000u);
    if (preempt_interval_ != 0u) scheduler_.preempt_current(runtime, ctx);
}

void KernelCore::delete_thread(psprecomp::Runtime &runtime,
                               psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    if (uid == scheduler_.current_uid()) {
        // sceKernelDeleteThread is specified for other (dormant) threads, but
        // some titles use it as an exit path. Preserve that behavior.
        scheduler_.complete_current_thread(runtime, ctx);
        return;
    }
    const Scheduler::ThreadRecord *target = scheduler_.find_thread(uid);
    if (target == nullptr) {
        ctx.set_gpr(2, 0x80020198u); // UNKNOWN_THID
        return;
    }

    // Copy the fields used by diagnostics/features before running callbacks:
    // the title handoff spawns threads and can rehash the thread table.
    const std::string name = target->name;
    const std::uint32_t pc = target->context.pc;
    if (callbacks_.note_thread_deleted)
        callbacks_.note_thread_deleted(runtime, ctx, name);
    if (thread_diag()) {
        std::cerr << "[tow3] delete thread uid=" << uid << " name=\"" << name
                  << "\" pc=" << psprecomp::hex32(pc) << "\n";
    }
    // Title-screen handoff: the module checks PSPRECOMP_TOW3_TITLE_TRIGGER
    // itself and does nothing for ordinary thread deletions.
    if (name == "soundThread" && callbacks_.on_sound_thread_deleted &&
        callbacks_.on_sound_thread_deleted(runtime, ctx)) {
        if (callbacks_.on_title_mount_started) callbacks_.on_title_mount_started();
    }

    scheduler_.remove_thread(runtime, uid);
    ctx.set_gpr(2, 0u);
}

} // namespace tow3
