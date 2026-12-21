// IoFileMgr, ModuleMgr and EZBIND/UMD I/O HLE for ToW2. See tow2_io.hpp for
// the state owned by IoFeature and the environment switches.
#include "tow2_io.hpp"

#include "tow2_env.hpp"

#include "psprecomp/common.hpp"
#include "psprecomp/elf32.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace psprecomp {
// Defined by the renamed libfile.prx corpus.
void libfile_register_generated_functions(Runtime &runtime);
}

namespace tow2::features::io {
namespace {

// Plain-ELF libfile.prx module at 0x08000000 (64 KiB stack grows down from
// 0x08040000). Its export at base+0x10 runs natively through libfile_export.
constexpr std::uint32_t kLibfileBase = 0x08000000u;
constexpr std::uint32_t kLibfileStackTop = 0x08040000u;
constexpr std::uint32_t kLibfileStackSize = 0x00020000u;

} // namespace

IoFeature *IoFeature::s_active_ = nullptr;

IoFeature::IoFeature(Scheduler &scheduler,
                     intro_movie::IntroMovieFeature &intro_movie,
                     character_creation::CharacterCreationFeature &character_creation,
                     title_screen::TitleScreenFeature &title_screen)
    : scheduler_(scheduler),
      intro_movie_(intro_movie),
      character_creation_(character_creation),
      title_screen_(title_screen),
      file_diag_(tow2::env_present("PSPRECOMP_FILE_DIAG")),
      module_diag_(tow2::env_present("PSPRECOMP_MODULE_DIAG")) {
    s_active_ = this;
}

void IoFeature::inspect_archive_entry(const std::filesystem::path &host_path,
                                      const std::string &psp_path) {
    if (s_active_ != nullptr) s_active_->inspect_ezbind_archive(host_path, psp_path);
}

void IoFeature::register_hle(psprecomp::Runtime &runtime) {
    s_active_ = this;
    register_io_hle(runtime);
    register_module_hle(runtime);
    register_umd_hle(runtime);
}

void IoFeature::register_io_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("IoFileMgrForUser", 0x109F50BCu, // sceIoOpen
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_open(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x89AA9906u, // sceIoOpenAsync
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_open_async(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x810C4BC3u, // sceIoClose
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_close(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x6A638D83u, // sceIoRead
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_read(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xA0B5A7C2u, // sceIoReadAsync
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_read_async(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x35DBD746u, // sceIoWaitAsyncCB
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_wait_async_cb(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x27EB27B8u, // sceIoLseek
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_lseek(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xACE946E8u, // sceIoGetstat
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_getstat(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xB29DDF9Cu, // sceIoDopen
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_dopen(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xE3EB004Cu, // sceIoDread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_dread(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xEB092469u, // sceIoDclose
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_dclose(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x54F5FB11u, // sceIoDevctl
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_devctl(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x63632449u, // sceIoIoctl
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_ioctl(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x42EC03ACu, // sceIoWrite
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_write(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x779103A0u, // sceIoRename
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_rename(rt, ctx); });
}

void IoFeature::register_module_hle(psprecomp::Runtime &runtime) {
    runtime.register_hle("ModuleMgrForUser", 0x977DE386u, // sceKernelLoadModule
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { load_module(rt, ctx); });
    runtime.register_hle("ModuleMgrForUser", 0x50F0C1ECu, // sceKernelStartModule
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { start_module(rt, ctx); });
    runtime.register_hle("ModuleMgrForUser", 0xD1FF982Au, // sceKernelStopModule
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { stop_module(rt, ctx); });
    runtime.register_hle("ModuleMgrForUser", 0x2E0911AAu, // sceKernelUnloadModule
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { unload_module(rt, ctx); });
    runtime.register_hle("ModuleMgrForUser", 0x8F2DF740u, // sceKernelStopUnloadSelfModuleWithStatus
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            stop_unload_self_module_with_status(rt, ctx);
        });
    runtime.register_hle("libfile", 0xD8E69C7Du, // tow-2 libfile export
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            libfile_export(rt, ctx);
        });
    runtime.register_hle("ModuleMgrForUser", 0xF0A26395u, // sceKernelGetModuleId
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 1u);
        });
    runtime.register_hle("ModuleMgrForUser", 0xD8B73127u, // sceKernelGetModuleIdByAddress
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t address = ctx.gpr[4];
            const bool in_main_module =
                address >= psprecomp::kDefaultPspUserLoadBase && address < module_end_;
            ctx.set_gpr(2, in_main_module ? 1u : 0x80020130u);
        });
}

void IoFeature::register_umd_hle(psprecomp::Runtime &runtime) {
    // The disc is modelled as permanently present/ready/readable.
    runtime.register_hle("sceUmdUser", 0xAEE7404Du, // sceUmdRegisterUMDCallBack
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUmdUser", 0x46EBB729u, // sceUmdCheckMedium
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("sceUmdUser", 0x6B4A146Cu, // sceUmdGetDriveStat
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0x32u); });
    runtime.register_hle("sceUmdUser", 0x8EF08FCEu, // sceUmdWaitDriveStat
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUmdUser", 0x4A9E5E29u, // sceUmdWaitDriveStatCB
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUmdUser", 0x6AF9B50Au, // sceUmdWaitDriveStatWithTimer
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUmdUser", 0xC6183D47u, // sceUmdActivate
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
}

bool IoFeature::is_device_root(const std::string &psp_path) {
    const auto colon = psp_path.find(':');
    if (colon == std::string::npos) return false;
    std::string rest = psp_path.substr(colon + 1u);
    while (!rest.empty() && (rest.front() == '/' || rest.front() == '\\')) {
        rest.erase(rest.begin());
    }
    return rest.empty();
}

const EzbindArchive *IoFeature::find_ezbind_archive(
    const std::string &psp_path) {
    const auto it = ezbind_archives_.find(psp_path);
    return it == ezbind_archives_.end() ? nullptr : &it->second;
}

void IoFeature::inspect_ezbind_archive(const std::filesystem::path &host_path,
                                       const std::string &psp_path) {
    if (host_path.extension() != ".arc") return;
    if (ezbind_archives_.contains(psp_path)) return;

    tow2::EzbindArchive archive;
    std::string error;
    if (!archive.load(host_path, &error)) {
        if (file_diag()) {
            std::cerr << "[tow2][ezbind] skip \"" << psp_path << "\": " << error
                      << "\n";
        }
        return;
    }

    std::cerr << "[tow2][ezbind] archive=\"" << psp_path << "\" version="
              << archive.version() << " entries=" << archive.entries().size()
              << "\n";
    for (const auto &entry : archive.entries()) {
        std::cerr << "[tow2][ezbind]   " << entry.name << " off="
                  << entry.data_offset << " size=" << entry.size << " hash="
                  << psprecomp::hex32(entry.hash) << "\n";
    }
    ezbind_archives_.emplace(psp_path, std::move(archive));
}

std::filesystem::path IoFeature::umd_image_path(psprecomp::Runtime &runtime) {
    if (const char *configured = tow2::env_value("PSPRECOMP_TOW2_ISO");
        configured != nullptr && *configured != '\0') {
        return std::filesystem::path(configured);
    }
    return runtime.game_root().parent_path() / "tow2.iso";
}

std::int32_t IoFeature::open_host_file(psprecomp::Runtime &runtime,
                                       const std::string &psp_path,
                                       std::uint32_t flags) {
    if (is_device_root(psp_path)) {
        const std::filesystem::path image = umd_image_path(runtime);
        std::error_code device_error;
        if (!std::filesystem::is_regular_file(image, device_error)) {
            if (file_diag()) {
                std::cerr << "[tow2][io] device ENOENT \"" << psp_path << "\" -> "
                          << image.string() << "\n";
            }
            return 0x80010002;
        }
        FileHandle handle{};
        handle.stream.open(image, std::ios::binary);
        if (!handle.stream) return 0x80010001;
        handle.size = std::filesystem::file_size(image, device_error);
        handle.position = 0;
        handle.psp_path = psp_path;
        handle.device = true;
        const std::int32_t fd = next_fd_++;
        files_.emplace(fd, std::move(handle));
        if (file_diag()) {
            std::cerr << "[tow2][io] open device fd=" << fd
                      << " image=\"" << image.string() << "\" size="
                      << files_[fd].size << "\n";
        }
        return fd;
    }

    const std::filesystem::path host_path = runtime.translate_path(psp_path);
    std::error_code error;
    if (!std::filesystem::is_regular_file(host_path, error)) {
        if (file_diag()) {
            std::cerr << "[tow2][io] open ENOENT \"" << psp_path << "\" -> "
                      << host_path.string() << "\n";
        }
        return 0x80010002; // ENOENT
    }
    FileHandle handle{};
    handle.stream.open(host_path, std::ios::binary);
    if (!handle.stream) return 0x80010001; // EACCES
    handle.size = std::filesystem::file_size(host_path, error);
    handle.position = 0;
    handle.psp_path = psp_path;
    handle.writable = (flags & 3u) != 1u; // O_WRONLY or O_RDWR
    if (host_path.extension() == ".pmf") {
        // PSMF packets are 2048 bytes; the packet count drives ringbuffer
        // accounting for the intro movie (features/gameplay/tow2_intro_movie.cpp).
        intro_movie_.note_pmf_source(
            host_path.string(), static_cast<std::uint32_t>(handle.size / 2048u));
    }

    const std::int32_t fd = next_fd_++;
    files_.emplace(fd, std::move(handle));
    if (file_diag()) {
        std::cerr << "[tow2][io] open fd=" << fd << " size=" << files_[fd].size
                  << " \"" << psp_path << "\"\n";
    }
    inspect_ezbind_archive(host_path, psp_path);
    return fd;
}

void IoFeature::io_open(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_pointer = ctx.gpr[4];
    std::string path;
    if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u)) {
        path = runtime.memory().read_c_string(path_pointer, 1024u);
    }
    const std::int32_t fd = open_host_file(runtime, path, ctx.gpr[5]);
    ctx.set_gpr(2, static_cast<std::uint32_t>(fd));
    if (file_diag() && fd >= 0) {
        std::cerr << "[tow2][io] open-ra fd=" << fd
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " uid=" << scheduler_.current_uid()
                  << " path=\"" << path << "\"\n";
    }
}

void IoFeature::io_open_async(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    io_open(runtime, ctx);
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[2]);
    if (fd >= 0) {
        const auto handle = files_.find(fd);
        if (handle != files_.end()) handle->second.async_result = 0;
    }
}

void IoFeature::io_close(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, files_.erase(fd) == 1u ? 0u : 0x80010009u);
}

std::int32_t IoFeature::read_host_file(psprecomp::Runtime &runtime,
                                       std::int32_t fd,
                                       std::uint32_t buffer,
                                       std::uint32_t size,
                                       std::uint32_t caller_ra) {
    const auto handle = files_.find(fd);
    if (handle == files_.end()) return 0x80010009; // EBADF
    if (size == 0u) return 0;

    // The raw UMD device is addressed in 2048-byte sectors by this engine:
    // sceIoRead's count is a sector count, and the return value is the number
    // of sectors read. Normal files use byte counts.
    constexpr std::uint64_t kSectorSize = 2048u;
    const bool device = handle->second.device;
    const std::uint64_t requested =
        device ? static_cast<std::uint64_t>(size) * kSectorSize
               : static_cast<std::uint64_t>(size);
    if (requested > std::numeric_limits<std::uint32_t>::max() ||
        buffer == 0u ||
        !runtime.memory().contains(buffer, static_cast<std::size_t>(requested)))
        return 0x80010014;

    const std::uint64_t remaining =
        handle->second.size > handle->second.position
            ? handle->second.size - handle->second.position : 0u;
    const std::size_t to_read =
        static_cast<std::size_t>(std::min<std::uint64_t>(requested, remaining));
    if (to_read == 0u) return 0;

    std::vector<std::uint8_t> data(to_read);
    handle->second.stream.clear();
    handle->second.stream.seekg(static_cast<std::streamoff>(handle->second.position));
    handle->second.stream.read(reinterpret_cast<char *>(data.data()),
                               static_cast<std::streamsize>(to_read));
    const std::size_t got = static_cast<std::size_t>(handle->second.stream.gcount());
    if (got != 0u) {
        runtime.memory().copy_in(buffer, std::span<const std::uint8_t>(data.data(), got));
        handle->second.position += got;
    }
    if (device && got >= 1369296u &&
        runtime.memory().contains(buffer, 8u)) {
        const std::uint64_t start = handle->second.position - got;
        char head[9] = {};
        for (std::uint32_t i = 0; i < 8u; ++i) {
            head[i] = static_cast<char>(runtime.memory().load8(buffer + i));
        }
        std::cerr << "[tow2][archive] raw device load start=" << start
                  << " bytes=" << got << " buf="
                  << psprecomp::hex32(buffer) << " head=\"" << head
                  << "\" path=\"" << handle->second.psp_path
                  << "\" t_us=" << scheduler_.now_us()
                  << " ra=" << psprecomp::hex32(caller_ra)
                  << " uid=" << scheduler_.current_uid() << "\n";
        character_creation_.note_archive_read(got);
        title_screen_.note_title_archive_loaded(
            buffer, static_cast<std::uint32_t>(got));
        if (runtime.memory().contains(buffer + 0x160u, 16u) &&
            runtime.memory().contains(buffer + 0x26Cu, 4u)) {
            char name[16] = {};
            for (std::uint32_t i = 0; i < 15u; ++i) {
                name[i] = static_cast<char>(runtime.memory().load8(buffer + 0x160u + i));
            }
            std::cerr << "[tow2][archive] name_table[0]=\"" << name
                      << "\" entry_data_head="
                      << psprecomp::hex32(runtime.memory().load32(buffer + 0x26Cu))
                      << "\n";
        }
    }
    if (file_diag() && read_diag_count_ < 24u) {
        ++read_diag_count_;
        const Scheduler::ThreadRecord *current =
            scheduler_.find_thread(scheduler_.current_uid());
        std::cerr << "[tow2][io] read fd=" << fd << " request=" << size
                  << (device ? " sectors" : " bytes")
                  << " bytes=" << got << " pos=" << handle->second.position
                  << " buf=" << psprecomp::hex32(buffer)
                  << " ra=" << psprecomp::hex32(caller_ra)
                  << " uid=" << scheduler_.current_uid()
                  << " name=\"" << (current != nullptr ? current->name : "?")
                  << "\" path=\"" << handle->second.psp_path << "\"\n";
    }
    if (device)
        return static_cast<std::int32_t>(got / kSectorSize);
    return static_cast<std::int32_t>(got);
}

void IoFeature::io_read(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, static_cast<std::uint32_t>(read_host_file(
        runtime, static_cast<std::int32_t>(ctx.gpr[4]), ctx.gpr[5], ctx.gpr[6],
        ctx.gpr[31])));
}

void IoFeature::io_read_async(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t result = read_host_file(runtime, fd, ctx.gpr[5], ctx.gpr[6],
                                               ctx.gpr[31]);
    const auto handle = files_.find(fd);
    if (handle != files_.end()) handle->second.async_result = result;
    ctx.set_gpr(2, 0u);
}

void IoFeature::io_wait_async_cb(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t result_pointer = ctx.gpr[5];
    const auto handle = files_.find(fd);
    const std::int64_t result = handle != files_.end() ? handle->second.async_result : 0;
    if (result_pointer != 0u && runtime.memory().contains(result_pointer, 8u)) {
        runtime.memory().store32(result_pointer,
                                 static_cast<std::uint32_t>(result));
        runtime.memory().store32(result_pointer + 4u,
                                 static_cast<std::uint32_t>(
                                     static_cast<std::uint64_t>(result) >> 32u));
    }
    ctx.set_gpr(2, 0u);
}

void IoFeature::io_lseek(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    // MIPS o32 aligns a 64-bit argument to an even register pair: the fd is
    // a0, the aligned SceOff occupies a2/a3, and whence is a4 (t0).
    const std::int64_t offset = static_cast<std::int64_t>(
        static_cast<std::uint64_t>(ctx.gpr[6]) |
        (static_cast<std::uint64_t>(ctx.gpr[7]) << 32u));
    const std::int32_t whence = static_cast<std::int32_t>(ctx.gpr[8]);
    const auto handle = files_.find(fd);
    if (handle == files_.end()) {
        ctx.set_gpr(2, 0x80010009u);
        ctx.set_gpr(3, 0u);
        return;
    }
    const std::int64_t byte_offset = handle->second.device ? offset * 2048 : offset;
    std::int64_t position = 0;
    if (whence == 0) position = byte_offset;
    else if (whence == 1) position = static_cast<std::int64_t>(handle->second.position) + byte_offset;
    else position = static_cast<std::int64_t>(handle->second.size) + byte_offset;
    if (position < 0) position = 0;
    if (static_cast<std::uint64_t>(position) > handle->second.size) {
        position = static_cast<std::int64_t>(handle->second.size);
    }
    handle->second.position = static_cast<std::uint64_t>(position);
    handle->second.stream.clear();
    handle->second.stream.seekg(static_cast<std::streamoff>(position));
    if (file_diag() && lseek_diag_count_ < 24u) {
        ++lseek_diag_count_;
        std::cerr << "[tow2][io] lseek fd=" << fd << " offset=" << offset
                  << " whence=" << whence << " -> " << position
                  << " path=\"" << handle->second.psp_path << "\"\n";
    }
    const std::int64_t logical_position =
        handle->second.device ? position / 2048 : position;
    ctx.set_gpr(2, static_cast<std::uint32_t>(static_cast<std::uint64_t>(logical_position)));
    ctx.set_gpr(3, static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(logical_position) >> 32u));
}

void IoFeature::io_getstat(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_pointer = ctx.gpr[4];
    const std::uint32_t stat_pointer = ctx.gpr[5];
    std::string path;
    if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u)) {
        path = runtime.memory().read_c_string(path_pointer, 1024u);
    }
    if (is_device_root(path)) {
        const std::filesystem::path image = umd_image_path(runtime);
        std::error_code device_error;
        const std::uint64_t size = std::filesystem::is_regular_file(image, device_error)
            ? std::filesystem::file_size(image, device_error) : 0u;
        if (stat_pointer == 0u || !runtime.memory().contains(stat_pointer, 88u)) {
            ctx.set_gpr(2, 0x80010014u);
            return;
        }
        runtime.memory().zero(stat_pointer, 88u);
        runtime.memory().store32(stat_pointer, 0x21FFu);
        runtime.memory().store32(stat_pointer + 8u,
                                 static_cast<std::uint32_t>(size));
        runtime.memory().store32(stat_pointer + 12u,
                                 static_cast<std::uint32_t>(size >> 32u));
        ctx.set_gpr(2, 0u);
        return;
    }

    const std::filesystem::path host_path = runtime.translate_path(path);
    std::error_code error;
    const bool directory = std::filesystem::is_directory(host_path, error);
    const bool regular = std::filesystem::is_regular_file(host_path, error);
    if (!directory && !regular) {
        ctx.set_gpr(2, 0x80010002u);
        return;
    }
    if (stat_pointer == 0u || !runtime.memory().contains(stat_pointer, 88u)) {
        ctx.set_gpr(2, 0x80010014u);
        return;
    }
    const std::uint64_t size = regular
        ? std::filesystem::file_size(host_path, error) : 0u;
    runtime.memory().zero(stat_pointer, 88u);
    runtime.memory().store32(stat_pointer, directory ? 0x11FFu : 0x21FFu);
    runtime.memory().store32(stat_pointer + 8u, static_cast<std::uint32_t>(size));
    runtime.memory().store32(stat_pointer + 12u,
                             static_cast<std::uint32_t>(size >> 32u));
    ctx.set_gpr(2, 0u);
}

