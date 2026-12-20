// IoFileMgr + raw UMD disc device + ModuleMgr feature for ToW1.
//
// See tow1_io.hpp for the file/device/module model, callbacks and env knobs.
#include "tow1_io.hpp"

#include "tow1_env.hpp"

#include "psprecomp/common.hpp"
#include "psprecomp/elf32.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <ostream>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace tow1::features::io_file {

bool IoFileMgrFeature::file_diag() {
    static const bool enabled = tow1::env_present("PSPRECOMP_FILE_DIAG");
    return enabled;
}

bool IoFileMgrFeature::module_diag() {
    static const bool enabled = tow1::env_present("PSPRECOMP_MODULE_DIAG");
    return enabled;
}

void IoFileMgrFeature::initialize(std::uint32_t module_end) {
    module_end_ = module_end;
    files_.clear();
    next_fd_ = 3;
    read_diag_count_ = 0;
    lseek_diag_count_ = 0;
    dirs_.clear();
    next_dir_fd_ = 0x100;
    loaded_modules_.clear();
    next_module_uid_ = 0x400;
}

void IoFileMgrFeature::report_state(std::ostream &out) const {
    out << "[tow1] open files:\n";
    for (const auto &[fd, file] : files_) {
        out << "  fd=" << fd << " pos=" << file.position
            << " size=" << file.size << " path=\"" << file.psp_path << "\"\n";
    }
}

bool IoFileMgrFeature::is_device_root(const std::string &psp_path) {
    const auto colon = psp_path.find(':');
    if (colon == std::string::npos) return false;
    std::string rest = psp_path.substr(colon + 1u);
    while (!rest.empty() && (rest.front() == '/' || rest.front() == '\\')) {
        rest.erase(rest.begin());
    }
    return rest.empty();
}

std::filesystem::path IoFileMgrFeature::umd_image_path(psprecomp::Runtime &runtime) {
    if (const char *configured = tow1::env_value("PSPRECOMP_TOW1_ISO");
        configured != nullptr && *configured != '\0') {
        return std::filesystem::path(configured);
    }
    return runtime.game_root().parent_path() / "tow1.iso";
}

std::int32_t IoFileMgrFeature::open_host_file(psprecomp::Runtime &runtime, const std::string &psp_path,
                            std::uint32_t flags) {
    if (is_device_root(psp_path)) {
        const std::filesystem::path image = umd_image_path(runtime);
        std::error_code device_error;
        if (!std::filesystem::is_regular_file(image, device_error)) {
            if (file_diag()) {
                std::cerr << "[tow1][io] device ENOENT \"" << psp_path << "\" -> "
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
            std::cerr << "[tow1][io] open device fd=" << fd
                      << " image=\"" << image.string() << "\" size="
                      << files_[fd].size << "\n";
        }
        return fd;
    }

    const std::filesystem::path host_path = runtime.translate_path(psp_path);
    std::error_code error;
    if (!std::filesystem::is_regular_file(host_path, error)) {
        if (file_diag()) {
            std::cerr << "[tow1][io] open ENOENT \"" << psp_path << "\" -> "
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
        // Record the guest's actual .pmf file for the movie feature and reset
        // its PSMF stream byte accounting for the new stream.
        if (callbacks_.note_pmf_source != nullptr)
            callbacks_.note_pmf_source(host_path.string());
    }

    const std::int32_t fd = next_fd_++;
    files_.emplace(fd, std::move(handle));
    if (file_diag()) {
        std::cerr << "[tow1][io] open fd=" << fd << " size=" << files_[fd].size
                  << " \"" << psp_path << "\"\n";
    }
    return fd;
}

void IoFileMgrFeature::io_open(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_pointer = ctx.gpr[4];
    std::string path;
    if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u)) {
        path = runtime.memory().read_c_string(path_pointer, 1024u);
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(
        open_host_file(runtime, path, ctx.gpr[5])));
}

void IoFileMgrFeature::io_open_async(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_pointer = ctx.gpr[4];
    std::string path;
    if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u)) {
        path = runtime.memory().read_c_string(path_pointer, 1024u);
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(
        open_host_file(runtime, path, ctx.gpr[5])));
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[2]);
    if (fd >= 0) {
        const auto handle = files_.find(fd);
        if (handle != files_.end()) handle->second.async_result = 0;
    }
}

void IoFileMgrFeature::io_close(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, files_.erase(fd) == 1u ? 0u : 0x80010009u);
}

