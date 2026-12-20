// PSP kernel synchronization objects implementation for the tow-2 profile.
#include "tow2_kernel_objects.hpp"

#include "tow2_env.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <iostream>
#include <limits>
#include <utility>

namespace tow2 {

namespace {
bool thread_diag() {
    static const bool enabled = tow2::env_present("PSPRECOMP_THREAD_DIAG");
    return enabled;
}

bool sound_diag() {
    static const bool enabled = tow2::env_present("PSPRECOMP_TOW2_SOUND_DIAG");
    return enabled;
}
} // namespace

KernelObjects::KernelObjects(Scheduler &scheduler) : scheduler_(scheduler) {}

void KernelObjects::reset() {
    semaphores_.clear();
    next_semaphore_uid_ = 0x200;
    sleep_semaphore_uid_ = -1;
    next_vblank_us_ = 16683u;
    callbacks_.clear();
    next_callback_uid_ = 0x300;
    mutexes_.clear();
    next_mutex_uid_ = 0x400;
    event_flags_.clear();
    next_event_flag_uid_ = 0x500;
    mbxs_.clear();
    next_mbx_uid_ = 0x600;
    sema_events_ = {};
    sema_event_count_ = 0u;
}

// ---------------------------------------------------------------------------
// Event flags
// ---------------------------------------------------------------------------

bool KernelObjects::event_flag_satisfied(std::uint32_t pattern,
                                         const EventFlagWaiter &waiter) const {
    const bool and_mode = (waiter.mode & 1u) != 0u;
    return and_mode ? ((pattern & waiter.bits) == waiter.bits)
                    : ((pattern & waiter.bits) != 0u);
}

void KernelObjects::wake_event_flag_waiters(psprecomp::Runtime &runtime,
                                            EventFlagRecord &flag) {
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
        if ((waiter->mode & 0x20u) != 0u) flag.pattern &= ~waiter->bits; // WAITCLEAR
        else if ((waiter->mode & 0x10u) != 0u) flag.pattern = 0u;         // WAITCLEARALL
        psprecomp::AllegrexContext context = waiter->context;
        context.set_gpr(2, 0u);
        scheduler_.enqueue_thread(waiter->uid, context);
        waiter = flag.waiters.erase(waiter);
    }
}

bool KernelObjects::signal_named_event_flag(psprecomp::Runtime &runtime,
                                            const std::string &name,
                                            std::uint32_t bits) {
    for (auto &[uid, flag] : event_flags_) {
        (void)uid;
        if (flag.name != name) continue;
        flag.pattern |= bits;
        wake_event_flag_waiters(runtime, flag);
        if (sound_diag()) {
            std::cerr << "[tow2-sound] signal \"" << name << "\" bits="
                      << psprecomp::hex32(bits) << " pattern="
                      << psprecomp::hex32(flag.pattern) << "\n";
        }
        return true;
    }
    return false;
}

bool KernelObjects::reset_named_event_flag(psprecomp::Runtime &runtime,
                                           const std::string &name,
                                           std::uint32_t pattern) {
    for (auto &[uid, flag] : event_flags_) {
        (void)uid;
        if (flag.name != name) continue;
        flag.pattern = pattern;
        wake_event_flag_waiters(runtime, flag);
        if (sound_diag()) {
            std::cerr << "[tow2-sound] reset \"" << name << "\" pattern="
                      << psprecomp::hex32(flag.pattern) << "\n";
        }
        return true;
    }
    return false;
}

void KernelObjects::evf_log(const char *op, std::uint32_t uid,
                            const EventFlagRecord &flag, std::uint32_t bits,
                            std::uint32_t mode, bool movie_video_eof) const {
    if (!sound_diag()) return;
    // Sets/clears are noisy; focus on the waits/polls.
    if (op[0] != 'w' && op[0] != 'p') return;
    const bool interesting =
        flag.name == "control_waitFlag" || flag.name == "cSoundEffect" ||
        flag.name == "cSoundMusic" || flag.name == "cSoundVoice" ||
        flag.name == "cOnMediaStream";
    if (!interesting) return;
    if (!movie_video_eof && flag.name != "control_waitFlag") return;
    static std::unordered_map<std::string, std::uint32_t> counts;
    auto &count = counts[flag.name];
    if (count >= 20u) return;
    ++count;
    std::cerr << "[tow2-sound] " << op << " uid=" << uid
              << " name=\"" << flag.name << "\" bits=" << psprecomp::hex32(bits)
              << " mode=" << psprecomp::hex32(mode)
              << " pattern=" << psprecomp::hex32(flag.pattern) << "\n";
}