void IoFeature::io_dopen(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_pointer = ctx.gpr[4];
    std::string path;
    if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u)) {
        path = runtime.memory().read_c_string(path_pointer, 1024u);
    }
    const std::filesystem::path host_path = runtime.translate_path(path);
    std::error_code error;
    if (!std::filesystem::is_directory(host_path, error)) {
        ctx.set_gpr(2, 0x80010002u);
        return;
    }
    DirHandle handle{};
    for (const auto &entry : std::filesystem::directory_iterator(host_path, error)) {
        handle.entries.push_back(entry);
    }
    const std::int32_t uid = next_dir_fd_++;
    dirs_.emplace(uid, std::move(handle));
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void IoFeature::io_dread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t entry_pointer = ctx.gpr[5];
    const auto handle = dirs_.find(uid);
    if (handle == dirs_.end() || handle->second.next >= handle->second.entries.size()) {
        ctx.set_gpr(2, 0u);
        return;
    }
    if (entry_pointer == 0u || !runtime.memory().contains(entry_pointer, 352u)) {
        ctx.set_gpr(2, 0x80010014u);
        return;
    }
    const std::filesystem::directory_entry &entry =
        handle->second.entries[handle->second.next++];
    std::error_code error;
    const bool directory = entry.is_directory(error);
    const std::uint64_t size = entry.is_regular_file(error)
        ? entry.file_size(error) : 0u;
    runtime.memory().zero(entry_pointer, 352u);
    runtime.memory().store32(entry_pointer, directory ? 0x11FFu : 0x21FFu);
    runtime.memory().store32(entry_pointer + 8u, static_cast<std::uint32_t>(size));
    runtime.memory().store32(entry_pointer + 12u,
                             static_cast<std::uint32_t>(size >> 32u));
    const std::string name = entry.path().filename().string();
    std::vector<std::uint8_t> bytes(name.begin(), name.end());
    bytes.push_back(0u);
    if (bytes.size() > 256u) bytes.resize(256u);
    runtime.memory().copy_in(entry_pointer + 88u, bytes);
    ctx.set_gpr(2, 1u);
}

