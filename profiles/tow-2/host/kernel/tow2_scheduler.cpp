// Cooperative PSP scheduler implementation for the tow-2 profile.
//
// PSP priorities are inverted: a smaller numeric priority runs first. Equal
// priority threads are scheduled in ready-queue FIFO order, using a monotonic
// sequence number as tie-breaker. Virtual time only advances on explicit
// delays/vblank waits or when all threads are delayed.
#include "tow2_scheduler.hpp"

#include "tow2_env.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace tow2 {

namespace {
// Top of PSP user RAM; thread stacks/kernel contexts grow downward from here.
constexpr std::uint32_t kUserRamTop = 0x0A000000u;
// Stack reserved for the module_start boot thread (64 KiB).
constexpr std::uint32_t kModuleStackSize = 0x10000u;
// Sentinel `ra` for HLE-created thread entries; address 0 is the return
// trampoline registered in initialize().
constexpr std::uint32_t kThreadReturnPc = 0x00000000u;

bool thread_diag() {
    static const bool enabled = tow2::env_present("PSPRECOMP_THREAD_DIAG");
    return enabled;
}
} // namespace

Scheduler *Scheduler::s_active_ = nullptr;

Scheduler::Scheduler(MemoryPartitions &partitions) : partitions_(partitions) {}

void Scheduler::initialize(psprecomp::Runtime &runtime) {
    threads_.clear();
    ready_.clear();
    end_waiters_.clear();
    current_uid_ = 0;
    next_uid_ = 1;
    next_stack_top_ = kUserRamTop - kModuleStackSize;
    now_us_ = 0;
    next_sequence_ = 1;
    s_active_ = this;

    ThreadRecord module{};
    module.name = "module_start";
    module.priority = 32u;
    module.stack_size = kModuleStackSize;
    module.stack_top = kUserRamTop;
    module.stack_bottom = kUserRamTop - kModuleStackSize;
    module.kernel_context = kUserRamTop - 0x100u;
    module.state = ThreadState::Running;
    module.context = runtime.cpu();
    threads_.emplace(0, std::move(module));

    psprecomp::set_runtime_thread_identity(0, "module_start");
    runtime.register_function(kThreadReturnPc, &thread_return_trampoline,
                              "tow2_thread_return");
}

Scheduler::ThreadRecord *Scheduler::find_thread(std::int32_t uid) {
    const auto found = threads_.find(uid);
    return found == threads_.end() ? nullptr : &found->second;
}

const Scheduler::ThreadRecord *Scheduler::find_thread(std::int32_t uid) const {
    const auto found = threads_.find(uid);
    return found == threads_.end() ? nullptr : &found->second;
}

std::uint32_t Scheduler::priority_of(std::int32_t uid) const {
    const ThreadRecord *thread = find_thread(uid);
    return thread != nullptr ? thread->priority : 0xFFFFFFFFu;
}

void Scheduler::enqueue_thread(std::int32_t uid,
                               const psprecomp::AllegrexContext &context) {
    ThreadRecord *thread = find_thread(uid);
    if (thread == nullptr) return;
    thread->state = ThreadState::Ready;
    thread->context = context;

    const auto existing = std::find_if(
        ready_.begin(), ready_.end(),
        [uid](const ReadyEntry &entry) { return entry.uid == uid; });
    if (existing != ready_.end()) return; // preserve FIFO position

    ready_.push_back(ReadyEntry{uid, next_sequence_++});
}

void Scheduler::promote_expired_delays() {
    struct Expired {
        std::int32_t uid;
        std::uint64_t deadline;
        std::uint64_t sequence;
    };
    std::vector<Expired> expired;
    for (const auto &[uid, thread] : threads_) {
        if (thread.state == ThreadState::Delayed &&
            thread.delay_until_us <= now_us_) {
            expired.push_back(Expired{uid, thread.delay_until_us, thread.delay_sequence});
        }
    }
    std::sort(expired.begin(), expired.end(),
              [](const Expired &left, const Expired &right) {
                  if (left.deadline != right.deadline) return left.deadline < right.deadline;
                  if (left.sequence != right.sequence) return left.sequence < right.sequence;
                  return left.uid < right.uid;
              });
    for (const Expired &item : expired) {
        const ThreadRecord *thread = find_thread(item.uid);
        if (thread != nullptr) enqueue_thread(item.uid, thread->context);
    }
}

