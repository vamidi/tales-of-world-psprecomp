// IoFileMgr, ModuleMgr and EZBIND/UMD I/O HLE for ToW3. See tow3_io.hpp for
// the state owned by IoFeature and the environment switches.
#include "tow3_io.hpp"

#include "tow3_env.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <cctype>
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

namespace tow3::features::io {

IoFeature::IoFeature(Scheduler &scheduler,
                     intro_movie::IntroMovieFeature &intro_movie,
                     character_creation::CharacterCreationFeature &character_creation,
                     title_screen::TitleScreenFeature &title_screen)
    : scheduler_(scheduler),
      intro_movie_(intro_movie),
      character_creation_(character_creation),
      title_screen_(title_screen),
      file_diag_(tow3::env_present("PSPRECOMP_FILE_DIAG")),
      module_diag_(tow3::env_present("PSPRECOMP_MODULE_DIAG")) {}

void IoFeature::register_hle(psprecomp::Runtime &runtime) {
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

bool IoFeature::is_device_root(const std::string &psp_path) const {
    const auto colon = psp_path.find(':');
    if (colon == std::string::npos) return false;
    std::string rest = psp_path.substr(colon + 1u);
    while (!rest.empty() && (rest.front() == '/' || rest.front() == '\\')) {
        rest.erase(rest.begin());
    }
    return rest.empty();
}

const EzbindArchive *IoFeature::find_ezbind_archive(
    const std::string &psp_path) const {
    const auto it = ezbind_archives_.find(psp_path);
    return it == ezbind_archives_.end() ? nullptr : &it->second;
}

void IoFeature::inspect_ezbind_archive(const std::filesystem::path &host_path,
                                       const std::string &psp_path) {
    if (host_path.extension() != ".arc") return;
    if (ezbind_archives_.contains(psp_path)) return;

    tow3::EzbindArchive archive;
    std::string error;
    if (!archive.load(host_path, &error)) {
        if (file_diag()) {
            std::cerr << "[tow3][ezbind] skip \"" << psp_path << "\": " << error
                      << "\n";
        }
        return;
    }

    std::cerr << "[tow3][ezbind] archive=\"" << psp_path << "\" version="
              << archive.version() << " entries=" << archive.entries().size()
              << "\n";
    for (const auto &entry : archive.entries()) {
        std::cerr << "[tow3][ezbind]   " << entry.name << " off="
                  << entry.data_offset << " size=" << entry.size << " hash="
                  << psprecomp::hex32(entry.hash) << "\n";
    }
    ezbind_archives_.emplace(psp_path, std::move(archive));
}

std::filesystem::path IoFeature::umd_image_path(
    psprecomp::Runtime &runtime) const {
    if (const char *configured = tow3::env_value("PSPRECOMP_TOW3_ISO");
        configured != nullptr && *configured != '\0') {
        return std::filesystem::path(configured);
    }
    const std::filesystem::path game_dir = runtime.game_root().parent_path();
    const std::filesystem::path preferred = game_dir / "tow3.iso";
    std::error_code error;
    if (std::filesystem::is_regular_file(preferred, error)) return preferred;
    std::filesystem::path best;
    std::uintmax_t best_size = 0u;
    if (std::filesystem::is_directory(game_dir, error)) {
        for (const auto &entry :
             std::filesystem::directory_iterator(game_dir, error)) {
            std::error_code entry_error;
            if (!entry.is_regular_file(entry_error)) continue;
            const auto extension = entry.path().extension().string();
            if (extension != ".iso" && extension != ".ISO") continue;
            const std::uintmax_t size = entry.file_size(entry_error);
            if (size >= best_size) {
                best = entry.path();
                best_size = size;
            }
        }
    }
    return best.empty() ? preferred : best;
}

std::string IoFeature::normalize_psp_path(const std::string &psp_path) {
    std::string relative = psp_path;
    const auto colon = relative.find(':');
    if (colon != std::string::npos) relative.erase(0, colon + 1u);
    while (!relative.empty() && (relative.front() == '/' || relative.front() == '\\'))
        relative.erase(relative.begin());
    std::string out;
    out.reserve(relative.size());
    for (char ch : relative) {
        if (ch == '\\') ch = '/';
        out.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::optional<IoFeature::SceLbnRequest> IoFeature::parse_sce_lbn_path(
    const std::string &psp_path) {
    const auto lbn_pos = psp_path.find("sce_lbn");
    if (lbn_pos == std::string::npos) return std::nullopt;
    auto parse_hex_at = [&](std::size_t pos, std::uint32_t &out) -> bool {
        if (pos + 1u < psp_path.size() && psp_path[pos] == '0' &&
            (psp_path[pos + 1u] == 'x' || psp_path[pos + 1u] == 'X')) {
            pos += 2u;
        }
        const std::size_t start = pos;
        std::uint64_t value = 0u;
        while (pos < psp_path.size()) {
            const char ch = psp_path[pos];
            if (ch >= '0' && ch <= '9') value = value * 16u + (ch - '0');
            else if (ch >= 'a' && ch <= 'f') value = value * 16u + (ch - 'a' + 10);
            else if (ch >= 'A' && ch <= 'F') value = value * 16u + (ch - 'A' + 10);
            else break;
            ++pos;
        }
        if (pos == start) return false;
        out = static_cast<std::uint32_t>(value);
        return true;
    };
    SceLbnRequest request{};
    std::size_t cursor = lbn_pos + 7u;
    if (!parse_hex_at(cursor, request.sector)) return std::nullopt;
    const auto size_pos = psp_path.find("_size", cursor);
    if (size_pos == std::string::npos) return std::nullopt;
    cursor = size_pos + 5u;
    if (!parse_hex_at(cursor, request.size)) return std::nullopt;
    return request;
}

void IoFeature::parse_iso_directory(psprecomp::Runtime &runtime,
                                    std::ifstream &image,
                                    std::uint32_t extent,
                                    std::uint32_t size,
                                    const std::string &prefix, int depth) {
    (void)runtime;
    if (depth > 16 || size == 0u || size > 0x100000u) return;
    std::vector<std::uint8_t> data(size);
    image.clear();
    image.seekg(static_cast<std::streamoff>(static_cast<std::uint64_t>(extent) * 2048u));
    image.read(reinterpret_cast<char *>(data.data()),
               static_cast<std::streamsize>(data.size()));
    const std::size_t got = static_cast<std::size_t>(image.gcount());
    if (got < 34u) return;
    auto read_le32 = [&](std::size_t at) {
        return static_cast<std::uint32_t>(data[at]) |
               (static_cast<std::uint32_t>(data[at + 1u]) << 8u) |
               (static_cast<std::uint32_t>(data[at + 2u]) << 16u) |
               (static_cast<std::uint32_t>(data[at + 3u]) << 24u);
    };
    std::uint32_t offset = 0u;
    while (offset + 34u <= got) {
        const std::uint8_t record_length = data[offset];
        if (record_length == 0u) {
            const std::uint32_t next_sector =
                ((offset / 2048u) + 1u) * 2048u;
            if (next_sector <= offset) break;
            offset = next_sector;
            continue;
        }
        if (record_length < 34u || offset + record_length > got) break;
        const std::uint32_t child_extent = read_le32(offset + 2u);
        const std::uint32_t child_size = read_le32(offset + 10u);
        const std::uint8_t flags = data[offset + 25u];
        const std::uint8_t name_length = data[offset + 32u];
        const std::size_t name_start = offset + 33u;
        if (name_length != 0u && name_start + name_length <= offset + record_length) {
            const std::uint8_t first = data[name_start];
            if (!(name_length == 1u && (first == 0u || first == 1u))) {
                std::string name(reinterpret_cast<const char *>(data.data() + name_start),
                                 name_length);
                const auto version = name.find(';');
                if (version != std::string::npos) name.erase(version);
                for (char &ch : name)
                    ch = static_cast<char>(
                        std::tolower(static_cast<unsigned char>(ch)));
                const std::string full_path =
                    prefix.empty() ? name : prefix + "/" + name;
                iso_index_[full_path] = IsoExtent{child_extent, child_size};
                if ((flags & 0x02u) != 0u && child_size != 0u &&
                    child_extent != extent) {
                    parse_iso_directory(runtime, image, child_extent, child_size,
                                        full_path, depth + 1);
                }
            }
        }
        offset += record_length;
    }
}

void IoFeature::ensure_iso_index(psprecomp::Runtime &runtime) {
    if (iso_index_loaded_) return;
    iso_index_loaded_ = true;
    const std::filesystem::path image_path = umd_image_path(runtime);
    std::error_code error;
    if (!std::filesystem::is_regular_file(image_path, error)) return;
    std::ifstream image(image_path, std::ios::binary);
    if (!image) return;
    std::vector<std::uint8_t> descriptor(2048u);
    image.seekg(16 * 2048);
    image.read(reinterpret_cast<char *>(descriptor.data()),
               static_cast<std::streamsize>(descriptor.size()));
    if (image.gcount() < 2048 || std::memcmp(descriptor.data() + 1u, "CD001", 5u) != 0)
        return;
    auto read_le32 = [&](std::size_t at) {
        return static_cast<std::uint32_t>(descriptor[at]) |
               (static_cast<std::uint32_t>(descriptor[at + 1u]) << 8u) |
               (static_cast<std::uint32_t>(descriptor[at + 2u]) << 16u) |
               (static_cast<std::uint32_t>(descriptor[at + 3u]) << 24u);
    };
    const std::uint32_t root_extent = read_le32(156u + 2u);
    const std::uint32_t root_size = read_le32(156u + 10u);
    parse_iso_directory(runtime, image, root_extent, root_size, "", 0);
}

std::uint32_t IoFeature::iso_lbn_for_path(psprecomp::Runtime &runtime,
                                          const std::string &psp_path) {
    ensure_iso_index(runtime);
    const std::string key = normalize_psp_path(psp_path);
    const auto found = iso_index_.find(key);
    return found == iso_index_.end() ? 0u : found->second.lba;
}

void IoFeature::write_io_stat(psprecomp::GuestMemory &memory,
                              std::uint32_t pointer, bool directory,
                              std::uint64_t size, std::uint32_t lbn) {
    memory.zero(pointer, 88u);
    memory.store32(pointer + 0u, directory ? 0x11FFu : 0x21FFu);
    memory.store32(pointer + 8u, static_cast<std::uint32_t>(size));
    memory.store32(pointer + 12u, static_cast<std::uint32_t>(size >> 32u));
    // st_private[0] carries the UMD LBN; games build disc0:/sce_lbn paths from it.
    memory.store32(pointer + 64u, lbn);
}

std::int32_t IoFeature::open_sce_lbn(psprecomp::Runtime &runtime,
                                     const std::string &psp_path,
                                     const SceLbnRequest &request) {
    const std::filesystem::path image = umd_image_path(runtime);
    std::error_code error;
    if (!std::filesystem::is_regular_file(image, error)) return 0x80010002;
    const std::uint64_t image_size = std::filesystem::file_size(image, error);
    const std::uint64_t offset = static_cast<std::uint64_t>(request.sector) * 2048u;
    if (offset >= image_size) return 0x80010002;
    const std::uint64_t size = request.size != 0u
        ? std::min<std::uint64_t>(request.size, image_size - offset)
        : image_size - offset;
    FileHandle handle{};
    handle.stream.open(image, std::ios::binary);
    if (!handle.stream) return 0x80010001;
    handle.size = size;
    handle.position = 0u;
    handle.base_offset = offset;
    handle.psp_path = psp_path;
    handle.device = false;
    handle.stream.seekg(static_cast<std::streamoff>(offset));
    const std::int32_t fd = next_fd_++;
    files_.emplace(fd, std::move(handle));
    if (file_diag()) {
        std::cerr << "[tow3][io] open raw fd=" << fd
                  << " sector=" << psprecomp::hex32(request.sector)
                  << " size=" << size << " path=\"" << psp_path << "\"\n";
    }
    return fd;
}

std::int32_t IoFeature::open_host_file(psprecomp::Runtime &runtime,
                                       const std::string &psp_path,
                                       std::uint32_t flags) {
    if (is_device_root(psp_path)) {
        const std::filesystem::path image = umd_image_path(runtime);
        std::error_code device_error;
        if (!std::filesystem::is_regular_file(image, device_error)) {
            if (file_diag()) {
                std::cerr << "[tow3][io] device ENOENT \"" << psp_path << "\" -> "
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
            std::cerr << "[tow3][io] open device fd=" << fd
                      << " image=\"" << image.string() << "\" size="
                      << files_[fd].size << "\n";
        }
        return fd;
    }

    if (const auto request = parse_sce_lbn_path(psp_path))
        return open_sce_lbn(runtime, psp_path, *request);

    const std::filesystem::path host_path = runtime.translate_path(psp_path);
    std::error_code error;
    if (!std::filesystem::is_regular_file(host_path, error)) {
        if (file_diag()) {
            std::cerr << "[tow3][io] open ENOENT \"" << psp_path << "\" -> "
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
        // accounting for the intro movie (features/gameplay/tow3_intro_movie.cpp).
        intro_movie_.note_pmf_source(
            host_path.string(), static_cast<std::uint32_t>(handle.size / 2048u));
    }

    const std::int32_t fd = next_fd_++;
    files_.emplace(fd, std::move(handle));
    if (file_diag()) {
        std::cerr << "[tow3][io] open fd=" << fd << " size=" << files_[fd].size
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
        std::cerr << "[tow3][io] open-ra fd=" << fd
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
    handle->second.stream.seekg(static_cast<std::streamoff>(
        handle->second.base_offset + handle->second.position));
    handle->second.stream.read(reinterpret_cast<char *>(data.data()),
                               static_cast<std::streamsize>(to_read));
    const std::size_t got = static_cast<std::size_t>(handle->second.stream.gcount());
    if (got != 0u) {
        runtime.memory().copy_in(buffer, std::span<const std::uint8_t>(data.data(), got));
        handle->second.position += got;
    }
    if (device) {
        note_raw_device_read(runtime, buffer, got, caller_ra,
                             handle->second.psp_path);
    }
    if (file_diag() && read_diag_count_ < 24u) {
        ++read_diag_count_;
        const Scheduler::ThreadRecord *current =
            scheduler_.find_thread(scheduler_.current_uid());
        std::cerr << "[tow3][io] read fd=" << fd << " request=" << size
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

void IoFeature::note_raw_device_read(psprecomp::Runtime &runtime,
                                     std::uint32_t buffer, std::size_t got,
                                     std::uint32_t caller_ra,
                                     const std::string &psp_path) {
    character_creation_.note_archive_read(got);
    if (got < 8u || !runtime.memory().contains(buffer, 8u)) return;
    char magic[9] = {};
    for (std::uint32_t i = 0u; i < 8u; ++i)
        magic[i] = static_cast<char>(runtime.memory().load8(buffer + i));
    if (std::memcmp(magic, "EZBIND", 6u) != 0) return;
    title_screen_.note_title_archive_loaded(buffer, static_cast<std::uint32_t>(got));
    std::cerr << "[tow3][archive] raw device load t_us=" << scheduler_.now_us()
              << " bytes=" << got << " buf=" << psprecomp::hex32(buffer)
              << " path=\"" << psp_path << "\" ra=" << psprecomp::hex32(caller_ra)
              << " uid=" << scheduler_.current_uid() << "\n";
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
    handle->second.stream.seekg(static_cast<std::streamoff>(
        handle->second.base_offset + handle->second.position));
    if (file_diag() && lseek_diag_count_ < 24u) {
        ++lseek_diag_count_;
        std::cerr << "[tow3][io] lseek fd=" << fd << " offset=" << offset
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
        write_io_stat(runtime.memory(), stat_pointer, false, size, 0u);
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
    write_io_stat(runtime.memory(), stat_pointer, directory, size,
                  iso_lbn_for_path(runtime, path));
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
    handle.psp_path = path;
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
    const std::string name = entry.path().filename().string();
    const std::string child_psp_path = handle->second.psp_path + "/" + name;
    runtime.memory().zero(entry_pointer, 352u);
    write_io_stat(runtime.memory(), entry_pointer, directory, size,
                  iso_lbn_for_path(runtime, child_psp_path));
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
        std::string path;
        const std::uint32_t path_pointer = ctx.gpr[4];
        if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u))
            path = runtime.memory().read_c_string(path_pointer, 256u);
        std::cerr << "[tow3][io] devctl path=\"" << path
                  << "\" cmd=" << psprecomp::hex32(ctx.gpr[5])
                  << " in=" << psprecomp::hex32(ctx.gpr[6])
                  << " in_size=" << ctx.gpr[7]
                  << " out=" << psprecomp::hex32(out_pointer)
                  << " out_size=" << out_size << "\n";
    }
    ctx.set_gpr(2, 0u);
}

void IoFeature::io_ioctl(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t out_pointer = ctx.gpr[8];
    const std::uint32_t out_size = ctx.gpr[9];
    if (file_diag()) {
        const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
        const auto handle = files_.find(fd);
        std::cerr << "[tow3][io] ioctl fd=" << fd
                  << " path=\""
                  << (handle != files_.end() ? handle->second.psp_path : "?")
                  << "\" cmd=" << psprecomp::hex32(ctx.gpr[5])
                  << " in=" << psprecomp::hex32(ctx.gpr[6])
                  << " in_size=" << ctx.gpr[7]
                  << " out=" << psprecomp::hex32(out_pointer)
                  << " out_size=" << out_size << "\n";
    }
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
        std::cerr << "[tow3][module] load uid=" << uid << " path=\"" << path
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
        std::cerr << "[tow3][module] start uid=" << uid << "\n";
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

} // namespace tow3::features::io
