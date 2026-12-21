// Kernel object tables and their ThreadMan/SysMem/sceSuspend imports for ToW1.
//
// See tow1_kernel_objects.hpp for the table semantics, scheduler callback seam
// and environment knobs. Every wait path builds a waiter record before asking
// the scheduler callback to suspend the current thread.
#include "tow1_kernel_objects.hpp"

#include "tow1_env.hpp"

#include "features/tow1_intro_movie.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace tow1::features::kernel_objects {

bool KernelObjectsFeature::thread_diag() {
    static const bool enabled = tow1::env_present("PSPRECOMP_THREAD_DIAG");
    return enabled;
}

void KernelObjectsFeature::set_callbacks(const Callbacks &callbacks) {
    callbacks_ = callbacks;
}

void KernelObjectsFeature::initialize(std::uint32_t user_arena_start) {
    partitions_ = PartitionTable{};
    partitions_.next_address = (user_arena_start + 0xFFu) & ~0xFFu;
    fixed_pools_.clear();
    next_fixed_pool_ = 0x2000;
    semaphores_.clear();
    next_semaphore_uid_ = 0x200;
    sleep_semaphore_uid_ = -1;
    callbacks_table_.clear();
    next_callback_uid_ = 0x300;
    mutexes_.clear();
    next_mutex_uid_ = 0x400;
    event_flags_.clear();
    next_event_flag_uid_ = 0x500;
    mbxs_.clear();
    next_mbx_uid_ = 0x600;
    volatile_memory_locked_ = false;
}

std::uint32_t KernelObjectsFeature::next_partition_address() const {
    return partitions_.next_address;
}

void KernelObjectsFeature::signal_sleep_semaphore_for_vblank() {
    if (sleep_semaphore_uid_ < 0) return;
    const auto semaphore = semaphores_.find(sleep_semaphore_uid_);
    if (semaphore == semaphores_.end() || semaphore->second.waiters.empty())
        return;
    SemaphoreWaiter waiter = semaphore->second.waiters.front();
    semaphore->second.waiters.erase(semaphore->second.waiters.begin());
    psprecomp::AllegrexContext context = waiter.context;
    context.set_gpr(2, 0u);
    if (callbacks_.enqueue_thread != nullptr)
        callbacks_.enqueue_thread(waiter.uid, context);
}

void KernelObjectsFeature::report_state(std::ostream &out) const {
    out << "[tow1] semaphores:\n";
    for (const auto &[uid, semaphore] : semaphores_) {
        out << "  uid=" << uid << " name=\"" << semaphore.name
            << "\" value=" << semaphore.value
            << " waiters=" << semaphore.waiters.size() << "\n";
    }
    out << "[tow1] mutexes:\n";
    for (const auto &[uid, mutex] : mutexes_) {
        out << "  uid=" << uid << " name=\"" << mutex.name
            << "\" owner=" << mutex.owner << " count=" << mutex.count
            << " waiters=" << mutex.waiters.size() << "\n";
    }
    out << "[tow1] mailboxes:\n";
    for (const auto &[uid, mbx] : mbxs_) {
        out << "  uid=" << uid << " name=\"" << mbx.name
            << "\" messages=" << mbx.messages.size()
            << " waiters=" << mbx.waiters.size() << "\n";
    }
}

bool KernelObjectsFeature::event_flag_satisfied(
    std::uint32_t pattern, const EventFlagWaiter &waiter) {
    const bool and_mode = (waiter.mode & 1u) != 0u;
    return and_mode ? ((pattern & waiter.bits) == waiter.bits)
                    : ((pattern & waiter.bits) != 0u);
}

void KernelObjectsFeature::wake_event_flag_waiters(
    psprecomp::Runtime &runtime, EventFlagRecord &flag) {
    auto waiter = flag.waiters.begin();
    while (waiter != flag.waiters.end()) {
        if (!event_flag_satisfied(flag.pattern, *waiter)) {
            ++waiter;
            continue;
        }
        if (waiter->output_pointer != 0u &&
            runtime.memory().contains(waiter->output_pointer, 4u)) {
            runtime.memory().store32(waiter->output_pointer, flag.pattern);
        }
        if ((waiter->mode & 4u) != 0u) flag.pattern &= ~waiter->bits; // CLEAR
        psprecomp::AllegrexContext context = waiter->context;
        context.set_gpr(2, 0u);
        if (callbacks_.enqueue_thread != nullptr)
            callbacks_.enqueue_thread(waiter->uid, context);
        waiter = flag.waiters.erase(waiter);
    }
}