std::vector<Scheduler::ReadyEntry>::iterator Scheduler::best_ready_thread() {
    return std::min_element(
        ready_.begin(), ready_.end(),
        [this](const ReadyEntry &left, const ReadyEntry &right) {
            const std::uint32_t left_priority = priority_of(left.uid);
            const std::uint32_t right_priority = priority_of(right.uid);
            if (left_priority != right_priority) return left_priority < right_priority;
            return left.sequence < right.sequence;
        });
}

bool Scheduler::activate_next_thread(psprecomp::AllegrexContext &ctx,
                                     const char *reason) {
    promote_expired_delays();
    if (ready_.empty()) {
        std::uint64_t earliest = std::numeric_limits<std::uint64_t>::max();
        for (const auto &[uid, thread] : threads_) {
            (void)uid;
            if (thread.state == ThreadState::Delayed)
                earliest = std::min(earliest, thread.delay_until_us);
        }
        if (earliest != std::numeric_limits<std::uint64_t>::max()) {
            now_us_ = std::max(now_us_, earliest);
            promote_expired_delays();
        }
    }
    if (ready_.empty()) return false;

    const auto selected = best_ready_thread();
    const std::int32_t uid = selected->uid;
    ready_.erase(selected);

    ThreadRecord *thread = find_thread(uid);
    if (thread == nullptr) return activate_next_thread(ctx, reason);

    thread->state = ThreadState::Running;
    current_uid_ = uid;
    ctx = thread->context;
    psprecomp::set_runtime_thread_identity(uid, thread->name);

    if (thread_diag()) {
        std::cerr << "[tow2] switch reason=" << reason << " uid=" << uid
                  << " name=" << thread->name
                  << " pc=" << psprecomp::hex32(ctx.pc)
                  << " sp=" << psprecomp::hex32(ctx.gpr[29])
                  << " ready=" << ready_.size() << "\n";
    }
    return true;
}

void Scheduler::complete_current_thread(psprecomp::Runtime &runtime,
                                        psprecomp::AllegrexContext &ctx) {
    const std::int32_t completed_uid = current_uid_;
    std::uint32_t exit_status = 0u;
    if (ThreadRecord *current = find_thread(completed_uid); current != nullptr) {
        current->state = ThreadState::Completed;
        exit_status = current->exit_status;
    }
    ready_.erase(
        std::remove_if(ready_.begin(), ready_.end(),
                       [completed_uid](const ReadyEntry &entry) {
                           return entry.uid == completed_uid;
                       }),
        ready_.end());

    const auto waiters = end_waiters_.find(completed_uid);
    if (waiters != end_waiters_.end()) {
        for (ThreadWaiter &waiter : waiters->second) {
            waiter.context.set_gpr(2, exit_status);
            if (waiter.status_pointer != 0u &&
                runtime.memory().contains(waiter.status_pointer, 4u)) {
                runtime.memory().store32(waiter.status_pointer, exit_status);
            }
            enqueue_thread(waiter.uid, waiter.context);
        }
        end_waiters_.erase(waiters);
    }

    if (!activate_next_thread(ctx, "thread-complete")) {
        ctx.set_gpr(2, 0u);
        runtime.stop("All PSP threads completed");
    }
}

bool Scheduler::begin_wait_current(psprecomp::AllegrexContext &ctx,
                                   psprecomp::AllegrexContext &suspended) {
    ThreadRecord *current = find_thread(current_uid_);
    if (current == nullptr) {
        ctx.set_gpr(2, 0x80020198u);
        return false;
    }
    current->state = ThreadState::Waiting;
    suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    current->context = suspended;
    return true;
}

bool Scheduler::remove_thread(psprecomp::Runtime &runtime, std::int32_t uid) {
    const auto target = threads_.find(uid);
    if (target == threads_.end()) return false;
    const std::uint32_t exit_status = target->second.exit_status;

    ready_.erase(
        std::remove_if(ready_.begin(), ready_.end(),
                       [uid](const ReadyEntry &entry) { return entry.uid == uid; }),
        ready_.end());

    if (const auto waiters = end_waiters_.find(uid); waiters != end_waiters_.end()) {
        for (ThreadWaiter &waiter : waiters->second) {
            waiter.context.set_gpr(2, exit_status);
            if (waiter.status_pointer != 0u &&
                runtime.memory().contains(waiter.status_pointer, 4u)) {
                runtime.memory().store32(waiter.status_pointer, exit_status);
            }
            enqueue_thread(waiter.uid, waiter.context);
        }
        end_waiters_.erase(waiters);
    }

    threads_.erase(target);
    return true;
}