void IoFeature::io_dclose(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, dirs_.erase(uid) == 1u ? 0u : 0x80010009u);
}

void IoFeature::io_devctl(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t out_pointer = ctx.gpr[8];
    const std::uint32_t out_size = ctx.gpr[9];
    if (out_pointer != 0u && out_size != 0u &&
        runtime.memory().contains(out_pointer, out_size)) {
        runtime.memory().zero(out_pointer, out_size);
    }
    if (file_diag()) {
        std::cerr << "[tow2][io] devctl cmd=" << psprecomp::hex32(ctx.gpr[5])
                  << " out_size=" << out_size << "\n";
    }
    ctx.set_gpr(2, 0u);
}

void IoFeature::io_ioctl(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t out_pointer = ctx.gpr[8];
    const std::uint32_t out_size = ctx.gpr[9];
    if (out_pointer != 0u && out_size != 0u &&
        runtime.memory().contains(out_pointer, out_size)) {
        runtime.memory().zero(out_pointer, out_size);
    }
    ctx.set_gpr(2, 0u);
}

void IoFeature::io_write(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto handle = files_.find(fd);
    if (handle == files_.end()) {
        ctx.set_gpr(2, 0x80010009u);
        return;
    }
    ctx.set_gpr(2, handle->second.writable ? ctx.gpr[6] : 0x80010001u);
}