void KernelObjects::hle_create_event_flag(psprecomp::Runtime &runtime,
                                          psprecomp::AllegrexContext &ctx) {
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
        std::cerr << "[tow2] create event flag uid=" << uid << " name=\""
                  << event_flags_[uid].name << "\" pattern="
                  << psprecomp::hex32(initial) << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void KernelObjects::hle_set_event_flag(psprecomp::Runtime &runtime,
                                       psprecomp::AllegrexContext &ctx,
                                       bool movie_video_eof) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto flag = event_flags_.find(uid);
    if (flag == event_flags_.end()) {
        ctx.set_gpr(2, 0x8002019Au);
        return;
    }
    flag->second.pattern |= ctx.gpr[5];
    evf_log("set", static_cast<std::uint32_t>(uid), flag->second, ctx.gpr[5], 0u,
            movie_video_eof);
    if (sound_diag() && flag->second.name == "cOnMediaStream") {
        static std::uint32_t logs = 0u;
        if (logs++ < 200u) {
            const Scheduler::ThreadRecord *current =
                scheduler_.find_thread(scheduler_.current_uid());
            std::cerr << "[tow2-sound] cOnMediaStream set bits="
                      << psprecomp::hex32(ctx.gpr[5])
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " uid=" << scheduler_.current_uid() << " thread=\""
                      << (current != nullptr ? current->name : "?")
                      << "\" pattern=" << psprecomp::hex32(flag->second.pattern) << "\n";
        }
    }
    wake_event_flag_waiters(runtime, flag->second);
    ctx.set_gpr(2, 0u);
}

void KernelObjects::hle_clear_event_flag(psprecomp::Runtime &,
                                         psprecomp::AllegrexContext &ctx,
                                         bool movie_video_eof) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto flag = event_flags_.find(uid);
    if (flag == event_flags_.end()) {
        ctx.set_gpr(2, 0x8002019Au);
        return;
    }
    flag->second.pattern &= ~ctx.gpr[5];
    evf_log("clear", static_cast<std::uint32_t>(uid), flag->second, ctx.gpr[5],
            0u, movie_video_eof);
    ctx.set_gpr(2, 0u);
}

void KernelObjects::hle_wait_event_flag(psprecomp::Runtime &runtime,
                                        psprecomp::AllegrexContext &ctx,
                                        bool movie_video_eof) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto flag = event_flags_.find(uid);
    if (flag == event_flags_.end()) {
        ctx.set_gpr(2, 0x8002019Au);
        return;
    }
    EventFlagWaiter waiter{};
    waiter.uid = scheduler_.current_uid();
    waiter.bits = ctx.gpr[5];
    waiter.mode = ctx.gpr[6];
    waiter.output_pointer = ctx.gpr[7];
    evf_log("wait", static_cast<std::uint32_t>(uid), flag->second, ctx.gpr[5],
            ctx.gpr[6], movie_video_eof);
    if (event_flag_satisfied(flag->second.pattern, waiter)) {
        if (waiter.output_pointer != 0u &&
            runtime.memory().contains(waiter.output_pointer, 4u)) {
            runtime.memory().store32(waiter.output_pointer, flag->second.pattern);
        }
        if ((waiter.mode & 0x20u) != 0u) flag->second.pattern &= ~waiter.bits;
        else if ((waiter.mode & 0x10u) != 0u) flag->second.pattern = 0u;
        ctx.set_gpr(2, 0u);
        return;
    }

    psprecomp::AllegrexContext suspended;
    if (!scheduler_.begin_wait_current(ctx, suspended)) return;
    waiter.context = suspended;
    flag->second.waiters.push_back(waiter);
    if (!scheduler_.activate_next_thread(ctx, "wait-event-flag")) {
        runtime.stop("PSP scheduler deadlock waiting for event flag " +
                     std::to_string(uid));
    }
}

