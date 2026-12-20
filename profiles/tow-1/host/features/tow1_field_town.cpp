// Field/town/quest task probes and frame observers for ToW1.
//
// See tow1_field_town.hpp for the guest entry points, memory addresses and
// environment switches. Every probe is opt-in; default runs only pay a cheap
// environment check.
#include "tow1_field_town.hpp"

#include "tow1_env.hpp"
#include "tow1_window.hpp"

#include "psprecomp/common.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

namespace tow1::features::field_town {

FieldTownFeature &FieldTownFeature::instance() {
    static FieldTownFeature feature;
    return feature;
}

void FieldTownFeature::arm_bootstrap_hooks(psprecomp::Runtime &runtime) {
    // FORCE_TOWN_AT_PRESENT: invoke the Town task at post-OSK present N.
    if (const char *force_text =
            tow1::env_value("PSPRECOMP_TOW1_FORCE_TOWN_AT_PRESENT");
        force_text != nullptr && *force_text != '\0') {
        force_target_present_ = static_cast<std::uint32_t>(
            std::strtoul(force_text, nullptr, 0));
        psprecomp::set_runtime_pre_dispatch_hook(
            &FieldTownFeature::force_town_pre_dispatch_entry);
        std::cerr << "[tow1-force-town] armed at post-OSK present="
                  << force_target_present_ << "\n";
    }
    // REQUEST_TASK_AT_PRESENT / REQUEST_TASK_INDEX: set the guest task-request
    // slot at post-OSK present N. Arming order matches the original bootstrap:
    // if both probes are set, the request-task hook is the active one.
    if (const char *request_text =
            tow1::env_value("PSPRECOMP_TOW1_REQUEST_TASK_AT_PRESENT");
        request_text != nullptr && *request_text != '\0') {
        request_target_present_ = static_cast<std::uint32_t>(
            std::strtoul(request_text, nullptr, 0));
        if (const char *index_text =
                tow1::env_value("PSPRECOMP_TOW1_REQUEST_TASK_INDEX");
            index_text != nullptr && *index_text != '\0') {
            request_task_index_ = static_cast<std::uint32_t>(
                std::strtoul(index_text, nullptr, 0));
        }
        psprecomp::set_runtime_pre_dispatch_hook(
            &FieldTownFeature::request_task_pre_dispatch_entry);
        std::cerr << "[tow1-request-task] armed index=" << request_task_index_
                  << " at present=" << request_target_present_ << "\n";
    }
}

void FieldTownFeature::request_task_pre_dispatch_entry(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
    std::uint32_t dispatch_pc, std::int32_t thread_uid) {
    instance().request_task_pre_dispatch(runtime, ctx, dispatch_pc, thread_uid);
}

void FieldTownFeature::request_task_pre_dispatch(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
    std::uint32_t, std::int32_t) {
    if (request_used_ ||
        window_post_osk_present_count() < request_target_present_) return;
    request_used_ = true;
    const psprecomp::AllegrexContext saved = ctx;
    psprecomp::AllegrexContext call = ctx;
    call.pc = 0x088062A0u;   // task-request setter: next request = a0
    call.gpr[4] = request_task_index_;
    call.gpr[29] = ctx.gpr[29] - 0x2000u;
    call.gpr[31] = kForceReturnSentinel;
    unsigned steps = 0u;
    while (call.pc != kForceReturnSentinel && steps < 32u) {
        if (!runtime.invoke_isolated_aot(call.pc, call)) break;
        ++steps;
    }
    ctx = saved;
    std::cerr << "[tow1-request-task] index=" << request_task_index_
              << " at present=" << window_post_osk_present_count()
              << " end_pc=" << psprecomp::hex32(call.pc)
              << " steps=" << steps << "\n";
}

void FieldTownFeature::force_town_pre_dispatch_entry(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
    std::uint32_t dispatch_pc, std::int32_t thread_uid) {
    instance().force_town_pre_dispatch(runtime, ctx, dispatch_pc, thread_uid);
}

void FieldTownFeature::force_town_pre_dispatch(
    psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
    std::uint32_t, std::int32_t) {
    if (!force_used_ && !force_active_ &&
        window_post_osk_armed() &&
        window_post_osk_present_count() >= force_target_present_) {
        // Save the interrupted guest context and restore it when the Town
        // task returns to the sentinel address.
        force_saved_context_ = ctx;
        force_active_ = true;
        force_used_ = true;
        psprecomp::AllegrexContext town = ctx;
        town.pc = 0x08828570u;
        town.gpr[29] = ctx.gpr[29] - 0x2000u;
        town.gpr[31] = kForceReturnSentinel;
        town.gpr[4] = 0u;
        // The town menu confirms with Circle; holding it makes the traced
        // FUN_08a55858 loop return index 0 (Guild).
        window_set_override_buttons(0x2000u);
        std::cerr << "[tow1-force-town] invoking Town task at present="
                  << window_post_osk_present_count() << "\n";
        unsigned steps = 0u;
        while (town.pc != kForceReturnSentinel && steps < 1000000u) {
            if (!runtime.invoke_isolated_aot(town.pc, town)) {
                std::cerr << "[tow1-force-town] stopped at non-entry PC "
                          << psprecomp::hex32(town.pc) << " after " << steps << "\n";
                break;
            }
            ++steps;
        }
        window_set_override_buttons(0u);
        std::cerr << "[tow1-force-town] Town task loop end pc="
                  << psprecomp::hex32(town.pc) << " steps=" << steps << "\n";
        ctx = force_saved_context_;
        force_active_ = false;
    }
}

bool FieldTownFeature::looks_like_town_menu(
    const std::vector<std::uint32_t> &frame) {
    constexpr std::uint32_t width = 480u;
    constexpr std::uint32_t height = 272u;
    if (frame.size() != static_cast<std::size_t>(width) * height) return false;
    unsigned pink = 0u;
    unsigned blue = 0u;
    unsigned white = 0u;
    // The Ailily town screen has a white list panel on the left, a pink
    // selected-row bar, and the blue sea/sky illustration to its right.
    // Requiring all three rejects the plaza's pink carpet and blue sky.
    for (std::uint32_t y = 0u; y < 220u; ++y) {
        for (std::uint32_t x = 0u; x < 170u; ++x) {
            const std::uint32_t p = frame[static_cast<std::size_t>(y) * width + x];
            const unsigned r = (p >> 16u) & 0xFFu;
            const unsigned g = (p >> 8u) & 0xFFu;
            const unsigned b = p & 0xFFu;
            if (r > 180u && g > 180u && b > 180u) ++white;
            if (y < 48u && r > 180u && g < 185u && b > 105u &&
                r > g + 20u && b > g) ++pink;
        }
    }
    for (std::uint32_t y = 55u; y < 155u; ++y) {
        for (std::uint32_t x = 150u; x < 360u; ++x) {
            const std::uint32_t p = frame[static_cast<std::size_t>(y) * width + x];
            const unsigned r = (p >> 16u) & 0xFFu;
            const unsigned g = (p >> 8u) & 0xFFu;
            const unsigned b = p & 0xFFu;
            if (b > 110u && b > r + 15u && g > 65u) ++blue;
        }
    }
    return white >= 1800u && pink >= 40u && blue >= 1500u;
}

void FieldTownFeature::observe_present_frame(
    const std::vector<std::uint32_t> &frame, std::uint32_t present_count) {
    if (!tow1::env_present("PSPRECOMP_TOW1_AUTO_GUILD")) return;
    if (!looks_like_town_menu(frame) ||
        present_count < auto_guild_last_trigger_ + 30u) return;
    auto_guild_last_trigger_ = present_count;
    // Hold Circle (0x2000) for the current and next four presents, matching
    // the old g_auto_cross_until = g_present_count + 5 behavior.
    window_schedule_present_input(0x2000u, 0u, 5u);
    std::cerr << "[tow1-frame] town menu detected at present="
              << present_count << "; auto-confirm Guild (Circle)\n";
}

void FieldTownFeature::observe_scene_state(
    const psprecomp::GuestMemory &memory, std::uint32_t present_count) {
    if (!tow1::env_present("PSPRECOMP_TOW1_SCENE_DIAG")) return;
    const std::uint32_t second = present_count / 60u;
    const bool title_window = present_count >= 3650u && present_count <= 3740u;
    if (!title_window && second == scene_diag_last_second_) return;
    scene_diag_last_second_ = second;
    const std::uint32_t obj1 = memory.load32(0x08D42228u);
    const std::uint32_t sentinel = obj1 != 0u ? memory.load32(obj1 + 60u) : 0u;
    const std::uint32_t first = sentinel != 0u ? memory.load32(sentinel) : 0u;
    const std::uint32_t element = (first != 0u && first != sentinel)
        ? memory.load32(first + 8u) : 0u;
    const std::uint32_t vtable = element != 0u ? memory.load32(element) : 0u;
    const std::uint32_t vis_object = element != 0u ? memory.load32(element + 48u) : 0u;
    const std::uint32_t flag = vis_object != 0u ? memory.load32(vis_object + 4u) : 0u;
    std::cerr << "[tow1-scene] present=" << present_count
              << " obj1=" << psprecomp::hex32(obj1)
              << " sentinel=" << psprecomp::hex32(sentinel)
              << " first=" << psprecomp::hex32(first)
              << " element=" << psprecomp::hex32(element)
              << " vtable=" << psprecomp::hex32(vtable)
              << " vis=" << psprecomp::hex32(vis_object)
              << " flag=" << psprecomp::hex32(flag)
              << (first != 0u && first == sentinel ? " EMPTY" : " nodes");
    if (sentinel != 0u) {
        std::uint32_t node = memory.contains(sentinel, 4u)
            ? memory.load32(sentinel) : 0u;
        for (unsigned index = 0u;
             index < 8u && node != 0u && node != sentinel &&
             memory.contains(node, 12u);
             ++index) {
            const std::uint32_t value = memory.load32(node + 8u);
            const std::uint32_t node_vtable = memory.contains(value, 4u)
                ? memory.load32(value) : 0u;
            const std::uint32_t vis = memory.contains(value + 48u, 4u)
                ? memory.load32(value + 48u) : 0u;
            const std::uint32_t vis_flag = memory.contains(vis + 4u, 1u)
                ? memory.load8(vis + 4u) : 0u;
            std::cerr << " [" << index << "] node=" << psprecomp::hex32(node)
                      << " val=" << psprecomp::hex32(value)
                      << " vt=" << psprecomp::hex32(node_vtable)
                      << " vis=" << psprecomp::hex32(vis)
                      << " flag8=" << vis_flag;
            node = memory.load32(node);
        }
    }
    std::cerr << "\n";
}

} // namespace tow1::features::field_town
