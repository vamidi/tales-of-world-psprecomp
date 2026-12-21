// Kernel core for ToW2: SysMem/ThreadMan HLE on top of MemoryPartitions,
// Scheduler and KernelObjects. See tow2_kernel.hpp for callbacks and env knobs.
#include "tow2_kernel.hpp"

#include "../tow2_env.hpp"

#include "psprecomp/common.hpp"

#include <cstdint>
#include <iostream>
#include <string>

namespace tow2 {

KernelCore *KernelCore::s_active_ = nullptr;

KernelCore::KernelCore()
    : thread_diag_(tow2::env_present("PSPRECOMP_THREAD_DIAG")),
      partition_diag_(tow2::env_present("PSPRECOMP_PARTITION_DIAG")),
      vblank_sema_(!tow2::env_present("PSPRECOMP_TOW2_NO_VBLANK_SEMA")) {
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
                std::cerr << "[tow2] partition alloc uid=" << alloc.uid << " name=\"" << name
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
                std::cerr << "[tow2] memblock alloc uid=" << alloc.uid << " name=\"" << name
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
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, scheduler_.suspend_interrupts());
        });
    runtime.register_hle("Kernel_Library", 0x5F10D406u, // sceKernelCpuResumeIntr
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            scheduler_.resume_interrupts(ctx.gpr[4]);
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
                tow2::env_present("PSPRECOMP_TOW2_MOUNT_SPIN")) {
                ctx.set_gpr(2, 0u);
                return;
            }
            if (tow2::env_present("PSPRECOMP_TOW2_SLEEP_CB_NOW")) {
                scheduler_.hle_delay_current_thread(rt, ctx, 1000u);
                return;
            }
            // The module pump (0x08A6C3D8) signals SleepSema and then calls
            // SleepThreadCB from 0x08A70418, expecting the frame interrupt to
            // resume it. No guest WakeupThread ever targets that thread, and
            // the title has no alarm/vblank-handler imports, so the only
            // frame-paced source is the vblank tick. Model that wakeup here;
            // other SleepThreadCB users keep true indefinite-sleep semantics.
            if (ctx.gpr[31] == 0x08A70420u &&
                !tow2::env_present("PSPRECOMP_TOW2_SLEEP_CB_INFINITE")) {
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
    const std::uint64_t interval = Scheduler::timeslice_interval();
    if (interval != 0u) {
        psprecomp::set_runtime_starvation_hook(&KernelCore::starvation_preempt_entry,
                                               interval);
    }
    return interval;
}

void KernelCore::starvation_preempt(psprecomp::Runtime &runtime,
                                    psprecomp::AllegrexContext &ctx) {
    // Timed preemption is interrupt-driven: a thread inside a
    // sceKernelCpuSuspendIntr critical section must keep the CPU until it
    // restores interrupts. The guest allocator relies on this to keep its
    // heap locked against another thread re-entering the allocator.
    if (scheduler_.interrupts_suspended()) return;
    // Approximate execution-driven time and model the vblank/timer signal the
    // title's SleepSema wait depends on.
    if (vblank_sema_) {
        scheduler_.advance_time(5000u);
        objects_.handle_vblank_tick(scheduler_, title_mount_thread_uid());
    }
    scheduler_.preempt_current(runtime, ctx);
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
        std::cerr << "[tow2] delete thread uid=" << uid << " name=\"" << name
                  << "\" pc=" << psprecomp::hex32(pc) << "\n";
    }
    // Title-screen handoff: the module checks PSPRECOMP_TOW2_TITLE_TRIGGER
    // itself and does nothing for ordinary thread deletions.
    if (name == "soundThread" && callbacks_.on_sound_thread_deleted &&
        callbacks_.on_sound_thread_deleted(runtime, ctx)) {
        if (callbacks_.on_title_mount_started) callbacks_.on_title_mount_started();
    }

    scheduler_.remove_thread(runtime, uid);
    ctx.set_gpr(2, 0u);
}

} // namespace tow2