void IoFeature::io_rename(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t old_pointer = ctx.gpr[4];
    const std::uint32_t new_pointer = ctx.gpr[5];
    std::string old_path;
    std::string new_path;
    if (old_pointer != 0u && runtime.memory().contains(old_pointer, 1u))
        old_path = runtime.memory().read_c_string(old_pointer, 1024u);
    if (new_pointer != 0u && runtime.memory().contains(new_pointer, 1u))
        new_path = runtime.memory().read_c_string(new_pointer, 1024u);
    std::error_code error;
    std::filesystem::rename(runtime.translate_path(old_path),
                            runtime.translate_path(new_path), error);
    ctx.set_gpr(2, error ? 0x80010005u : 0u);
}

void IoFeature::load_module(psprecomp::Runtime &runtime,
                            psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_pointer = ctx.gpr[4];
    std::string path;
    if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u)) {
        path = runtime.memory().read_c_string(path_pointer, 1024u);
    }
    const std::int32_t uid = next_module_uid_++;
    loaded_modules_.emplace(uid, LoadedModule{path});
    if (module_diag()) {
        std::cerr << "[tow2][module] load uid=" << uid << " path=\"" << path
                  << "\" flags=" << psprecomp::hex32(ctx.gpr[5]) << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void IoFeature::start_module(psprecomp::Runtime &runtime,
                             psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t status_pointer = ctx.gpr[7];
    if (status_pointer != 0u && runtime.memory().contains(status_pointer, 4u)) {
        runtime.memory().store32(status_pointer, 0u);
    }
    if (module_diag()) {
        std::cerr << "[tow2][module] start uid=" << uid << "\n";
    }
    ctx.set_gpr(2, 0u);
}

void IoFeature::stop_module(psprecomp::Runtime &runtime,
                            psprecomp::AllegrexContext &ctx) {
    const std::uint32_t status_pointer = ctx.gpr[7];
    if (status_pointer != 0u && runtime.memory().contains(status_pointer, 4u)) {
        runtime.memory().store32(status_pointer, 0u);
    }
    ctx.set_gpr(2, 0u);
}

void IoFeature::unload_module(psprecomp::Runtime &,
                              psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, loaded_modules_.erase(uid) == 1u ? 0u : 0x80020130u);
}