void KernelObjects::hle_poll_event_flag(psprecomp::Runtime &runtime,
                                        psprecomp::AllegrexContext &ctx,
                                        bool movie_video_eof) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t bits = ctx.gpr[5];
    const std::uint32_t mode = ctx.gpr[6];
    const std::uint32_t out_pointer = ctx.gpr[7];
    const auto flag = event_flags_.find(uid);
    if (flag == event_flags_.end()) {
        ctx.set_gpr(2, 0x8002019Au);
        return;
    }
    if (bits == 0u) {
        ctx.set_gpr(2, 0x800201B1u); // EVF_ILPAT
        return;
    }
    EventFlagWaiter waiter{};
    waiter.bits = bits;
    waiter.mode = mode;
    evf_log("poll", static_cast<std::uint32_t>(uid), flag->second, bits, mode,
            movie_video_eof);
    if (sound_diag() && flag->second.name == "cOnMediaStream") {
        static bool first_object = true;
        static bool eof_object = false;
        const std::uint32_t object = ctx.gpr[18];
        if ((first_object || (movie_video_eof && !eof_object)) &&
            object != 0u && runtime.memory().contains(object, 0x30u)) {
            std::cerr << "[tow2-sound] stream object=" << psprecomp::hex32(object)
                      << " +00=" << psprecomp::hex32(runtime.memory().load32(object + 0x00u))
                      << " +04=" << psprecomp::hex32(runtime.memory().load32(object + 0x04u))
                      << " +08=" << psprecomp::hex32(runtime.memory().load32(object + 0x08u))
                      << " +0C=" << psprecomp::hex32(runtime.memory().load32(object + 0x0Cu))
                      << " +10=" << psprecomp::hex32(runtime.memory().load32(object + 0x10u))
                      << " +14=" << psprecomp::hex32(runtime.memory().load32(object + 0x14u))
                      << " +18=" << psprecomp::hex32(runtime.memory().load32(object + 0x18u))
                      << " +1C=" << psprecomp::hex32(runtime.memory().load32(object + 0x1Cu))
                      << " +20=" << psprecomp::hex32(runtime.memory().load32(object + 0x20u))
                      << " +24=" << psprecomp::hex32(runtime.memory().load32(object + 0x24u))
                      << " +28=" << psprecomp::hex32(runtime.memory().load32(object + 0x28u))
                      << " +2C=" << psprecomp::hex32(runtime.memory().load32(object + 0x2Cu))
                      << "\n";
            first_object = false;
            if (movie_video_eof) eof_object = true;
        }
    }
    if (sound_diag() && movie_video_eof && flag->second.name == "cOnMediaStream") {
        static std::uint32_t logs = 0u;
        if (logs++ < 100u) {
            const Scheduler::ThreadRecord *current =
                scheduler_.find_thread(scheduler_.current_uid());
            std::cerr << "[tow2-sound] cOnMediaStream poll bits="
                      << psprecomp::hex32(bits) << " mode=" << psprecomp::hex32(mode)
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " uid=" << scheduler_.current_uid() << " thread=\""
                      << (current != nullptr ? current->name : "?")
                      << "\" pattern=" << psprecomp::hex32(flag->second.pattern) << "\n";
        }
    }
    // Diagnostic: some media consumers clear the event bits on the first poll
    // and then keep polling. Re-publish the event while probing the title gate.
    if (tow2::env_present("PSPRECOMP_TOW2_FORCE_MEDIA_EVENTS") && movie_video_eof &&
        flag->second.name == "cOnMediaStream" && bits == 0x0Fu) {
        flag->second.pattern |= 0x0Fu;
    }
    if (!event_flag_satisfied(flag->second.pattern, waiter)) {
        if (out_pointer != 0u && runtime.memory().contains(out_pointer, 4u)) {
            runtime.memory().store32(out_pointer, flag->second.pattern);
        }
        ctx.set_gpr(2, 0x800201AFu); // EVF_COND (poll did not match)
        return;
    }
    if (out_pointer != 0u && runtime.memory().contains(out_pointer, 4u)) {
        runtime.memory().store32(out_pointer, flag->second.pattern);
    }
    if ((mode & 0x20u) != 0u) flag->second.pattern &= ~bits;
    else if ((mode & 0x10u) != 0u) flag->second.pattern = 0u;
    ctx.set_gpr(2, 0u);
}

