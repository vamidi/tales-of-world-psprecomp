// Cooperative PSP thread scheduler feature for ToW1.
//
// See tow1_scheduler.hpp for the guest stack/kc layout, callbacks and env
// switches. The scheduler owns thread records, ready/delay ordering, thread
// lifecycle HLE imports and the optional execution-driven vblank tick.
#include "tow1_scheduler.hpp"

#include "tow1_env.hpp"

#include "features/tow1_intro_movie.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace tow1::features::scheduler {
namespace {

constexpr std::uint32_t kUserRamTop = 0x0A000000u;
constexpr std::uint32_t kModuleStackSize = 0x10000u;
constexpr std::uint32_t kThreadReturnPc = 0x00000000u;

} // namespace

SchedulerFeature *SchedulerFeature::s_active_ = nullptr;

void SchedulerFeature::set_callbacks(const Callbacks &callbacks) {
    callbacks_ = callbacks;
}

bool SchedulerFeature::thread_diag() const {
    static const bool enabled = tow1::env_present("PSPRECOMP_THREAD_DIAG");
    return enabled;
}

std::uint64_t SchedulerFeature::now_us() const {
    return now_us_;
}

void SchedulerFeature::set_now_us(std::uint64_t value) {
    now_us_ = value;
}

void SchedulerFeature::add_now_us(std::uint64_t delta) {
    now_us_ += delta;
}

void SchedulerFeature::reschedule_next_vblank() {
    next_vblank_us_ = now_us_ + 16683u;
}

std::int32_t SchedulerFeature::current_uid() const {
    return current_uid_;
}

std::string SchedulerFeature::thread_name(std::int32_t uid) const {
    const auto found = threads_.find(uid);
    return found != threads_.end() ? found->second.name : "?";
}

std::string SchedulerFeature::current_thread_name() const {
    return thread_name(current_uid_);
}

bool SchedulerFeature::current_thread_exists() const {
    return threads_.find(current_uid_) != threads_.end();
}

std::uint32_t SchedulerFeature::next_stack_top() const {
    return next_stack_top_;
}

std::uint32_t SchedulerFeature::priority_of(std::int32_t uid) const {
    const auto found = threads_.find(uid);
    return found != threads_.end() ? found->second.priority : 0xFFFFFFFFu;
}

void SchedulerFeature::enqueue_thread(
    std::int32_t uid, const psprecomp::AllegrexContext &context) {
    auto thread = threads_.find(uid);
    if (thread == threads_.end()) return;
    thread->second.state = ThreadState::Ready;
    thread->second.context = context;

    const auto existing = std::find_if(
        ready_.begin(), ready_.end(),
        [uid](const ReadyEntry &entry) { return entry.uid == uid; });
    if (existing != ready_.end()) return; // preserve FIFO position

    ready_.push_back(ReadyEntry{uid, next_sequence_++});
}

void SchedulerFeature::promote_expired_delays() {
    struct Expired {
        std::int32_t uid;
        std::uint64_t deadline;
        std::uint64_t sequence;
    };
    std::vector<Expired> expired;
    for (const auto &[uid, thread] : threads_) {
        if (thread.state == ThreadState::Delayed &&
            thread.delay_until_us <= now_us_) {
            expired.push_back(Expired{uid, thread.delay_until_us,
                                      thread.delay_sequence});
        }
    }
    std::sort(expired.begin(), expired.end(),
              [](const Expired &left, const Expired &right) {
                  if (left.deadline != right.deadline)
                      return left.deadline < right.deadline;
                  if (left.sequence != right.sequence)
                      return left.sequence < right.sequence;
                  return left.uid < right.uid;
              });
    for (const Expired &item : expired) {
        const auto thread = threads_.find(item.uid);
        if (thread != threads_.end()) {
            enqueue_thread(item.uid, thread->second.context);
        }
    }
}

auto SchedulerFeature::best_ready_thread()
    -> std::vector<ReadyEntry>::iterator {
    return std::min_element(
        ready_.begin(), ready_.end(),
        [this](const ReadyEntry &left, const ReadyEntry &right) {
            const std::uint32_t left_priority = priority_of(left.uid);
            const std::uint32_t right_priority = priority_of(right.uid);
            if (left_priority != right_priority)
                return left_priority < right_priority;
            return left.sequence < right.sequence;
        });
}