void Scheduler::preempt_current(psprecomp::Runtime &runtime,
                                psprecomp::AllegrexContext &ctx) {
    (void)runtime;
    if (ready_.empty()) return;
    const ThreadRecord *current = find_thread(current_uid_);
    if (current == nullptr || current->state != ThreadState::Running) return;
    // The hook runs at an outer-dispatch boundary, so ctx.pc is exactly the
    // next instruction. Save it as-is; do not treat it as an HLE return.
    enqueue_thread(current_uid_, ctx);
    (void)activate_next_thread(ctx, "timeslice");
}

std::uint32_t Scheduler::suspend_interrupts() {
    ThreadRecord *current = find_thread(current_uid_);
    if (current == nullptr) return 0u;
    const std::uint32_t previous = current->interrupts_suspended ? 1u : 0u;
    current->interrupts_suspended = true;
    return previous;
}

void Scheduler::resume_interrupts(std::uint32_t state) {
    ThreadRecord *current = find_thread(current_uid_);
    if (current != nullptr) current->interrupts_suspended = state != 0u;
}

bool Scheduler::interrupts_suspended() const {
    const ThreadRecord *current = find_thread(current_uid_);
    return current != nullptr && current->interrupts_suspended;
}

void Scheduler::thread_return_trampoline(psprecomp::Runtime &runtime,
                                         psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr) s_active_->complete_current_thread(runtime, ctx);
}

bool Scheduler::allocate_thread_stack(psprecomp::Runtime &runtime,
                                      std::uint32_t size,
                                      std::uint32_t &top,
                                      std::uint32_t &bottom) {
    top = next_stack_top_ & ~0xFFu;
    if (top < size) return false;
    bottom = top - size;
    // The partition arena grows upward; stacks must not descend into it.
    if (bottom < partitions_.next_address()) return false;
    if (!runtime.memory().contains(bottom, size)) return false;
    next_stack_top_ = bottom;
    return true;
}