void KernelObjects::hle_refer_event_flag_status(psprecomp::Runtime &runtime,
                                                psprecomp::AllegrexContext &ctx) {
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
    if (!name.empty()) {
        std::vector<std::uint8_t> bytes(name.begin(), name.end());
        runtime.memory().copy_in(status_pointer + 4u, bytes);
    }
    runtime.memory().store32(status_pointer + 36u, 0u);
    runtime.memory().store32(status_pointer + 40u, flag->second.pattern);
    runtime.memory().store32(status_pointer + 44u, flag->second.pattern);
    runtime.memory().store32(status_pointer + 48u,
                             static_cast<std::uint32_t>(flag->second.waiters.size()));
    ctx.set_gpr(2, 0u);
}

void KernelObjects::hle_delete_event_flag(psprecomp::Runtime &,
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
        scheduler_.enqueue_thread(waiter.uid, context);
    }
    event_flags_.erase(flag);
    ctx.set_gpr(2, 0u);
}

// ---------------------------------------------------------------------------
// Mailboxes
// ---------------------------------------------------------------------------

void KernelObjects::hle_create_mbx(psprecomp::Runtime &runtime,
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
        std::cerr << "[tow2] create mbx uid=" << uid << " name=\""
                  << mbxs_[uid].name << "\"\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void KernelObjects::hle_send_mbx(psprecomp::Runtime &runtime,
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
        scheduler_.enqueue_thread(waiter.uid, context);
    } else {
        mbx->second.messages.push_back(message);
    }
    ctx.set_gpr(2, 0u);
}

void KernelObjects::hle_receive_mbx(psprecomp::Runtime &runtime,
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

    psprecomp::AllegrexContext suspended;
    if (!scheduler_.begin_wait_current(ctx, suspended)) return;
    mbx->second.waiters.push_back(
        MbxWaiter{scheduler_.current_uid(), output_pointer, suspended});
    if (!scheduler_.activate_next_thread(ctx, "receive-mbx")) {
        runtime.stop("PSP scheduler deadlock waiting for mailbox " +
                     std::to_string(uid));
    }
}