void KernelObjectsFeature::create_event_flag(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t name_pointer = ctx.gpr[4];
    const std::uint32_t initial = ctx.gpr[6];
    std::string name = "event";
    if (name_pointer != 0u && runtime.memory().contains(name_pointer, 1u)) {
        name = runtime.memory().read_c_string(name_pointer, 128u);
    }
    const std::int32_t uid = next_event_flag_uid_++;
    EventFlagRecord record{};
    record.name = std::move(name);
    record.pattern = initial;
    event_flags_.emplace(uid, std::move(record));
    if (thread_diag()) {
        std::cerr << "[tow1] create event flag uid=" << uid << " name=\""
                  << event_flags_[uid].name << "\" pattern="
                  << psprecomp::hex32(initial) << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void KernelObjectsFeature::set_event_flag(psprecomp::Runtime &runtime,
                                          psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto flag = event_flags_.find(uid);
    if (flag == event_flags_.end()) {
        ctx.set_gpr(2, 0x8002019Au);
        return;
    }
    flag->second.pattern |= ctx.gpr[5];
    wake_event_flag_waiters(runtime, flag->second);
    ctx.set_gpr(2, 0u);
}

void KernelObjectsFeature::clear_event_flag(psprecomp::Runtime &,
                                            psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto flag = event_flags_.find(uid);
    if (flag == event_flags_.end()) {
        ctx.set_gpr(2, 0x8002019Au);
        return;
    }
    flag->second.pattern &= ~ctx.gpr[5];
    ctx.set_gpr(2, 0u);
}

void KernelObjectsFeature::wait_event_flag(psprecomp::Runtime &runtime,
                                           psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto flag = event_flags_.find(uid);
    if (flag == event_flags_.end()) {
        ctx.set_gpr(2, 0x8002019Au);
        return;
    }
    EventFlagWaiter waiter{};
    waiter.uid = callbacks_.current_uid != nullptr ? callbacks_.current_uid() : 0;
    waiter.bits = ctx.gpr[5];
    waiter.mode = ctx.gpr[6];
    waiter.output_pointer = ctx.gpr[7];
    if (event_flag_satisfied(flag->second.pattern, waiter)) {
        if (waiter.output_pointer != 0u &&
            runtime.memory().contains(waiter.output_pointer, 4u)) {
            runtime.memory().store32(waiter.output_pointer, flag->second.pattern);
        }
        if ((waiter.mode & 4u) != 0u) flag->second.pattern &= ~waiter.bits;
        ctx.set_gpr(2, 0u);
        return;
    }

    if (callbacks_.current_thread_exists == nullptr ||
        !callbacks_.current_thread_exists()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    waiter.context = suspended;
    flag->second.waiters.push_back(waiter);
    const std::string deadlock =
        "PSP scheduler deadlock waiting for event flag " + std::to_string(uid);
    if (callbacks_.suspend_current_thread != nullptr)
        callbacks_.suspend_current_thread(runtime, ctx, suspended,
                                          "wait-event-flag", deadlock.c_str());
}

void KernelObjectsFeature::refer_event_flag_status(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t status_pointer = ctx.gpr[5];
    const auto flag = event_flags_.find(uid);
    if (flag == event_flags_.end() || status_pointer == 0u ||
        !runtime.memory().contains(status_pointer, 52u)) {
        ctx.set_gpr(2, 0x80020132u); // SCE_KERNEL_ERROR_UNKNOWN_EVFID
        return;
    }
    runtime.memory().zero(status_pointer, 52u);
    runtime.memory().store32(status_pointer + 0u, 52u);
    std::string name = flag->second.name;
    if (name.size() > 31u) name.resize(31u);
    if (!name.empty())
        runtime.memory().copy_in(status_pointer + 4u,
            std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t *>(name.data()), name.size()));
    runtime.memory().store32(status_pointer + 36u, 0u);
    runtime.memory().store32(status_pointer + 40u, flag->second.pattern);
    runtime.memory().store32(status_pointer + 44u, flag->second.pattern);
    runtime.memory().store32(status_pointer + 48u,
                             static_cast<std::uint32_t>(flag->second.waiters.size()));
    if (features::intro_movie::IntroMovieFeature::diag_enabled()) {
        static std::uint32_t logged = 0u;
        if (logged < 20u) {
            ++logged;
            std::cerr << "[tow1-mpeg] event-flag uid=" << uid
                      << " name=\"" << flag->second.name << "\""
                      << " pattern=" << psprecomp::hex32(flag->second.pattern)
                      << "\n";
        }
    }
    ctx.set_gpr(2, 0u);
}

void KernelObjectsFeature::delete_event_flag(psprecomp::Runtime &,
                                             psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto flag = event_flags_.find(uid);
    if (flag == event_flags_.end()) {
        ctx.set_gpr(2, 0x8002019Au);
        return;
    }
    for (EventFlagWaiter &waiter : flag->second.waiters) {
        psprecomp::AllegrexContext context = waiter.context;
        context.set_gpr(2, 0x800201A7u);
        if (callbacks_.enqueue_thread != nullptr)
            callbacks_.enqueue_thread(waiter.uid, context);
    }
    event_flags_.erase(flag);
    ctx.set_gpr(2, 0u);
}

void KernelObjectsFeature::create_mbx(psprecomp::Runtime &runtime,
                                      psprecomp::AllegrexContext &ctx) {
    const std::uint32_t name_pointer = ctx.gpr[4];
    std::string name = "mbx";
    if (name_pointer != 0u && runtime.memory().contains(name_pointer, 1u)) {
        name = runtime.memory().read_c_string(name_pointer, 128u);
    }
    const std::int32_t uid = next_mbx_uid_++;
    MbxRecord record{};
    record.name = std::move(name);
    mbxs_.emplace(uid, std::move(record));
    if (thread_diag()) {
        std::cerr << "[tow1] create mbx uid=" << uid << " name=\""
                  << mbxs_[uid].name << "\"\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void KernelObjectsFeature::send_mbx(psprecomp::Runtime &runtime,
                                    psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t message = ctx.gpr[5];
    const auto mbx = mbxs_.find(uid);
    if (mbx == mbxs_.end()) {
        ctx.set_gpr(2, 0x8002019Bu);
        return;
    }
    if (!mbx->second.waiters.empty()) {
        MbxWaiter waiter = mbx->second.waiters.front();
        mbx->second.waiters.erase(mbx->second.waiters.begin());
        if (waiter.output_pointer != 0u &&
            runtime.memory().contains(waiter.output_pointer, 4u)) {
            runtime.memory().store32(waiter.output_pointer, message);
        }
        psprecomp::AllegrexContext context = waiter.context;
        context.set_gpr(2, 0u);
        if (callbacks_.enqueue_thread != nullptr)
            callbacks_.enqueue_thread(waiter.uid, context);
    } else {
        mbx->second.messages.push_back(message);
    }
    ctx.set_gpr(2, 0u);
}

void KernelObjectsFeature::receive_mbx(psprecomp::Runtime &runtime,
                                       psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t output_pointer = ctx.gpr[5];
    const auto mbx = mbxs_.find(uid);
    if (mbx == mbxs_.end()) {
        ctx.set_gpr(2, 0x8002019Bu);
        return;
    }
    if (!mbx->second.messages.empty()) {
        const std::uint32_t message = mbx->second.messages.front();
        mbx->second.messages.pop_front();
        if (output_pointer != 0u && runtime.memory().contains(output_pointer, 4u)) {
            runtime.memory().store32(output_pointer, message);
        }
        ctx.set_gpr(2, 0u);
        return;
    }

    const std::uint32_t timeout_pointer = ctx.gpr[6];
    if (timeout_pointer != 0u && runtime.memory().contains(timeout_pointer, 4u) &&
        runtime.memory().load32(timeout_pointer) == 0u) {
        ctx.set_gpr(2, 0x800201A8u); // MBOX_EMPTY for a zero timeout
        return;
    }

    if (callbacks_.current_thread_exists == nullptr ||
        !callbacks_.current_thread_exists()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    const std::int32_t current = callbacks_.current_uid != nullptr
        ? callbacks_.current_uid() : 0;
    mbx->second.waiters.push_back(MbxWaiter{current, output_pointer, suspended});
    const std::string deadlock =
        "PSP scheduler deadlock waiting for mailbox " + std::to_string(uid);
    if (callbacks_.suspend_current_thread != nullptr)
        callbacks_.suspend_current_thread(runtime, ctx, suspended,
                                          "receive-mbx", deadlock.c_str());
}

void KernelObjectsFeature::poll_mbx(psprecomp::Runtime &runtime,
                                    psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t output_pointer = ctx.gpr[5];
    const auto mbx = mbxs_.find(uid);
    if (mbx == mbxs_.end()) {
        ctx.set_gpr(2, 0x8002019Bu);
        return;
    }
    if (mbx->second.messages.empty()) {
        ctx.set_gpr(2, 0x800201A8u);
        return;
    }
    const std::uint32_t message = mbx->second.messages.front();
    mbx->second.messages.pop_front();
    if (output_pointer != 0u && runtime.memory().contains(output_pointer, 4u)) {
        runtime.memory().store32(output_pointer, message);
    }
    ctx.set_gpr(2, 0u);
}

void KernelObjectsFeature::delete_mbx(psprecomp::Runtime &,
                                      psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto mbx = mbxs_.find(uid);
    if (mbx == mbxs_.end()) {
        ctx.set_gpr(2, 0x8002019Bu);
        return;
    }
    for (MbxWaiter &waiter : mbx->second.waiters) {
        psprecomp::AllegrexContext context = waiter.context;
        context.set_gpr(2, 0x800201A7u);
        if (callbacks_.enqueue_thread != nullptr)
            callbacks_.enqueue_thread(waiter.uid, context);
    }
    mbxs_.erase(mbx);
    ctx.set_gpr(2, 0u);
}

void KernelObjectsFeature::create_mutex(psprecomp::Runtime &runtime,
                                        psprecomp::AllegrexContext &ctx) {
    const std::uint32_t name_pointer = ctx.gpr[4];
    const std::int32_t initial = static_cast<std::int32_t>(ctx.gpr[6]);
    if (initial < 0) {
        ctx.set_gpr(2, 0x80020199u);
        return;
    }
    std::string name = "mutex";
    if (name_pointer != 0u && runtime.memory().contains(name_pointer, 1u)) {
        name = runtime.memory().read_c_string(name_pointer, 128u);
    }
    const std::int32_t uid = next_mutex_uid_++;
    MutexRecord record{};
    record.name = std::move(name);
    // ToW1's MemoryMutex is created with initCount=1 and then locked/unlocked by
    // the main thread as if 1 were an available count rather than ownership.
    // Treating it as pre-owned deadlocks ModuleDispatcher. Keep this profile
    // default; PSPRECOMP_TOW1_OWNED_MUTEX=1 restores strict PSP ownership.
    const bool unowned_on_create =
        !tow1::env_present("PSPRECOMP_TOW1_OWNED_MUTEX");
    const std::int32_t creator = callbacks_.current_uid != nullptr
        ? callbacks_.current_uid() : 0;
    record.count = unowned_on_create ? 0 : initial;
    record.owner = (!unowned_on_create && initial > 0) ? creator : -1;
    mutexes_.emplace(uid, std::move(record));
    if (thread_diag()) {
        std::cerr << "[tow1] create mutex uid=" << uid << " name=\""
                  << mutexes_[uid].name << "\" count=" << initial << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void KernelObjectsFeature::lock_mutex(psprecomp::Runtime &runtime,
                                      psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    const auto mutex = mutexes_.find(uid);
    if (mutex == mutexes_.end() || count <= 0) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    const std::int32_t current = callbacks_.current_uid != nullptr
        ? callbacks_.current_uid() : 0;
    if (mutex->second.owner == -1 || mutex->second.owner == current) {
        mutex->second.owner = current;
        mutex->second.count += count;
        ctx.set_gpr(2, 0u);
        return;
    }
    if (callbacks_.current_thread_exists == nullptr ||
        !callbacks_.current_thread_exists()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    mutex->second.waiters.push_back(MutexWaiter{current, count, suspended});
    const std::string deadlock =
        "PSP scheduler deadlock waiting for mutex " + std::to_string(uid);
    if (callbacks_.suspend_current_thread != nullptr)
        callbacks_.suspend_current_thread(runtime, ctx, suspended,
                                          "lock-mutex", deadlock.c_str());
}

void KernelObjectsFeature::unlock_mutex(psprecomp::Runtime &,
                                        psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    const auto mutex = mutexes_.find(uid);
    const std::int32_t current = callbacks_.current_uid != nullptr
        ? callbacks_.current_uid() : 0;
    if (mutex == mutexes_.end() || count <= 0 ||
        mutex->second.owner != current) {
        ctx.set_gpr(2, 0x800201A3u); // NOT_MUTEX_OWNER
        return;
    }
    mutex->second.count -= count;
    if (mutex->second.count <= 0) {
        mutex->second.count = 0;
        mutex->second.owner = -1;
        if (!mutex->second.waiters.empty()) {
            MutexWaiter waiter = mutex->second.waiters.front();
            mutex->second.waiters.erase(mutex->second.waiters.begin());
            mutex->second.owner = waiter.uid;
            mutex->second.count = waiter.count;
            psprecomp::AllegrexContext context = waiter.context;
            context.set_gpr(2, 0u);
            if (callbacks_.enqueue_thread != nullptr)
                callbacks_.enqueue_thread(waiter.uid, context);
        }
    }
    ctx.set_gpr(2, 0u);
}

void KernelObjectsFeature::delete_mutex(psprecomp::Runtime &,
                                        psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto mutex = mutexes_.find(uid);
    if (mutex == mutexes_.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    for (MutexWaiter &waiter : mutex->second.waiters) {
        psprecomp::AllegrexContext context = waiter.context;
        context.set_gpr(2, 0x800201A7u); // WAIT_DELETE
        if (callbacks_.enqueue_thread != nullptr)
            callbacks_.enqueue_thread(waiter.uid, context);
    }
    mutexes_.erase(mutex);
    ctx.set_gpr(2, 0u);
}

void KernelObjectsFeature::create_callback(psprecomp::Runtime &runtime,
                                           psprecomp::AllegrexContext &ctx) {
    const std::uint32_t name_pointer = ctx.gpr[4];
    const std::uint32_t function = ctx.gpr[6];
    const std::uint32_t argument = ctx.gpr[7];
    // A null function is legal: the object exists but notification is a no-op.
    // ToW1 creates such a callback as a boot-time checkpoint.
    std::string name = "callback";
    if (name_pointer != 0u && runtime.memory().contains(name_pointer, 1u)) {
        name = runtime.memory().read_c_string(name_pointer, 128u);
    }
    const std::int32_t uid = next_callback_uid_++;
    const std::int32_t owner = callbacks_.current_uid != nullptr
        ? callbacks_.current_uid() : 0;
    callbacks_table_.emplace(uid, CallbackRecord{std::move(name), function,
                                                 argument, owner});
    if (thread_diag()) {
        std::cerr << "[tow1] create callback uid=" << uid << " name=\""
                  << callbacks_table_[uid].name << "\" function="
                  << psprecomp::hex32(function) << " arg="
                  << psprecomp::hex32(argument) << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void KernelObjectsFeature::delete_callback(psprecomp::Runtime &,
                                           psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, callbacks_table_.erase(uid) == 1u ? 0u : 0x80020198u);
}

void KernelObjectsFeature::create_semaphore(psprecomp::Runtime &runtime,
                                            psprecomp::AllegrexContext &ctx) {
    const std::uint32_t name_pointer = ctx.gpr[4];
    const std::int32_t initial = static_cast<std::int32_t>(ctx.gpr[6]);
    const std::int32_t maximum = static_cast<std::int32_t>(ctx.gpr[7]);
    if (maximum <= 0 || initial < 0 || initial > maximum) {
        ctx.set_gpr(2, 0x80020199u);
        return;
    }
    std::string name = "sema";
    if (name_pointer != 0u && runtime.memory().contains(name_pointer, 1u)) {
        name = runtime.memory().read_c_string(name_pointer, 128u);
    }
    const std::int32_t uid = next_semaphore_uid_++;
    if (name == "SleepSema") sleep_semaphore_uid_ = uid;
    semaphores_.emplace(uid, SemaphoreRecord{std::move(name), initial, maximum, {}});
    if (thread_diag()) {
        std::cerr << "[tow1] create sema uid=" << uid << " name=\""
                  << semaphores_[uid].name << "\" value=" << initial
                  << " max=" << maximum << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void KernelObjectsFeature::wait_semaphore(psprecomp::Runtime &runtime,
                                          psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    const auto semaphore = semaphores_.find(uid);
    if (semaphore == semaphores_.end() || count <= 0 ||
        count > semaphore->second.maximum) {
        ctx.set_gpr(2, 0x80020199u);
        return;
    }
    if (semaphore->second.value >= count) {
        semaphore->second.value -= count;
        ctx.set_gpr(2, 0u);
        return;
    }

    const std::uint32_t timeout_pointer = ctx.gpr[6];
    if (timeout_pointer != 0u && runtime.memory().contains(timeout_pointer, 4u) &&
        runtime.memory().load32(timeout_pointer) == 0u) {
        ctx.set_gpr(2, 0x800201A8u); // SEMA_ZERO for a zero timeout
        return;
    }

    if (callbacks_.current_thread_exists == nullptr ||
        !callbacks_.current_thread_exists()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    const std::int32_t current = callbacks_.current_uid != nullptr
        ? callbacks_.current_uid() : 0;
    semaphore->second.waiters.push_back(
        SemaphoreWaiter{current, count, suspended});
    const std::string deadlock =
        "PSP scheduler deadlock waiting for semaphore " + std::to_string(uid);
    if (callbacks_.suspend_current_thread != nullptr)
        callbacks_.suspend_current_thread(runtime, ctx, suspended,
                                          "wait-sema", deadlock.c_str());
}

void KernelObjectsFeature::signal_semaphore(psprecomp::Runtime &,
                                            psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    const auto semaphore = semaphores_.find(uid);
    if (semaphore == semaphores_.end() || count <= 0) {
        ctx.set_gpr(2, 0x80020199u);
        return;
    }
    semaphore->second.value = std::min(semaphore->second.maximum,
                                       semaphore->second.value + count);

    auto waiter = semaphore->second.waiters.begin();
    while (waiter != semaphore->second.waiters.end()) {
        if (semaphore->second.value < waiter->count) {
            ++waiter;
            continue;
        }
        semaphore->second.value -= waiter->count;
        psprecomp::AllegrexContext context = waiter->context;
        context.set_gpr(2, 0u);
        if (callbacks_.enqueue_thread != nullptr)
            callbacks_.enqueue_thread(waiter->uid, context);
        waiter = semaphore->second.waiters.erase(waiter);
    }
    ctx.set_gpr(2, 0u);
}

void KernelObjectsFeature::poll_semaphore(psprecomp::Runtime &,
                                          psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    const auto semaphore = semaphores_.find(uid);
    if (semaphore == semaphores_.end() || count <= 0) {
        ctx.set_gpr(2, 0x80020199u);
        return;
    }
    if (semaphore->second.value < count) {
        ctx.set_gpr(2, 0x800201A8u);
        return;
    }
    semaphore->second.value -= count;
    ctx.set_gpr(2, 0u);
}

void KernelObjectsFeature::delete_semaphore(psprecomp::Runtime &,
                                            psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto semaphore = semaphores_.find(uid);
    if (semaphore == semaphores_.end()) {
        ctx.set_gpr(2, 0x80020199u);
        return;
    }
    for (SemaphoreWaiter &waiter : semaphore->second.waiters) {
        psprecomp::AllegrexContext context = waiter.context;
        context.set_gpr(2, 0x800201A7u); // WAIT_DELETE
        if (callbacks_.enqueue_thread != nullptr)
            callbacks_.enqueue_thread(waiter.uid, context);
    }
    semaphores_.erase(semaphore);
    ctx.set_gpr(2, 0u);
}

void KernelObjectsFeature::register_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("SysMemUserForUser", 0x7591C7DBu, // sceKernelSetCompiledSdkVersion
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("SysMemUserForUser", 0xF77D77CBu, // sceKernelSetCompilerVersion
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("SysMemUserForUser", 0x13A5ABEFu, // sceKernelPrintf
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t format_pointer = ctx.gpr[4];
            if (format_pointer != 0u && rt.memory().contains(format_pointer, 1u)) {
                std::cerr << "[guest printf] "
                          << rt.memory().read_c_string(format_pointer, 512u) << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("SysMemUserForUser", 0x237DBD4Fu, // sceKernelAllocPartitionMemory
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t name_pointer = ctx.gpr[5];
            const std::uint32_t size = ctx.gpr[7];
            constexpr std::uint32_t alignment = 0x100u;
            const std::uint32_t aligned_size =
                (size + alignment - 1u) & ~(alignment - 1u);
            const std::uint32_t address =
                (partitions_.next_address + alignment - 1u) & ~(alignment - 1u);
            const std::uint32_t stack_top =
                callbacks_.next_stack_top != nullptr
                    ? callbacks_.next_stack_top() : 0x0A000000u;
            if (aligned_size == 0u ||
                !rt.memory().contains(address, aligned_size) ||
                address + aligned_size > stack_top) {
                ctx.set_gpr(2, 0x80020190u); // NO_MEMORY
                return;
            }
            std::string name = "partition";
            if (name_pointer != 0u && rt.memory().contains(name_pointer, 1u)) {
                name = rt.memory().read_c_string(name_pointer, 128u);
            }
            rt.memory().zero(address, aligned_size);
            if (callbacks_.on_partition_alloc != nullptr)
                callbacks_.on_partition_alloc(rt, aligned_size);
            const std::int32_t uid = partitions_.next_uid++;
            partitions_.blocks.emplace(
                uid, PartitionBlock{name, address, aligned_size});
            partitions_.next_address = address + aligned_size;
            if (thread_diag() ||
                tow1::env_present("PSPRECOMP_PARTITION_DIAG")) {
                std::cerr << "[tow1] partition alloc uid=" << uid
                          << " name=\"" << name << "\" addr="
                          << psprecomp::hex32(address) << " size="
                          << psprecomp::hex32(aligned_size) << " next="
                          << psprecomp::hex32(partitions_.next_address)
                          << " stack_top=" << psprecomp::hex32(stack_top)
                          << "\n";
            }
            ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
        });
    runtime.register_hle("SysMemUserForUser", 0x9D9A5BA1u, // sceKernelGetBlockHeadAddr
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            const auto block = partitions_.blocks.find(uid);
            ctx.set_gpr(2, block == partitions_.blocks.end()
                ? 0u : block->second.address);
        });
    runtime.register_hle("SysMemUserForUser", 0xB6D61D02u, // sceKernelFreePartitionMemory
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            ctx.set_gpr(2, partitions_.blocks.erase(uid) == 1u
                ? 0u : 0x800200CBu);
        });
    runtime.register_hle("SysMemUserForUser", 0xA291F107u, // sceKernelMaxFreeMemSize
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t low =
                (partitions_.next_address + 0xFFu) & ~0xFFu;
            const std::uint32_t high = (callbacks_.next_stack_top != nullptr
                ? callbacks_.next_stack_top() : 0x0A000000u) & ~0xFFu;
            ctx.set_gpr(2, high > low ? high - low : 0u);
        });

    runtime.register_hle("ThreadManForUser", 0xA66B0120u, // sceKernelReferEventFlagStatus
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            refer_event_flag_status(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x8125221Du, // sceKernelCreateMbx
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            create_mbx(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0xE9B3061Eu, // sceKernelSendMbx
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            send_mbx(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x18260574u, // sceKernelReceiveMbx
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            receive_mbx(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x0D81716Au, // sceKernelPollMbx
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            poll_mbx(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x86255ADAu, // sceKernelDeleteMbx
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            delete_mbx(rt, ctx);
        });

    runtime.register_hle("ThreadManForUser", 0x55C20A00u, // sceKernelCreateEventFlag
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            create_event_flag(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x1FB15A32u, // sceKernelSetEventFlag
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            set_event_flag(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x812346E4u, // sceKernelClearEventFlag
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            clear_event_flag(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x402FCF22u, // sceKernelWaitEventFlag
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            wait_event_flag(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0xEF9E4C70u, // sceKernelDeleteEventFlag
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            delete_event_flag(rt, ctx);
        });

    runtime.register_hle("ThreadManForUser", 0xB7D098C6u, // sceKernelCreateMutex
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            create_mutex(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0xB011B11Fu, // sceKernelLockMutex
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            lock_mutex(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x6B30100Fu, // sceKernelUnlockMutex
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            unlock_mutex(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0xF8170FBEu, // sceKernelDeleteMutex
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            delete_mutex(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0xC07BB470u, // sceKernelCreateFpl
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t size = ctx.gpr[7];
            const std::uint32_t blocks =
                rt.memory().contains(ctx.gpr[29], 0x14u)
                    ? rt.memory().load32(ctx.gpr[29] + 0x10u) : 0u;
            if (size == 0u || blocks == 0u || blocks > 4096u) {
                ctx.set_gpr(2, 0x800201A5u);
                return;
            }
            const std::uint64_t total = static_cast<std::uint64_t>(size) * blocks;
            const std::uint32_t address =
                (partitions_.next_address + 15u) & ~15u;
            const std::uint32_t stack_top = callbacks_.next_stack_top != nullptr
                ? callbacks_.next_stack_top() : 0x0A000000u;
            if (!rt.memory().contains(address, static_cast<std::size_t>(total)) ||
                address + total > stack_top) {
                ctx.set_gpr(2, 0x80020190u);
                return;
            }
            partitions_.next_address =
                address + static_cast<std::uint32_t>(total);
            const std::int32_t uid = next_fixed_pool_++;
            FixedPool pool;
            pool.block_size = size;
            pool.blocks.reserve(blocks);
            for (std::uint32_t index = 0u; index < blocks; ++index) {
                pool.blocks.push_back(address + index * size);
            }
            pool.used.assign(blocks, false);
            fixed_pools_.emplace(uid, std::move(pool));
            ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
        });
    runtime.register_hle("ThreadManForUser", 0xD979E9BFu, // sceKernelAllocateFpl
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const auto pool = fixed_pools_.find(
                static_cast<std::int32_t>(ctx.gpr[4]));
            if (pool == fixed_pools_.end() || ctx.gpr[5] == 0u ||
                !rt.memory().contains(ctx.gpr[5], 4u)) {
                ctx.set_gpr(2, 0x800201A5u);
                return;
            }
            for (std::size_t index = 0u; index < pool->second.used.size(); ++index) {
                if (!pool->second.used[index]) {
                    pool->second.used[index] = true;
                    rt.memory().store32(ctx.gpr[5], pool->second.blocks[index]);
                    ctx.set_gpr(2, 0u);
                    return;
                }
            }
            ctx.set_gpr(2, 0x800201A5u);
        });
    runtime.register_hle("ThreadManForUser", 0x623AE665u, // sceKernelTryAllocateFpl
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const auto pool = fixed_pools_.find(
                static_cast<std::int32_t>(ctx.gpr[4]));
            if (pool == fixed_pools_.end() || ctx.gpr[5] == 0u ||
                !rt.memory().contains(ctx.gpr[5], 4u)) {
                ctx.set_gpr(2, 0x800201A5u);
                return;
            }
            for (std::size_t index = 0u; index < pool->second.used.size(); ++index) {
                if (!pool->second.used[index]) {
                    pool->second.used[index] = true;
                    rt.memory().store32(ctx.gpr[5], pool->second.blocks[index]);
                    ctx.set_gpr(2, 0u);
                    return;
                }
            }
            ctx.set_gpr(2, 0x800201A5u);
        });
    runtime.register_hle("ThreadManForUser", 0xF6414A71u, // sceKernelFreeFpl
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto pool = fixed_pools_.find(
                static_cast<std::int32_t>(ctx.gpr[4]));
            if (pool != fixed_pools_.end()) {
                for (std::size_t index = 0u;
                     index < pool->second.blocks.size(); ++index) {
                    if (pool->second.blocks[index] == ctx.gpr[5]) {
                        pool->second.used[index] = false;
                        break;
                    }
                }
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0xED1410E0u, // sceKernelDeleteFpl
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            fixed_pools_.erase(static_cast<std::int32_t>(ctx.gpr[4]));
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0xE81CAF8Fu, // sceKernelCreateCallback
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            create_callback(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0xEDBA5844u, // sceKernelDeleteCallback
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            delete_callback(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x2A3D44FFu, // sceKernelGetCallbackCount
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0x349D6D6Cu, // sceKernelCheckCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0xD6DA4BA1u, // sceKernelCreateSema
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            create_semaphore(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x4E3A1105u, // sceKernelWaitSema
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            wait_semaphore(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x3F53E640u, // sceKernelSignalSema
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            signal_semaphore(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x58B1F937u, // sceKernelPollSema
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            poll_semaphore(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x28B6489Cu, // sceKernelDeleteSema
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            delete_semaphore(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x6D212BACu, // sceKernelWaitSemaCB
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            wait_semaphore(rt, ctx);
        });

    runtime.register_hle("sceSuspendForUser", 0x3E0271D3u, // sceKernelVolatileMemLock
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            constexpr std::uint32_t volatile_base = 0x08400000u;
            constexpr std::uint32_t volatile_size = 0x00400000u;
            if (ctx.gpr[4] != 0u) {
                ctx.set_gpr(2, 0x80000107u);
                return;
            }
            if (volatile_memory_locked_) {
                ctx.set_gpr(2, 0x80000021u);
                return;
            }
            if (!rt.memory().contains(volatile_base, volatile_size) ||
                !rt.memory().contains(ctx.gpr[5], 4u) ||
                !rt.memory().contains(ctx.gpr[6], 4u)) {
                ctx.set_gpr(2, 0x800200D3u);
                return;
            }
            rt.memory().store32(ctx.gpr[5], volatile_base);
            rt.memory().store32(ctx.gpr[6], volatile_size);
            rt.memory().zero(volatile_base, volatile_size);
            volatile_memory_locked_ = true;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSuspendForUser", 0xA569E425u, // sceKernelVolatileMemUnlock
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[4] != 0u) {
                ctx.set_gpr(2, 0x80000107u);
                return;
            }
            if (!volatile_memory_locked_) {
                ctx.set_gpr(2, 0x800201AEu);
                return;
            }
            volatile_memory_locked_ = false;
            ctx.set_gpr(2, 0u);
        });
}

} // namespace tow1::features::kernel_objects