std::int32_t IoFileMgrFeature::read_host_file(psprecomp::Runtime &runtime, std::int32_t fd,
                            std::uint32_t buffer, std::uint32_t size,
                            std::uint32_t caller_ra) {
    const auto handle = files_.find(fd);
    if (handle == files_.end()) return 0x80010009; // EBADF
    if (size == 0u) return 0;

    // The raw UMD device is addressed in 2048-byte sectors by this title:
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
    const bool title_archive_read =
        handle->second.psp_path.find("title.arc") != std::string::npos ||
        handle->second.psp_path.find("umd") != std::string::npos;
    if (file_diag() && (read_diag_count_ < 24u || title_archive_read)) {
        if (read_diag_count_ < 24u) ++read_diag_count_;
        std::cerr << "[tow1][io] read fd=" << fd << " request=" << size
                  << (device ? " sectors" : " bytes")
                  << " bytes=" << got << " pos=" << handle->second.position
                  << " buf=" << psprecomp::hex32(buffer)
                  << " ra=" << psprecomp::hex32(caller_ra)
                  << " uid=" << (callbacks_.current_uid != nullptr
                          ? callbacks_.current_uid() : 0)
                  << " name=\""
                  << (callbacks_.current_thread_name != nullptr
                          ? callbacks_.current_thread_name() : std::string("?"))
                  << "\" path=\"" << handle->second.psp_path << "\"\n";
    }
    if (device)
        return static_cast<std::int32_t>(got / kSectorSize);
    return static_cast<std::int32_t>(got);
}

void IoFileMgrFeature::io_read(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, static_cast<std::uint32_t>(read_host_file(
        runtime, static_cast<std::int32_t>(ctx.gpr[4]), ctx.gpr[5], ctx.gpr[6],
        ctx.gpr[31])));
}

void IoFileMgrFeature::io_read_async(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t result = read_host_file(runtime, fd, ctx.gpr[5], ctx.gpr[6],
                                               ctx.gpr[31]);
    const auto handle = files_.find(fd);
    if (handle != files_.end()) handle->second.async_result = result;
    ctx.set_gpr(2, 0u);
}

void IoFileMgrFeature::io_wait_async_cb(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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

void IoFileMgrFeature::io_lseek(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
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
    // The raw UMD device is addressed in 2048-byte sectors by this title.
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
        std::cerr << "[tow1][io] lseek fd=" << fd << " offset=" << offset
                  << " whence=" << whence << " -> " << position
                  << " path=\"" << handle->second.psp_path << "\"\n";
    }
    const std::int64_t logical_position =
        handle->second.device ? position / 2048 : position;
    ctx.set_gpr(2, static_cast<std::uint32_t>(static_cast<std::uint64_t>(logical_position)));
    ctx.set_gpr(3, static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(logical_position) >> 32u));
}

void IoFileMgrFeature::io_getstat(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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

void IoFileMgrFeature::io_dopen(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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

void IoFileMgrFeature::io_dread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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

void IoFileMgrFeature::io_dclose(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, dirs_.erase(uid) == 1u ? 0u : 0x80010009u);
}

void IoFileMgrFeature::io_devctl(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t out_pointer = ctx.gpr[8];
    const std::uint32_t out_size = ctx.gpr[9];
    if (out_pointer != 0u && out_size != 0u &&
        runtime.memory().contains(out_pointer, out_size)) {
        runtime.memory().zero(out_pointer, out_size);
    }
    if (file_diag()) {
        std::cerr << "[tow1][io] devctl cmd=" << psprecomp::hex32(ctx.gpr[5])
                  << " out_size=" << out_size << "\n";
    }
    ctx.set_gpr(2, 0u);
}

void IoFileMgrFeature::io_ioctl(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t out_pointer = ctx.gpr[8];
    const std::uint32_t out_size = ctx.gpr[9];
    if (out_pointer != 0u && out_size != 0u &&
        runtime.memory().contains(out_pointer, out_size)) {
        runtime.memory().zero(out_pointer, out_size);
    }
    ctx.set_gpr(2, 0u);
}

void IoFileMgrFeature::io_write(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto handle = files_.find(fd);
    if (handle == files_.end()) {
        ctx.set_gpr(2, 0x80010009u);
        return;
    }
    ctx.set_gpr(2, handle->second.writable ? ctx.gpr[6] : 0x80010001u);
}

void IoFileMgrFeature::io_rename(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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

void IoFileMgrFeature::load_module(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_pointer = ctx.gpr[4];
    std::string path;
    if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u)) {
        path = runtime.memory().read_c_string(path_pointer, 1024u);
    }
    if (const char *size_text = tow1::env_value("PSPRECOMP_TOW1_LIBFONT_SIZE");
        size_text != nullptr && *size_text != '\0' &&
        path.find("libfont") != std::string::npos) {
        const std::uint32_t value =
            static_cast<std::uint32_t>(std::strtoul(size_text, nullptr, 0));
        if (value != 0u) runtime.memory().store32(0x08E0E3D4u, value);
    }
    const std::int32_t uid = next_module_uid_++;
    loaded_modules_.emplace(uid, LoadedModule{path});
    if (module_diag()) {
        std::cerr << "[tow1][module] load uid=" << uid << " path=\"" << path
                  << "\" flags=" << psprecomp::hex32(ctx.gpr[5]) << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void IoFileMgrFeature::start_module(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t status_pointer = ctx.gpr[7];
    if (status_pointer != 0u && runtime.memory().contains(status_pointer, 4u)) {
        // The libfont PRX is an encrypted ~SCE module: its entry point cannot be
        // AOT-executed, so the module manager would otherwise wait forever for
        // the entry to finish.  Report a completed module start here, in the
        // game's own sceKernelStartModule path, rather than faking it from the
        // dispatcher wake.  This keeps the title scene/font start sequence in
        // order instead of releasing user_main before the title load task runs.
        runtime.memory().store32(status_pointer, 1u);
    }
    if (module_diag()) {
        std::cerr << "[tow1][module] start uid=" << uid << "\n";
    }
    ctx.set_gpr(2, 0u);
}

void IoFileMgrFeature::stop_module(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t status_pointer = ctx.gpr[7];
    if (status_pointer != 0u && runtime.memory().contains(status_pointer, 4u)) {
        runtime.memory().store32(status_pointer, 0u);
    }
    ctx.set_gpr(2, 0u);
}

void IoFileMgrFeature::unload_module(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, loaded_modules_.erase(uid) == 1u ? 0u : 0x80020130u);
}

void IoFileMgrFeature::stop_unload_self_module_with_status(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, 0u);
}