bool SchedulerFeature::activate_next_thread(psprecomp::AllegrexContext &ctx,
                                            const char *reason) {
    promote_expired_delays();
    if (ready_.empty()) {
        std::uint64_t earliest = std::numeric_limits<std::uint64_t>::max();
        for (const auto &[uid, thread] : threads_) {
            (void)uid;
            if (thread.state == ThreadState::Delayed) {
                earliest = std::min(earliest, thread.delay_until_us);
            }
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

    const auto thread = threads_.find(uid);
    if (thread == threads_.end())
        return activate_next_thread(ctx, reason);

    thread->second.state = ThreadState::Running;
    current_uid_ = uid;
    ctx = thread->second.context;
    psprecomp::set_runtime_thread_identity(uid, thread->second.name);

    if (thread_diag()) {
        std::cerr << "[tow1] switch reason=" << reason << " uid=" << uid
                  << " name=" << thread->second.name
                  << " pc=" << psprecomp::hex32(ctx.pc)
                  << " sp=" << psprecomp::hex32(ctx.gpr[29])
                  << " ready=" << ready_.size() << "\n";
    }
    return true;
}

void SchedulerFeature::suspend_current_thread(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
    const psprecomp::AllegrexContext &suspended, const char *reason,
    const char *deadlock_message) {
    auto current = threads_.find(current_uid_);
    if (current != threads_.end()) {
        current->second.state = ThreadState::Waiting;
        current->second.context = suspended;
    }
    if (!activate_next_thread(ctx, reason)) {
        runtime.stop(deadlock_message);
    }
}

void SchedulerFeature::delete_thread(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx) {
    std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    if (uid == 0) uid = current_uid_;
    if (uid == current_uid_) {
        complete_current_thread(runtime, ctx);
        return;
    }
    const auto thread = threads_.find(uid);
    if (thread == threads_.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    const std::string name = thread->second.name;
    thread->second.state = ThreadState::Completed;
    ready_.erase(
        std::remove_if(ready_.begin(), ready_.end(),
                       [uid](const ReadyEntry &entry) { return entry.uid == uid; }),
        ready_.end());
    if (const auto waiters = end_waiters_.find(uid);
        waiters != end_waiters_.end()) {
        for (ThreadWaiter &waiter : waiters->second) {
            waiter.context.set_gpr(2, 0u);
            enqueue_thread(waiter.uid, waiter.context);
        }
        end_waiters_.erase(waiters);
    }
    threads_.erase(uid);
    if (tow1::env_present("PSPRECOMP_TOW1_EXIT_DIAG")) {
        std::cerr << "[tow1-exit] deleted non-current thread uid=" << uid
                  << " name=\"" << name << "\"\n";
    }
    ctx.set_gpr(2, 0u);
}

void SchedulerFeature::complete_current_thread(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t completed_uid = current_uid_;
    std::uint32_t exit_status = 0u;
    if (auto current = threads_.find(completed_uid);
        current != threads_.end()) {
        current->second.state = ThreadState::Completed;
        exit_status = current->second.exit_status;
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

void SchedulerFeature::thread_return_trampoline(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    complete_current_thread(runtime, ctx);
}

void SchedulerFeature::thread_return_trampoline_entry(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr)
        s_active_->thread_return_trampoline(runtime, ctx);
}

void SchedulerFeature::starvation_preempt(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    (void)runtime;
    // ToW1's main loop waits on a semaphore named "SleepSema" that the real
    // vblank/timer path signals. The execution-driven tick below models that.
    // Opt out with PSPRECOMP_TOW1_NO_VBLANK_SEMA=1.
    static const bool vblank_sema =
        !tow1::env_present("PSPRECOMP_TOW1_NO_VBLANK_SEMA");
    if (vblank_sema) {
        // Approximate execution-driven time: one 59.94 Hz vblank per ~3 ticks.
        now_us_ += 5000u;
        if (now_us_ >= next_vblank_us_) {
            next_vblank_us_ = now_us_ + 16683u;
            if (callbacks_.signal_sleep_semaphore_for_vblank != nullptr)
                callbacks_.signal_sleep_semaphore_for_vblank();
        }
    }
    if (ready_.empty()) return;
    auto current = threads_.find(current_uid_);
    if (current == threads_.end() ||
        current->second.state != ThreadState::Running) {
        return;
    }
    // The hook runs at an outer-dispatch boundary, so ctx.pc is exactly the
    // next instruction. Save it as-is; do not treat it as an HLE return.
    enqueue_thread(current_uid_, ctx);
    (void)activate_next_thread(ctx, "timeslice");
}

void SchedulerFeature::starvation_preempt_entry(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    if (s_active_ != nullptr) s_active_->starvation_preempt(runtime, ctx);
}

std::uint64_t SchedulerFeature::timeslice_interval() const {
    // The startup/title state machine drives the module command queue through
    // paired getter/process calls on both user_main and ModuleDispatcher. A
    // timer preemption between those pairs leaves the queue in its transient
    // processing state and stalls the title transition. Keep the scheduler
    // cooperative by default; explicit sleeps and waits still switch threads.
    // PSPRECOMP_TOW1_TIMESLICE re-enables execution-driven preemption.
    const char *text = tow1::env_value("PSPRECOMP_TOW1_TIMESLICE");
    if (text == nullptr || *text == '\0') return 0u;
    char *end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 0);
    return end != text && *end == '\0' ? value : 0u;
}

bool SchedulerFeature::allocate_thread_stack(psprecomp::Runtime &runtime,
                                             std::uint32_t size,
                                             std::uint32_t &top,
                                             std::uint32_t &bottom) {
    top = next_stack_top_ & ~0xFFu;
    if (top < size) return false;
    bottom = top - size;
    // The partition arena grows upward; stacks must not descend into it.
    const std::uint32_t arena_floor = callbacks_.partition_next_address != nullptr
        ? callbacks_.partition_next_address() : 0u;
    if (bottom < arena_floor) return false;
    if (!runtime.memory().contains(bottom, size)) return false;
    next_stack_top_ = bottom;
    return true;
}

void SchedulerFeature::create_thread(psprecomp::Runtime &runtime,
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
    runtime.memory().store32(record.kernel_context + 0xC0u,
                             static_cast<std::uint32_t>(uid));
    runtime.memory().store32(record.kernel_context + 0xC8u, stack_bottom);
    runtime.memory().store32(record.kernel_context + 0xF8u, 0xFFFFFFFFu);
    runtime.memory().store32(record.kernel_context + 0xFCu, 0xFFFFFFFFu);

    std::cerr << "[tow1] create thread uid=" << uid << " name=\"" << record.name
              << "\" entry=" << psprecomp::hex32(entry)
              << " priority=" << priority
              << " stack=" << psprecomp::hex32(stack_bottom) << "-"
              << psprecomp::hex32(stack_top) << "\n";

    threads_.emplace(uid, std::move(record));
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void SchedulerFeature::start_thread(psprecomp::Runtime &runtime,
                                    psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto found = threads_.find(uid);
    if (found == threads_.end()) {
        ctx.set_gpr(2, 0x80020198u); // UNKNOWN_THID
        return;
    }
    ThreadRecord &thread = found->second;
    if (thread.state != ThreadState::Created) {
        ctx.set_gpr(2, 0x800201A4u); // NOT_DORMANT
        return;
    }

    const std::uint32_t arg_size = ctx.gpr[5];
    const std::uint32_t arg_pointer = ctx.gpr[6];
    std::uint32_t sp = thread.kernel_context;

    psprecomp::AllegrexContext next{};
    if (arg_pointer != 0u && arg_size != 0u) {
        if (!runtime.memory().contains(arg_pointer, arg_size)) {
            ctx.set_gpr(2, 0x800200D3u); // ILLEGAL_ADDR
            return;
        }
        const std::uint32_t aligned_args = (arg_size + 0xFu) & ~0xFu;
        if (sp < thread.stack_bottom + aligned_args + 64u) {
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
    next.set_gpr(26, thread.kernel_context);
    // The title's newlib uses $k0 as a module context pointer: [k0+4] points
    // at a module-info block whose +0x37C field is the module UID. The guest
    // initializes this for the module-start thread; propagate the same block
    // into each new thread's kernel context so its _getmodreent() lookup does
    // not fall back with "no reent structure".
    if (ctx.gpr[26] != 0u && runtime.memory().contains(ctx.gpr[26] + 4u, 4u)) {
        const std::uint32_t module_info = runtime.memory().load32(ctx.gpr[26] + 4u);
        if (module_info != 0u)
            runtime.memory().store32(thread.kernel_context + 4u, module_info);
    }
    next.set_gpr(28, ctx.gpr[28]);
    next.set_gpr(29, sp);
    next.set_gpr(30, sp);
    next.set_gpr(31, kThreadReturnPc);
    next.pc = thread.entry;
    enqueue_thread(uid, next);

    const std::int32_t caller_uid = current_uid_;
    const std::uint32_t caller_priority = priority_of(caller_uid);

    std::cerr << "[tow1] start thread uid=" << uid << " name=\"" << thread.name
              << "\" entry=" << psprecomp::hex32(thread.entry)
              << " priority=" << thread.priority << " caller=" << caller_uid
              << " caller_priority=" << caller_priority << "\n";

    // Starting a thread only preempts when its numeric PSP priority is
    // strictly higher. Otherwise it stays ready and runs at the next boundary.
    if (thread.priority < caller_priority) {
        psprecomp::AllegrexContext caller = ctx;
        caller.set_gpr(2, 0u);
        caller.pc = ctx.gpr[31];
        enqueue_thread(caller_uid, caller);
        if (!activate_next_thread(ctx, "start-thread")) ctx.set_gpr(2, 0u);
    } else {
        ctx.set_gpr(2, 0u);
    }
}

void SchedulerFeature::delay_current_thread(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
    std::uint32_t microseconds) {
    (void)runtime;
    auto current = threads_.find(current_uid_);
    if (current == threads_.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    current->second.state = ThreadState::Delayed;
    current->second.delay_until_us = now_us_ + microseconds;
    current->second.delay_sequence = next_sequence_++;

    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    current->second.context = suspended;

    if (!activate_next_thread(ctx, "delay")) {
        // Nobody else is runnable: advancing to this deadline is the only
        // legal wakeup. Keep the same thread running with the call returned.
        now_us_ = current->second.delay_until_us;
        current->second.state = ThreadState::Running;
        ctx.set_gpr(2, 0u);
    }
}

void SchedulerFeature::wait_thread_end(psprecomp::Runtime &runtime,
                                       psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    if (features::intro_movie::IntroMovieFeature::diag_enabled()) {
        const auto target = threads_.find(uid);
        std::cerr << "[tow1-mpeg] wait-thread-end uid=" << uid
                  << " name=\""
                  << (target != threads_.end() ? target->second.name : "?")
                  << "\" state="
                  << (target != threads_.end()
                          ? static_cast<int>(target->second.state) : -1)
                  << "\n";
    }
    if (uid == current_uid_) {
        ctx.set_gpr(2, 0x800201A4u);
        return;
    }
    const auto target = threads_.find(uid);
    if (target == threads_.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }

    const std::uint32_t status_pointer = ctx.gpr[5];

    if (target->second.state == ThreadState::Completed) {
        const std::uint32_t exit_status = target->second.exit_status;
        if (status_pointer != 0u && runtime.memory().contains(status_pointer, 4u)) {
            runtime.memory().store32(status_pointer, exit_status);
        }
        ctx.set_gpr(2, exit_status);
        return;
    }

    auto current = threads_.find(current_uid_);
    if (current == threads_.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    current->second.state = ThreadState::Waiting;
    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    current->second.context = suspended;
    end_waiters_[uid].push_back(
        ThreadWaiter{current_uid_, status_pointer, suspended});

    if (!activate_next_thread(ctx, "wait-thread-end")) {
        runtime.stop("PSP scheduler deadlock waiting for thread " +
                     std::to_string(uid));
    }
}

void SchedulerFeature::sleep_thread(psprecomp::Runtime &runtime,
                                    psprecomp::AllegrexContext &ctx) {
    auto current = threads_.find(current_uid_);
    if (current == threads_.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    const bool movie_eof = callbacks_.movie_video_eof != nullptr &&
                           callbacks_.movie_video_eof();
    if (movie_eof && ctx.gpr[31] == 0x08B17FD8u &&
        ctx.gpr[18] != 0u && runtime.memory().contains(ctx.gpr[18], 4u)) {
        // Module queue pump: restore the list head it cleared before its
        // sleep, then use a short time slice instead of an indefinite sleep
        // so the cooperative scheduler can keep the movie->title task loop
        // moving once no other guest thread wakes the pump.
        runtime.memory().store32(ctx.gpr[18], ctx.gpr[20]);
        delay_current_thread(runtime, ctx, 1000u);
        return;
    }
    current->second.state = ThreadState::Sleeping;
    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    current->second.context = suspended;
    if (!activate_next_thread(ctx, "sleep-thread")) {
        runtime.stop("All PSP threads are sleeping");
    }
}

bool SchedulerFeature::wake_thread_by_name(const char *name) {
    for (auto &[uid, thread] : threads_) {
        if (thread.name != name || thread.state != ThreadState::Sleeping)
            continue;
        psprecomp::AllegrexContext context = thread.context;
        context.set_gpr(2, 0u);
        enqueue_thread(uid, context);
        return true;
    }
    return false;
}

void SchedulerFeature::wakeup_thread(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx) {
    std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    if (uid == 0) uid = current_uid_;
    const auto thread = threads_.find(uid);
    if (thread == threads_.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    if (thread->second.state != ThreadState::Sleeping) {
        ctx.set_gpr(2, 0x800201A2u);
        return;
    }
    // The libfont PRX is an encrypted ~SCE module, so its entry cannot be
    // AOT-executed. Complete its module request from the dispatcher wake, but
    // only after the title task has run (title.pmf open / MpegPlayer present).
    // Completing it earlier releases user_main into the frame manager and
    // skips the title.arc/title.pmf load entirely.
    if (thread->second.name == "ModuleDispatcher" &&
        callbacks_.movie_player_present != nullptr &&
        callbacks_.movie_player_present()) {
        const std::uint32_t object = ctx.gpr[16];
        if (object != 0u && runtime.memory().contains(object + 8u, 8u) &&
            runtime.memory().load32(object + 8u) ==
                static_cast<std::uint32_t>(uid) &&
            runtime.memory().load32(object + 12u) == 2u) {
            runtime.memory().store32(object + 12u, 1u);
        }
    }
    psprecomp::AllegrexContext context = thread->second.context;
    context.set_gpr(2, 0u);
    enqueue_thread(uid, context);
    ctx.set_gpr(2, 0u);
}

void SchedulerFeature::initialize(psprecomp::Runtime &runtime) {
    s_active_ = this;
    threads_.clear();
    ready_.clear();
    end_waiters_.clear();
    current_uid_ = 0;
    next_uid_ = 1;
    next_stack_top_ = kUserRamTop - kModuleStackSize;
    now_us_ = 0;
    next_sequence_ = 1;
    next_vblank_us_ = 16683u;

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
    current_uid_ = 0;

    psprecomp::set_runtime_thread_identity(0, "module_start");
    runtime.register_function(kThreadReturnPc,
                              &SchedulerFeature::thread_return_trampoline_entry,
                              "tow1_thread_return");
}

const char *SchedulerFeature::thread_state_name(ThreadState state) const {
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

void SchedulerFeature::report_state(std::ostream &out) const {
    out << "[tow1] thread states:\n";
    for (const auto &[uid, thread] : threads_) {
        out << "  uid=" << uid << " name=\"" << thread.name
            << "\" state=" << thread_state_name(thread.state)
            << " priority=" << thread.priority
            << " pc=" << psprecomp::hex32(thread.context.pc)
            << " ra=" << psprecomp::hex32(thread.context.gpr[31])
            << " sp=" << psprecomp::hex32(thread.context.gpr[29])
            << " s0=" << psprecomp::hex32(thread.context.gpr[16])
            << " s1=" << psprecomp::hex32(thread.context.gpr[17])
            << " s2=" << psprecomp::hex32(thread.context.gpr[18])
            << " s3=" << psprecomp::hex32(thread.context.gpr[19]) << "\n";
    }
}

void SchedulerFeature::register_hle(psprecomp::Runtime &runtime) {
    // Coherent host memory makes cache maintenance a no-op.
    for (const std::uint32_t nid : {0x79D1C3FAu, 0xB435DEC5u, 0xBFA98062u,
                                    0x34B9FA9Eu, 0x3EE30821u}) {
        runtime.register_hle("UtilsForUser", nid,
            [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
                ctx.set_gpr(2, 0u);
            });
    }
    runtime.register_hle("UtilsForUser", 0x91E4F6A7u, // sceKernelLibcClock
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(now_us_));
        });
    runtime.register_hle("UtilsForUser", 0x27CC57F0u, // sceKernelLibcTime
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t seconds =
                static_cast<std::uint32_t>(now_us_ / 1000000u);
            if (ctx.gpr[4] != 0u && rt.memory().contains(ctx.gpr[4], 4u))
                rt.memory().store32(ctx.gpr[4], seconds);
            ctx.set_gpr(2, seconds);
        });
    runtime.register_hle("UtilsForUser", 0x71EC4271u, // sceKernelLibcGettimeofday
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t seconds =
                static_cast<std::uint32_t>(now_us_ / 1000000u);
            const std::uint32_t microseconds =
                static_cast<std::uint32_t>(now_us_ % 1000000u);
            if (ctx.gpr[4] != 0u && rt.memory().contains(ctx.gpr[4], 8u)) {
                rt.memory().store32(ctx.gpr[4], seconds);
                rt.memory().store32(ctx.gpr[4] + 4u, microseconds);
            }
            ctx.set_gpr(2, 0u);
        });

    runtime.register_hle("Kernel_Library", 0x092968F4u, // sceKernelCpuSuspendIntr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("Kernel_Library", 0x5F10D406u, // sceKernelCpuResumeIntr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });

    runtime.register_hle("ThreadManForUser", 0xE1619D7Cu, // sceKernelSysClock2USecWide
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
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
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, ctx.gpr[4]);
            ctx.set_gpr(3, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x369ED59Du, // sceKernelGetSystemTimeLow
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(now_us_));
        });
    runtime.register_hle("ThreadManForUser", 0x82BC5777u, // sceKernelGetSystemTimeWide
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(now_us_));
            ctx.set_gpr(3, static_cast<std::uint32_t>(now_us_ >> 32u));
        });

    runtime.register_hle("ThreadManForUser", 0x9ACE131Eu, // sceKernelSleepThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            sleep_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0xD59EAD2Fu, // sceKernelWakeupThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            wakeup_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0xAA73C935u, // sceKernelExitThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (auto current = threads_.find(current_uid_);
                current != threads_.end()) {
                current->second.exit_status = ctx.gpr[4];
            }
            complete_current_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x840E8133u, // sceKernelWaitThreadEndCB
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            wait_thread_end(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0xEA748E31u, // sceKernelChangeCurrentThreadAttr
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t attributes = ctx.gpr[4];
            const std::uint32_t mask = ctx.gpr[5];
            const auto current = threads_.find(current_uid_);
            if (current != threads_.end()) {
                current->second.attributes =
                    (current->second.attributes & ~mask) | (attributes & mask);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x71BC9871u, // sceKernelChangeThreadPriority
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
            if (uid == 0) uid = current_uid_;
            const auto thread = threads_.find(uid);
            if (thread == threads_.end()) {
                ctx.set_gpr(2, 0x80020198u);
                return;
            }
            thread->second.priority = ctx.gpr[5];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x446D8DE6u, // sceKernelCreateThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            create_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0xF475845Du, // sceKernelStartThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            start_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x809CE29Bu, // sceKernelExitDeleteThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (auto current = threads_.find(current_uid_);
                current != threads_.end()) {
                current->second.exit_status = ctx.gpr[4];
            }
            complete_current_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x9FA03CD3u, // sceKernelDeleteThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (tow1::env_present("PSPRECOMP_TOW1_EXIT_DIAG")) {
                std::cerr << "[tow1-exit] DeleteThread uid=" << current_uid_
                          << " pc=" << psprecomp::hex32(ctx.pc)
                          << " ra=" << psprecomp::hex32(ctx.gpr[31])
                          << " a0=" << psprecomp::hex32(ctx.gpr[4])
                          << " now=" << now_us_ << "\n";
            }
            delete_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x293B45B8u, // sceKernelGetThreadId
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(current_uid_));
        });
    runtime.register_hle("ThreadManForUser", 0xCEADEB47u, // sceKernelDelayThread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            delay_current_thread(rt, ctx, ctx.gpr[4]);
        });
    runtime.register_hle("ThreadManForUser", 0x68DA9E36u, // sceKernelDelayThreadCB
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            delay_current_thread(rt, ctx, ctx.gpr[4]);
        });
    runtime.register_hle("ThreadManForUser", 0x278C0DF5u, // sceKernelWaitThreadEnd
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            wait_thread_end(rt, ctx);
        });

    const std::uint64_t interval = timeslice_interval();
    if (interval != 0u) {
        psprecomp::set_runtime_starvation_hook(
            &SchedulerFeature::starvation_preempt_entry, interval);
    }
}

} // namespace tow1::features::scheduler