void IoFeature::stop_unload_self_module_with_status(
    psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, 0u);
}

// Load and register the plain-ELF libfile.prx secondary module.
void IoFeature::load_libfile_module(psprecomp::Runtime &runtime,
                                    const std::filesystem::path &path) {
    if (libfile_loaded_) return;
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) {
        std::cerr << "[tow2][module] libfile.prx not found: " << path.string() << "\n";
        return;
    }
    auto elf = psprecomp::Elf32Image::from_file(path);
    const auto stats = elf.load_and_relocate(runtime.memory(), kLibfileBase);
    if (stats.unsupported != 0u || stats.invalid != 0u) {
        std::cerr << "[tow2][module] libfile relocation failed: unsupported="
                  << stats.unsupported << " invalid=" << stats.invalid << "\n";
        return;
    }
    const auto module = elf.find_module_info(runtime.memory(), kLibfileBase);
    if (!module) {
        std::cerr << "[tow2][module] libfile module info not found\n";
        return;
    }
    libfile_gp_ = module->gp;
    libfile_stack_top_ = kLibfileStackTop;
    runtime.memory().zero(kLibfileStackTop - kLibfileStackSize, kLibfileStackSize);
    psprecomp::libfile_register_generated_functions(runtime);
    libfile_loaded_ = true;
    std::cerr << "[tow2][module] libfile loaded base=" << psprecomp::hex32(kLibfileBase)
              << " gp=" << psprecomp::hex32(libfile_gp_) << "\n";
}

void IoFeature::libfile_export(psprecomp::Runtime &rt,
                               psprecomp::AllegrexContext &ctx) {
    if (!libfile_loaded_) {
        ctx.set_gpr(2, 0xFFFFFFFFu);
        return;
    }
    // Call the real libfile export in an isolated context. The module is
    // loaded at kLibfileBase; its export is at base+0x10.
    psprecomp::AllegrexContext module_ctx = ctx;
    module_ctx.pc = kLibfileBase + 0x10u;
    module_ctx.set_gpr(28, libfile_gp_);
    const std::uint32_t stack = libfile_stack_top_ - 0x100u;
    module_ctx.set_gpr(26, stack);
    module_ctx.set_gpr(29, stack);
    module_ctx.set_gpr(30, stack);
    module_ctx.set_gpr(31, kLibfileBase); // sentinel return
    if (!rt.invoke_isolated_aot(module_ctx.pc, module_ctx)) {
        ctx.set_gpr(2, 0xFFFFFFFFu);
        return;
    }
    ctx.set_gpr(2, module_ctx.gpr[2]);
    ctx.set_gpr(3, module_ctx.gpr[3]);
}

} // namespace tow2::features::io