void IoFileMgrFeature::register_hle(psprecomp::Runtime &runtime,
                                    const Callbacks &callbacks) {
    callbacks_ = callbacks;

    runtime.register_hle("IoFileMgrForUser", 0x109F50BCu, // sceIoOpen
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_open(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0x89AA9906u, // sceIoOpenAsync
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_open_async(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0x810C4BC3u, // sceIoClose
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_close(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0x6A638D83u, // sceIoRead
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_read(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0xA0B5A7C2u, // sceIoReadAsync
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_read_async(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0x35DBD746u, // sceIoWaitAsyncCB
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_wait_async_cb(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0x27EB27B8u, // sceIoLseek
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_lseek(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0xACE946E8u, // sceIoGetstat
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_getstat(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0xB29DDF9Cu, // sceIoDopen
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_dopen(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0xE3EB004Cu, // sceIoDread
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_dread(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0xEB092469u, // sceIoDclose
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_dclose(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0x54F5FB11u, // sceIoDevctl
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_devctl(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0x63632449u, // sceIoIoctl
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_ioctl(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0x42EC03ACu, // sceIoWrite
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_write(rt, ctx);
        });
    runtime.register_hle("IoFileMgrForUser", 0x779103A0u, // sceIoRename
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            io_rename(rt, ctx);
        });

    // The disc is modelled as permanently present/ready/readable; ToW1 only
    // imports the activate/check/stat/wait/register subset of sceUmdUser.
    runtime.register_hle("sceUmdUser", 0xAEE7404Du, // sceUmdRegisterUMDCallBack
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUmdUser", 0x46EBB729u, // sceUmdCheckMedium
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 1u);
        });
    runtime.register_hle("sceUmdUser", 0x6B4A146Cu, // sceUmdGetDriveStat
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0x32u); // PRESENT | READY | READABLE
        });
    runtime.register_hle("sceUmdUser", 0x8EF08FCEu, // sceUmdWaitDriveStat
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUmdUser", 0x4A9E5E29u, // sceUmdWaitDriveStatCB
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUmdUser", 0x6AF9B50Au, // sceUmdWaitDriveStatWithTimer
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUmdUser", 0xC6183D47u, // sceUmdActivate
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });


    runtime.register_hle("ModuleMgrForUser", 0x977DE386u, // sceKernelLoadModule
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            load_module(rt, ctx);
        });
    runtime.register_hle("ModuleMgrForUser", 0x50F0C1ECu, // sceKernelStartModule
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            start_module(rt, ctx);
        });
    runtime.register_hle("ModuleMgrForUser", 0xD1FF982Au, // sceKernelStopModule
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            stop_module(rt, ctx);
        });
    runtime.register_hle("ModuleMgrForUser", 0x2E0911AAu, // sceKernelUnloadModule
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            unload_module(rt, ctx);
        });
    runtime.register_hle("ModuleMgrForUser", 0x8F2DF740u, // sceKernelStopUnloadSelfModuleWithStatus
        [this](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            stop_unload_self_module_with_status(rt, ctx);
        });
    runtime.register_hle("ModuleMgrForUser", 0xF0A26395u, // sceKernelGetModuleId
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, kMainModuleUid);
        });
    runtime.register_hle("ModuleMgrForUser", 0xD8B73127u, // sceKernelGetModuleIdByAddress
        [this](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t address = ctx.gpr[4];
            const bool in_main_module =
                address >= psprecomp::kDefaultPspUserLoadBase &&
                address < module_end_;
            ctx.set_gpr(2, in_main_module ? kMainModuleUid : 0x80020130u);
        });
}

} // namespace tow1::features::io_file