void KernelObjects::hle_poll_mbx(psprecomp::Runtime &runtime,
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

void KernelObjects::hle_delete_mbx(psprecomp::Runtime &runtime,
                                   psprecomp::AllegrexContext &ctx) {
    (void)runtime;
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto mbx = mbxs_.find(uid);
    if (mbx == mbxs_.end()) {
        ctx.set_gpr(2, 0x8002019Bu);
        return;
    }
    for (MbxWaiter &waiter : mbx->second.waiters) {
        psprecomp::AllegrexContext context = waiter.context;
        context.set_gpr(2, 0x800201A7u);
        scheduler_.enqueue_thread(waiter.uid, context);
    }
    mbxs_.erase(mbx);
    ctx.set_gpr(2, 0u);
}

// ---------------------------------------------------------------------------
// Mutexes
// ---------------------------------------------------------------------------

void KernelObjects::hle_create_mutex(psprecomp::Runtime &runtime,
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
    // The Alfasystem MemoryMutex is created with initCount=1 and then
    // locked/unlocked as if 1 were an available count rather than ownership.
    // Treating it as pre-owned deadlocks the module dispatcher. Keep this
    // profile default; PSPRECOMP_TOW2_OWNED_MUTEX=1 restores strict ownership.
    const bool unowned_on_create = !tow2::env_present("PSPRECOMP_TOW2_OWNED_MUTEX");
    record.count = unowned_on_create ? 0 : initial;
    record.owner = (!unowned_on_create && initial > 0)
        ? scheduler_.current_uid() : -1;
    mutexes_.emplace(uid, std::move(record));
    if (thread_diag()) {
        std::cerr << "[tow2] create mutex uid=" << uid << " name=\""
                  << mutexes_[uid].name << "\" count=" << initial << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void KernelObjects::hle_lock_mutex(psprecomp::Runtime &runtime,
                                   psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    const auto mutex = mutexes_.find(uid);
    if (mutex == mutexes_.end() || count <= 0) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    if (mutex->second.owner == -1 || mutex->second.owner == scheduler_.current_uid()) {
        mutex->second.owner = scheduler_.current_uid();
        mutex->second.count += count;
        ctx.set_gpr(2, 0u);
        return;
    }

    psprecomp::AllegrexContext suspended;
    if (!scheduler_.begin_wait_current(ctx, suspended)) return;
    mutex->second.waiters.push_back(
        MutexWaiter{scheduler_.current_uid(), count, suspended});
    if (!scheduler_.activate_next_thread(ctx, "lock-mutex")) {
        runtime.stop("PSP scheduler deadlock waiting for mutex " +
                     std::to_string(uid));
    }
}

void KernelObjects::hle_unlock_mutex(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx) {
    (void)runtime;
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    const auto mutex = mutexes_.find(uid);
    if (mutex == mutexes_.end() || count <= 0 ||
        mutex->second.owner != scheduler_.current_uid()) {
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
            scheduler_.enqueue_thread(waiter.uid, context);
        }
    }
    ctx.set_gpr(2, 0u);
}

void KernelObjects::hle_delete_mutex(psprecomp::Runtime &runtime,
                                     psprecomp::AllegrexContext &ctx) {
    (void)runtime;
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto mutex = mutexes_.find(uid);
    if (mutex == mutexes_.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    for (MutexWaiter &waiter : mutex->second.waiters) {
        psprecomp::AllegrexContext context = waiter.context;
        context.set_gpr(2, 0x800201A7u); // WAIT_DELETE
        scheduler_.enqueue_thread(waiter.uid, context);
    }
    mutexes_.erase(mutex);
    ctx.set_gpr(2, 0u);
}

// ---------------------------------------------------------------------------
// Callbacks
// ---------------------------------------------------------------------------

void KernelObjects::hle_create_callback(psprecomp::Runtime &runtime,
                                        psprecomp::AllegrexContext &ctx) {
    const std::uint32_t name_pointer = ctx.gpr[4];
    const std::uint32_t function = ctx.gpr[6];
    const std::uint32_t argument = ctx.gpr[7];
    // A null function is legal: the object exists but notification is a no-op.
    std::string name = "callback";
    if (name_pointer != 0u && runtime.memory().contains(name_pointer, 1u)) {
        name = runtime.memory().read_c_string(name_pointer, 128u);
    }
    const std::int32_t uid = next_callback_uid_++;
    callbacks_.emplace(uid, CallbackRecord{std::move(name), function, argument,
                                           scheduler_.current_uid()});
    if (thread_diag()) {
        std::cerr << "[tow2] create callback uid=" << uid << " name=\""
                  << callbacks_[uid].name << "\" function="
                  << psprecomp::hex32(function) << " arg="
                  << psprecomp::hex32(argument) << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void KernelObjects::hle_delete_callback(psprecomp::Runtime &,
                                        psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, callbacks_.erase(uid) == 1u ? 0u : 0x80020198u);
}

// ---------------------------------------------------------------------------
// Semaphores
// ---------------------------------------------------------------------------

void KernelObjects::record_sema_event(bool wait, std::int32_t sema,
                                      std::int32_t count, std::uint32_t ra) {
    if (!tow2::env_present("PSPRECOMP_TOW2_SEMA_DIAG")) return;
    const auto found = semaphores_.find(sema);
    SemaEventRecord &event = sema_events_[sema_event_count_ % 256u];
    event.wait = wait;
    event.sema = sema;
    event.thread = scheduler_.current_uid();
    event.count = count;
    event.value = found != semaphores_.end() ? found->second.value : -1;
    event.waiters = found != semaphores_.end() ? found->second.waiters.size() : 0u;
    event.ra = ra;
    ++sema_event_count_;
}

void KernelObjects::hle_create_semaphore(psprecomp::Runtime &runtime,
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
        std::cerr << "[tow2] create sema uid=" << uid << " name=\""
                  << semaphores_[uid].name << "\" value=" << initial
                  << " max=" << maximum << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void KernelObjects::hle_wait_semaphore(psprecomp::Runtime &runtime,
                                       psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    record_sema_event(true, uid, count, ctx.gpr[31]);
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

    psprecomp::AllegrexContext suspended;
    if (!scheduler_.begin_wait_current(ctx, suspended)) return;
    semaphore->second.waiters.push_back(
        SemaphoreWaiter{scheduler_.current_uid(), count, suspended});
    if (!scheduler_.activate_next_thread(ctx, "wait-sema")) {
        runtime.stop("PSP scheduler deadlock waiting for semaphore " +
                     std::to_string(uid));
    }
}

void KernelObjects::hle_signal_semaphore(psprecomp::Runtime &,
                                         psprecomp::AllegrexContext &ctx,
                                         std::int32_t title_mount_thread_uid) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    record_sema_event(false, uid, count, ctx.gpr[31]);
    const auto semaphore = semaphores_.find(uid);
    if (semaphore == semaphores_.end() || count <= 0) {
        ctx.set_gpr(2, 0x80020199u);
        return;
    }
    semaphore->second.value = std::min(semaphore->second.maximum,
                                       semaphore->second.value + count);

    // Diagnostic ordering: when the title mount thread ticks the sleep
    // semaphore, keep user_main asleep so the mount and its asset dispatch
    // complete first. The vblank model still wakes the highest-priority
    // sleeper, which is the mount thread.
    if (tow2::env_present("PSPRECOMP_TOW2_HOLD_MAIN_SEMA") &&
        title_mount_thread_uid >= 0 && uid == sleep_semaphore_uid_ &&
        scheduler_.current_uid() == title_mount_thread_uid) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::cerr << "[tow2-sched] hold user_main: mount thread signals "
                         "sleep semaphore\n";
        }
        ctx.set_gpr(2, 0u);
        return;
    }

    while (!semaphore->second.waiters.empty()) {
        // PSP semaphores wake the highest-priority waiter that fits.
        std::size_t best = semaphore->second.waiters.size();
        int best_priority = std::numeric_limits<int>::max();
        const bool hold_main = title_mount_thread_uid >= 0 &&
            tow2::env_present("PSPRECOMP_TOW2_HOLD_MAIN_SEMA");
        for (std::size_t i = 0; i < semaphore->second.waiters.size(); ++i) {
            const SemaphoreWaiter &candidate = semaphore->second.waiters[i];
            if (semaphore->second.value < candidate.count) continue;
            const Scheduler::ThreadRecord *thread = scheduler_.find_thread(candidate.uid);
            if (hold_main && thread != nullptr && thread->name == "user_main")
                continue;
            const int priority = thread == nullptr
                ? std::numeric_limits<int>::max()
                : static_cast<int>(thread->priority);
            if (priority < best_priority) {
                best_priority = priority;
                best = i;
            }
        }
        if (best == semaphore->second.waiters.size()) break;
        SemaphoreWaiter selected = semaphore->second.waiters[best];
        semaphore->second.value -= selected.count;
        psprecomp::AllegrexContext context = selected.context;
        context.set_gpr(2, 0u);
        scheduler_.enqueue_thread(selected.uid, context);
        semaphore->second.waiters.erase(
            semaphore->second.waiters.begin() + static_cast<std::ptrdiff_t>(best));
    }
    ctx.set_gpr(2, 0u);
}

void KernelObjects::hle_poll_semaphore(psprecomp::Runtime &,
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

void KernelObjects::hle_delete_semaphore(psprecomp::Runtime &,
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
        scheduler_.enqueue_thread(waiter.uid, context);
    }
    semaphores_.erase(semaphore);
    ctx.set_gpr(2, 0u);
}

// ---------------------------------------------------------------------------
// Vblank / SleepSema model and diagnostics
// ---------------------------------------------------------------------------

void KernelObjects::handle_vblank_tick(Scheduler &scheduler,
                                       std::int32_t title_mount_thread_uid) {
    if (scheduler.now_us() < next_vblank_us_) return;
    next_vblank_us_ = scheduler.now_us() + 16683u;
    if (sleep_semaphore_uid_ < 0) return;
    const auto semaphore = semaphores_.find(sleep_semaphore_uid_);
    if (semaphore == semaphores_.end() || semaphore->second.waiters.empty()) return;
    // PSP semaphore queues are priority-ordered: wake the highest-priority
    // waiter, not the oldest. FIFO woke user_main (priority 63) before the
    // title mount thread (priority 17) and re-entered it out of order.
    std::size_t best = 0;
    int best_priority = std::numeric_limits<int>::max();
    const bool hold_main = title_mount_thread_uid >= 0 &&
        tow2::env_present("PSPRECOMP_TOW2_HOLD_MAIN_SEMA");
    for (std::size_t i = 0; i < semaphore->second.waiters.size(); ++i) {
        const Scheduler::ThreadRecord *thread =
            scheduler.find_thread(semaphore->second.waiters[i].uid);
        if (hold_main && thread != nullptr && thread->name == "user_main") continue;
        const int priority = thread == nullptr
            ? std::numeric_limits<int>::max()
            : static_cast<int>(thread->priority);
        if (priority < best_priority) {
            best_priority = priority;
            best = i;
        }
    }
    if (best_priority == std::numeric_limits<int>::max()) return;
    SemaphoreWaiter waiter = semaphore->second.waiters[best];
    semaphore->second.waiters.erase(
        semaphore->second.waiters.begin() + static_cast<std::ptrdiff_t>(best));
    psprecomp::AllegrexContext context = waiter.context;
    context.set_gpr(2, 0u);
    scheduler.enqueue_thread(waiter.uid, context);
}

void KernelObjects::report_state() const {
    std::cerr << "[tow2] callbacks:";
    if (callbacks_.empty()) std::cerr << " none";
    for (const auto &[uid, callback] : callbacks_) {
        std::cerr << " uid=" << uid << " name=\"" << callback.name
                  << "\" function=" << psprecomp::hex32(callback.function)
                  << " arg=" << psprecomp::hex32(callback.argument);
    }
    std::cerr << "\n";
    if (sema_event_count_ != 0u) {
        const std::size_t shown = std::min<std::size_t>(sema_event_count_, 48u);
        std::cerr << "[tow2] sema trace (last " << shown << " of "
                  << sema_event_count_ << "):\n";
        for (std::size_t i = 0u; i < shown; ++i) {
            const std::size_t index = (sema_event_count_ - shown + i) % 256u;
            const SemaEventRecord &event = sema_events_[index];
            std::cerr << "  " << (event.wait ? "wait  " : "signal")
                      << " sema=" << event.sema << " by=" << event.thread
                      << " count=" << event.count
                      << " value=" << event.value
                      << " waiters=" << event.waiters
                      << " ra=" << psprecomp::hex32(event.ra) << "\n";
        }
    }
    std::cerr << "[tow2] semaphores:\n";
    for (const auto &[uid, semaphore] : semaphores_) {
        std::cerr << "  uid=" << uid << " name=\"" << semaphore.name
                  << "\" value=" << semaphore.value
                  << " waiters=" << semaphore.waiters.size() << "\n";
    }
    std::cerr << "[tow2] mutexes:\n";
    for (const auto &[uid, mutex] : mutexes_) {
        std::cerr << "  uid=" << uid << " name=\"" << mutex.name
                  << "\" owner=" << mutex.owner << " count=" << mutex.count
                  << " waiters=" << mutex.waiters.size() << "\n";
    }
    std::cerr << "[tow2] mailboxes:\n";
    for (const auto &[uid, mbx] : mbxs_) {
        std::cerr << "  uid=" << uid << " name=\"" << mbx.name
                  << "\" messages=" << mbx.messages.size()
                  << " waiters=" << mbx.waiters.size() << "\n";
    }
    std::cerr << "[tow2] event flags:\n";
    for (const auto &[uid, flag] : event_flags_) {
        std::cerr << "  uid=" << uid << " name=\"" << flag.name
                  << "\" pattern=" << psprecomp::hex32(flag.pattern)
                  << " waiters=" << flag.waiters.size() << "\n";
    }
}

} // namespace tow2