void Scheduler::hle_create_thread(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx) {
    const std::uint32_t name_pointer = ctx.gpr[4];
    const std::uint32_t entry = ctx.gpr[5];
    const std::uint32_t priority = ctx.gpr[6];
    const std::uint32_t requested_stack = ctx.gpr[7];
    const std::uint32_t attributes = ctx.gpr[8];

    if (requested_stack < 0x200u) {
        ctx.set_gpr(2, 0x80020194u); // SCE_KERNEL_ERROR_ILLEGAL_STACK_SIZE
        return;
    }
    const std::uint32_t stack_size = (requested_stack + 0xFFu) & ~0xFFu;
    std::uint32_t stack_top = 0u;
    std::uint32_t stack_bottom = 0u;
    if (!allocate_thread_stack(runtime, stack_size, stack_top, stack_bottom)) {
        ctx.set_gpr(2, 0x80020190u); // SCE_KERNEL_ERROR_NO_MEMORY
        return;
    }

    std::string name = "unnamed";
    if (name_pointer != 0u && runtime.memory().contains(name_pointer, 1u)) {
        name = runtime.memory().read_c_string(name_pointer, 128u);
    }

    const std::int32_t uid = next_uid_++;
    ThreadRecord record{};
    record.name = std::move(name);
    record.entry = entry;
    record.priority = priority;
    record.stack_size = stack_size;
    record.attributes = attributes;
    record.stack_top = stack_top;
    record.stack_bottom = stack_bottom;
    record.kernel_context = stack_top - 0x100u;
    record.state = ThreadState::Created;

    runtime.memory().zero(stack_bottom, stack_size);
    runtime.memory().store32(stack_bottom, static_cast<std::uint32_t>(uid));
    runtime.memory().store32(record.kernel_context + 0xC0u, static_cast<std::uint32_t>(uid));
    runtime.memory().store32(record.kernel_context + 0xC8u, stack_bottom);
    runtime.memory().store32(record.kernel_context + 0xF8u, 0xFFFFFFFFu);
    runtime.memory().store32(record.kernel_context + 0xFCu, 0xFFFFFFFFu);

    if (thread_diag()) {
        std::cerr << "[tow2] create thread uid=" << uid << " name=\"" << record.name
                  << "\" entry=" << psprecomp::hex32(entry)
                  << " priority=" << priority
                  << " stack=" << psprecomp::hex32(stack_bottom) << "-"
                  << psprecomp::hex32(stack_top) << "\n";
    }

    threads_.emplace(uid, std::move(record));
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void Scheduler::hle_start_thread(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    ThreadRecord *thread = find_thread(uid);
    if (thread == nullptr) {
        ctx.set_gpr(2, 0x80020198u); // UNKNOWN_THID
        return;
    }
    if (thread->state != ThreadState::Created) {
        ctx.set_gpr(2, 0x800201A4u); // NOT_DORMANT
        return;
    }

    const std::uint32_t arg_size = ctx.gpr[5];
    const std::uint32_t arg_pointer = ctx.gpr[6];
    std::uint32_t sp = thread->kernel_context;

    psprecomp::AllegrexContext next{};
    if (arg_pointer != 0u && arg_size != 0u) {
        if (!runtime.memory().contains(arg_pointer, arg_size)) {
            ctx.set_gpr(2, 0x800200D3u); // ILLEGAL_ADDR
            return;
        }
        const std::uint32_t aligned_args = (arg_size + 0xFu) & ~0xFu;
        if (sp < thread->stack_bottom + aligned_args + 64u) {
            ctx.set_gpr(2, 0x800200D3u);
            return;
        }
        sp -= aligned_args;
        std::vector<std::uint8_t> arguments(arg_size);
        runtime.memory().copy_out(arg_pointer, arguments);
        runtime.memory().copy_in(sp, arguments);
        next.set_gpr(4, arg_size);
        next.set_gpr(5, sp);
    } else {
        next.set_gpr(4, 0u);
        next.set_gpr(5, 0u);
    }

    sp -= 64u; // PSP kernel frame below the argument copy
    next.set_gpr(26, thread->kernel_context);
    // The title's newlib uses $k0 as a module context pointer: [k0+4] points
    // at a module-info block whose +0x37C field is the module UID. Propagate
    // the same block into each new thread's kernel context so its
    // _getmodreent() lookup does not fall back with "no reent structure".
    if (ctx.gpr[26] != 0u && runtime.memory().contains(ctx.gpr[26] + 4u, 4u)) {
        const std::uint32_t module_info = runtime.memory().load32(ctx.gpr[26] + 4u);
        if (module_info != 0u)
            runtime.memory().store32(thread->kernel_context + 4u, module_info);
    }
    next.set_gpr(28, ctx.gpr[28]);
    next.set_gpr(29, sp);
    next.set_gpr(30, sp);
    next.set_gpr(31, kThreadReturnPc);
    next.pc = thread->entry;
    enqueue_thread(uid, next);

    const std::int32_t caller_uid = current_uid_;
    const std::uint32_t caller_priority = priority_of(caller_uid);

    if (thread_diag()) {
        std::cerr << "[tow2] start thread uid=" << uid << " name=\"" << thread->name
                  << "\" entry=" << psprecomp::hex32(thread->entry)
                  << " priority=" << thread->priority << " caller=" << caller_uid
                  << " caller_priority=" << caller_priority << "\n";
    }

    // Starting a thread only preempts when its numeric PSP priority is
    // strictly higher. Otherwise it stays ready and runs at the next boundary.
    if (thread->priority < caller_priority) {
        psprecomp::AllegrexContext caller = ctx;
        caller.set_gpr(2, 0u);
        caller.pc = ctx.gpr[31];
        enqueue_thread(caller_uid, caller);
        if (!activate_next_thread(ctx, "start-thread")) ctx.set_gpr(2, 0u);
    } else {
        ctx.set_gpr(2, 0u);
    }
}

void Scheduler::hle_delay_current_thread(psprecomp::Runtime &runtime,
                                         psprecomp::AllegrexContext &ctx,
                                         std::uint32_t microseconds) {
    (void)runtime;
    ThreadRecord *current = find_thread(current_uid_);
    if (current == nullptr) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    current->state = ThreadState::Delayed;
    current->delay_until_us = now_us_ + microseconds;
    current->delay_sequence = next_sequence_++;

    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    current->context = suspended;

    if (!activate_next_thread(ctx, "delay")) {
        // Nobody else is runnable: advancing to this deadline is the only
        // legal wakeup. Keep the same thread running with the call returned.
        now_us_ = current->delay_until_us;
        current->state = ThreadState::Running;
        ctx.set_gpr(2, 0u);
    }
}

void Scheduler::hle_wait_thread_end(psprecomp::Runtime &runtime,
                                    psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    if (uid == current_uid_) {
        ctx.set_gpr(2, 0x800201A4u);
        return;
    }
    ThreadRecord *target = find_thread(uid);
    if (target == nullptr) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }

    const std::uint32_t status_pointer = ctx.gpr[5];

    if (target->state == ThreadState::Completed) {
        const std::uint32_t exit_status = target->exit_status;
        if (status_pointer != 0u && runtime.memory().contains(status_pointer, 4u)) {
            runtime.memory().store32(status_pointer, exit_status);
        }
        ctx.set_gpr(2, exit_status);
        return;
    }

    psprecomp::AllegrexContext suspended;
    if (!begin_wait_current(ctx, suspended)) return;
    end_waiters_[uid].push_back(ThreadWaiter{current_uid_, status_pointer, suspended});

    if (!activate_next_thread(ctx, "wait-thread-end")) {
        runtime.stop("PSP scheduler deadlock waiting for thread " + std::to_string(uid));
    }
}

