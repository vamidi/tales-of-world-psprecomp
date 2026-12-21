#include "tow3_diagnostics.hpp"

#include "tow3_env.hpp"
#include "psprecomp/common.hpp"
#include "psprecomp/elf32.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>

namespace tow3::features::diagnostics {
namespace {

std::uint64_t parse_number(const char *text) {
    if (text == nullptr || *text == '\0') return 0u;
    char *end = nullptr;
    return std::strtoull(text, &end, 0);
}

std::vector<std::uint32_t> parse_address_list(const char *text) {
    std::vector<std::uint32_t> result;
    if (text == nullptr) return result;
    const char *cursor = text;
    while (*cursor != '\0') {
        while (*cursor == ',' || *cursor == ' ' || *cursor == '\t') ++cursor;
        if (*cursor == '\0') break;
        char *end = nullptr;
        const unsigned long long value = std::strtoull(cursor, &end, 0);
        if (end != cursor) result.push_back(static_cast<std::uint32_t>(value));
        cursor = end;
        while (*cursor != '\0' && *cursor != ',') ++cursor;
    }
    return result;
}

std::uint64_t parse_env_time(const char *name) {
    return parse_number(tow3::env_value(name));
}

} // namespace

DiagnosticsFeature *DiagnosticsFeature::s_active_ = nullptr;

DiagnosticsFeature::DiagnosticsFeature(Scheduler &scheduler,
                                       KernelObjects &kernel_objects,
                                       const std::uint64_t &present_count)
    : scheduler_(scheduler),
      kernel_objects_(kernel_objects),
      present_count_(present_count) {}

bool DiagnosticsFeature::contains(const std::vector<std::uint32_t> &values,
                                  std::uint32_t value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool DiagnosticsFeature::log_allowed(std::uint64_t &count,
                                     std::uint64_t limit) const {
    if (count >= limit) return false;
    ++count;
    return true;
}

void DiagnosticsFeature::register_hooks() {
    log_limit_ = [this] {
        const char *text = tow3::env_value("PSPRECOMP_TOW3_TRACE_LIMIT");
        const std::uint64_t parsed = parse_number(text);
        return parsed != 0u ? parsed : std::uint64_t{200u};
    }();
    trace_pcs_ = parse_address_list(tow3::env_value("PSPRECOMP_TOW3_TRACE_PCS"));
    trace_pcs_from_us_ = parse_env_time("PSPRECOMP_TOW3_TRACE_PCS_FROM_US");
    trace_ras_ = parse_address_list(tow3::env_value("PSPRECOMP_TOW3_TRACE_RA"));
    trace_a0s_ = parse_address_list(tow3::env_value("PSPRECOMP_TOW3_TRACE_A0"));
    if (const char *text = tow3::env_value("PSPRECOMP_TOW3_TRACE_UID"))
        trace_uid_ = static_cast<std::int32_t>(parse_number(text));
    trace_uid_from_us_ = parse_env_time("PSPRECOMP_TOW3_TRACE_UID_FROM_US");
    trace_ret_ = parse_address_list(tow3::env_value("PSPRECOMP_TOW3_TRACE_RET"));
    trace_ret_from_us_ = parse_env_time("PSPRECOMP_TOW3_TRACE_RET_FROM_US");

    if (const char *text = tow3::env_value("PSPRECOMP_TOW3_TRACE_CHAIN_FROM")) {
        const std::string spec(text);
        const auto dash = spec.find('-');
        if (dash != std::string::npos) {
            chain_from_start_ = static_cast<std::uint32_t>(
                std::strtoull(spec.substr(0, dash).c_str(), nullptr, 0));
            chain_from_end_ = static_cast<std::uint32_t>(
                std::strtoull(spec.substr(dash + 1u).c_str(), nullptr, 0));
        } else {
            chain_from_start_ = static_cast<std::uint32_t>(
                std::strtoull(spec.c_str(), nullptr, 0));
            chain_from_end_ = chain_from_start_ + 0x1000u;
        }
        has_chain_from_ = true;
    }

    watch32_addresses_ =
        parse_address_list(tow3::env_value("PSPRECOMP_TOW3_WATCH32"));

    if (const char *text = tow3::env_value("PSPRECOMP_TOW3_DUMP_AT")) {
        std::stringstream stream(text);
        std::string item;
        while (std::getline(stream, item, ',')) {
            const auto first = item.find(':');
            const auto second =
                first == std::string::npos ? std::string::npos
                                           : item.find(':', first + 1u);
            if (first == std::string::npos || second == std::string::npos) continue;
            DumpSpec spec{};
            spec.at_us = std::strtoull(item.substr(0, first).c_str(), nullptr, 0);
            spec.address = static_cast<std::uint32_t>(
                std::strtoull(item.substr(first + 1u, second - first - 1u).c_str(),
                              nullptr, 0));
            spec.length = static_cast<std::uint32_t>(
                std::strtoull(item.substr(second + 1u).c_str(), nullptr, 0));
            if (spec.length != 0u) dump_specs_.push_back(spec);
        }
    }

    s_active_ = this;
    const bool needs_pre =
        !trace_pcs_.empty() || !trace_ras_.empty() || !trace_a0s_.empty() ||
        trace_uid_ >= 0;
    const bool needs_post = !trace_ret_.empty();
    if (needs_pre)
        psprecomp::set_runtime_pre_dispatch_hook(&DiagnosticsFeature::pre_dispatch_entry);
    if (needs_post)
        psprecomp::set_runtime_post_dispatch_hook(&DiagnosticsFeature::post_dispatch_entry);
    if (has_chain_from_) {
        psprecomp::set_runtime_pre_chained_call_hook(
            &DiagnosticsFeature::chained_pre_entry);
        psprecomp::set_runtime_post_chained_call_hook(
            &DiagnosticsFeature::chained_return_entry);
    }
}

void DiagnosticsFeature::register_overrides(psprecomp::Runtime &) {
    // Tow-3 overrides are registered by the feature that owns the contract.
}

void DiagnosticsFeature::run_startup_probes(psprecomp::Runtime &runtime,
                                            std::uint32_t user_arena_start) {
    scan_startup_word(runtime, user_arena_start);
}

void DiagnosticsFeature::scan_startup_word(psprecomp::Runtime &runtime,
                                           std::uint32_t user_arena_start) {
    const char *text = tow3::env_value("PSPRECOMP_TOW3_SCAN_WORD");
    if (text == nullptr || *text == '\0') return;
    const std::uint32_t target = static_cast<std::uint32_t>(parse_number(text));
    std::uint32_t found = 0u;
    for (std::uint32_t address = psprecomp::kDefaultPspUserLoadBase;
         address < user_arena_start; address += 4u) {
        if (!runtime.memory().contains(address, 4u)) continue;
        if (runtime.memory().load32(address) != target) continue;
        if (found++ >= 64u) break;
        std::cerr << "[tow3-scan-word] addr=" << psprecomp::hex32(address)
                  << " value=" << psprecomp::hex32(target) << "\n";
    }
}

void DiagnosticsFeature::pre_dispatch_entry(psprecomp::Runtime &runtime,
                                            psprecomp::AllegrexContext &ctx,
                                            std::uint32_t dispatch_pc,
                                            std::int32_t thread_uid) {
    if (s_active_ != nullptr)
        s_active_->pre_dispatch(runtime, ctx, dispatch_pc, thread_uid);
}

void DiagnosticsFeature::post_dispatch_entry(psprecomp::Runtime &runtime,
                                             psprecomp::AllegrexContext &ctx,
                                             std::uint32_t dispatch_pc,
                                             std::int32_t thread_uid) {
    if (s_active_ != nullptr)
        s_active_->post_dispatch(runtime, ctx, dispatch_pc, thread_uid);
}

void DiagnosticsFeature::chained_pre_entry(psprecomp::Runtime &,
                                           psprecomp::AllegrexContext &ctx,
                                           std::uint32_t target_pc,
                                           std::uint32_t native_depth) {
    if (s_active_ != nullptr)
        s_active_->chained_pre(ctx, target_pc, native_depth);
}

void DiagnosticsFeature::chained_return_entry(psprecomp::Runtime &,
                                              psprecomp::AllegrexContext &ctx,
                                              std::uint32_t target_pc,
                                              std::uint32_t native_depth) {
    if (s_active_ != nullptr)
        s_active_->chained_return(ctx, target_pc, native_depth);
}

void DiagnosticsFeature::pre_dispatch(psprecomp::Runtime &,
                                      const psprecomp::AllegrexContext &ctx,
                                      std::uint32_t dispatch_pc,
                                      std::int32_t thread_uid) {
    const std::uint64_t now_us = scheduler_.now_us();
    const bool pc_match = contains(trace_pcs_, dispatch_pc);
    const bool ra_match = contains(trace_ras_, ctx.gpr[31]);
    const bool a0_match = contains(trace_a0s_, ctx.gpr[4]);
    const bool uid_match =
        trace_uid_ >= 0 && thread_uid == trace_uid_ && now_us >= trace_uid_from_us_;
    if (pc_match && now_us >= trace_pcs_from_us_ &&
        log_allowed(trace_pc_logged_, log_limit_)) {
        std::cerr << "[tow3-trace-pc] pc=" << psprecomp::hex32(dispatch_pc)
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " a0=" << psprecomp::hex32(ctx.gpr[4])
                  << " a1=" << psprecomp::hex32(ctx.gpr[5])
                  << " sp=" << psprecomp::hex32(ctx.gpr[29])
                  << " uid=" << thread_uid << " t_us=" << now_us << "\n";
    }
    if (ra_match && log_allowed(trace_ra_logged_, log_limit_)) {
        std::cerr << "[tow3-trace-ra] pc=" << psprecomp::hex32(dispatch_pc)
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " a0=" << psprecomp::hex32(ctx.gpr[4])
                  << " uid=" << thread_uid << " t_us=" << now_us << "\n";
    }
    if (a0_match && log_allowed(trace_a0_logged_, log_limit_)) {
        std::cerr << "[tow3-trace-a0] pc=" << psprecomp::hex32(dispatch_pc)
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " a0=" << psprecomp::hex32(ctx.gpr[4])
                  << " a1=" << psprecomp::hex32(ctx.gpr[5])
                  << " a2=" << psprecomp::hex32(ctx.gpr[6])
                  << " uid=" << thread_uid << " t_us=" << now_us << "\n";
    }
    if (uid_match && log_allowed(trace_uid_logged_, log_limit_)) {
        std::cerr << "[tow3-trace-uid] uid=" << thread_uid
                  << " pc=" << psprecomp::hex32(dispatch_pc)
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " a0=" << psprecomp::hex32(ctx.gpr[4])
                  << " sp=" << psprecomp::hex32(ctx.gpr[29])
                  << " t_us=" << now_us << "\n";
    }
}

void DiagnosticsFeature::post_dispatch(psprecomp::Runtime &,
                                       const psprecomp::AllegrexContext &ctx,
                                       std::uint32_t dispatch_pc,
                                       std::int32_t thread_uid) {
    const std::uint64_t now_us = scheduler_.now_us();
    if (!contains(trace_ret_, dispatch_pc) || now_us < trace_ret_from_us_) return;
    if (!log_allowed(trace_ret_logged_, log_limit_)) return;
    std::cerr << "[tow3-trace-ret] pc=" << psprecomp::hex32(dispatch_pc)
              << " v0=" << psprecomp::hex32(ctx.gpr[2])
              << " v1=" << psprecomp::hex32(ctx.gpr[3])
              << " a0=" << psprecomp::hex32(ctx.gpr[4])
              << " ra=" << psprecomp::hex32(ctx.gpr[31])
              << " uid=" << thread_uid << " t_us=" << now_us << "\n";
}

void DiagnosticsFeature::chained_pre(const psprecomp::AllegrexContext &ctx,
                                     std::uint32_t target_pc,
                                     std::uint32_t native_depth) {
    if (!has_chain_from_) return;
    const std::uint32_t ra = ctx.gpr[31];
    if (ra >= chain_from_start_ && ra < chain_from_end_ &&
        log_allowed(chain_logged_, log_limit_)) {
        std::cerr << "[tow3-trace-chain] target=" << psprecomp::hex32(target_pc)
                  << " depth=" << native_depth
                  << " ra=" << psprecomp::hex32(ra)
                  << " a0=" << psprecomp::hex32(ctx.gpr[4])
                  << " t_us=" << scheduler_.now_us() << "\n";
    }
}

void DiagnosticsFeature::chained_return(const psprecomp::AllegrexContext &ctx,
                                        std::uint32_t target_pc,
                                        std::uint32_t native_depth) {
    if (!has_chain_from_) return;
    const std::uint32_t ra = ctx.gpr[31];
    if (ra >= chain_from_start_ && ra < chain_from_end_ &&
        log_allowed(chain_logged_, log_limit_)) {
        std::cerr << "[tow3-trace-chain-ret] target=" << psprecomp::hex32(target_pc)
                  << " depth=" << native_depth
                  << " v0=" << psprecomp::hex32(ctx.gpr[2])
                  << " t_us=" << scheduler_.now_us() << "\n";
    }
}

void DiagnosticsFeature::on_frame(psprecomp::Runtime &runtime) {
    watch32_present(runtime);
    dump_at_present(runtime);
}

void DiagnosticsFeature::watch32_present(psprecomp::Runtime &runtime) {
    if (watch32_addresses_.empty()) return;
    if (!watch32_initialized_) {
        watch32_initialized_ = true;
        watch32_last_.assign(watch32_addresses_.size(), 0xFFFFFFFFu);
    }
    for (std::size_t index = 0u; index < watch32_addresses_.size(); ++index) {
        const std::uint32_t address = watch32_addresses_[index];
        if (!runtime.memory().contains(address, 4u)) continue;
        const std::uint32_t value = runtime.memory().load32(address);
        if (value == watch32_last_[index]) continue;
        watch32_last_[index] = value;
        if (!log_allowed(watch32_logged_, log_limit_ * 4u)) continue;
        std::cerr << "[tow3-watch32] addr=" << psprecomp::hex32(address)
                  << " value=" << psprecomp::hex32(value)
                  << " frame=" << present_count_
                  << " t_us=" << scheduler_.now_us() << "\n";
    }
}

void DiagnosticsFeature::dump_at_present(psprecomp::Runtime &runtime) {
    if (dump_specs_.empty()) return;
    const std::uint64_t now_us = scheduler_.now_us();
    for (DumpSpec &spec : dump_specs_) {
        if (spec.done || now_us < spec.at_us) continue;
        spec.done = true;
        std::cerr << "[tow3-dump-at] t_us=" << now_us
                  << " addr=" << psprecomp::hex32(spec.address)
                  << " len=" << spec.length << "\n";
        const std::uint32_t limit = std::min(spec.length, 256u);
        for (std::uint32_t offset = 0u; offset < limit; ++offset) {
            const std::uint32_t at = spec.address + offset;
            if (!runtime.memory().contains(at, 1u)) break;
            std::cerr << psprecomp::hex32(runtime.memory().load8(at)) << " ";
            if ((offset + 1u) % 16u == 0u) std::cerr << "\n";
        }
        std::cerr << "\n";
    }
}

void DiagnosticsFeature::report_threads() {
    std::cerr << "[tow3-threads] t_us=" << scheduler_.now_us()
              << " current_uid=" << scheduler_.current_uid()
              << " count=" << scheduler_.threads().size() << "\n";
    for (const auto &[uid, thread] : scheduler_.threads()) {
        std::cerr << "[tow3-threads] uid=" << uid
                  << " name=\"" << thread.name << "\""
                  << " state="
                  << Scheduler::thread_state_name(thread.state)
                  << " prio=" << thread.priority
                  << " entry=" << psprecomp::hex32(thread.entry)
                  << " pc=" << psprecomp::hex32(thread.context.pc)
                  << " ra=" << psprecomp::hex32(thread.context.gpr[31])
                  << "\n";
    }
    kernel_objects_.report_state();
}

} // namespace tow3::features::diagnostics