void Scheduler::hle_sleep_thread(psprecomp::Runtime &runtime,
                                 psprecomp::AllegrexContext &ctx) {
    ThreadRecord *current = find_thread(current_uid_);
    if (current == nullptr) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    static std::uint64_t sleeps = 0u;
    ++sleeps;
    if (tow2::env_present("PSPRECOMP_TOW2_SCHED_DIAG") &&
        current_uid_ == 1 && sleeps < 400u) {
        std::cerr << "[tow2-sched] sleep uid=" << current_uid_
                  << " name=\"" << current->name << "\""
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " total=" << sleeps << "\n";
    }
    current->state = ThreadState::Sleeping;
    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    current->context = suspended;
    if (!activate_next_thread(ctx, "sleep-thread")) {
        runtime.stop("All PSP threads are sleeping");
    }
}

void Scheduler::hle_wakeup_thread(psprecomp::Runtime &runtime,
                                  psprecomp::AllegrexContext &ctx) {
    (void)runtime;
    std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    if (uid == 0) uid = current_uid_;
    ThreadRecord *thread = find_thread(uid);
    if (thread == nullptr) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    if (thread->state != ThreadState::Sleeping) {
        ctx.set_gpr(2, 0x800201A2u);
        return;
    }
    static std::uint64_t wakeups = 0u;
    ++wakeups;
    if (tow2::env_present("PSPRECOMP_TOW2_SCHED_DIAG") && wakeups < 400u) {
        std::cerr << "[tow2-sched] wakeup uid=" << uid
                  << " name=\"" << thread->name << "\""
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " stub=" << psprecomp::hex32(psprecomp::runtime_dispatch_pc())
                  << " total=" << wakeups << "\n";
    }
    psprecomp::AllegrexContext context = thread->context;
    context.set_gpr(2, 0u);
    enqueue_thread(uid, context);
    ctx.set_gpr(2, 0u);
}

std::int32_t Scheduler::create_guest_thread(psprecomp::Runtime &runtime,
                                            std::uint32_t entry,
                                            std::uint32_t priority,
                                            std::uint32_t stack_size) {
    psprecomp::AllegrexContext context{};
    context.gpr[4] = 0u; // thread name pointer
    context.gpr[5] = entry;
    context.gpr[6] = priority;
    context.gpr[7] = stack_size;
    context.gpr[8] = 0u; // attributes
    hle_create_thread(runtime, context);
    return static_cast<std::int32_t>(context.gpr[2]);
}

void Scheduler::start_guest_thread(psprecomp::Runtime &runtime, std::int32_t uid) {
    psprecomp::AllegrexContext context{};
    context.gpr[4] = static_cast<std::uint32_t>(uid);
    context.gpr[5] = 0u; // arg size
    context.gpr[6] = 0u; // arg pointer
    hle_start_thread(runtime, context);
}

void Scheduler::hold_user_main_for_mount() {
    for (auto &[thread_uid, thread] : threads_) {
        if (thread.name != "user_main") continue;
        thread.state = ThreadState::Delayed;
        thread.delay_until_us = std::numeric_limits<std::uint64_t>::max();
        thread.delay_sequence = next_sequence_++;
        ready_.erase(
            std::remove_if(ready_.begin(), ready_.end(),
                           [thread_uid = thread_uid](const ReadyEntry &entry) {
                               return entry.uid == thread_uid;
                           }),
            ready_.end());
        std::cerr << "[tow2-sched] held user_main uid="
                  << thread_uid << " until mount completes\n";
    }
}

std::uint64_t Scheduler::timeslice_interval() {
    const char *text = tow2::env_value("PSPRECOMP_TOW2_TIMESLICE");
    if (text == nullptr || *text == '\0') return 20000u;
    char *end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 0);
    return end != text && *end == '\0' ? value : 20000u;
}

const char *Scheduler::thread_state_name(ThreadState state) {
    switch (state) {
    case ThreadState::Created: return "created";
    case ThreadState::Ready: return "ready";
    case ThreadState::Running: return "running";
    case ThreadState::Delayed: return "delayed";
    case ThreadState::Waiting: return "waiting";
    case ThreadState::Sleeping: return "sleeping";
    case ThreadState::Completed: return "completed";
    }
    return "?";
}

} // namespace tow2
