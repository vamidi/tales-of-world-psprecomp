#include "tow2_hle.h"

#include "tow2_atrac.hpp"
#include "tow2_atrac_stream.hpp"
#include "tow2_audio.hpp"
#include "tow2_ezbind.hpp"
#include "tow2_ge.hpp"
#include "tow2_hostfont.hpp"
#include "tow2_mpeg.hpp"
#include "tow2_window.hpp"

#include "generated_units.hpp"

#include "psprecomp/common.hpp"
#include "psprecomp/elf32.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace psprecomp {
// Defined by the renamed libfile.prx corpus.
void libfile_register_generated_functions(Runtime &runtime);
}

namespace tow2 {
namespace {

constexpr std::uint32_t kUserRamTop = 0x0A000000u;
constexpr std::uint32_t kModuleStackSize = 0x10000u;
constexpr std::uint32_t kThreadReturnPc = 0x00000000u;
constexpr std::uint32_t kTitleCreatorThread = 0x0F000000u;
constexpr std::uint32_t kTitleStateThread = 0x0F000001u;
constexpr std::uint32_t kTitleThreadCreator = 0x0F000002u;
constexpr std::uint32_t kTitleState2Thread = 0x0F000003u;

// Secondary plain-ELF module: libfile.prx is loaded and executed at a free
// kernel-area base instead of being HLE-stubbed.
constexpr std::uint32_t kLibfileBase = 0x08000000u;
constexpr std::uint32_t kLibfileStackTop = 0x08040000u;
constexpr std::uint32_t kLibfileStackSize = 0x00020000u;
std::uint32_t g_libfile_gp = 0;
std::uint32_t g_libfile_stack_top = 0;
bool g_libfile_loaded = false;

enum class ThreadState {
    Created,
    Ready,
    Running,
    Delayed,
    Waiting,
    Sleeping,
    Completed,
};

struct ThreadRecord {
    std::string name;
    std::uint32_t entry{};
    std::uint32_t priority{};
    std::uint32_t stack_size{};
    std::uint32_t attributes{};
    std::uint32_t stack_top{};
    std::uint32_t stack_bottom{};
    std::uint32_t kernel_context{};
    ThreadState state{ThreadState::Created};
    std::uint32_t exit_status{};
    psprecomp::AllegrexContext context{};
    std::uint64_t delay_until_us{};
    std::uint64_t delay_sequence{};
};

struct ReadyEntry {
    std::int32_t uid{};
    std::uint64_t sequence{};
};

struct ThreadWaiter {
    std::int32_t uid{};
    std::uint32_t status_pointer{};
    psprecomp::AllegrexContext context{};
};

struct Scheduler {
    std::unordered_map<std::int32_t, ThreadRecord> threads;
    std::vector<ReadyEntry> ready;
    std::unordered_map<std::int32_t, std::vector<ThreadWaiter>> end_waiters;
    std::int32_t current_uid{0};
    std::int32_t next_uid{1};
    std::uint32_t next_stack_top{kUserRamTop - kModuleStackSize};
    std::uint64_t now_us{0};
    std::uint64_t next_sequence{1};
};

Scheduler g_scheduler;

struct PartitionBlock {
    std::string name;
    std::uint32_t address{};
    std::uint32_t size{};
};

struct PartitionTable {
    std::int32_t next_uid{0x100};
    std::uint32_t next_address{};
    std::unordered_map<std::int32_t, PartitionBlock> blocks;
};

PartitionTable g_partitions;

struct SemaphoreWaiter {
    std::int32_t uid{};
    std::int32_t count{};
    psprecomp::AllegrexContext context{};
};

struct SemaphoreRecord {
    std::string name;
    std::int32_t value{};
    std::int32_t maximum{};
    std::vector<SemaphoreWaiter> waiters;
};

std::unordered_map<std::int32_t, SemaphoreRecord> g_semaphores;
std::int32_t g_next_semaphore_uid = 0x200;

// The title's main loop waits on a semaphore named "SleepSema". The scheduler
// tick models a vblank signal for it; opt out with
// PSPRECOMP_TOW2_NO_VBLANK_SEMA=1.
std::int32_t g_sleep_semaphore_uid = -1;
std::uint64_t g_next_vblank_us = 16683u;
// Set by the title mount-thread diagnostic so the sleep-semaphore handshake
// does not wake user_main before the mount has completed.
std::int32_t g_mount_thread_uid = -1;

struct CallbackRecord {
    std::string name;
    std::uint32_t function{};
    std::uint32_t argument{};
    std::int32_t owner_uid{};
};

std::unordered_map<std::int32_t, CallbackRecord> g_callbacks;
std::int32_t g_next_callback_uid = 0x300;

struct MutexWaiter {
    std::int32_t uid{};
    std::int32_t count{};
    psprecomp::AllegrexContext context{};
};

struct MutexRecord {
    std::string name;
    std::int32_t owner{-1};
    std::int32_t count{};
    std::vector<MutexWaiter> waiters;
};

std::unordered_map<std::int32_t, MutexRecord> g_mutexes;
std::int32_t g_next_mutex_uid = 0x400;

struct EventFlagWaiter {
    std::int32_t uid{};
    std::uint32_t bits{};
    std::uint32_t mode{};
    std::uint32_t output_pointer{};
    psprecomp::AllegrexContext context{};
};

struct EventFlagRecord {
    std::string name;
    std::uint32_t pattern{};
    std::vector<EventFlagWaiter> waiters;
};

std::unordered_map<std::int32_t, EventFlagRecord> g_event_flags;
std::int32_t g_next_event_flag_uid = 0x500;

struct MbxWaiter {
    std::int32_t uid{};
    std::uint32_t output_pointer{};
    psprecomp::AllegrexContext context{};
};

struct MbxRecord {
    std::string name;
    std::deque<std::uint32_t> messages;
    std::vector<MbxWaiter> waiters;
};

std::unordered_map<std::int32_t, MbxRecord> g_mbxs;
std::int32_t g_next_mbx_uid = 0x600;

struct FileHandle {
    std::ifstream stream;
    std::uint64_t size{};
    std::uint64_t position{};
    std::string psp_path;
    std::int64_t async_result{0};
    bool writable{};
    bool device{};
};

std::unordered_map<std::int32_t, FileHandle> g_files;
std::int32_t g_next_fd = 3;
std::uint64_t g_read_diag_count = 0;
std::uint64_t g_lseek_diag_count = 0;

// EZBIND archives opened by the guest, parsed natively so the host can resolve
// entries without re-running the guest container parser.
std::unordered_map<std::string, tow2::EzbindArchive> g_ezbind_archives;

struct DirHandle {
    std::vector<std::filesystem::directory_entry> entries;
    std::size_t next{};
};

std::unordered_map<std::int32_t, DirHandle> g_dirs;
std::int32_t g_next_dir_fd = 0x100;

struct LoadedModule {
    std::string path;
};

std::unordered_map<std::int32_t, LoadedModule> g_loaded_modules;
std::int32_t g_next_module_uid = 0x700;

std::uint32_t g_module_end = psprecomp::kDefaultPspUserLoadBase;

// Boot-level display state. The real GE interpreter/presenter arrives in a
// later phase; these values let the guest configure a framebuffer now.
std::uint32_t g_display_mode = 0u;
std::uint32_t g_display_width = 480u;
std::uint32_t g_display_height = 272u;
std::uint32_t g_framebuffer = 0u;
std::uint32_t g_framebuffer_stride = 0u;
std::uint32_t g_framebuffer_format = 0u;
bool g_volatile_memory_locked = false;
std::int32_t g_savedata_status = 0;
std::int32_t g_osk_status = 0;
std::uint32_t g_osk_params = 0u;

std::array<bool, 8> g_audio_channel_reserved{};
std::array<std::uint32_t, 8> g_audio_channel_samples{};
std::array<std::uint32_t, 8> g_audio_channel_format{};   // 0 = mono, 1 = stereo
std::array<std::uint32_t, 8> g_audio_channel_volume_l{};
std::array<std::uint32_t, 8> g_audio_channel_volume_r{};
std::uint32_t g_audio_rate = 44100u;
bool g_audio_started = false;
std::uint32_t g_sas_last_output = 0u;
bool g_sas_guest_outputs = false;
std::array<std::uint32_t, 8> g_sas_output_history{};
std::size_t g_sas_output_history_index = 0u;

constexpr std::uint32_t kSasEnvelopeMax = 0x40000000u;
constexpr std::uint32_t kSasVolumeMax = 0x1000u;

struct SasVoice {
    std::uint32_t vag_addr{};
    std::uint32_t vag_size{};
    bool loop{};
    bool keyed{};
    bool releasing{};
    bool paused{};
    bool configured{};
    bool noise{};
    int pitch{0x1000};
    int volume_l{static_cast<int>(kSasVolumeMax)};
    int volume_r{static_cast<int>(kSasVolumeMax)};
    std::uint32_t attack_rate{0x40000000u};
    std::uint32_t decay_rate{0x40000000u};
    std::uint32_t sustain_rate{0u};
    std::uint32_t release_rate{0x40000000u};
    std::uint32_t attack_type{0u};  // 0 linear+, 1 linear-, 2 bent, 3 exp-, 4 exp+, 5 direct
    std::uint32_t decay_type{1u};
    std::uint32_t sustain_type{1u};
    std::uint32_t release_type{1u};
    std::uint32_t sustain_level{kSasEnvelopeMax};
    int noise_clock{};
    std::uint32_t lfsr{0x1234567u};
    double envelope{0.0};
    int envelope_state{}; // 0 off, 1 attack, 2 decay, 3 sustain, 4 release
    int warmup{};
    std::vector<std::int16_t> samples;
    std::size_t loop_start{};
    std::size_t loop_end{};
    double position{0.0};
};

struct SasState {
    std::uint32_t core{};
    std::int32_t grain{256};
    std::int32_t max_voices{32};
    std::int32_t output_mode{0}; // 0 = stereo interleaved, 1 = 4 planar
    std::int32_t sample_rate{44100};
    std::uint32_t voice_mask{};
    std::uint32_t end_mask{};
    std::uint32_t pause_mask{};
    std::array<SasVoice, 32> voices{};
};
SasState g_sas;

struct AtracSlot {
    std::unique_ptr<tow2::Atrac3Stream> stream;
    bool end_reported{};
};
std::unordered_map<std::int32_t, AtracSlot> g_atrac_streams;
std::int32_t g_next_atrac_id = 0;

bool audio_disabled() {
    static const bool disabled =
        std::getenv("PSPRECOMP_TOW2_AUDIO_DISABLE") != nullptr;
    return disabled;
}

void ensure_audio_started() {
    if (g_audio_started) return;
    g_audio_started = true;
    // Diagnostic: run the guest audio state machine without the host device or
    // pacing.  Used to isolate real-audout timing on the console.
    if (audio_disabled()) return;
    tow2::audio::start(static_cast<int>(g_audio_rate), 2);
}

// Base grain duration plus host-side backpressure and a small prebuffer.
// The guest's audio clock is virtual, so a busy movie/GE thread can either
// enqueue too fast (overflow/chop) or stall long enough to starve the device.
// Keep a target queue: below it, let the sound thread run ahead; above it,
// stretch the guest's delay so other threads run and the device catches up.
std::uint32_t max_audio_delay_us() {
    static const std::uint32_t value = [] {
        const char *text = std::getenv("PSPRECOMP_TOW2_AUDIO_MAX_DELAY_US");
        if (text == nullptr || *text == '\0') return 250000u;
        return static_cast<std::uint32_t>(std::strtoul(text, nullptr, 0));
    }();
    return value;
}

std::uint32_t audio_pacing_us(int port, std::uint32_t frames,
                              std::uint32_t target_ms) {
    if (audio_disabled()) return 0u;
    const std::uint32_t rate = g_audio_rate != 0u ? g_audio_rate : 44100u;
    const std::uint32_t base = (frames * 1000000u) / rate;
    const std::size_t backlog = tow2::audio::detail::queued(port);
    const std::size_t target =
        (static_cast<std::size_t>(rate) * target_ms) / 1000u;
    if (backlog < target) {
        // Prebuffer: yield briefly, then let the sound thread enqueue ahead.
        return 100u;
    }
    std::uint32_t microseconds = base;
    if (backlog > target) {
        const std::uint64_t extra =
            (static_cast<std::uint64_t>(backlog - target) * 1000000u) / rate;
        microseconds += static_cast<std::uint32_t>(
            std::min<std::uint64_t>(extra, 250000u)); // cap the extra wait
    }
    return std::min(std::max<std::uint32_t>(microseconds, 100u), max_audio_delay_us());
}

std::uint32_t read_be32(const std::uint8_t *at) {
    return (static_cast<std::uint32_t>(at[0]) << 24u) |
           (static_cast<std::uint32_t>(at[1]) << 16u) |
           (static_cast<std::uint32_t>(at[2]) << 8u) |
           static_cast<std::uint32_t>(at[3]);
}

// Decode a PlayStation 4-bit ADPCM sample.  `data` points either at the VAG
// header or directly at the blocks; `bytes` is the size the guest passed to
// __sceSasSetVoice.
bool decode_vag_sample(const psprecomp::GuestMemory &memory, std::uint32_t address,
                       std::uint32_t bytes, SasVoice &voice) {
    static const int kFilter[5][2] = {
        {0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
    voice.samples.clear();
    voice.loop_start = 0;
    voice.loop_end = 0;
    if (address == 0u || bytes < 16u) return false;
    if (!memory.contains(address, bytes)) return false;
    const std::uint8_t *base = memory.raw_pointer(address, bytes);
    if (base == nullptr) return false;
    if (const char *dump_path = std::getenv("PSPRECOMP_TOW2_SAS_DUMP");
        dump_path != nullptr && *dump_path != '\0') {
        static int dump_index = 0;
        if (dump_index < 4) {
            std::ofstream dump(std::string(dump_path) + "." +
                                   std::to_string(dump_index) + ".vag",
                               std::ios::binary | std::ios::trunc);
            dump.write(reinterpret_cast<const char *>(base),
                       static_cast<std::streamsize>(bytes));
            ++dump_index;
        }
    }

    std::size_t offset = 0;
    std::size_t data_size = bytes;
    if (bytes >= 0x30u && std::memcmp(base, "VAGp", 4) == 0) {
        const std::uint32_t declared = read_be32(base + 0x0Cu);
        offset = 0x30u;
        if (declared != 0u && declared <= bytes - offset)
            data_size = declared;
        else
            data_size = bytes - offset;
    }

    std::size_t blocks = data_size / 16u;
    if (blocks == 0u) return false;
    // 64K blocks ≈ 1.8M samples ≈ 3.6 MB of decoded PCM.  Anything larger is
    // not an SAS voice on this platform.
    if (blocks > 65536u) blocks = 65536u;

    const bool loop_requested = voice.loop;
    voice.samples.resize(blocks * 28u);
    std::int32_t previous1 = 0;
    std::int32_t previous2 = 0;
    bool loop_start_found = false;
    bool loop_end_found = false;
    std::size_t out = 0;
    for (std::size_t block_index = 0; block_index < blocks; ++block_index) {
        const std::uint8_t *block = base + offset + block_index * 16u;
        const std::uint8_t header = block[0];
        const std::uint8_t flags = block[1];
        // PlayStation VAG block flags: 0x07 = end, 0x06 = loop start marker,
        // 0x03 = loop end marker.  0x01/0x02 appear in bank data and are not
        // loop points.
        if (flags == 0x07u) break;
        if (flags == 0x06u) {
            voice.loop_start = (block_index + 1u) * 28u;
            loop_start_found = true;
        }
        if (flags == 0x03u) {
            voice.loop_end = (block_index + 1u) * 28u;
            loop_end_found = true;
        }
        int shift = header & 0x0Fu;
        int filter = (header >> 4u) & 0x0Fu;
        if (shift > 12) shift = 12;
        if (filter > 4) filter = 0;
        for (int index = 0; index < 28; ++index) {
            const std::uint8_t byte = block[2u + static_cast<std::size_t>(index) / 2u];
            int nibble = (index & 1) != 0 ? (byte >> 4u) : (byte & 0x0Fu);
            if (nibble >= 8) nibble -= 16;
            std::int32_t sample = nibble << 12;
            sample >>= shift;
            sample += (previous1 * kFilter[filter][0] +
                       previous2 * kFilter[filter][1] + 32) >> 6;
            if (sample > 32767) sample = 32767;
            if (sample < -32768) sample = -32768;
            previous2 = previous1;
            previous1 = sample;
            voice.samples[out++] = static_cast<std::int16_t>(sample);
        }
    }
    voice.samples.resize(out);
    if (voice.samples.empty()) return false;
    if (!loop_start_found) voice.loop_start = 0;
    if (!loop_end_found || voice.loop_end <= voice.loop_start)
        voice.loop_end = voice.samples.size();
    voice.loop = loop_requested && loop_start_found && loop_end_found &&
                 voice.loop_start < voice.loop_end;
    if (voice.loop && voice.loop_end < voice.samples.size())
        voice.samples.resize(voice.loop_end);
    return true;
}

std::uint32_t sas_simple_rate(int value) {
    value &= 0x7F;
    if (value == 0x7F) return 0u;
    const int rate = ((7 - (value & 3)) << 26) >> (value >> 2);
    return rate == 0 ? 1u : static_cast<std::uint32_t>(rate);
}

std::uint32_t sas_exponent_rate(int value) {
    value &= 0x7F;
    if (value == 0x7F) return 0u;
    const int rate = ((7 - (value & 3)) << 24) >> (value >> 2);
    return rate == 0 ? 1u : static_cast<std::uint32_t>(rate);
}

std::uint32_t sas_release_rate(std::uint32_t envelope2) {
    const std::uint32_t n = envelope2 & 0x1Fu;
    const bool linear = (envelope2 & 0x20u) == 0u;
    if (n == 31u) return 0u;
    if (linear) {
        if (n == 30u) return 0x40000000u;
        if (n == 29u) return 1u;
        return 0x10000000u >> n;
    }
    if (n == 0u) return 0x7FFFFFFFu;
    return 0x80000000u >> n;
}

std::uint32_t sas_decay_rate(std::uint32_t level) {
    return level == 0u ? 0x7FFFFFFFu : (0x80000000u >> level);
}

std::uint32_t sas_simple_sustain_rate(std::uint32_t envelope2) {
    const std::uint32_t type = (envelope2 >> 14u) & 3u;
    if (type == 3u) return sas_exponent_rate(static_cast<int>(envelope2 >> 6u));
    return sas_simple_rate(static_cast<int>(envelope2 >> 6u));
}

void sas_finish_voice(std::size_t index) {
    SasVoice &voice = g_sas.voices[index];
    voice.keyed = false;
    voice.releasing = false;
    voice.envelope = 0.0;
    voice.envelope_state = 0;
    g_sas.voice_mask &= ~(1u << index);
    g_sas.end_mask |= 1u << index;
}

void sas_start_voice(std::size_t index) {
    SasVoice &voice = g_sas.voices[index];
    voice.keyed = true;
    voice.releasing = false;
    voice.position = 0.0; // play the intro, then wrap at the loop end
    if (voice.samples.empty() && !voice.noise) {
        sas_finish_voice(index);
        return;
    }
    g_sas.voice_mask |= 1u << index;
    g_sas.end_mask &= ~(1u << index);
    voice.envelope = voice.configured ? 0.0
                                      : static_cast<double>(kSasEnvelopeMax);
    voice.envelope_state = voice.configured ? 1 : 3;
    // The PSP inserts a short pitch-scaled silence at key-on so the first
    // decoded sample does not click.
    voice.warmup = (32 * voice.pitch >> 12) + 1;
}

void sas_key_off_voice(std::size_t index) {
    SasVoice &voice = g_sas.voices[index];
    if (voice.samples.empty() && !voice.noise) {
        sas_finish_voice(index);
        return;
    }
    if (!voice.keyed) return;
    voice.releasing = true;
    voice.envelope_state = 4;
    if (voice.envelope <= 0.0) sas_finish_voice(index);
}

void sas_walk_curve(SasVoice &voice, std::uint32_t type, std::uint32_t rate) {
    const std::int64_t maximum = static_cast<std::int64_t>(kSasEnvelopeMax);
    const std::int64_t step = static_cast<std::int64_t>(rate);
    std::int64_t height = static_cast<std::int64_t>(voice.envelope);
    switch (type) {
    case 0: // linear increase
        height += step;
        break;
    case 1: // linear decrease
        height -= step;
        break;
    case 2: // linear bent
        height += height <= maximum * 3 / 4 ? step : step / 4;
        break;
    case 3: { // exponential decrease
        std::int64_t delta = height - maximum;
        delta += ((-delta) * step) >> 32;
        height = delta + maximum - (step + 3) / 4;
        break;
    }
    case 4: { // exponential increase
        std::int64_t delta = height - maximum;
        delta += ((-delta) * step) >> 32;
        height = delta + 0x4000 + maximum;
        break;
    }
    default: // direct
        height = step;
        break;
    }
    voice.envelope = static_cast<double>(
        std::clamp<std::int64_t>(height, 0, maximum));
}

void sas_advance_envelope(SasVoice &voice) {
    switch (voice.envelope_state) {
    case 1: // attack
        if (voice.attack_rate == 0u) {
            voice.envelope = static_cast<double>(kSasEnvelopeMax);
            voice.envelope_state = 2;
            break;
        }
        sas_walk_curve(voice, voice.attack_type, voice.attack_rate);
        if (voice.envelope >= static_cast<double>(kSasEnvelopeMax))
            voice.envelope_state = 2;
        break;
    case 2: // decay
        sas_walk_curve(voice, voice.decay_type, voice.decay_rate);
        if (voice.envelope <= static_cast<double>(voice.sustain_level))
            voice.envelope_state = 3;
        break;
    case 3: // sustain
        sas_walk_curve(voice, voice.sustain_type, voice.sustain_rate);
        if (voice.envelope <= 0.0) {
            voice.envelope = 0.0;
            voice.envelope_state = 4;
        }
        break;
    case 4: // release
        if (voice.release_rate == 0u) {
            voice.envelope = 0.0;
            voice.envelope_state = 0;
            break;
        }
        sas_walk_curve(voice, voice.release_type, voice.release_rate);
        if (voice.envelope <= 0.0) {
            voice.envelope = 0.0;
            voice.envelope_state = 0;
        }
        break;
    default:
        voice.envelope = 0.0;
        break;
    }
}

struct MpegState {
    std::uint32_t address{};
    std::uint32_t work{};
    std::uint32_t ringbuffer{};
    std::uint32_t frame_width{};
    std::uint32_t stream_offset{};
    std::uint32_t stream_size{};
    std::uint32_t video_frames{};
    std::uint32_t last_status{};
    std::uint32_t pixel_mode{3u};
    std::uint32_t es_buffer{};
};

std::unordered_map<std::uint32_t, MpegState> g_mpeg_states;
std::unique_ptr<tow2::MpegPlayer> g_mpeg_player;
std::unique_ptr<tow2::AtracPlayer> g_atrac_player;
std::vector<std::uint8_t> g_mpeg_frame;
bool g_mpeg_video_eof = false;
std::string g_pmf_host_path;
std::uint32_t g_pmf_packet_count = 0u;
std::uint32_t g_movie_fp = 0u;
std::uint32_t g_movie_vcount = 0u;
std::uint32_t g_movie_counter_18 = 0u;
std::uint32_t g_movie_counter_1c = 0u;
std::uint32_t g_movie_counter_30 = 0u;
std::uint32_t g_movie_counter_34 = 0u;
std::uint32_t g_title_object = 0u;
bool g_movie_done = false;
psprecomp::GuestMemory *g_mpeg_memory = nullptr;

bool thread_diag() {
    static const bool enabled = std::getenv("PSPRECOMP_THREAD_DIAG") != nullptr;
    return enabled;
}

bool partition_diag() {
    static const bool enabled = std::getenv("PSPRECOMP_PARTITION_DIAG") != nullptr;
    return enabled;
}

bool file_diag() {
    static const bool enabled = std::getenv("PSPRECOMP_FILE_DIAG") != nullptr;
    return enabled;
}

bool module_diag() {
    static const bool enabled = std::getenv("PSPRECOMP_MODULE_DIAG") != nullptr;
    return enabled;
}

bool mpeg_diag() {
    static const bool enabled = std::getenv("PSPRECOMP_TOW2_MPEG_DIAG") != nullptr;
    return enabled;
}

bool sound_diag() {
    static const bool enabled = std::getenv("PSPRECOMP_TOW2_SOUND_DIAG") != nullptr;
    return enabled;
}

// PSP priorities are inverted: a smaller number is a higher priority.
std::uint32_t priority_of(std::int32_t uid) {
    const auto found = g_scheduler.threads.find(uid);
    return found != g_scheduler.threads.end() ? found->second.priority : 0xFFFFFFFFu;
}

void enqueue_thread(std::int32_t uid, const psprecomp::AllegrexContext &context) {
    auto thread = g_scheduler.threads.find(uid);
    if (thread == g_scheduler.threads.end()) return;
    thread->second.state = ThreadState::Ready;
    thread->second.context = context;

    const auto existing = std::find_if(
        g_scheduler.ready.begin(), g_scheduler.ready.end(),
        [uid](const ReadyEntry &entry) { return entry.uid == uid; });
    if (existing != g_scheduler.ready.end()) return; // preserve FIFO position

    g_scheduler.ready.push_back(ReadyEntry{uid, g_scheduler.next_sequence++});
}

void promote_expired_delays() {
    struct Expired {
        std::int32_t uid;
        std::uint64_t deadline;
        std::uint64_t sequence;
    };
    std::vector<Expired> expired;
    for (const auto &[uid, thread] : g_scheduler.threads) {
        if (thread.state == ThreadState::Delayed &&
            thread.delay_until_us <= g_scheduler.now_us) {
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
        const auto thread = g_scheduler.threads.find(item.uid);
        if (thread != g_scheduler.threads.end()) {
            enqueue_thread(item.uid, thread->second.context);
        }
    }
}

auto best_ready_thread() {
    return std::min_element(
        g_scheduler.ready.begin(), g_scheduler.ready.end(),
        [](const ReadyEntry &left, const ReadyEntry &right) {
            const std::uint32_t left_priority = priority_of(left.uid);
            const std::uint32_t right_priority = priority_of(right.uid);
            if (left_priority != right_priority) return left_priority < right_priority;
            return left.sequence < right.sequence;
        });
}

bool activate_next_thread(psprecomp::AllegrexContext &ctx, const char *reason) {
    promote_expired_delays();
    if (g_scheduler.ready.empty()) {
        std::uint64_t earliest = std::numeric_limits<std::uint64_t>::max();
        for (const auto &[uid, thread] : g_scheduler.threads) {
            (void)uid;
            if (thread.state == ThreadState::Delayed) {
                earliest = std::min(earliest, thread.delay_until_us);
            }
        }
        if (earliest != std::numeric_limits<std::uint64_t>::max()) {
            g_scheduler.now_us = std::max(g_scheduler.now_us, earliest);
            promote_expired_delays();
        }
    }
    if (g_scheduler.ready.empty()) return false;

    const auto selected = best_ready_thread();
    const std::int32_t uid = selected->uid;
    g_scheduler.ready.erase(selected);

    const auto thread = g_scheduler.threads.find(uid);
    if (thread == g_scheduler.threads.end()) return activate_next_thread(ctx, reason);

    thread->second.state = ThreadState::Running;
    g_scheduler.current_uid = uid;
    ctx = thread->second.context;
    psprecomp::set_runtime_thread_identity(uid, thread->second.name);

    if (thread_diag()) {
        std::cerr << "[tow2] switch reason=" << reason << " uid=" << uid
                  << " name=" << thread->second.name
                  << " pc=" << psprecomp::hex32(ctx.pc)
                  << " sp=" << psprecomp::hex32(ctx.gpr[29])
                  << " ready=" << g_scheduler.ready.size() << "\n";
    }
    return true;
}

void complete_current_thread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t completed_uid = g_scheduler.current_uid;
    std::uint32_t exit_status = 0u;
    if (auto current = g_scheduler.threads.find(completed_uid);
        current != g_scheduler.threads.end()) {
        current->second.state = ThreadState::Completed;
        exit_status = current->second.exit_status;
    }
    g_scheduler.ready.erase(
        std::remove_if(g_scheduler.ready.begin(), g_scheduler.ready.end(),
                       [completed_uid](const ReadyEntry &entry) {
                           return entry.uid == completed_uid;
                       }),
        g_scheduler.ready.end());

    const auto waiters = g_scheduler.end_waiters.find(completed_uid);
    if (waiters != g_scheduler.end_waiters.end()) {
        for (ThreadWaiter &waiter : waiters->second) {
            waiter.context.set_gpr(2, exit_status);
            if (waiter.status_pointer != 0u &&
                runtime.memory().contains(waiter.status_pointer, 4u)) {
                runtime.memory().store32(waiter.status_pointer, exit_status);
            }
            enqueue_thread(waiter.uid, waiter.context);
        }
        g_scheduler.end_waiters.erase(waiters);
    }

    if (!activate_next_thread(ctx, "thread-complete")) {
        ctx.set_gpr(2, 0u);
        runtime.stop("All PSP threads completed");
    }
}

void thread_return_trampoline(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    complete_current_thread(runtime, ctx);
}

void title_creator_thread_entry(psprecomp::Runtime &runtime,
                                psprecomp::AllegrexContext &ctx) {
    const std::uint32_t scene =
        runtime.memory().contains(0x08D14F2Cu, 4u)
            ? runtime.memory().load32(0x08D14F2Cu) : g_title_object;
    ctx.gpr[4] = scene;
    ctx.gpr[5] = 0u;
    ctx.gpr[6] = 0u;
    ctx.gpr[7] = 0u;
    ctx.gpr[31] = kThreadReturnPc;
    ctx.pc = 0x0896FEC4u;
}

std::uint32_t g_scene_watch_address = 0u;
std::uint32_t g_scene_watch_value = 0xFFFFFFFFu;
// Actual `this` passed to the scene registration method 0x0881C224.
std::uint32_t g_asset_owner = 0u;
// One-shot: after the title frame entry has run, locate the registered asset
// container (vtable 0x08C44B08) and invoke one of its virtual methods.
int g_drive_container_countdown = -1;
std::uint32_t g_watched_container = 0u;
std::uint32_t g_last_container_state = 0xFFFFFFFFu;
std::uint32_t g_state_prev_pc = 0u;
// Guest buffer that holds the raw title.arc image (EZBIND), captured from the
// sector-addressed UMD read.
std::uint32_t g_title_arc_buffer = 0u;
std::uint32_t g_title_arc_bytes = 0u;
std::uint64_t g_present_count = 0u;
// Set when the raw multi-megabyte charmake archive read has completed.
bool g_charmake_archive_loaded = false;
// The 25520-byte character object allocated by the charmake confirm.
std::uint32_t g_character_object = 0u;

constexpr std::uint32_t kIsolatedReturnSentinel = 0xDEADBEEFu;
void inspect_ezbind_archive(const std::filesystem::path &host_path,
                            const std::string &psp_path);
bool run_isolated_aot(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx, std::uint32_t entry,
                      std::uint32_t return_sentinel, int max_steps,
                      const char *tag);
void field_scenario_model(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx);
void field_actor_append_model(psprecomp::Runtime &runtime,
                              psprecomp::AllegrexContext &ctx);
void scene_caller_hook(psprecomp::Runtime &runtime,
                       psprecomp::AllegrexContext &ctx,
                       std::uint32_t dispatch_pc,
                       std::int32_t thread_uid) {
    static const std::vector<std::uint32_t> trace_pcs = [] {
        std::vector<std::uint32_t> targets;
        const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_PCS");
        if (text == nullptr || *text == '\0') return targets;
        const char *cursor = text;
        while (*cursor != '\0') {
            while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                ++cursor;
            if (*cursor == '\0') break;
            char *end = nullptr;
            const unsigned long value = std::strtoul(cursor, &end, 0);
            if (end == cursor) break;
            targets.push_back(static_cast<std::uint32_t>(value));
            cursor = end;
        }
        return targets;
    }();
    static const std::uint64_t trace_pcs_from_us = [] {
        if (const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_PCS_FROM_US"))
            return static_cast<std::uint64_t>(std::strtoull(text, nullptr, 0));
        return std::uint64_t{0u};
    }();
    if (!trace_pcs.empty()) {
        for (const std::uint32_t target : trace_pcs) {
            if (dispatch_pc != target) continue;
            static std::uint64_t logged = 0u;
            if (g_scheduler.now_us >= trace_pcs_from_us && logged++ < 2000u) {
                std::uint32_t pad = 0u;
                if (runtime.memory().contains(0x08D4F6D0u, 4u))
                    pad = runtime.memory().load32(0x08D4F6D0u);
                std::cerr << "[tow2-pc] pc=" << psprecomp::hex32(dispatch_pc)
                          << " uid=" << thread_uid
                          << " t_us=" << g_scheduler.now_us
                          << " ra=" << psprecomp::hex32(ctx.gpr[31])
                          << " a0=" << psprecomp::hex32(ctx.gpr[4])
                          << " a1=" << psprecomp::hex32(ctx.gpr[5])
                          << " a2=" << psprecomp::hex32(ctx.gpr[6])
                          << " a3=" << psprecomp::hex32(ctx.gpr[7])
                          << " pad=" << psprecomp::hex32(pad) << "\n";
            }
            break;
        }
    }
    static const std::vector<std::uint32_t> trace_ras = [] {
        std::vector<std::uint32_t> targets;
        const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_RA");
        if (text == nullptr || *text == '\0') return targets;
        const char *cursor = text;
        while (*cursor != '\0') {
            while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                ++cursor;
            if (*cursor == '\0') break;
            char *end = nullptr;
            const unsigned long value = std::strtoul(cursor, &end, 0);
            if (end == cursor) break;
            targets.push_back(static_cast<std::uint32_t>(value));
            cursor = end;
        }
        return targets;
    }();
    if (!trace_ras.empty()) {
        for (const std::uint32_t target : trace_ras) {
            if (ctx.gpr[31] != target) continue;
            static std::uint64_t logged = 0u;
            if (logged++ < 400u) {
                std::cerr << "[tow2-ra] pc=" << psprecomp::hex32(dispatch_pc)
                          << " uid=" << thread_uid
                          << " t_us=" << g_scheduler.now_us
                          << " ra=" << psprecomp::hex32(ctx.gpr[31])
                          << " a0=" << psprecomp::hex32(ctx.gpr[4])
                          << " a1=" << psprecomp::hex32(ctx.gpr[5])
                          << " a2=" << psprecomp::hex32(ctx.gpr[6])
                          << " a3=" << psprecomp::hex32(ctx.gpr[7]) << "\n";
            }
            break;
        }
    }
    // Log every guest function that is entered with one of the listed objects
    // in a0, i.e. every caller/method of that object. This is how a state
    // machine's update entry and its call sites are located without guessing.
    //   PSPRECOMP_TOW2_TRACE_A0="0x08DA0880,0x09FA1100"
    static const std::vector<std::uint32_t> trace_a0s = [] {
        std::vector<std::uint32_t> targets;
        const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_A0");
        if (text == nullptr || *text == '\0') return targets;
        const char *cursor = text;
        while (*cursor != '\0') {
            while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                ++cursor;
            if (*cursor == '\0') break;
            char *end = nullptr;
            const unsigned long value = std::strtoul(cursor, &end, 0);
            if (end == cursor) break;
            targets.push_back(static_cast<std::uint32_t>(value));
            cursor = end;
        }
        return targets;
    }();
    if (!trace_a0s.empty()) {
        for (const std::uint32_t target : trace_a0s) {
            if (ctx.gpr[4] != target) continue;
            struct A0Site {
                std::uint32_t pc;
                std::uint32_t ra;
                std::uint64_t count;
            };
            static std::vector<A0Site> sites;
            static bool summary_installed = false;
            if (!summary_installed) {
                summary_installed = true;
                std::atexit([] {
                    std::cerr << "[tow2-a0] summary sites=" << sites.size() << "\n";
                    for (const A0Site &site : sites) {
                        std::cerr << "[tow2-a0]   pc=" << psprecomp::hex32(site.pc)
                                  << " ra=" << psprecomp::hex32(site.ra)
                                  << " calls=" << site.count << "\n";
                    }
                });
            }
            A0Site *site = nullptr;
            for (A0Site &candidate : sites) {
                if (candidate.pc == dispatch_pc) { site = &candidate; break; }
            }
            if (site == nullptr) {
                sites.push_back(A0Site{dispatch_pc, ctx.gpr[31], 0u});
                site = &sites.back();
            }
            const std::uint64_t seen = ++site->count;
            if (seen <= 3u || seen % 500u == 0u) {
                std::cerr << "[tow2-a0] object=" << psprecomp::hex32(target)
                          << " pc=" << psprecomp::hex32(dispatch_pc)
                          << " calls=" << seen
                          << " uid=" << thread_uid
                          << " t_us=" << g_scheduler.now_us
                          << " ra=" << psprecomp::hex32(ctx.gpr[31])
                          << " a1=" << psprecomp::hex32(ctx.gpr[5])
                          << " a2=" << psprecomp::hex32(ctx.gpr[6])
                          << " a3=" << psprecomp::hex32(ctx.gpr[7]) << "\n";
            }
            break;
        }
    }
    static const int trace_uid = [] {
        const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_UID");
        if (text == nullptr || *text == '\0') return -1;
        return std::atoi(text);
    }();
    static const std::uint64_t trace_uid_from_us = [] {
        const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_UID");
        if (text == nullptr) return std::uint64_t{0u};
        const char *colon = std::strchr(text, ':');
        if (colon == nullptr) return std::uint64_t{0u};
        return static_cast<std::uint64_t>(std::strtoull(colon + 1, nullptr, 0));
    }();
    static const std::uint64_t trace_uid_count = [] {
        const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_UID");
        if (text == nullptr) return std::uint64_t{0u};
        const char *first = std::strchr(text, ':');
        if (first == nullptr) return std::uint64_t{0u};
        const char *second = std::strchr(first + 1, ':');
        if (second == nullptr) return std::uint64_t{200u};
        return static_cast<std::uint64_t>(std::strtoull(second + 1, nullptr, 0));
    }();
    if (trace_uid >= 0 && thread_uid == trace_uid &&
        g_scheduler.now_us >= trace_uid_from_us) {
        static std::uint64_t logged = 0u;
        if (logged++ < trace_uid_count) {
            std::uint32_t pad = 0u;
            if (runtime.memory().contains(0x08D4F6D0u, 4u))
                pad = runtime.memory().load32(0x08D4F6D0u);
            std::cerr << "[tow2-uid] pc=" << psprecomp::hex32(dispatch_pc)
                      << " uid=" << thread_uid
                      << " t_us=" << g_scheduler.now_us
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " a2=" << psprecomp::hex32(ctx.gpr[6])
                      << " a3=" << psprecomp::hex32(ctx.gpr[7])
                      << " pad=" << psprecomp::hex32(pad) << "\n";
        }
    }
    static const bool scene_trace =
        std::getenv("PSPRECOMP_TOW2_SCENE_TRACE") != nullptr;
    if (scene_trace) {
        const bool interesting =
            dispatch_pc == 0x088206A0u ||   // movie scene entry
            dispatch_pc == 0x08A487D0u ||   // start movie (manager, path)
            dispatch_pc == 0x08814AECu ||   // install quest/scene fields
            dispatch_pc == 0x08814628u ||   // tear down quest/scene
            dispatch_pc == 0x08AC1308u ||   // get movie manager
            dispatch_pc == 0x08AC1350u ||   // get pump object
            dispatch_pc == 0x08A4AE08u;     // title drain: queue busy check
        if (dispatch_pc == 0x08A4AE08u) {
            static std::uint64_t checks = 0u;
            ++checks;
            if (checks % 2000u == 0u) {
                const std::uint32_t manager = ctx.gpr[4];
                const std::uint32_t queue = manager + 520u;
                std::uint32_t head = 0u;
                std::uint32_t tail = 0u;
                if (runtime.memory().contains(queue + 0x24u, 8u)) {
                    head = runtime.memory().load32(queue + 0x24u);
                    tail = runtime.memory().load32(queue + 0x28u);
                }
                std::cerr << "[tow2-scene-trace] drain checks=" << checks
                          << " frame=" << g_present_count
                          << " manager=" << psprecomp::hex32(manager)
                          << " head=" << psprecomp::hex32(head)
                          << " tail=" << psprecomp::hex32(tail)
                          << " pending=" << (head != tail ? 1 : 0) << "\n";
            }
        }
        if (interesting) {
            static std::uint32_t traces = 0u;
            if (traces++ < 400u) {
                std::cerr << "[tow2-scene-trace] pc="
                          << psprecomp::hex32(dispatch_pc)
                          << " frame=" << g_present_count
                          << " uid=" << thread_uid
                          << " ra=" << psprecomp::hex32(ctx.gpr[31])
                          << " a0=" << psprecomp::hex32(ctx.gpr[4])
                          << " a1=" << psprecomp::hex32(ctx.gpr[5])
                          << " a2=" << psprecomp::hex32(ctx.gpr[6])
                          << " a3=" << psprecomp::hex32(ctx.gpr[7])
                          << "\n";
            }
        }
    }
    if (dispatch_pc == 0x08A5FDBCu) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::cerr << "[tow2-title] 0x08A5FDBC caller ra="
                      << psprecomp::hex32(ctx.gpr[31])
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " uid=" << thread_uid << "\n";
        }
    }
    if (dispatch_pc == 0x08814848u || dispatch_pc == 0x08817AD0u) {
        std::cerr << "[tow2-scene-caller] pc="
                  << psprecomp::hex32(dispatch_pc)
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " a0=" << psprecomp::hex32(ctx.gpr[4])
                  << " a1=" << psprecomp::hex32(ctx.gpr[5])
                  << " uid=" << thread_uid << "\n";
    }
    if (dispatch_pc == 0x0881C224u && g_asset_owner == 0u) {
        g_asset_owner = ctx.gpr[4];
        std::cerr << "[tow2-asset-owner] this="
                  << psprecomp::hex32(g_asset_owner)
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " uid=" << thread_uid << "\n";
    }
    if (dispatch_pc == 0x08A59C10u) {
        std::string path;
        if (ctx.gpr[5] != 0u && runtime.memory().contains(ctx.gpr[5], 1u)) {
            path = runtime.memory().read_c_string(ctx.gpr[5], 256u);
        }
        std::uint32_t caller = 0u;
        if (runtime.memory().contains(ctx.gpr[29] + 8u, 4u))
            caller = runtime.memory().load32(ctx.gpr[29] + 8u);
        std::cerr << "[tow2-open] path=\"" << path << "\" ra="
                  << psprecomp::hex32(ctx.gpr[31])
                  << " caller=" << psprecomp::hex32(caller)
                  << " uid=" << thread_uid
                  << " frame=" << g_present_count
                  << " t_us=" << g_scheduler.now_us << "\n";
        if (path.rfind("TitleArchive/", 0) == 0) {
            static bool dumped = false;
            if (!dumped) {
                dumped = true;
                const std::uint32_t manager = ctx.gpr[4];
                std::cerr << "[tow2-mount] manager=" << psprecomp::hex32(manager)
                          << " guest_buffer="
                          << psprecomp::hex32(g_title_arc_buffer)
                          << " bytes=" << g_title_arc_bytes << "\n";
                if (manager != 0u &&
                    runtime.memory().contains(manager + 16u, 8u)) {
                    std::uint32_t node = runtime.memory().load32(manager + 16u);
                    const std::uint32_t sentinel = manager + 16u;
                    for (int pass = 0; pass < 8 && node != 0u &&
                                       node != sentinel; ++pass) {
                        if (!runtime.memory().contains(node, 12u)) break;
                        const std::uint32_t name =
                            runtime.memory().load32(node + 8u);
                        std::string node_name;
                        if (name != 0u && runtime.memory().contains(name, 1u)) {
                            node_name = runtime.memory().read_c_string(name, 64u);
                        }
                        std::cerr << "[tow2-mount] node="
                                  << psprecomp::hex32(node) << " name=\""
                                  << node_name << "\"";
                        if (runtime.memory().contains(name + 264u, 4u)) {
                            const std::uint32_t source =
                                runtime.memory().load32(name + 264u);
                            std::cerr << " src=" << psprecomp::hex32(source);
                            if (source != 0u &&
                                runtime.memory().contains(source, 48u)) {
                                for (std::uint32_t k = 0; k < 12u; ++k) {
                                    std::cerr << " "
                                              << psprecomp::hex32(
                                                     runtime.memory().load32(
                                                         source + k * 4u));
                                }
                            }
                        }
                        std::cerr << "\n";
                        node = runtime.memory().load32(node);
                    }
                }
            }
        }
        if (path == "title/title.arc") {
            const std::uint32_t manager = ctx.gpr[4];
            std::cerr << "[tow2-arc] manager=" << psprecomp::hex32(manager)
                      << " guest_buffer="
                      << psprecomp::hex32(g_title_arc_buffer) << "\n";
            if (manager != 0u &&
                runtime.memory().contains(manager + 16u, 8u)) {
                std::uint32_t node = runtime.memory().load32(manager + 16u);
                const std::uint32_t sentinel = manager + 16u;
                for (int index = 0; index < 8 && node != 0u &&
                                    node != sentinel; ++index) {
                    if (!runtime.memory().contains(node, 12u)) break;
                    const std::uint32_t name =
                        runtime.memory().load32(node + 8u);
                    std::string node_name;
                    if (name != 0u && runtime.memory().contains(name, 1u)) {
                        node_name = runtime.memory().read_c_string(name, 64u);
                    }
                    std::cerr << "[tow2-arc] node=" << psprecomp::hex32(node)
                              << " name=\"" << node_name << "\"";
                    if (node_name == "title/title.arc" &&
                        runtime.memory().contains(name + 264u, 4u)) {
                        const std::uint32_t source =
                            runtime.memory().load32(name + 264u);
                        std::cerr << " src=" << psprecomp::hex32(source);
                        if (source != 0u &&
                            runtime.memory().contains(source, 40u)) {
                            for (std::uint32_t k = 0; k < 10u; ++k) {
                                std::cerr << " "
                                          << psprecomp::hex32(
                                                 runtime.memory().load32(
                                                     source + k * 4u));
                            }
                        }
                    }
                    std::cerr << "\n";
                    node = runtime.memory().load32(node);
                }
            }
        }
        if (path.size() > 4u &&
            path.compare(path.size() - 4u, 4u, ".arc") == 0) {
            std::error_code error;
            std::filesystem::path host = runtime.translate_path(path);
            if (!std::filesystem::is_regular_file(host, error)) {
                host = runtime.game_root() / "PSP_GAME" / "USRDIR" / path;
            }
            if (std::filesystem::is_regular_file(host, error)) {
                inspect_ezbind_archive(host, path);
            }
        }
    }
    if (dispatch_pc == 0x08817298u || dispatch_pc == 0x08813874u ||
        dispatch_pc == 0x08814460u || dispatch_pc == 0x0881460Cu ||
        dispatch_pc == 0x08813F00u) {        static std::uint64_t seen = 0;
        if (seen < 40u) {
            ++seen;
            std::cerr << "[tow2-scene-caller] pc="
                      << psprecomp::hex32(dispatch_pc)
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " uid=" << thread_uid << "\n";
        }
    }
    if (std::getenv("PSPRECOMP_TOW2_DRIVE_CONTAINER") != nullptr) {
        if (g_drive_container_countdown > 0) {
            --g_drive_container_countdown;
        } else if (g_drive_container_countdown == 0) {
            g_drive_container_countdown = -1;
            constexpr std::uint32_t kVtable = 0x08C44B08u;
            for (std::uint32_t address = 0x08D15000u; address < 0x08EC7000u;
                 address += 4u) {
                if (!runtime.memory().contains(address, 4u)) continue;
                if (runtime.memory().load32(address) == kVtable) {
                    g_watched_container = address;
                    break;
                }
            }
            std::cerr << "[tow2-state] container="
                      << psprecomp::hex32(g_watched_container)
                      << " state="
                      << psprecomp::hex32(
                             g_watched_container != 0u
                                 ? runtime.memory().load32(
                                       g_watched_container + 1228u)
                                 : 0u)
                      << "\n";
            if (std::getenv("PSPRECOMP_TOW2_RESOLVE") != nullptr) {
                const char *query = std::getenv("PSPRECOMP_TOW2_RESOLVE");
                std::uint32_t text = 0x08C24000u;
                bool ok = runtime.memory().contains(text, 128u);
                if (ok) {
                    for (std::size_t i = 0; i < 128u; ++i) {
                        runtime.memory().store8(
                            text + static_cast<std::uint32_t>(i), 0u);
                    }
                    for (std::size_t i = 0; query[i] != '\0' && i < 127u; ++i) {
                        runtime.memory().store8(
                            text + static_cast<std::uint32_t>(i),
                            static_cast<std::uint8_t>(query[i]));
                    }
                }
                psprecomp::AllegrexContext manager_ctx = ctx;
                manager_ctx.set_gpr(4, 0u);
                manager_ctx.set_gpr(29, ctx.gpr[29] - 0x1000u);
                const bool manager_ok = run_isolated_aot(
                    runtime, manager_ctx, 0x08AC5338u, kIsolatedReturnSentinel,
                    200000, "resolve-manager");
                const std::uint32_t manager = manager_ctx.gpr[2];
                psprecomp::AllegrexContext resolve_ctx = ctx;
                resolve_ctx.set_gpr(4, manager);
                resolve_ctx.set_gpr(5, text);
                resolve_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
                const bool resolve_ok = run_isolated_aot(
                    runtime, resolve_ctx, 0x08A58D3Cu, kIsolatedReturnSentinel,
                    500000, "resolve");
                std::cerr << "[tow2-resolve] query=\"" << query
                          << "\" manager_ok=" << (manager_ok ? 1 : 0)
                          << " manager=" << psprecomp::hex32(manager)
                          << " ok=" << (resolve_ok ? 1 : 0)
                          << " ret=" << psprecomp::hex32(resolve_ctx.gpr[2])
                          << "\n";
                if (manager != 0u &&
                    runtime.memory().contains(manager + 16u, 8u)) {
                    const std::uint32_t head =
                        runtime.memory().load32(manager + 16u);
                    std::cerr << "[tow2-resolve] head="
                              << psprecomp::hex32(head)
                              << " sentinel=" << psprecomp::hex32(manager + 16u);
                    if (head != manager + 16u &&
                        runtime.memory().contains(head + 8u, 4u)) {
                        const std::uint32_t name =
                            runtime.memory().load32(head + 8u);
                        std::cerr << " name=" << psprecomp::hex32(name)
                                  << " \""
                                  << (runtime.memory().contains(name, 1u)
                                          ? runtime.memory().read_c_string(name, 64u)
                                          : std::string())
                                  << "\"";
                        if (runtime.memory().contains(name + 264u, 4u)) {
                            const std::uint32_t source =
                                runtime.memory().load32(name + 264u);
                            std::cerr << " src=" << psprecomp::hex32(source);
                            if (source != 0u &&
                                runtime.memory().contains(source, 4u)) {
                                const std::uint32_t svtable =
                                    runtime.memory().load32(source);
                                std::cerr << " svt="
                                          << psprecomp::hex32(svtable);
                                if (runtime.memory().contains(svtable + 36u, 4u)) {
                                    std::cerr << " open="
                                              << psprecomp::hex32(
                                                     runtime.memory().load32(
                                                         svtable + 36u));
                                }
                                for (std::uint32_t index = 0; index < 12u;
                                     ++index) {
                                    std::cerr << " svt+" << index * 4u << "="
                                              << psprecomp::hex32(
                                                     runtime.memory().load32(
                                                         svtable + index * 4u));
                                }
                            }
                        }
                    }
                    std::cerr << "\n";
                }
            }
            if (std::getenv("PSPRECOMP_TOW2_VFS_CHECK") != nullptr) {
                psprecomp::AllegrexContext manager_ctx = ctx;
                manager_ctx.set_gpr(4, 0u);
                manager_ctx.set_gpr(29, ctx.gpr[29] - 0x1000u);
                const bool manager_ok = run_isolated_aot(
                    runtime, manager_ctx, 0x08AC5338u, kIsolatedReturnSentinel,
                    200000, "vfs-manager");
                const std::uint32_t manager = manager_ctx.gpr[2];
                psprecomp::AllegrexContext find_ctx = ctx;
                find_ctx.set_gpr(4, manager);
                find_ctx.set_gpr(
                    5, 0x08C239A4u); // "TitleArchive/water_02.ppt"
                find_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
                const bool find_ok = run_isolated_aot(
                    runtime, find_ctx, 0x08A59378u, kIsolatedReturnSentinel,
                    200000, "vfs-find");
                std::cerr << "[tow2-vfs-check] manager_ok="
                          << (manager_ok ? 1 : 0) << " manager="
                          << psprecomp::hex32(manager) << " find_ok="
                          << (find_ok ? 1 : 0) << " find="
                          << psprecomp::hex32(find_ctx.gpr[2]) << "\n";
                if (manager != 0u &&
                    runtime.memory().contains(manager + 16u, 12u)) {
                    std::cerr << "[tow2-vfs-check] head="
                              << psprecomp::hex32(
                                     runtime.memory().load32(manager + 16u))
                              << " sentinel=" << psprecomp::hex32(manager + 16u)
                              << " +20="
                              << psprecomp::hex32(
                                     runtime.memory().load32(manager + 20u))
                              << " +24="
                              << psprecomp::hex32(
                                     runtime.memory().load32(manager + 24u))
                              << "\n";
                    std::uint32_t node =
                        runtime.memory().load32(manager + 16u);
                    for (int index = 0; index < 16 && node != 0u &&
                                        node != manager + 16u; ++index) {
                        if (!runtime.memory().contains(node, 16u)) break;
                        const std::uint32_t name =
                            runtime.memory().load32(node + 8u);
                        std::string text;
                        if (name != 0u &&
                            runtime.memory().contains(name, 1u)) {
                            text = runtime.memory().read_c_string(name, 64u);
                        }
                        std::cerr << "[tow2-vfs-check] node="
                                  << psprecomp::hex32(node) << " next="
                                  << psprecomp::hex32(
                                         runtime.memory().load32(node))
                                  << " name=" << psprecomp::hex32(name)
                                  << " \"" << text << "\"\n";
                        if (index == 0) {
                            for (std::uint32_t offset = 0; offset < 0x110u;
                                 offset += 4u) {
                                if (!runtime.memory().contains(node + offset, 4u))
                                    break;
                                const std::uint32_t word =
                                    runtime.memory().load32(node + offset);
                                if (word == 0u) continue;
                                std::cerr << "[tow2-vfs-check]   +" << offset
                                          << " = " << psprecomp::hex32(word);
                                if (word >= 0x08C00000u && word < 0x08D20000u &&
                                    runtime.memory().contains(word, 1u)) {
                                    const std::string s =
                                        runtime.memory().read_c_string(word, 48u);
                                    bool printable = !s.empty();
                                    for (char c : s) {
                                        if (c < 0x20 || c > 0x7E) printable = false;
                                    }
                                    if (printable) std::cerr << " \"" << s << "\"";
                                }
                                std::cerr << "\n";
                            }
                            for (std::uint32_t sprite = 0; sprite < 5u; ++sprite) {
                                const std::uint32_t base =
                                    g_watched_container + 576u + sprite * 128u;
                                std::cerr << "[tow2-sprite] " << sprite << " @"
                                          << psprecomp::hex32(base) << ":";
                                for (std::uint32_t offset = 0; offset < 128u;
                                     offset += 4u) {
                                    std::cerr << " "
                                              << psprecomp::hex32(
                                                     runtime.memory().load32(
                                                         base + offset));
                                }
                                std::cerr << "\n";
                                if (sprite == 0u) {
                                    const std::uint32_t vt =
                                        runtime.memory().load32(base);
                                    for (std::uint32_t index = 0; index < 20u;
                                         ++index) {
                                        std::cerr << "[tow2-sprite] vt+"
                                                  << index * 4u << " = "
                                                  << psprecomp::hex32(
                                                         runtime.memory().load32(
                                                             vt + index * 4u))
                                                  << "\n";
                                    }
                                }
                            }
                            for (const std::uint32_t field : {64u, 68u}) {
                                const std::uint32_t object =
                                    runtime.memory().load32(node + field);
                                if (object == 0u ||
                                    !runtime.memory().contains(object, 4u))
                                    continue;
                                std::cerr << "[tow2-mount] +" << field << " obj="
                                          << psprecomp::hex32(object)
                                          << " vtable="
                                          << psprecomp::hex32(
                                                 runtime.memory().load32(object))
                                          << "\n";
                                for (std::uint32_t offset = 0; offset < 32u;
                                     offset += 4u) {
                                    std::cerr << "[tow2-mount]   obj+"
                                              << offset << " = "
                                              << psprecomp::hex32(
                                                     runtime.memory().load32(
                                                         object + offset))
                                              << "\n";
                                }
                                const std::uint32_t table =
                                    runtime.memory().load32(object);
                                for (std::uint32_t index = 0; index < 12u;
                                     ++index) {
                                    std::cerr << "[tow2-mount]   vt+"
                                              << index * 4u << " = "
                                              << psprecomp::hex32(
                                                     runtime.memory().load32(
                                                         table + index * 4u))
                                              << "\n";
                                }
                            }
                        }
                        node = runtime.memory().load32(node);
                    }
                }
            }
        }
    }
    if (std::getenv("PSPRECOMP_TOW2_STATE_WATCH") != nullptr &&
        g_watched_container != 0u &&
        runtime.memory().contains(g_watched_container + 1228u, 8u)) {
        const std::uint32_t state =
            runtime.memory().load32(g_watched_container + 1228u);
        if (state != g_last_container_state) {
            std::cerr << "[tow2-state] " << psprecomp::hex32(g_last_container_state)
                      << " -> " << psprecomp::hex32(state)
                      << " after_pc=" << psprecomp::hex32(g_state_prev_pc)
                      << " uid=" << thread_uid << "\n";
            g_last_container_state = state;
        }
    }
    g_state_prev_pc = dispatch_pc;
}

void scene_watch_hook(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx,
                      std::uint32_t dispatch_pc,
                      std::int32_t thread_uid) {
    static const std::vector<std::uint32_t> trace_ret = [] {
        std::vector<std::uint32_t> targets;
        const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_RET");
        if (text == nullptr || *text == '\0') return targets;
        const char *cursor = text;
        while (*cursor != '\0') {
            while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                ++cursor;
            if (*cursor == '\0') break;
            char *end = nullptr;
            const unsigned long value = std::strtoul(cursor, &end, 0);
            if (end == cursor) break;
            targets.push_back(static_cast<std::uint32_t>(value));
            cursor = end;
        }
        return targets;
    }();
    static const std::uint64_t trace_ret_from_us = [] {
        if (const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_RET_FROM_US"))
            return static_cast<std::uint64_t>(std::strtoull(text, nullptr, 0));
        return std::uint64_t{0u};
    }();
    if (dispatch_pc == 0x08A59C10u) {
        std::cerr << "[tow2-open-ret] v0=" << psprecomp::hex32(ctx.gpr[2])
                  << " t_us=" << g_scheduler.now_us << "\n";
    }
    if (!trace_ret.empty() && g_scheduler.now_us >= trace_ret_from_us) {
        const std::uint32_t value = ctx.gpr[2];
        for (const std::uint32_t target : trace_ret) {
            if (value != target) continue;
            static std::uint64_t logged = 0u;
            if (logged++ < 400u) {
                std::cerr << "[tow2-ret] pc=" << psprecomp::hex32(dispatch_pc)
                          << " uid=" << thread_uid
                          << " v0=" << psprecomp::hex32(value)
                          << " ra=" << psprecomp::hex32(ctx.gpr[31]) << "\n";
            }
            break;
        }
    }
    const std::uint32_t scene =
        runtime.memory().contains(0x08D14F2Cu, 4u)
            ? runtime.memory().load32(0x08D14F2Cu) : 0u;
    std::uint32_t value = 0xFFFFFFFFu;
    if (scene != 0u && runtime.memory().contains(scene + 4u, 2u)) {
        value = runtime.memory().load16(scene + 4u);
    }
    if (scene != g_scene_watch_address || value != g_scene_watch_value) {
        std::cerr << "[tow2-scene-watch] scene="
                  << psprecomp::hex32(scene)
                  << " value=" << psprecomp::hex32(value)
                  << " dispatch=" << psprecomp::hex32(dispatch_pc)
                  << " uid=" << thread_uid << "\n";
        g_scene_watch_address = scene;
        g_scene_watch_value = value;
    }
}

// Pre-chained-call variant of TRACE_PCS: logs chained calls into the listed
// target PCs, with the caller's return address and arguments.
void chained_call_pre_hook(psprecomp::Runtime &,
                           psprecomp::AllegrexContext &ctx,
                           std::uint32_t target_pc,
                           std::uint32_t native_depth) {
    static const std::vector<std::uint32_t> trace_pcs = [] {
        std::vector<std::uint32_t> targets;
        const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_PCS");
        if (text == nullptr || *text == '\0') return targets;
        const char *cursor = text;
        while (*cursor != '\0') {
            while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                ++cursor;
            if (*cursor == '\0') break;
            char *end = nullptr;
            const unsigned long value = std::strtoul(cursor, &end, 0);
            if (end == cursor) break;
            targets.push_back(static_cast<std::uint32_t>(value));
            cursor = end;
        }
        return targets;
    }();
    static const std::uint32_t chain_from_start = [] {
        const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_CHAIN_FROM");
        if (text == nullptr || *text == '\0') return 0u;
        return static_cast<std::uint32_t>(std::strtoul(text, nullptr, 0));
    }();
    static const std::uint32_t chain_from_end = [] {
        const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_CHAIN_FROM");
        if (text == nullptr) return 0u;
        const char *colon = std::strchr(text, ':');
        if (colon == nullptr) return 0u;
        return static_cast<std::uint32_t>(std::strtoul(colon + 1, nullptr, 0));
    }();
    if (chain_from_end != 0u && ctx.gpr[31] >= chain_from_start &&
        ctx.gpr[31] < chain_from_end) {
        static std::uint64_t logged = 0u;
        if (logged++ < 600u) {
            std::cerr << "[tow2-chain-from] target="
                      << psprecomp::hex32(target_pc)
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " t_us=" << g_scheduler.now_us
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " a2=" << psprecomp::hex32(ctx.gpr[6])
                      << " a3=" << psprecomp::hex32(ctx.gpr[7]) << "\n";
        }
    }
    if (trace_pcs.empty()) return;
    for (const std::uint32_t target : trace_pcs) {
        if (target_pc != target) continue;
        static std::uint64_t logged = 0u;
        if (logged++ < 600u) {
            std::cerr << "[tow2-chain] pc=" << psprecomp::hex32(target_pc)
                      << " depth=" << native_depth
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " a2=" << psprecomp::hex32(ctx.gpr[6])
                      << " a3=" << psprecomp::hex32(ctx.gpr[7]) << "\n";
        }
        break;
    }
}

// Post-chained-call variant of TRACE_RET: catches getters reached through
// invoke_chained_call(), which the outer dispatch hooks do not observe.
void chained_call_return_hook(psprecomp::Runtime &,
                              psprecomp::AllegrexContext &ctx,
                              std::uint32_t target_pc,
                              std::uint32_t native_depth) {
    static const std::vector<std::uint32_t> trace_ret = [] {
        std::vector<std::uint32_t> targets;
        const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_RET");
        if (text == nullptr || *text == '\0') return targets;
        const char *cursor = text;
        while (*cursor != '\0') {
            while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                ++cursor;
            if (*cursor == '\0') break;
            char *end = nullptr;
            const unsigned long value = std::strtoul(cursor, &end, 0);
            if (end == cursor) break;
            targets.push_back(static_cast<std::uint32_t>(value));
            cursor = end;
        }
        return targets;
    }();
    static const std::uint64_t from_us = [] {
        if (const char *text = std::getenv("PSPRECOMP_TOW2_TRACE_RET_FROM_US"))
            return static_cast<std::uint64_t>(std::strtoull(text, nullptr, 0));
        return std::uint64_t{0u};
    }();
    if (trace_ret.empty() || g_scheduler.now_us < from_us) return;
    const std::uint32_t value = ctx.gpr[2];
    for (const std::uint32_t target : trace_ret) {
        if (value != target) continue;
        static std::uint64_t logged = 0u;
        if (logged++ < 400u) {
            std::cerr << "[tow2-chain-ret] pc=" << psprecomp::hex32(target_pc)
                      << " depth=" << native_depth
                      << " v0=" << psprecomp::hex32(value)
                      << " ra=" << psprecomp::hex32(ctx.gpr[31]) << "\n";
        }
        break;
    }
}

void log_scene_state(psprecomp::Runtime &runtime, const char *tag) {
    const std::uint32_t scene =
        runtime.memory().contains(0x08D14F2Cu, 4u)
            ? runtime.memory().load32(0x08D14F2Cu) : 0u;
    std::uint32_t id = 0xFFFFFFFFu;
    if (scene != 0u && runtime.memory().contains(scene + 4u, 2u)) {
        id = runtime.memory().load16(scene + 4u);
    }
    std::cerr << "[tow2-title] " << tag << " scene="
              << psprecomp::hex32(scene)
              << " id=" << psprecomp::hex32(id) << "\n";
}

void title_state_thread_entry(psprecomp::Runtime &runtime,
                              psprecomp::AllegrexContext &ctx) {
    const std::uint32_t manager =
        runtime.memory().contains(0x08D14F54u, 4u)
            ? runtime.memory().load32(0x08D14F54u) : 0u;
    std::cerr << "[tow2-title] state manager=" << psprecomp::hex32(manager) << "\n";
    ctx.gpr[4] = manager;
    ctx.gpr[5] = 0u;
    ctx.gpr[31] = kThreadReturnPc;
    ctx.pc = 0x08813874u;
}

void title_thread_creator_entry(psprecomp::Runtime &,
                                psprecomp::AllegrexContext &ctx) {
    std::cerr << "[tow2-title] direct title creator object="
              << psprecomp::hex32(g_title_object) << "\n";
    ctx.gpr[4] = g_title_object;
    ctx.gpr[5] = 5u;
    ctx.gpr[31] = kThreadReturnPc;
    ctx.pc = 0x08A4B168u;
}

void title_state2_thread_entry(psprecomp::Runtime &runtime,
                               psprecomp::AllegrexContext &ctx) {
    log_scene_state(runtime, "state2");
    std::cerr << "[tow2-title] state2 mode=1\n";
    ctx.gpr[4] = 0u;
    ctx.gpr[5] = 1u;
    ctx.gpr[31] = kThreadReturnPc;
    ctx.pc = 0x08813F00u;
}



// GE finish callback registered through sceGeSetCallback. The guest render
// loop arms one and then sleeps waiting for the signal, so a sync must invoke
// it or the first title frame is also the last.
std::uint32_t g_ge_callback_func = 0u;
std::uint32_t g_ge_callback_arg = 0u;
bool g_ge_callback_running = false;
std::uint64_t g_ge_callback_calls = 0u;

void fire_ge_callback(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx) {
    if (g_ge_callback_func == 0u || g_ge_callback_running) return;
    if (!runtime.memory().contains(g_ge_callback_func, 4u)) return;
    g_ge_callback_running = true;
    ++g_ge_callback_calls;
    psprecomp::AllegrexContext callback_ctx = ctx;
    callback_ctx.set_gpr(4, 0u);
    callback_ctx.set_gpr(5, g_ge_callback_arg);
    callback_ctx.set_gpr(29, ctx.gpr[29] - 0x400u);
    const bool ok = run_isolated_aot(runtime, callback_ctx, g_ge_callback_func,
                                     kIsolatedReturnSentinel, 20000,
                                     "ge-callback");
    if (g_ge_callback_calls <= 8u || !ok) {
        std::cerr << "[tow2-ge-cb] call=" << g_ge_callback_calls
                  << " ok=" << (ok ? 1 : 0)
                  << " func=" << psprecomp::hex32(g_ge_callback_func)
                  << " arg=" << psprecomp::hex32(g_ge_callback_arg)
                  << " pc=" << psprecomp::hex32(callback_ctx.pc) << "\n";
    }
    if (std::getenv("PSPRECOMP_TOW2_GE_CB_DIAG") != nullptr &&
        g_scheduler.now_us >= 10000000u) {
        std::uint32_t flag = 0u;
        if (runtime.memory().contains(0x09FA3DF0u, 4u))
            flag = runtime.memory().load32(0x09FA3DF0u);
        std::cerr << "[tow2-ge-cb] t_us=" << g_scheduler.now_us
                  << " call=" << g_ge_callback_calls
                  << " ok=" << (ok ? 1 : 0)
                  << " func=" << psprecomp::hex32(g_ge_callback_func)
                  << " arg=" << psprecomp::hex32(g_ge_callback_arg)
                  << " flag=" << psprecomp::hex32(flag) << "\n";
    }
    g_ge_callback_running = false;
}

// Walks the GE display list a guest enqueues and reports what it contains.
// Nothing is rasterized: this only measures whether the title screen actually
// submits work, and which command subset a renderer would have to implement.
void dump_tow2_ge_list(psprecomp::Runtime &rt, std::uint32_t address,
                       std::uint32_t stall, std::uint32_t callback,
                       const char *kind) {
    static std::uint32_t dumped = 0u;
    static std::uint32_t prim_lists = 0u;
    static std::uint64_t total_lists = 0u;
    static std::uint64_t total_words = 0u;
    static std::uint64_t total_prims = 0u;
    ++total_lists;
    if (address == 0u) return;
    if (std::getenv("PSPRECOMP_TOW2_GE_DUMP") == nullptr && total_lists != 1u) {
        return;
    }

    std::array<std::uint32_t, 1024> words{};
    std::uint32_t count = 0u;
    std::uint32_t prims = 0u;
    bool terminated = false;
    for (; count < words.size(); ++count) {
        const std::uint32_t at = address + count * 4u;
        if (!rt.memory().contains(at, 4u)) break;
        words[count] = rt.memory().load32(at);
        const std::uint32_t opcode = words[count] >> 24u;
        if (opcode == 0x04u) ++prims;
        if (opcode == 0x0Bu || opcode == 0x0Cu || opcode == 0x0Fu) {
            ++count;
            terminated = true;
            break;
        }
    }
    total_words += count;
    total_prims += prims;

    if (std::getenv("PSPRECOMP_TOW2_GE_DUMP") == nullptr) {
        std::cerr << "[tow2-gelist] first " << kind
                  << " list=" << psprecomp::hex32(address)
                  << " words=" << count << " prims=" << prims
                  << " term=" << (terminated ? "yes" : "no") << "\n";
        return;
    }
    if (dumped >= 24u) {
        if (total_lists % 5000u == 0u) {
            std::cerr << "[tow2-gelist] totals lists=" << total_lists
                      << " words=" << total_words
                      << " prims=" << total_prims << "\n";
        }
        return;
    }
    ++dumped;

    std::array<std::uint32_t, 256> histogram{};
    for (std::uint32_t index = 0u; index < count; ++index) {
        ++histogram[words[index] >> 24u];
    }
    std::cerr << "[tow2-gelist] " << kind
              << " list=" << psprecomp::hex32(address)
              << " stall=" << psprecomp::hex32(stall)
              << " cb=" << psprecomp::hex32(callback)
              << " words=" << count << " prims=" << prims
              << " term=" << (terminated ? "yes" : "no") << "\n";

    if (prims == 0u || prim_lists >= 6u) return;
    ++prim_lists;
    const std::uint32_t shown = std::min(count, 64u);
    for (std::uint32_t index = 0u; index < shown; ++index) {
        const std::uint32_t word = words[index];
        const std::uint32_t opcode = word >> 24u;
        const std::uint32_t argument = word & 0x00FFFFFFu;
        std::cerr << "[tow2-gelist]   +" << index * 4u << " "
                  << psprecomp::hex32(word) << " op=" << opcode
                  << " arg=" << psprecomp::hex32(argument);
        if (opcode == 0x04u) {
            std::cerr << " prim_type=" << (argument & 7u)
                      << " prim_count=" << (argument >> 16u);
        }
        std::cerr << "\n";
    }
    if (count > shown) {
        std::cerr << "[tow2-gelist]   ... " << (count - shown)
                  << " more words\n";
    }
    std::cerr << "[tow2-gelist]   ops:";
    for (std::uint32_t opcode = 0u; opcode < histogram.size(); ++opcode) {
        if (histogram[opcode] == 0u) continue;
        std::cerr << " " << opcode << "x" << histogram[opcode];
    }
    std::cerr << "\n";
}

void ge_draw_stub(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    static bool logged = false;
    if (!logged) {
        logged = true;
        std::cerr << "[tow2-ge] stubbing guest draw with null GE context\n";
    }
    ctx.set_gpr(2, 0u);
    ctx.pc = ctx.gpr[31];
}

void signal_sleep_semaphore_for_vblank() {
    if (g_sleep_semaphore_uid < 0) return;
    const auto semaphore = g_semaphores.find(g_sleep_semaphore_uid);
    if (semaphore == g_semaphores.end() || semaphore->second.waiters.empty()) return;
    // PSP semaphore queues are priority-ordered: wake the highest-priority
    // waiter, not the oldest. FIFO here woke user_main (priority 63) before the
    // title mount thread (priority 17) and re-entered it out of order.
    std::size_t best = 0;
    int best_priority = std::numeric_limits<int>::max();
    const bool hold_main = g_mount_thread_uid >= 0 &&
        std::getenv("PSPRECOMP_TOW2_HOLD_MAIN_SEMA") != nullptr;
    for (std::size_t i = 0; i < semaphore->second.waiters.size(); ++i) {
        const auto thread =
            g_scheduler.threads.find(semaphore->second.waiters[i].uid);
        if (hold_main && thread != g_scheduler.threads.end() &&
            thread->second.name == "user_main") {
            continue;
        }
        const int priority = thread == g_scheduler.threads.end()
            ? std::numeric_limits<int>::max()
            : static_cast<int>(thread->second.priority);
        if (priority < best_priority) {
            best_priority = priority;
            best = i;
        }
    }
    if (best_priority == std::numeric_limits<int>::max()) return;
    SemaphoreWaiter waiter = semaphore->second.waiters[best];
    semaphore->second.waiters.erase(semaphore->second.waiters.begin() +
                                    static_cast<std::ptrdiff_t>(best));
    psprecomp::AllegrexContext context = waiter.context;
    context.set_gpr(2, 0u);
    enqueue_thread(waiter.uid, context);
}

void starvation_preempt(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    (void)runtime;
    // Approximate execution-driven time and model the vblank/timer signal the
    // title's SleepSema wait depends on.
    static const bool vblank_sema =
        std::getenv("PSPRECOMP_TOW2_NO_VBLANK_SEMA") == nullptr;
    if (vblank_sema) {
        g_scheduler.now_us += 5000u;
        if (g_scheduler.now_us >= g_next_vblank_us) {
            g_next_vblank_us = g_scheduler.now_us + 16683u;
            signal_sleep_semaphore_for_vblank();
        }
    }
    if (g_scheduler.ready.empty()) return;
    auto current = g_scheduler.threads.find(g_scheduler.current_uid);
    if (current == g_scheduler.threads.end() || current->second.state != ThreadState::Running) {
        return;
    }
    // The hook runs at an outer-dispatch boundary, so ctx.pc is exactly the
    // next instruction. Save it as-is; do not treat it as an HLE return.
    enqueue_thread(g_scheduler.current_uid, ctx);
    (void)activate_next_thread(ctx, "timeslice");
}

bool allocate_thread_stack(psprecomp::Runtime &runtime, std::uint32_t size,
                           std::uint32_t &top, std::uint32_t &bottom) {
    top = g_scheduler.next_stack_top & ~0xFFu;
    if (top < size) return false;
    bottom = top - size;
    // The partition arena grows upward; stacks must not descend into it.
    if (bottom < g_partitions.next_address) return false;
    if (!runtime.memory().contains(bottom, size)) return false;
    g_scheduler.next_stack_top = bottom;
    return true;
}

void create_thread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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

    const std::int32_t uid = g_scheduler.next_uid++;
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

    g_scheduler.threads.emplace(uid, std::move(record));
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void start_thread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto found = g_scheduler.threads.find(uid);
    if (found == g_scheduler.threads.end()) {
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
    // at a module-info block whose +0x37C field is the module UID. Propagate
    // the same block into each new thread's kernel context so its
    // _getmodreent() lookup does not fall back with "no reent structure".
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

    const std::int32_t caller_uid = g_scheduler.current_uid;
    const std::uint32_t caller_priority = priority_of(caller_uid);

    if (thread_diag()) {
        std::cerr << "[tow2] start thread uid=" << uid << " name=\"" << thread.name
                  << "\" entry=" << psprecomp::hex32(thread.entry)
                  << " priority=" << thread.priority << " caller=" << caller_uid
                  << " caller_priority=" << caller_priority << "\n";
    }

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

void delay_current_thread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx,
                          std::uint32_t microseconds) {
    (void)runtime;
    auto current = g_scheduler.threads.find(g_scheduler.current_uid);
    if (current == g_scheduler.threads.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    current->second.state = ThreadState::Delayed;
    current->second.delay_until_us = g_scheduler.now_us + microseconds;
    current->second.delay_sequence = g_scheduler.next_sequence++;

    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    current->second.context = suspended;

    if (!activate_next_thread(ctx, "delay")) {
        // Nobody else is runnable: advancing to this deadline is the only
        // legal wakeup. Keep the same thread running with the call returned.
        g_scheduler.now_us = current->second.delay_until_us;
        current->second.state = ThreadState::Running;
        ctx.set_gpr(2, 0u);
    }
}

void wait_thread_end(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    if (uid == g_scheduler.current_uid) {
        ctx.set_gpr(2, 0x800201A4u);
        return;
    }
    const auto target = g_scheduler.threads.find(uid);
    if (target == g_scheduler.threads.end()) {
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

    auto current = g_scheduler.threads.find(g_scheduler.current_uid);
    if (current == g_scheduler.threads.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    current->second.state = ThreadState::Waiting;
    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    current->second.context = suspended;
    g_scheduler.end_waiters[uid].push_back(
        ThreadWaiter{g_scheduler.current_uid, status_pointer, suspended});

    if (!activate_next_thread(ctx, "wait-thread-end")) {
        runtime.stop("PSP scheduler deadlock waiting for thread " + std::to_string(uid));
    }
}

bool run_isolated_aot(psprecomp::Runtime &runtime,
                      psprecomp::AllegrexContext &ctx, std::uint32_t entry,
                      std::uint32_t return_sentinel, int max_steps,
                      const char *tag) {
    ctx.pc = entry;
    ctx.set_gpr(31, return_sentinel);

    std::array<std::uint32_t, 12> recent{};
    std::size_t recent_count = 0;
    auto record = [&](std::uint32_t pc) {
        recent[recent_count % recent.size()] = pc;
        ++recent_count;
    };
    auto dump_recent = [&]() {
        const std::size_t shown = std::min<std::size_t>(recent_count, recent.size());
        std::cerr << "[tow2-iso] " << tag << " recent:";
        for (std::size_t i = 0; i < shown; ++i) {
            const std::size_t index =
                (recent_count - shown + i) % recent.size();
            std::cerr << " " << psprecomp::hex32(recent[index]);
        }
        std::cerr << "\n[tow2-iso] " << tag << " regs: a0="
                  << psprecomp::hex32(ctx.gpr[4]) << " a1="
                  << psprecomp::hex32(ctx.gpr[5]) << " a2="
                  << psprecomp::hex32(ctx.gpr[6]) << " a3="
                  << psprecomp::hex32(ctx.gpr[7]) << " sp="
                  << psprecomp::hex32(ctx.gpr[29]) << " ra="
                  << psprecomp::hex32(ctx.gpr[31]) << "\n";
    };

    for (int step = 0; step < max_steps; ++step) {
        if (ctx.pc == return_sentinel) return true;
        record(ctx.pc);
        bool stepped = false;
        try {
            stepped = runtime.invoke_isolated_aot(ctx.pc, ctx);
        } catch (const std::exception &error) {
            std::cerr << "[tow2-iso] " << tag << " fault at pc="
                      << psprecomp::hex32(ctx.pc)
                      << " step=" << step
                      << " a0=" << psprecomp::hex32(ctx.gpr[4])
                      << " a1=" << psprecomp::hex32(ctx.gpr[5])
                      << " a2=" << psprecomp::hex32(ctx.gpr[6])
                      << " a3=" << psprecomp::hex32(ctx.gpr[7])
                      << " sp=" << psprecomp::hex32(ctx.gpr[29])
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " : " << error.what() << "\n";
            dump_recent();
            throw;
        }
        if (!stepped) {
            std::cerr << "[tow2-iso] " << tag
                      << " unresolved pc=" << psprecomp::hex32(ctx.pc)
                      << " step=" << step
                      << " registered="
                      << (runtime.has_function(ctx.pc) ? 1 : 0) << "\n";
            dump_recent();
            return false;
        }
    }
    std::cerr << "[tow2-iso] " << tag << " step limit=" << max_steps
              << " at pc=" << psprecomp::hex32(ctx.pc) << "\n";
    dump_recent();
    return false;
}

// Restore the field-scene request that the charmake return path never issues.
//
// Normal field entry (around 0x0898E2FC) does, in order:
//     manager = 0x08AC5428();                 // 0x08D9B920
//     id = 0x0881460C(manager);               // returns manager+4 id if < 28
//     if (id >= 0) 0x0895F32C(0x08AC538C());  // process queued scene requests
//     0x088177C8(manager, 4, 0);              // reset manager+4 to 0xFFFF
//     0x08A11FA4(field, 0);                   // scenario spawner
//
// 0x0881460C is the gate: it reads the u16 at manager+4 and returns -1 when the
// value is 0xFFFF, so 0x0895F32C never runs. The charmake return path leaves
// manager+4 at 0xFFFF because nothing issued a scene request after the reset.
//
// PROBE, not a fix. Publishing a valid id makes the gate pass, but the request
// object 0x08DA0340 has request code 0 at +0x4C and no writer ever sets it, so
// 0x0895F32C takes its out-of-range exit and still spawns nothing. The scenario
// placement table at manager+4+0x2C2/+0x2C4 is also still empty, so 0x08A11FA4
// has no records to walk. What is missing is the request/placement producer.
//   PSPRECOMP_TOW2_SCENE_RESTORE=1            (enable)
//   PSPRECOMP_TOW2_SCENE_RESTORE_ID=<0..27>   (default 0)
//   PSPRECOMP_TOW2_LOAD_QDATA=1               (probe the qdata deserialiser)
void field_scenario_model(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx) {
    static bool attempted = false;
    if (attempted) return;
    auto &memory = runtime.memory();
    constexpr std::uint32_t kManager = 0x08D9B920u;
    constexpr std::uint32_t kField = 0x09FA02F0u;
    constexpr std::uint32_t kSceneBlock = kManager + 4u;
    if (!memory.contains(kManager + 4u, 2u)) return;
    // The block reads 0 before the manager is constructed and only becomes the
    // "no scene" marker once the manager exists. Never latch on a transient
    // value, and only act after the field has loaded its prop entities.
    if (memory.load16(kSceneBlock) != 0xFFFFu) return;
    if (!memory.contains(kField + 8u, 4u)) return;
    const std::uint32_t entityCount = memory.load32(kField + 8u);
    if (entityCount == 0u || entityCount > 64u) return;
    attempted = true;

    std::uint32_t sceneId = 0u;
    if (const char *text = std::getenv("PSPRECOMP_TOW2_SCENE_RESTORE_ID")) {
        const unsigned long value = std::strtoul(text, nullptr, 0);
        if (value < 28ul) sceneId = static_cast<std::uint32_t>(value);
    }
    const std::uint32_t fieldCountBefore = memory.load32(kField + 8u);
    const std::uint8_t fieldMapId = memory.load8(kField + 0x84u);
    const std::uint8_t managerFieldId = memory.load8(kManager + 0x3BD8u);

    memory.store16(kSceneBlock, static_cast<std::uint16_t>(sceneId));

    bool queueOk = false;
    bool processOk = false;
    std::uint32_t queue = 0u;
    std::uint32_t processRet = 0u;
    // Optional: run the real scenario load (0x088177C8 with an id below 4
    // deserialises quest/qdata.bin into the scene block at manager+4 through
    // 0x088181C0). It needs the quest subsystem, so it is a separate probe.
    //   PSPRECOMP_TOW2_LOAD_QDATA=1
    if (std::getenv("PSPRECOMP_TOW2_LOAD_QDATA") != nullptr) {
        try {
            psprecomp::AllegrexContext load_ctx = ctx;
            load_ctx.set_gpr(4, kManager);
            load_ctx.set_gpr(5, 0u);
            load_ctx.set_gpr(6, 0u);
            load_ctx.set_gpr(29, ctx.gpr[29] - 0x4000u);
            const bool loadOk = run_isolated_aot(runtime, load_ctx, 0x088177C8u,
                                                 kIsolatedReturnSentinel,
                                                 4000000, "qdata-load");
            std::cerr << "[tow2-qdata] ok=" << (loadOk ? 1 : 0)
                      << " pc=" << psprecomp::hex32(load_ctx.pc)
                      << " id=" << psprecomp::hex32(memory.load16(kSceneBlock))
                      << " records="
                      << static_cast<unsigned>(memory.load8(kSceneBlock + 0x2C2u))
                      << "\n";
        } catch (const std::exception &error) {
            std::cerr << "[tow2-qdata] exception: " << error.what() << "\n";
        } catch (...) {
            std::cerr << "[tow2-qdata] exception: unknown\n";
        }
    }
    try {
        psprecomp::AllegrexContext queue_ctx = ctx;        queue_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
        queueOk = run_isolated_aot(runtime, queue_ctx, 0x08AC538Cu,
                                   kIsolatedReturnSentinel, 20000,
                                   "scene-queue");
        queue = queue_ctx.gpr[2];
        if (queue != 0u) {
            psprecomp::AllegrexContext proc_ctx = ctx;
            proc_ctx.set_gpr(4, queue);
            proc_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
            processOk = run_isolated_aot(runtime, proc_ctx, 0x0895F32Cu,
                                         kIsolatedReturnSentinel, 400000,
                                         "scene-process");
            processRet = proc_ctx.gpr[2];
        }
    } catch (const std::exception &error) {
        std::cerr << "[tow2-scene-restore] exception: " << error.what() << "\n";
    } catch (...) {
        std::cerr << "[tow2-scene-restore] exception: unknown\n";
    }

    // Model the real producer: 0x0898E370(field, arg) is the field-setup
    // routine the charmake path never calls. It resolves the scene source for
    // id 3 (0x088103C4), applies it, and loads quest/qdata.bin through
    // 0x088177C8(manager, 3, arg).
    //   PSPRECOMP_TOW2_FIELD_SETUP=1
    //   PSPRECOMP_TOW2_FIELD_SETUP_ARG=<value passed as arg2> (default 0)
    if (std::getenv("PSPRECOMP_TOW2_FIELD_SETUP") != nullptr) {
        std::uint32_t arg = 0u;
        if (const char *text = std::getenv("PSPRECOMP_TOW2_FIELD_SETUP_ARG"))
            arg = static_cast<std::uint32_t>(std::strtoul(text, nullptr, 0));
        try {
            psprecomp::AllegrexContext setup_ctx = ctx;
            setup_ctx.set_gpr(4, kField);
            setup_ctx.set_gpr(5, arg);
            setup_ctx.set_gpr(29, ctx.gpr[29] - 0x6000u);
            const bool setupOk = run_isolated_aot(runtime, setup_ctx, 0x0898E370u,
                                                 kIsolatedReturnSentinel,
                                                 8000000, "field-setup");
            std::cerr << "[tow2-field-setup] ok=" << (setupOk ? 1 : 0)
                      << " arg=" << psprecomp::hex32(arg)
                      << " pc=" << psprecomp::hex32(setup_ctx.pc)
                      << " id=" << psprecomp::hex32(memory.load16(kSceneBlock))
                      << " scenario="
                      << static_cast<unsigned>(memory.load8(kManager + 0x3BD8u))
                      << " records="
                      << static_cast<unsigned>(memory.load8(kSceneBlock + 0x2C2u))
                      << " field_scenario="
                      << static_cast<unsigned>(memory.load8(kField + 0x17u))
                      << " entities=" << memory.load32(kField + 8u)
                      << "\n";
        } catch (const std::exception &error) {
            std::cerr << "[tow2-field-setup] exception: " << error.what()
                      << " records="
                      << static_cast<unsigned>(memory.load8(kSceneBlock + 0x2C2u))
                      << " entities=" << memory.load32(kField + 8u) << "\n";
        } catch (...) {
            std::cerr << "[tow2-field-setup] exception: unknown\n";
        }
    }

    const std::uint16_t afterId =
        memory.contains(kSceneBlock, 2u) ? memory.load16(kSceneBlock) : 0xFFFFu;
    const std::uint32_t fieldCountAfter = memory.load32(kField + 8u);
    const std::uint32_t entity0 =
        memory.contains(kField + 4u, 4u) ? memory.load32(memory.load32(kField + 4u)) : 0u;
    std::cerr << "[tow2-scene-restore] id=" << sceneId
              << " field_map=" << static_cast<unsigned>(fieldMapId)
              << " manager_field=" << static_cast<unsigned>(managerFieldId)
              << " queue_ok=" << (queueOk ? 1 : 0)
              << " queue=" << psprecomp::hex32(queue)
              << " process_ok=" << (processOk ? 1 : 0)
              << " ret=" << psprecomp::hex32(processRet)
              << " id_after=" << psprecomp::hex32(afterId)
              << " entities " << fieldCountBefore << "->" << fieldCountAfter
              << " entity0=" << psprecomp::hex32(entity0)
              << " t_us=" << g_scheduler.now_us << "\n";
}

// Model the field's own actor-list producer with one extra slot.
//
// The list that actually gets built is created by 0x0897E16C, captured as
//     0x0897E16C(field=0x09FA02F0, a1=0x08C99738, a2=0x09FA3B44, a3=0)
// from 0x08980A5C. It reads the actor count as a byte from the scene table and
// mallocs one 0x340-byte entity per slot (0x0897E648), initialising each with
// 0x0897FCDC. Bumping that count by one and re-running the producer is the
// narrowest way to ask the game itself for a thirteenth actor.
//   PSPRECOMP_TOW2_ACTOR_APPEND=1
void field_actor_append_model(psprecomp::Runtime &runtime,
                              psprecomp::AllegrexContext &ctx) {
    static bool done = false;
    if (done) return;
    auto &memory = runtime.memory();
    constexpr std::uint32_t kField = 0x09FA02F0u;
    constexpr std::uint32_t kSceneTable = 0x09FA3B44u;
    constexpr std::uint32_t kDefinitions = 0x08C99738u;
    if (!memory.contains(kField + 8u, 4u)) return;
    const std::uint32_t count = memory.load32(kField + 8u);
    if (count != 12u) return;   // wait for the normal setup to finish
    if (!memory.contains(kSceneTable + 0x40u, 4u)) return;
    done = true;

    const std::uint8_t at38 = memory.load8(kSceneTable + 0x38u);
    const std::uint8_t at3c = memory.load8(kSceneTable + 0x3Cu);
    std::uint32_t countOffset = 0u;
    if (at38 == 12u) countOffset = 0x38u;
    else if (at3c == 12u) countOffset = 0x3Cu;
    std::cerr << "[tow2-actor-append] count=" << count
              << " table+38=" << static_cast<unsigned>(at38)
              << " table+3C=" << static_cast<unsigned>(at3c)
              << " offset=" << countOffset << "\n";
    if (countOffset == 0u) return;
    memory.store8(kSceneTable + countOffset,
                  static_cast<std::uint8_t>(count + 1u));

    // Optionally hand the producer a RAM copy of the map-definition table with
    // one extra row, instead of the read-only image table.
    //   PSPRECOMP_TOW2_ACTOR_TABLE_COPY=1
    std::uint32_t definitions = kDefinitions;
    if (std::getenv("PSPRECOMP_TOW2_ACTOR_TABLE_COPY") != nullptr) {
        constexpr std::uint32_t kRows = 12u;
        constexpr std::uint32_t kStride = 0x30u;
        constexpr std::uint32_t kBytes = kRows * kStride;
        try {
            psprecomp::AllegrexContext alloc = ctx;
            alloc.set_gpr(4, kBytes + kStride);
            alloc.set_gpr(29, ctx.gpr[29] - 0x2000u);
            if (run_isolated_aot(runtime, alloc, 0x08A76974u,
                                 kIsolatedReturnSentinel, 40000,
                                 "table-alloc")) {
                const std::uint32_t copy = alloc.gpr[2];
                if (copy != 0u && memory.contains(copy, kBytes + kStride) &&
                    memory.contains(kDefinitions, kBytes)) {
                    for (std::uint32_t offset = 0u; offset < kBytes; offset += 4u)
                        memory.store32(copy + offset,
                                       memory.load32(kDefinitions + offset));
                    for (std::uint32_t offset = 0u; offset < kStride; offset += 4u)
                        memory.store32(copy + kBytes + offset,
                                       memory.load32(kDefinitions + offset));
                    definitions = copy;
                    std::cerr << "[tow2-actor-append] table copy="
                              << psprecomp::hex32(copy) << " rows=" << kRows + 1u
                              << " stride=" << psprecomp::hex32(kStride) << "\n";
                }
            }
        } catch (const std::exception &error) {
            std::cerr << "[tow2-actor-append] table copy failed: "
                      << error.what() << "\n";
        }
    }

    try {
        psprecomp::AllegrexContext call = ctx;
        call.set_gpr(4, kField);
        call.set_gpr(5, definitions);
        call.set_gpr(6, kSceneTable);
        call.set_gpr(7, 0u);
        call.set_gpr(8, 0u);
        call.set_gpr(9, 0u);
        call.set_gpr(10, 0u);
        call.set_gpr(29, ctx.gpr[29] - 0x4000u);
        const bool ok = run_isolated_aot(runtime, call, 0x0897E16Cu,
                                        kIsolatedReturnSentinel, 4000000,
                                        "actor-append");
        std::cerr << "[tow2-actor-append] ok=" << (ok ? 1 : 0)
                  << " pc=" << psprecomp::hex32(call.pc)
                  << " entities=" << memory.load32(kField + 8u)
                  << " array=" << psprecomp::hex32(memory.load32(kField + 4u))
                  << " table_count="
                  << static_cast<unsigned>(memory.load8(kSceneTable + countOffset))
                  << "\n";
    } catch (const std::exception &error) {
        std::cerr << "[tow2-actor-append] exception: " << error.what()
                  << " entities=" << memory.load32(kField + 8u) << "\n";
    } catch (...) {
        std::cerr << "[tow2-actor-append] exception: unknown\n";
    }
}

void delete_thread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    if (uid == g_scheduler.current_uid) {
        // sceKernelDeleteThread is specified for other (dormant) threads, but
        // some titles use it as an exit path. Preserve that behavior.
        complete_current_thread(runtime, ctx);
        return;
    }
    const auto target = g_scheduler.threads.find(uid);
    if (target == g_scheduler.threads.end()) {
        ctx.set_gpr(2, 0x80020198u); // UNKNOWN_THID
        return;
    }

    if (std::getenv("PSPRECOMP_TOW2_MOVIE_RESULT") != nullptr &&
        target->second.name == "soundThread" && ctx.gpr[30] != 0u &&
        runtime.memory().contains(ctx.gpr[30] + 0x2Cu, 4u)) {
        std::cerr << "[tow2] movie result="
                  << psprecomp::hex32(runtime.memory().load32(ctx.gpr[30] + 0x2Cu))
                  << " fp=" << psprecomp::hex32(ctx.gpr[30]) << "\n";
    }
    if (thread_diag()) {
        std::cerr << "[tow2] delete thread uid=" << uid << " name=\""
                  << target->second.name << "\" pc="
                  << psprecomp::hex32(target->second.context.pc) << "\n";
    }
    if (std::getenv("PSPRECOMP_TOW2_TITLE_TRIGGER") != nullptr &&
        target->second.name == "soundThread") {
        g_movie_done = true;
        const std::uint32_t title_object =
            runtime.memory().contains(0x08D14F10u, 4u)
                ? runtime.memory().load32(0x08D14F10u) : 0u;
        g_title_object = title_object;
        const std::uint32_t scene_object =
            runtime.memory().contains(0x08D14F2Cu, 4u)
                ? runtime.memory().load32(0x08D14F2Cu) : 0u;
        std::uint32_t scene_id = 0xFFFFFFFFu;
        if (scene_object != 0u &&
            runtime.memory().contains(scene_object + 4u, 2u)) {
            scene_id = runtime.memory().load16(scene_object + 4u);
        }
        std::cerr << "[tow2-title] scene object="
                  << psprecomp::hex32(scene_object)
                  << " id=" << psprecomp::hex32(scene_id) << "\n";
        if (std::getenv("PSPRECOMP_TOW2_SCAN_FN_PTR") != nullptr) {
            constexpr std::uint32_t kActivationPc = 0x08970A00u;
            for (std::uint32_t address = 0x08800000u;
                 address < 0x0A000000u; address += 4u) {
                if (!runtime.memory().contains(address, 4u)) continue;
                if (runtime.memory().load32(address) == kActivationPc) {
                    std::cerr << "[tow2-fnptr] 0x08970A00 at="
                              << psprecomp::hex32(address) << "\n";
                }
            }
        }
        if (scene_object != 0u &&
            runtime.memory().contains(scene_object + 0x3C80u, 1u)) {
            const std::uint8_t active =
                runtime.memory().load8(scene_object + 0x3C80u);
            std::cerr << "[tow2-title] scene active="
                      << static_cast<unsigned>(active) << "\n";
            if (active == 0u) {
                runtime.memory().store8(scene_object + 0x3C80u, 1u);
                std::cerr << "[tow2-title] forced scene active=1\n";
            }
        }
        if (const char *scene_id_text = std::getenv("PSPRECOMP_TOW2_SCENE_ID")) {
            if (scene_object != 0u &&
                runtime.memory().contains(scene_object + 4u, 2u)) {
                char *end = nullptr;
                const unsigned long value = std::strtoul(scene_id_text, &end, 0);
                if (end != scene_id_text && *end == '\0' && value < 28u) {
                    runtime.memory().store16(
                        scene_object + 4u, static_cast<std::uint16_t>(value));
                    std::cerr << "[tow2-title] forced scene id=" << value
                              << "\n";
                }
            }
        }
        if (std::getenv("PSPRECOMP_TOW2_TITLE_VTABLE") != nullptr &&
            title_object != 0u &&
            runtime.memory().contains(title_object + 12032u + 4u, 4u)) {
            const std::uint32_t container = title_object + 12032u;
            const std::uint32_t vtable = runtime.memory().load32(container);
            std::cerr << "[tow2-vt] container=" << psprecomp::hex32(container)
                      << " vtable=" << psprecomp::hex32(vtable)
                      << " state="
                      << psprecomp::hex32(
                             runtime.memory().load32(container + 1228u))
                      << "\n";
            std::cerr << "[tow2-flags] b68="
                      << static_cast<unsigned>(runtime.memory().load8(0x08CAE068u))
                      << " b70="
                      << static_cast<unsigned>(runtime.memory().load8(0x08CAE070u))
                      << " w60="
                      << psprecomp::hex32(runtime.memory().load32(0x08CAE060u))
                      << "\n";
            for (std::uint32_t index = 0; index < 32u; ++index) {
                if (!runtime.memory().contains(vtable + index * 4u, 4u)) break;
                std::cerr << "[tow2-vt] +" << index * 4u << " = "
                          << psprecomp::hex32(
                                 runtime.memory().load32(vtable + index * 4u))
                          << "\n";
            }
        }
        if (std::getenv("PSPRECOMP_TOW2_SCENE_START") != nullptr) {
            // Real scene-change path used by the title script at 0x0897C684:
            //   scene = 0x08AC5428();
            //   0x08814628(scene, 1);
            psprecomp::AllegrexContext manager_ctx = ctx;
            manager_ctx.set_gpr(4, 0u);
            manager_ctx.set_gpr(29, ctx.gpr[29] - 0x1000u);
            const bool manager_ok = run_isolated_aot(
                runtime, manager_ctx, 0x08AC5428u, kIsolatedReturnSentinel,
                200000, "scene-manager");
            const std::uint32_t scene_manager = manager_ctx.gpr[2];
            std::cerr << "[tow2-scene] manager ok=" << (manager_ok ? 1 : 0)
                      << " value=" << psprecomp::hex32(scene_manager) << "\n";
            psprecomp::AllegrexContext start_ctx = ctx;
            start_ctx.set_gpr(4, scene_manager);
            start_ctx.set_gpr(29, ctx.gpr[29] - 0x4000u);
            if (std::getenv("PSPRECOMP_TOW2_SCENE_REG") != nullptr) {
                psprecomp::AllegrexContext reg_ctx = ctx;
                reg_ctx.set_gpr(4, scene_manager);
                reg_ctx.set_gpr(5, 0u);
                reg_ctx.set_gpr(6, 0u);
                reg_ctx.set_gpr(7, scene_manager); // candidate scene object
                reg_ctx.set_gpr(8, 0u);
                reg_ctx.set_gpr(9, 0u);
                reg_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
                const bool reg_ok = run_isolated_aot(
                    runtime, reg_ctx, 0x08814AECu, kIsolatedReturnSentinel,
                    200000, "scene-reg");
                std::cerr << "[tow2-scene] register ok=" << (reg_ok ? 1 : 0)
                          << " object=" << psprecomp::hex32(scene_manager)
                          << " fields=" << psprecomp::hex32(
                                 runtime.memory().load32(scene_manager + 15340u))
                          << "," << psprecomp::hex32(
                                 runtime.memory().load32(scene_manager + 15348u))
                          << "\n";
            }
            for (std::uint32_t mode = 0; mode < 3u; ++mode) {
                start_ctx.set_gpr(4, scene_manager);
                start_ctx.set_gpr(5, mode);
                const bool start_ok = run_isolated_aot(
                    runtime, start_ctx, 0x08814628u, kIsolatedReturnSentinel,
                    2000000, "scene-start");
                std::cerr << "[tow2-scene] start(" << mode
                          << ") ok=" << (start_ok ? 1 : 0)
                          << " ret=" << psprecomp::hex32(start_ctx.gpr[2])
                          << " pc=" << psprecomp::hex32(start_ctx.pc) << "\n";
                log_scene_state(runtime, "after-start");
            }
        }

        if (title_object != 0u &&
            runtime.memory().contains(title_object + 0x4F68u, 1u)) {
            runtime.memory().store8(title_object + 0x4F68u, 0u);
            std::cerr << "[tow2-title] cleared movie flag object="
                      << psprecomp::hex32(title_object) << "\n";
        }
        if (title_object != 0u) {
            if (std::getenv("PSPRECOMP_TOW2_GE_DRAW_STUB") != nullptr) {
                runtime.register_function(0x08A76ED8u, &ge_draw_stub,
                                          "tow2_ge_draw_stub_trigger");
            }
            if (runtime.memory().contains(0x08D030D0u, 0x34u)) {
                const std::uint32_t scratch =
                    (g_partitions.next_address + 0xFFu) & ~0xFFu;
                if (scratch + 0x40u <= g_scheduler.next_stack_top &&
                    runtime.memory().contains(scratch, 0x40u)) {
                    for (std::uint32_t off = 0; off < 0x40u; off += 4u) {
                        runtime.memory().store32(scratch + off, 0u);
                    }
                    g_partitions.next_address = scratch + 0x40u;
                    runtime.memory().store32(0x08D03100u, scratch);
                    std::cerr << "[tow2-title] seeded GE context="
                              << psprecomp::hex32(scratch) << "\n";
                }
            }
            psprecomp::AllegrexContext load_ctx = ctx;
            load_ctx.set_gpr(4, title_object);
            load_ctx.set_gpr(29, ctx.gpr[29] - 0x1000u);
            const bool load_ok = run_isolated_aot(runtime, load_ctx, 0x08A4B0FCu,
                                                  kIsolatedReturnSentinel, 200000,
                                                  "load");
            std::cerr << "[tow2-title] load ok=" << (load_ok ? 1 : 0)
                      << " object=" << psprecomp::hex32(title_object) << "\n";
            if (std::getenv("PSPRECOMP_TOW2_TITLE_ARC_OPEN") != nullptr) {
                psprecomp::AllegrexContext arc_ctx = ctx;
                arc_ctx.set_gpr(4, 0x08C23BB0u); // "title/title.arc"
                arc_ctx.set_gpr(5, 0u);
                arc_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
                const bool open_ok = run_isolated_aot(
                    runtime, arc_ctx, 0x08A7384Cu, kIsolatedReturnSentinel,
                    200000, "open");
                std::cerr << "[tow2-title] title.arc open ok="
                          << (open_ok ? 1 : 0)
                          << " ret=" << psprecomp::hex32(arc_ctx.gpr[2])
                          << "\n";
            }
            if (std::getenv("PSPRECOMP_TOW2_TITLE_MOUNT") != nullptr) {
                // 0x088206D8 is the title-screen archive-mount routine
                // ("title/title.arc" -> mount point "TitleArchive/"). It is
                // only referenced from a relocated data pointer, so it never
                // runs through the normal boot path in the native port.
                psprecomp::AllegrexContext mount_ctx = ctx;
                mount_ctx.set_gpr(4, 0u);
                mount_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
                const bool mount_ok = run_isolated_aot(
                    runtime, mount_ctx, 0x088206D8u, kIsolatedReturnSentinel,
                    200000, "mount");
                std::cerr << "[tow2-title] mount ok=" << (mount_ok ? 1 : 0)
                          << " ret=" << psprecomp::hex32(mount_ctx.gpr[2])
                          << "\n";
            }
            if (std::getenv("PSPRECOMP_TOW2_TITLE_MOUNT_THREAD") != nullptr) {
                // The mount routine waits on a worker semaphore, so it cannot
                // run inside the isolated dispatcher (which never lets other
                // guest threads run). Start it as a real guest thread instead.
                psprecomp::AllegrexContext mount_thread_ctx = ctx;
                mount_thread_ctx.set_gpr(4, 0u);
                mount_thread_ctx.set_gpr(5, 0x088206D8u);
                mount_thread_ctx.set_gpr(6, 17u);
                mount_thread_ctx.set_gpr(7, 0x4000u);
                mount_thread_ctx.set_gpr(8, 0u);
                create_thread(runtime, mount_thread_ctx);
                const std::int32_t mount_uid =
                    static_cast<std::int32_t>(mount_thread_ctx.gpr[2]);
                if (mount_uid > 0) {
                    psprecomp::AllegrexContext start_ctx = ctx;
                    start_ctx.set_gpr(4, static_cast<std::uint32_t>(mount_uid));
                    start_ctx.set_gpr(5, 0u);
                    start_ctx.set_gpr(6, 0u);
                    start_thread(runtime, start_ctx);
                    std::cerr << "[tow2-title] mount thread uid=" << mount_uid
                              << "\n";
                    g_mount_thread_uid = mount_uid;
                    if (std::getenv("PSPRECOMP_TOW2_DRIVE_CONTAINER") != nullptr) {
                        g_drive_container_countdown = 20000;
                    }
                    if (std::getenv("PSPRECOMP_TOW2_HOLD_USER_MAIN") != nullptr) {
                        for (auto &[thread_uid, thread] : g_scheduler.threads) {
                            if (thread.name != "user_main") continue;
                            thread.state = ThreadState::Delayed;
                            thread.delay_until_us =
                                std::numeric_limits<std::uint64_t>::max();
                            thread.delay_sequence = g_scheduler.next_sequence++;
                            g_scheduler.ready.erase(
                                std::remove_if(
                                    g_scheduler.ready.begin(),
                                    g_scheduler.ready.end(),
                                    [thread_uid = thread_uid](const ReadyEntry &entry) {
                                        return entry.uid == thread_uid;
                                    }),
                                g_scheduler.ready.end());
                            std::cerr << "[tow2-sched] held user_main uid="
                                      << thread_uid << " until mount completes\n";
                        }
                    }
                } else {
                    std::cerr << "[tow2-title] mount thread create failed="
                              << psprecomp::hex32(mount_thread_ctx.gpr[2])
                              << "\n";
                }
            }
            if (std::getenv("PSPRECOMP_TOW2_VFS_FIND") != nullptr) {
                // Probe the engine VFS mount table after the title mount:
                // manager = 0x08AC5338(), then 0x08A59378(manager, path).
                psprecomp::AllegrexContext mgr_ctx = ctx;
                mgr_ctx.set_gpr(29, ctx.gpr[29] - 0x1000u);
                const bool mgr_ok = run_isolated_aot(
                    runtime, mgr_ctx, 0x08AC5338u, kIsolatedReturnSentinel,
                    200000, "manager");
                const std::uint32_t manager = mgr_ctx.gpr[2];
                std::cerr << "[tow2-vfs] manager ok=" << (mgr_ok ? 1 : 0)
                          << " value=" << psprecomp::hex32(manager) << "\n";
                psprecomp::AllegrexContext find_ctx = ctx;
                find_ctx.set_gpr(4, manager);
                find_ctx.set_gpr(5, 0x08C239A4u); // "TitleArchive/water_02.ppt"
                find_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
                const bool find_ok = run_isolated_aot(
                    runtime, find_ctx, 0x08A59378u, kIsolatedReturnSentinel,
                    200000, "find");
                std::cerr << "[tow2-vfs] find ok=" << (find_ok ? 1 : 0)
                          << " ret=" << psprecomp::hex32(find_ctx.gpr[2])
                          << "\n";
            }
            if (std::getenv("PSPRECOMP_TOW2_EZBIND_PROBE") != nullptr) {
                // Drive the engine's own synchronous open wrapper
                // (0x08A7384C) with the title archive path. Opening the file
                // through guest code proves the path is reachable; the host
                // then parses the container natively in inspect_ezbind_archive.
                constexpr char kTitleArchive[] =
                    "disc0:/PSP_GAME/USRDIR/title/title.arc";
                const std::uint32_t text = ctx.gpr[29] - 0x80u;
                bool writable = runtime.memory().contains(text, sizeof(kTitleArchive));
                for (std::size_t i = 0; writable && i < sizeof(kTitleArchive); ++i) {
                    runtime.memory().store8(text + static_cast<std::uint32_t>(i),
                                            static_cast<std::uint8_t>(kTitleArchive[i]));
                }
                psprecomp::AllegrexContext open_ctx = ctx;
                open_ctx.set_gpr(4, text);
                open_ctx.set_gpr(5, 1u);
                open_ctx.set_gpr(6, 0u);
                open_ctx.set_gpr(29, ctx.gpr[29] - 0x2000u);
                const bool open_ok = run_isolated_aot(
                    runtime, open_ctx, 0x08A7384Cu, kIsolatedReturnSentinel,
                    200000, "ezbind-open");
                std::cerr << "[tow2-title] title.arc guest open ok="
                          << (open_ok ? 1 : 0)
                          << " fd=" << psprecomp::hex32(open_ctx.gpr[2]) << "\n";
            }

            if (std::getenv("PSPRECOMP_TOW2_TITLE_MOUNT_THREAD") == nullptr) {
            psprecomp::AllegrexContext creator_ctx{};
            creator_ctx.gpr[4] = 0u;
            creator_ctx.gpr[5] = kTitleCreatorThread;
            creator_ctx.gpr[6] = 17u;
            creator_ctx.gpr[7] = 0x4000u;
            creator_ctx.gpr[8] = 0u;
            create_thread(runtime, creator_ctx);
            const std::int32_t creator_uid =
                static_cast<std::int32_t>(creator_ctx.gpr[2]);
            if (creator_uid > 0) {
                psprecomp::AllegrexContext start_ctx{};
                start_ctx.gpr[4] = static_cast<std::uint32_t>(creator_uid);
                start_ctx.gpr[5] = 0u;
                start_ctx.gpr[6] = 0u;
                start_thread(runtime, start_ctx);
                std::cerr << "[tow2-title] creator uid=" << creator_uid
                          << " object=" << psprecomp::hex32(title_object) << "\n";
            } else {
                std::cerr << "[tow2-title] creator create failed="
                          << psprecomp::hex32(creator_ctx.gpr[2]) << "\n";
            }

            psprecomp::AllegrexContext state_ctx{};
            state_ctx.gpr[4] = 0u;
            state_ctx.gpr[5] = kTitleStateThread;
            state_ctx.gpr[6] = 17u;
            state_ctx.gpr[7] = 0x4000u;
            state_ctx.gpr[8] = 0u;
            create_thread(runtime, state_ctx);
            const std::int32_t state_uid =
                static_cast<std::int32_t>(state_ctx.gpr[2]);
            if (state_uid > 0) {
                psprecomp::AllegrexContext start_ctx{};
                start_ctx.gpr[4] = static_cast<std::uint32_t>(state_uid);
                start_ctx.gpr[5] = 0u;
                start_ctx.gpr[6] = 0u;
                start_thread(runtime, start_ctx);
                std::cerr << "[tow2-title] state uid=" << state_uid << "\n";
            } else {
                std::cerr << "[tow2-title] state create failed="
                          << psprecomp::hex32(state_ctx.gpr[2]) << "\n";
            }

            psprecomp::AllegrexContext title_ctx{};
            title_ctx.gpr[4] = 0u;
            title_ctx.gpr[5] = kTitleThreadCreator;
            title_ctx.gpr[6] = 17u;
            title_ctx.gpr[7] = 0x4000u;
            title_ctx.gpr[8] = 0u;
            create_thread(runtime, title_ctx);
            const std::int32_t title_uid =
                static_cast<std::int32_t>(title_ctx.gpr[2]);
            if (title_uid > 0) {
                psprecomp::AllegrexContext start_ctx{};
                start_ctx.gpr[4] = static_cast<std::uint32_t>(title_uid);
                start_ctx.gpr[5] = 0u;
                start_ctx.gpr[6] = 0u;
                start_thread(runtime, start_ctx);
                std::cerr << "[tow2-title] title uid=" << title_uid << "\n";
            } else {
                std::cerr << "[tow2-title] title create failed="
                          << psprecomp::hex32(title_ctx.gpr[2]) << "\n";
            }

            psprecomp::AllegrexContext state2_ctx{};
            state2_ctx.gpr[4] = 0u;
            state2_ctx.gpr[5] = kTitleState2Thread;
            state2_ctx.gpr[6] = 17u;
            state2_ctx.gpr[7] = 0x8000u;
            state2_ctx.gpr[8] = 0u;
            create_thread(runtime, state2_ctx);
            const std::int32_t state2_uid =
                static_cast<std::int32_t>(state2_ctx.gpr[2]);
            if (state2_uid > 0) {
                psprecomp::AllegrexContext start_ctx{};
                start_ctx.gpr[4] = static_cast<std::uint32_t>(state2_uid);
                start_ctx.gpr[5] = 0u;
                start_ctx.gpr[6] = 0u;
                start_thread(runtime, start_ctx);
                std::cerr << "[tow2-title] state2 uid=" << state2_uid << "\n";
            } else {
                std::cerr << "[tow2-title] state2 create failed="
                          << psprecomp::hex32(state2_ctx.gpr[2]) << "\n";
            }
            }
        }
    }

    // The target must not be scheduled again, even if the caller skipped
    // WaitThreadEnd (the media EOF path does exactly that).
    g_scheduler.ready.erase(
        std::remove_if(g_scheduler.ready.begin(), g_scheduler.ready.end(),
                       [uid](const ReadyEntry &entry) { return entry.uid == uid; }),
        g_scheduler.ready.end());

    // Serve anyone already waiting for the target's exit before dropping it.
    if (const auto waiters = g_scheduler.end_waiters.find(uid);
        waiters != g_scheduler.end_waiters.end()) {
        for (ThreadWaiter &waiter : waiters->second) {
            waiter.context.set_gpr(2, target->second.exit_status);
            if (waiter.status_pointer != 0u &&
                runtime.memory().contains(waiter.status_pointer, 4u)) {
                runtime.memory().store32(waiter.status_pointer,
                                         target->second.exit_status);
            }
            enqueue_thread(waiter.uid, waiter.context);
        }
        g_scheduler.end_waiters.erase(waiters);
    }

    g_scheduler.threads.erase(target);
    ctx.set_gpr(2, 0u);
}

void create_event_flag(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t name_pointer = ctx.gpr[4];
    const std::uint32_t initial = ctx.gpr[6];
    std::string name = "event";
    if (name_pointer != 0u && runtime.memory().contains(name_pointer, 1u)) {
        name = runtime.memory().read_c_string(name_pointer, 128u);
    }
    const std::int32_t uid = g_next_event_flag_uid++;
    EventFlagRecord record{};
    record.name = std::move(name);
    record.pattern = initial;
    g_event_flags.emplace(uid, std::move(record));
    if (thread_diag()) {
        std::cerr << "[tow2] create event flag uid=" << uid << " name=\""
                  << g_event_flags[uid].name << "\" pattern="
                  << psprecomp::hex32(initial) << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

bool event_flag_satisfied(std::uint32_t pattern, const EventFlagWaiter &waiter) {
    const bool and_mode = (waiter.mode & 1u) != 0u;
    return and_mode ? ((pattern & waiter.bits) == waiter.bits)
                    : ((pattern & waiter.bits) != 0u);
}

void wake_event_flag_waiters(psprecomp::Runtime &runtime, EventFlagRecord &flag) {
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
        enqueue_thread(waiter->uid, context);
        waiter = flag.waiters.erase(waiter);
    }
}

bool signal_named_event_flag(psprecomp::Runtime &runtime, const std::string &name,
                             std::uint32_t bits) {
    for (auto &[uid, flag] : g_event_flags) {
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

bool reset_named_event_flag(psprecomp::Runtime &runtime, const std::string &name,
                            std::uint32_t pattern) {
    for (auto &[uid, flag] : g_event_flags) {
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

void evf_log(const char *op, std::uint32_t uid, const EventFlagRecord &flag,
             std::uint32_t bits, std::uint32_t mode) {
    if (!sound_diag()) return;
    // Sets/clears are noisy; focus on the waits/polls.
    if (op[0] != 'w' && op[0] != 'p') return;
    const bool interesting =
        flag.name == "control_waitFlag" || flag.name == "cSoundEffect" ||
        flag.name == "cSoundMusic" || flag.name == "cSoundVoice" ||
        flag.name == "cOnMediaStream";
    if (!interesting) return;
    if (!g_mpeg_video_eof && flag.name != "control_waitFlag") return;
    static std::unordered_map<std::string, std::uint32_t> counts;
    auto &count = counts[flag.name];
    if (count >= 20u) return;
    ++count;
    std::cerr << "[tow2-sound] " << op << " uid=" << uid
              << " name=\"" << flag.name << "\" bits=" << psprecomp::hex32(bits)
              << " mode=" << psprecomp::hex32(mode)
              << " pattern=" << psprecomp::hex32(flag.pattern) << "\n";
}

void set_event_flag(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto flag = g_event_flags.find(uid);
    if (flag == g_event_flags.end()) {
        ctx.set_gpr(2, 0x8002019Au);
        return;
    }
    flag->second.pattern |= ctx.gpr[5];
    evf_log("set", static_cast<std::uint32_t>(uid), flag->second, ctx.gpr[5], 0u);
    if (sound_diag() && flag->second.name == "cOnMediaStream") {
        static std::uint32_t logs = 0u;
        if (logs++ < 200u) {
            const auto current = g_scheduler.threads.find(g_scheduler.current_uid);
            std::cerr << "[tow2-sound] cOnMediaStream set bits="
                      << psprecomp::hex32(ctx.gpr[5])
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " uid=" << g_scheduler.current_uid << " thread=\""
                      << (current != g_scheduler.threads.end() ? current->second.name : "?")
                      << "\" pattern=" << psprecomp::hex32(flag->second.pattern) << "\n";
        }
    }
    wake_event_flag_waiters(runtime, flag->second);
    ctx.set_gpr(2, 0u);
}

void clear_event_flag(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto flag = g_event_flags.find(uid);
    if (flag == g_event_flags.end()) {
        ctx.set_gpr(2, 0x8002019Au);
        return;
    }
    flag->second.pattern &= ~ctx.gpr[5];
    evf_log("clear", static_cast<std::uint32_t>(uid), flag->second, ctx.gpr[5], 0u);
    ctx.set_gpr(2, 0u);
}

void wait_event_flag(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto flag = g_event_flags.find(uid);
    if (flag == g_event_flags.end()) {
        ctx.set_gpr(2, 0x8002019Au);
        return;
    }
    EventFlagWaiter waiter{};
    waiter.uid = g_scheduler.current_uid;
    waiter.bits = ctx.gpr[5];
    waiter.mode = ctx.gpr[6];
    waiter.output_pointer = ctx.gpr[7];
    evf_log("wait", static_cast<std::uint32_t>(uid), flag->second, ctx.gpr[5], ctx.gpr[6]);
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

    auto current = g_scheduler.threads.find(g_scheduler.current_uid);
    if (current == g_scheduler.threads.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    current->second.state = ThreadState::Waiting;
    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    current->second.context = suspended;
    waiter.context = suspended;
    flag->second.waiters.push_back(waiter);
    if (!activate_next_thread(ctx, "wait-event-flag")) {
        runtime.stop("PSP scheduler deadlock waiting for event flag " +
                     std::to_string(uid));
    }
}

void poll_event_flag(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t bits = ctx.gpr[5];
    const std::uint32_t mode = ctx.gpr[6];
    const std::uint32_t out_pointer = ctx.gpr[7];
    const auto flag = g_event_flags.find(uid);
    if (flag == g_event_flags.end()) {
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
    evf_log("poll", static_cast<std::uint32_t>(uid), flag->second, bits, mode);
    if (sound_diag() && flag->second.name == "cOnMediaStream") {
        static bool first_object = true;
        static bool eof_object = false;
        const std::uint32_t object = ctx.gpr[18];
        if ((first_object || (g_mpeg_video_eof && !eof_object)) &&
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
            if (g_mpeg_video_eof) eof_object = true;
        }
    }
    if (sound_diag() && g_mpeg_video_eof && flag->second.name == "cOnMediaStream") {
        static std::uint32_t logs = 0u;
        if (logs++ < 100u) {
            const auto current = g_scheduler.threads.find(g_scheduler.current_uid);
            std::cerr << "[tow2-sound] cOnMediaStream poll bits="
                      << psprecomp::hex32(bits) << " mode=" << psprecomp::hex32(mode)
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " uid=" << g_scheduler.current_uid << " thread=\""
                      << (current != g_scheduler.threads.end() ? current->second.name : "?")
                      << "\" pattern=" << psprecomp::hex32(flag->second.pattern) << "\n";
        }
    }
    // Diagnostic: some media consumers clear the event bits on the first poll
    // and then keep polling. Re-publish the event while probing the title gate.
    if (std::getenv("PSPRECOMP_TOW2_FORCE_MEDIA_EVENTS") != nullptr &&
        g_mpeg_video_eof && flag->second.name == "cOnMediaStream" && bits == 0x0Fu) {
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

void refer_event_flag_status(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t status_pointer = ctx.gpr[5];
    const auto flag = g_event_flags.find(uid);
    if (flag == g_event_flags.end() ||
        status_pointer == 0u ||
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

void delete_event_flag(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto flag = g_event_flags.find(uid);
    if (flag == g_event_flags.end()) {
        ctx.set_gpr(2, 0x8002019Au);
        return;
    }
    for (EventFlagWaiter &waiter : flag->second.waiters) {
        psprecomp::AllegrexContext context = waiter.context;
        context.set_gpr(2, 0x800201A7u);
        enqueue_thread(waiter.uid, context);
    }
    g_event_flags.erase(flag);
    ctx.set_gpr(2, 0u);
}

void sleep_thread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    auto current = g_scheduler.threads.find(g_scheduler.current_uid);
    if (current == g_scheduler.threads.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    static std::uint64_t sleeps = 0u;
    ++sleeps;
    if (std::getenv("PSPRECOMP_TOW2_SCHED_DIAG") != nullptr &&
        g_scheduler.current_uid == 1 && sleeps < 400u) {
        std::cerr << "[tow2-sched] sleep uid=" << g_scheduler.current_uid
                  << " name=\"" << current->second.name << "\""
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " total=" << sleeps << "\n";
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

void wakeup_thread(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    if (uid == 0) uid = g_scheduler.current_uid;
    const auto thread = g_scheduler.threads.find(uid);
    if (thread == g_scheduler.threads.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    if (thread->second.state != ThreadState::Sleeping) {
        ctx.set_gpr(2, 0x800201A2u);
        return;
    }
    static std::uint64_t wakeups = 0u;
    ++wakeups;
    if (std::getenv("PSPRECOMP_TOW2_SCHED_DIAG") != nullptr &&
        wakeups < 400u) {
        std::cerr << "[tow2-sched] wakeup uid=" << uid
                  << " name=\"" << thread->second.name << "\""
                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " stub=" << psprecomp::hex32(psprecomp::runtime_dispatch_pc())
                  << " total=" << wakeups << "\n";
    }
    psprecomp::AllegrexContext context = thread->second.context;
    context.set_gpr(2, 0u);
    enqueue_thread(uid, context);
    ctx.set_gpr(2, 0u);
}

// ---------------------------------------------------------------------------
// IoFileMgrForUser
// ---------------------------------------------------------------------------

bool is_device_root(const std::string &psp_path) {
    const auto colon = psp_path.find(':');
    if (colon == std::string::npos) return false;
    std::string rest = psp_path.substr(colon + 1u);
    while (!rest.empty() && (rest.front() == '/' || rest.front() == '\\')) {
        rest.erase(rest.begin());
    }
    return rest.empty();
}

const tow2::EzbindArchive *find_ezbind_archive(const std::string &psp_path) {
    const auto it = g_ezbind_archives.find(psp_path);
    return it == g_ezbind_archives.end() ? nullptr : &it->second;
}

void inspect_ezbind_archive(const std::filesystem::path &host_path,
                            const std::string &psp_path) {
    if (host_path.extension() != ".arc") return;
    if (g_ezbind_archives.contains(psp_path)) return;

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
    g_ezbind_archives.emplace(psp_path, std::move(archive));
}

std::filesystem::path umd_image_path(psprecomp::Runtime &runtime) {    if (const char *configured = std::getenv("PSPRECOMP_TOW2_ISO");
        configured != nullptr && *configured != '\0') {
        return std::filesystem::path(configured);
    }
    return runtime.game_root().parent_path() / "tow2.iso";
}

std::int32_t open_host_file(psprecomp::Runtime &runtime, const std::string &psp_path,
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
        const std::int32_t fd = g_next_fd++;
        g_files.emplace(fd, std::move(handle));
        if (file_diag()) {
            std::cerr << "[tow2][io] open device fd=" << fd
                      << " image=\"" << image.string() << "\" size="
                      << g_files[fd].size << "\n";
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
        g_pmf_host_path = host_path.string();
        g_pmf_packet_count =
            static_cast<std::uint32_t>(handle.size / 2048u);
    }

    const std::int32_t fd = g_next_fd++;
    g_files.emplace(fd, std::move(handle));
    if (file_diag()) {
        std::cerr << "[tow2][io] open fd=" << fd << " size=" << g_files[fd].size
                  << " \"" << psp_path << "\"\n";
    }
    inspect_ezbind_archive(host_path, psp_path);
    return fd;
}

void io_open(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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
                  << " uid=" << g_scheduler.current_uid
                  << " path=\"" << path << "\"\n";
    }
}

void io_open_async(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    io_open(runtime, ctx);
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[2]);
    if (fd >= 0) {
        const auto handle = g_files.find(fd);
        if (handle != g_files.end()) handle->second.async_result = 0;
    }
}

void io_close(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, g_files.erase(fd) == 1u ? 0u : 0x80010009u);
}

std::int32_t read_host_file(psprecomp::Runtime &runtime, std::int32_t fd,
                            std::uint32_t buffer, std::uint32_t size,
                            std::uint32_t caller_ra = 0u) {
    const auto handle = g_files.find(fd);
    if (handle == g_files.end()) return 0x80010009; // EBADF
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
                  << "\" t_us=" << g_scheduler.now_us
                  << " ra=" << psprecomp::hex32(caller_ra)
                  << " uid=" << g_scheduler.current_uid << "\n";
        if (got >= 2000000u) g_charmake_archive_loaded = true;
        g_title_arc_buffer = buffer;
        g_title_arc_bytes = static_cast<std::uint32_t>(got);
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
    if (file_diag() && g_read_diag_count < 24u) {        ++g_read_diag_count;
        const auto current = g_scheduler.threads.find(g_scheduler.current_uid);
        std::cerr << "[tow2][io] read fd=" << fd << " request=" << size
                  << (device ? " sectors" : " bytes")
                  << " bytes=" << got << " pos=" << handle->second.position
                  << " buf=" << psprecomp::hex32(buffer)
                  << " ra=" << psprecomp::hex32(caller_ra)
                  << " uid=" << g_scheduler.current_uid
                  << " name=\"" << (current != g_scheduler.threads.end() ? current->second.name : "?")
                  << "\" path=\"" << handle->second.psp_path << "\"\n";
    }
    if (device)
        return static_cast<std::int32_t>(got / kSectorSize);
    return static_cast<std::int32_t>(got);
}

void io_read(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, static_cast<std::uint32_t>(read_host_file(
        runtime, static_cast<std::int32_t>(ctx.gpr[4]), ctx.gpr[5], ctx.gpr[6],
        ctx.gpr[31])));
}

void io_read_async(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t result = read_host_file(runtime, fd, ctx.gpr[5], ctx.gpr[6],
                                               ctx.gpr[31]);
    const auto handle = g_files.find(fd);
    if (handle != g_files.end()) handle->second.async_result = result;
    ctx.set_gpr(2, 0u);
}

void io_wait_async_cb(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t result_pointer = ctx.gpr[5];
    const auto handle = g_files.find(fd);
    const std::int64_t result = handle != g_files.end() ? handle->second.async_result : 0;
    if (result_pointer != 0u && runtime.memory().contains(result_pointer, 8u)) {
        runtime.memory().store32(result_pointer,
                                 static_cast<std::uint32_t>(result));
        runtime.memory().store32(result_pointer + 4u,
                                 static_cast<std::uint32_t>(
                                     static_cast<std::uint64_t>(result) >> 32u));
    }
    ctx.set_gpr(2, 0u);
}

void io_lseek(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    // MIPS o32 aligns a 64-bit argument to an even register pair: the fd is
    // a0, the aligned SceOff occupies a2/a3, and whence is a4 (t0).
    const std::int64_t offset = static_cast<std::int64_t>(
        static_cast<std::uint64_t>(ctx.gpr[6]) |
        (static_cast<std::uint64_t>(ctx.gpr[7]) << 32u));
    const std::int32_t whence = static_cast<std::int32_t>(ctx.gpr[8]);
    const auto handle = g_files.find(fd);
    if (handle == g_files.end()) {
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
    if (file_diag() && g_lseek_diag_count < 24u) {
        ++g_lseek_diag_count;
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

void io_getstat(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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

void io_dopen(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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
    const std::int32_t uid = g_next_dir_fd++;
    g_dirs.emplace(uid, std::move(handle));
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void io_dread(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t entry_pointer = ctx.gpr[5];
    const auto handle = g_dirs.find(uid);
    if (handle == g_dirs.end() || handle->second.next >= handle->second.entries.size()) {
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

void io_dclose(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, g_dirs.erase(uid) == 1u ? 0u : 0x80010009u);
}

void io_devctl(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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

void io_ioctl(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t out_pointer = ctx.gpr[8];
    const std::uint32_t out_size = ctx.gpr[9];
    if (out_pointer != 0u && out_size != 0u &&
        runtime.memory().contains(out_pointer, out_size)) {
        runtime.memory().zero(out_pointer, out_size);
    }
    ctx.set_gpr(2, 0u);
}

void io_write(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t fd = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto handle = g_files.find(fd);
    if (handle == g_files.end()) {
        ctx.set_gpr(2, 0x80010009u);
        return;
    }
    ctx.set_gpr(2, handle->second.writable ? ctx.gpr[6] : 0x80010001u);
}

void io_rename(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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

// ---------------------------------------------------------------------------
// ModuleMgrForUser
// ---------------------------------------------------------------------------

void load_module(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_pointer = ctx.gpr[4];
    std::string path;
    if (path_pointer != 0u && runtime.memory().contains(path_pointer, 1u)) {
        path = runtime.memory().read_c_string(path_pointer, 1024u);
    }
    const std::int32_t uid = g_next_module_uid++;
    g_loaded_modules.emplace(uid, LoadedModule{path});
    if (module_diag()) {
        std::cerr << "[tow2][module] load uid=" << uid << " path=\"" << path
                  << "\" flags=" << psprecomp::hex32(ctx.gpr[5]) << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void start_module(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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

void stop_module(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t status_pointer = ctx.gpr[7];
    if (status_pointer != 0u && runtime.memory().contains(status_pointer, 4u)) {
        runtime.memory().store32(status_pointer, 0u);
    }
    ctx.set_gpr(2, 0u);
}

void unload_module(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, g_loaded_modules.erase(uid) == 1u ? 0u : 0x80020130u);
}

void stop_unload_self_module_with_status(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, 0u);
}

// Load and register the plain-ELF libfile.prx secondary module.
void load_libfile_module(psprecomp::Runtime &runtime, const std::filesystem::path &path) {
    if (g_libfile_loaded) return;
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
    g_libfile_gp = module->gp;
    g_libfile_stack_top = kLibfileStackTop;
    runtime.memory().zero(kLibfileStackTop - kLibfileStackSize, kLibfileStackSize);
    psprecomp::libfile_register_generated_functions(runtime);
    g_libfile_loaded = true;
    std::cerr << "[tow2][module] libfile loaded base=" << psprecomp::hex32(kLibfileBase)
              << " gp=" << psprecomp::hex32(g_libfile_gp) << "\n";
}

// ---------------------------------------------------------------------------
// MPEG/Atrac host decoding
// ---------------------------------------------------------------------------

std::uint32_t byte_swap32(std::uint32_t value) {
    return ((value & 0x000000FFu) << 24u) |
           ((value & 0x0000FF00u) << 8u) |
           ((value & 0x00FF0000u) >> 8u) |
           ((value & 0xFF000000u) >> 24u);
}

MpegState *mpeg_state_for(psprecomp::Runtime &runtime, std::uint32_t address) {
    if (address == 0u || !runtime.memory().contains(address, 4u)) return nullptr;
    const std::uint32_t handle = runtime.memory().load32(address);
    if (auto found = g_mpeg_states.find(handle); found != g_mpeg_states.end())
        return &found->second;
    if (auto found = g_mpeg_states.find(address); found != g_mpeg_states.end())
        return &found->second;
    return nullptr;
}

// Mark one guest ringbuffer packet as consumed. The title throttles its movie
// loop on sceMpegRingbufferAvailableSize, so keeping the used count at capacity
// stalls the post-movie transition forever.
void consume_mpeg_packet(psprecomp::Runtime &runtime, std::uint32_t mpeg) {
    MpegState *state = mpeg_state_for(runtime, mpeg);
    if (state == nullptr || state->ringbuffer == 0u ||
        !runtime.memory().contains(state->ringbuffer, 48u)) {
        return;
    }
    const std::uint32_t used = runtime.memory().load32(state->ringbuffer + 12u);
    if (used > 0u) runtime.memory().store32(state->ringbuffer + 12u, used - 1u);
    const std::uint32_t read = runtime.memory().load32(state->ringbuffer + 4u);
    runtime.memory().store32(state->ringbuffer + 4u, read + 1u);
}

bool ensure_atrac_player(psprecomp::Runtime &runtime, std::string &error) {
    if (g_atrac_player && g_atrac_player->is_open()) return true;
    std::string path = g_pmf_host_path;
    if (path.empty()) {
        path = (runtime.game_root() / "PSP_GAME" / "USRDIR" / "title" / "title.pmf").string();
    }
    std::error_code filesystem_error;
    if (!std::filesystem::is_regular_file(path, filesystem_error)) {
        error = "Atrac source not found: " + path;
        return false;
    }
    auto player = std::make_unique<tow2::AtracPlayer>();
    if (!player->open(path, error)) return false;
    g_atrac_player = std::move(player);
    if (mpeg_diag())
        std::cerr << "[tow2-mpeg] opened Atrac stream, frames="
                  << g_atrac_player->decoded_frames() << "\n";
    return true;
}

bool ensure_mpeg_player(psprecomp::Runtime &runtime, std::string &error) {
    if (g_mpeg_player && g_mpeg_player->is_open()) return true;
    std::string path = g_pmf_host_path;
    if (path.empty()) {
        path = (runtime.game_root() / "PSP_GAME" / "USRDIR" / "title" / "title.pmf").string();
    }
    std::error_code filesystem_error;
    if (!std::filesystem::is_regular_file(path, filesystem_error)) {
        error = "PMF source not found: " + path;
        return false;
    }
    auto player = std::make_unique<tow2::MpegPlayer>();
    if (!player->open(path, error)) return false;
    g_mpeg_player = std::move(player);
    if (mpeg_diag()) std::cerr << "[tow2-mpeg] opened host stream \"" << path << "\"\n";
    return true;
}

bool write_mpeg_frame(psprecomp::Runtime &runtime, std::uint32_t destination,
                      std::uint32_t frame_width, std::uint32_t pixel_mode,
                      const std::vector<std::uint8_t> &rgba, int width, int height) {
    if (destination == 0u || width <= 0 || height <= 0 ||
        frame_width == 0u || frame_width > 2048u) return false;
    const std::uint32_t copy_width = std::min<std::uint32_t>(
        static_cast<std::uint32_t>(width), frame_width);
    const std::uint32_t bytes_per_pixel = pixel_mode == 3u ? 4u : 2u;
    const std::uint64_t required = static_cast<std::uint64_t>(frame_width) *
                                   static_cast<std::uint64_t>(height) * bytes_per_pixel;
    if (required > 0x10000000u ||
        !runtime.memory().contains(destination, static_cast<std::size_t>(required))) {
        return false;
    }
    for (int y = 0; y < height; ++y) {
        const std::uint8_t *source = rgba.data() +
            static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4u;
        const std::uint32_t row = destination + static_cast<std::uint32_t>(y) *
            frame_width * bytes_per_pixel;
        for (std::uint32_t x = 0; x < copy_width; ++x) {
            const std::uint8_t r = source[x * 4u + 0u];
            const std::uint8_t g = source[x * 4u + 1u];
            const std::uint8_t b = source[x * 4u + 2u];
            if (pixel_mode == 3u) {
                runtime.memory().store32(row + x * 4u,
                    static_cast<std::uint32_t>(r) |
                    (static_cast<std::uint32_t>(g) << 8u) |
                    (static_cast<std::uint32_t>(b) << 16u));
            } else if (pixel_mode == 0u) {
                runtime.memory().store16(row + x * 2u,
                    static_cast<std::uint16_t>(((r >> 3u) << 11u) |
                                               ((g >> 2u) << 5u) |
                                               (b >> 3u)));
            } else if (pixel_mode == 1u) {
                runtime.memory().store16(row + x * 2u,
                    static_cast<std::uint16_t>(((b >> 3u) << 11u) |
                                               ((g >> 3u) << 6u) |
                                               ((r >> 3u) << 1u) | 1u));
            } else if (pixel_mode == 2u) {
                runtime.memory().store16(row + x * 2u,
                    static_cast<std::uint16_t>(((b >> 4u) << 12u) |
                                               ((g >> 4u) << 8u) |
                                               ((r >> 4u) << 4u)));
            } else {
                return false;
            }
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// sceLibFont (minimal boot contract)
// ---------------------------------------------------------------------------

constexpr std::uint32_t kFontLibHandle = 0x08801000u;
constexpr std::uint32_t kFontHandle = 0x08801100u;
constexpr std::uint32_t kFontGlyphScratch = 0x08800000u;

int g_font_pixel_height = 16;

// HostGlyph / rasterize_host_glyph live in tow2_hostfont.hpp: GDI on Windows,
// FreeType with the console shared font on Switch.

float font_load_float(psprecomp::GuestMemory &memory, std::uint32_t address) {
    const std::uint32_t bits = memory.load32(address);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

void font_store_float(psprecomp::GuestMemory &memory, std::uint32_t address,
                      float value) {
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &value, sizeof(bits));
    memory.store32(address, bits);
}

void font_new_lib(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t error_pointer = ctx.gpr[5];
    if (error_pointer != 0u && runtime.memory().contains(error_pointer, 4u)) {
        runtime.memory().store32(error_pointer, 0u);
    }
    ctx.set_gpr(2, kFontLibHandle);
}

void font_open(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t error_pointer = ctx.gpr[7];
    if (error_pointer != 0u && runtime.memory().contains(error_pointer, 4u)) {
        runtime.memory().store32(error_pointer, 0u);
    }
    ctx.set_gpr(2, kFontHandle);
}

void font_find_optimum(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t style_pointer = ctx.gpr[5];
    if (style_pointer != 0u && runtime.memory().contains(style_pointer, 8u)) {
        const float style_height =
            font_load_float(runtime.memory(), style_pointer + 4u);
        if (style_height > 0.0f) {
            g_font_pixel_height = std::clamp(
                static_cast<int>(std::lround(style_height)), 6, 48);
        }
    }
    const std::uint32_t error_pointer = ctx.gpr[6];
    if (error_pointer != 0u && runtime.memory().contains(error_pointer, 4u)) {
        runtime.memory().store32(error_pointer, 0u);
    }
    ctx.set_gpr(2, 0u); // font index 0
}

void font_get_info(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t info_pointer = ctx.gpr[5];
    if (info_pointer == 0u || !runtime.memory().contains(info_pointer, 264u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    const int pixel = std::clamp(g_font_pixel_height, 6, 48);
    runtime.memory().zero(info_pointer, 264u);
    runtime.memory().store32(info_pointer + 0u, static_cast<std::uint32_t>(pixel));
    runtime.memory().store32(info_pointer + 4u, static_cast<std::uint32_t>(pixel));
    runtime.memory().store32(info_pointer + 8u, static_cast<std::uint32_t>(pixel));
    runtime.memory().store32(info_pointer + 12u, 0u);
    runtime.memory().store32(info_pointer + 16u,
                             static_cast<std::uint32_t>(pixel) << 24u);
    runtime.memory().store32(info_pointer + 20u, 0u);
    runtime.memory().store32(info_pointer + 24u, 0u);
    runtime.memory().store32(info_pointer + 28u,
                             static_cast<std::uint32_t>(pixel) << 24u);
    font_store_float(runtime.memory(), info_pointer + 40u,
                     static_cast<float>(pixel));
    font_store_float(runtime.memory(), info_pointer + 44u,
                     static_cast<float>(pixel));
    font_store_float(runtime.memory(), info_pointer + 48u,
                     static_cast<float>(pixel));
    font_store_float(runtime.memory(), info_pointer + 52u, 0.0f);
    font_store_float(runtime.memory(), info_pointer + 56u,
                     static_cast<float>(pixel) * 0.5f);
    font_store_float(runtime.memory(), info_pointer + 60u, 0.0f);
    font_store_float(runtime.memory(), info_pointer + 64u, 0.0f);
    font_store_float(runtime.memory(), info_pointer + 68u,
                     static_cast<float>(pixel));
    font_store_float(runtime.memory(), info_pointer + 72u, 0.0f);
    font_store_float(runtime.memory(), info_pointer + 76u, 0.0f);
    runtime.memory().store16(info_pointer + 80u,
                             static_cast<std::uint16_t>(pixel));
    runtime.memory().store16(info_pointer + 82u,
                             static_cast<std::uint16_t>(pixel));
    runtime.memory().store32(info_pointer + 84u, 0x10000u);
    runtime.memory().store32(info_pointer + 88u, 0u);
    font_store_float(runtime.memory(), info_pointer + 92u,
                     static_cast<float>(pixel));
    font_store_float(runtime.memory(), info_pointer + 96u,
                     static_cast<float>(pixel));
    runtime.memory().store16(info_pointer + 112u, 0u);
    runtime.memory().store16(info_pointer + 114u, 1u);
    runtime.memory().store16(info_pointer + 118u, 2u);
    runtime.memory().store8(info_pointer + 260u, 8u);
    ctx.set_gpr(2, 0u);
}

void font_get_char_info(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t info_pointer = ctx.gpr[6];
    if (info_pointer == 0u || !runtime.memory().contains(info_pointer, 60u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    HostGlyph glyph;
    rasterize_host_glyph(ctx.gpr[5] & 0xFFFFu, g_font_pixel_height, glyph);
    runtime.memory().zero(info_pointer, 60u);
    const std::uint32_t width = static_cast<std::uint32_t>(
        glyph.width > 0 ? glyph.width : glyph.advance);
    const std::uint32_t height = static_cast<std::uint32_t>(glyph.height);
    runtime.memory().store32(info_pointer + 0u, width);
    runtime.memory().store32(info_pointer + 4u, height);
    runtime.memory().store32(info_pointer + 8u,
                             static_cast<std::uint32_t>(glyph.left));
    runtime.memory().store32(info_pointer + 12u,
                             static_cast<std::uint32_t>(glyph.top));
    runtime.memory().store32(info_pointer + 16u,
                             static_cast<std::uint32_t>(glyph.advance) << 6u);
    runtime.memory().store32(info_pointer + 20u,
                             static_cast<std::uint32_t>(g_font_pixel_height) << 6u);
    runtime.memory().store32(info_pointer + 24u,
                             static_cast<std::uint32_t>(glyph.top) << 6u);
    runtime.memory().store32(
        info_pointer + 28u,
        static_cast<std::uint32_t>(glyph.top - glyph.height) << 6u);
    runtime.memory().store32(info_pointer + 32u,
                             static_cast<std::uint32_t>(glyph.left) << 6u);
    runtime.memory().store32(info_pointer + 36u,
                             static_cast<std::uint32_t>(glyph.top) << 6u);
    runtime.memory().store32(info_pointer + 40u,
                             static_cast<std::uint32_t>(glyph.left) << 6u);
    runtime.memory().store32(info_pointer + 44u,
                             static_cast<std::uint32_t>(glyph.top) << 6u);
    runtime.memory().store32(info_pointer + 48u,
                             static_cast<std::uint32_t>(glyph.advance) << 6u);
    runtime.memory().store32(info_pointer + 52u, 0u);
    ctx.set_gpr(2, 0u);
}

void font_draw_glyph_to_image(psprecomp::GuestMemory &memory,
                              std::uint32_t image_pointer,
                              const HostGlyph &glyph) {
    if (glyph.width <= 0 || glyph.height <= 0) return;
    const std::uint32_t format = memory.load32(image_pointer + 0u);
    if (format != 0u && format != 2u) return;
    const std::int32_t x_fixed = static_cast<std::int32_t>(
        memory.load32(image_pointer + 4u));
    const std::int32_t y_fixed = static_cast<std::int32_t>(
        memory.load32(image_pointer + 8u));
    const int origin_x = x_fixed >> 6;
    const int origin_y = y_fixed >> 6;
    const int x_fraction = x_fixed & 0x3F;
    const std::uint32_t buffer_width = memory.load16(image_pointer + 12u);
    const std::uint32_t buffer_height = memory.load16(image_pointer + 14u);
    const std::uint32_t bytes_per_line = memory.load16(image_pointer + 16u);
    const std::uint32_t base = memory.load32(image_pointer + 20u);
    if (base == 0u || bytes_per_line == 0u) return;

    auto sample = [&](int x, int y) -> int {
        if (x < 0 || y < 0 || x >= glyph.width || y >= glyph.height) return 0;
        const std::uint8_t value =
            glyph.pixels[static_cast<std::size_t>(y * glyph.width + x)];
        return format == 0u ? (value >> 4) : value;
    };

    for (int y = 0; y < glyph.height; ++y) {
        for (int x = 0; x < glyph.width; ++x) {
            const int a = sample(x - 1, y);
            const int b = sample(x, y);
            const int blended = (a * x_fraction) / 64 +
                                (b * (64 - x_fraction) + 63) / 64;
            if (blended == 0) continue;
            const int dest_x = origin_x + x;
            const int dest_y = origin_y + y;
            if (dest_x < 0 || dest_y < 0 ||
                dest_x >= static_cast<int>(buffer_width) ||
                dest_y >= static_cast<int>(buffer_height))
                continue;
            if (format == 0u) {
                const std::uint32_t address =
                    base + static_cast<std::uint32_t>(dest_y) * bytes_per_line +
                    static_cast<std::uint32_t>(dest_x / 2);
                const int shift = ((dest_x & 1) != 0) ? 4 : 0;
                const std::uint8_t old_value = memory.load8(address);
                const int old_pixel = (old_value >> shift) & 0x0F;
                const int new_pixel = std::min(old_pixel + blended, 15);
                const std::uint8_t new_value = static_cast<std::uint8_t>(
                    (old_value & ~(0x0F << shift)) | (new_pixel << shift));
                memory.store8(address, new_value);
            } else {
                const std::uint32_t address =
                    base + static_cast<std::uint32_t>(dest_y) * bytes_per_line +
                    static_cast<std::uint32_t>(dest_x);
                const int old_pixel = memory.load8(address);
                const int new_pixel = std::min(old_pixel + blended, 255);
                memory.store8(address, static_cast<std::uint8_t>(new_pixel));
            }
        }
    }
}

void font_get_glyph(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t image_pointer = ctx.gpr[6];
    if (image_pointer == 0u || !runtime.memory().contains(image_pointer, 24u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    HostGlyph glyph;
    rasterize_host_glyph(ctx.gpr[5] & 0xFFFFu, g_font_pixel_height, glyph);
    if (std::getenv("PSPRECOMP_TOW2_LIBFONT_DIAG") != nullptr &&
        g_scheduler.now_us > 25000000u) {
        static std::uint32_t logged = 0u;
        if (logged++ < 64u) {
            std::size_t ink = 0u;
            for (const std::uint8_t pixel : glyph.pixels)
                ink += pixel != 0u ? 1u : 0u;
            std::cerr << "[tow2-font] glyph char="
                      << psprecomp::hex32(ctx.gpr[5])
                      << " ra=" << psprecomp::hex32(ctx.gpr[31])
                      << " obj=" << psprecomp::hex32(ctx.gpr[18])
                      << " str=" << psprecomp::hex32(ctx.gpr[19])
                      << " size=" << glyph.width << 'x' << glyph.height
                      << " ink=" << ink
                      << " fmt=" << runtime.memory().load32(image_pointer)
                      << " w=" << runtime.memory().load16(image_pointer + 12u)
                      << " h=" << runtime.memory().load16(image_pointer + 14u)
                      << " bpl=" << runtime.memory().load16(image_pointer + 16u)
                      << " data=" << psprecomp::hex32(
                             runtime.memory().load32(image_pointer + 20u))
                      << "\n";
        }
    }
    font_draw_glyph_to_image(runtime.memory(), image_pointer, glyph);
    ctx.set_gpr(2, 0u);
}

void font_get_char_image_rect(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t rect = ctx.gpr[6];
    if (rect == 0u || !runtime.memory().contains(rect, 4u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    HostGlyph glyph;
    rasterize_host_glyph(ctx.gpr[5] & 0xFFFFu, g_font_pixel_height, glyph);
    runtime.memory().store16(rect + 0u,
                             static_cast<std::uint16_t>(
                                 std::clamp(glyph.width, 0, 64)));
    runtime.memory().store16(rect + 2u,
                             static_cast<std::uint16_t>(
                                 std::clamp(glyph.height, 0, 64)));
    ctx.set_gpr(2, 0u);
}

void font_close(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, 0u);
}

void font_done(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, 0u);
}

void font_set_alt(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    ctx.set_gpr(2, 0u);
}

// ---------------------------------------------------------------------------
// sceUtility system parameters and the non-interactive savedata dialog
// ---------------------------------------------------------------------------

void get_system_param_int(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t id = ctx.gpr[4];
    const std::uint32_t destination = ctx.gpr[5];
    std::int32_t value = 0;
    switch (id) {
    case 1: value = 1; break; // language: English
    case 2: value = 0; break; // button preference
    case 3: value = 0; break;
    case 4: value = 0; break; // parental level
    case 5: value = 1; break; // 24h time
    case 6: value = 2; break; // DD/MM/YYYY
    case 7: value = 0; break; // timezone
    case 8: value = 0; break; // standard time
    case 9: value = 0; break; // adhoc channel
    case 10: value = 0; break; // WLAN power save
    default:
        ctx.set_gpr(2, 0x80110103u);
        return;
    }
    if (destination == 0u || !runtime.memory().contains(destination, 4u)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    runtime.memory().store32(destination, static_cast<std::uint32_t>(value));
    ctx.set_gpr(2, 0u);
}

void get_system_param_string(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t id = ctx.gpr[4];
    const std::uint32_t destination = ctx.gpr[5];
    const std::uint32_t size = ctx.gpr[6];
    if (id != 1u) {
        ctx.set_gpr(2, 0x80110103u);
        return;
    }
    if (destination == 0u || size < 2u || !runtime.memory().contains(destination, size)) {
        ctx.set_gpr(2, 0x80000108u);
        return;
    }
    const std::string nickname = "Player";
    std::vector<std::uint8_t> bytes(nickname.begin(), nickname.end());
    bytes.push_back(0u);
    if (bytes.size() > size) bytes.resize(size);
    runtime.memory().copy_in(destination, bytes);
    ctx.set_gpr(2, 0u);
}

void create_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t name_pointer = ctx.gpr[4];
    std::string name = "mbx";
    if (name_pointer != 0u && runtime.memory().contains(name_pointer, 1u)) {
        name = runtime.memory().read_c_string(name_pointer, 128u);
    }
    const std::int32_t uid = g_next_mbx_uid++;
    MbxRecord record{};
    record.name = std::move(name);
    g_mbxs.emplace(uid, std::move(record));
    if (thread_diag()) {
        std::cerr << "[tow2] create mbx uid=" << uid << " name=\""
                  << g_mbxs[uid].name << "\"\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void send_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t message = ctx.gpr[5];
    const auto mbx = g_mbxs.find(uid);
    if (mbx == g_mbxs.end()) {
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
        enqueue_thread(waiter.uid, context);
    } else {
        mbx->second.messages.push_back(message);
    }
    ctx.set_gpr(2, 0u);
}

void receive_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t output_pointer = ctx.gpr[5];
    const auto mbx = g_mbxs.find(uid);
    if (mbx == g_mbxs.end()) {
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

    auto current = g_scheduler.threads.find(g_scheduler.current_uid);
    if (current == g_scheduler.threads.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    current->second.state = ThreadState::Waiting;
    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    current->second.context = suspended;
    mbx->second.waiters.push_back(MbxWaiter{g_scheduler.current_uid, output_pointer,
                                            suspended});
    if (!activate_next_thread(ctx, "receive-mbx")) {
        runtime.stop("PSP scheduler deadlock waiting for mailbox " + std::to_string(uid));
    }
}

void poll_mbx(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::uint32_t output_pointer = ctx.gpr[5];
    const auto mbx = g_mbxs.find(uid);
    if (mbx == g_mbxs.end()) {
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

void delete_mbx(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto mbx = g_mbxs.find(uid);
    if (mbx == g_mbxs.end()) {
        ctx.set_gpr(2, 0x8002019Bu);
        return;
    }
    for (MbxWaiter &waiter : mbx->second.waiters) {
        psprecomp::AllegrexContext context = waiter.context;
        context.set_gpr(2, 0x800201A7u);
        enqueue_thread(waiter.uid, context);
    }
    g_mbxs.erase(mbx);
    ctx.set_gpr(2, 0u);
}

void create_mutex(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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
    const std::int32_t uid = g_next_mutex_uid++;
    MutexRecord record{};
    record.name = std::move(name);
    // The Alfasystem MemoryMutex is created with initCount=1 and then
    // locked/unlocked as if 1 were an available count rather than ownership.
    // Treating it as pre-owned deadlocks the module dispatcher. Keep this
    // profile default; PSPRECOMP_TOW2_OWNED_MUTEX=1 restores strict ownership.
    const bool unowned_on_create =
        std::getenv("PSPRECOMP_TOW2_OWNED_MUTEX") == nullptr;
    record.count = unowned_on_create ? 0 : initial;
    record.owner = (!unowned_on_create && initial > 0)
        ? g_scheduler.current_uid : -1;
    g_mutexes.emplace(uid, std::move(record));
    if (thread_diag()) {
        std::cerr << "[tow2] create mutex uid=" << uid << " name=\""
                  << g_mutexes[uid].name << "\" count=" << initial << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void lock_mutex(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    const auto mutex = g_mutexes.find(uid);
    if (mutex == g_mutexes.end() || count <= 0) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    if (mutex->second.owner == -1 || mutex->second.owner == g_scheduler.current_uid) {
        mutex->second.owner = g_scheduler.current_uid;
        mutex->second.count += count;
        ctx.set_gpr(2, 0u);
        return;
    }

    auto current = g_scheduler.threads.find(g_scheduler.current_uid);
    if (current == g_scheduler.threads.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    current->second.state = ThreadState::Waiting;
    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    current->second.context = suspended;
    mutex->second.waiters.push_back(
        MutexWaiter{g_scheduler.current_uid, count, suspended});
    if (!activate_next_thread(ctx, "lock-mutex")) {
        runtime.stop("PSP scheduler deadlock waiting for mutex " + std::to_string(uid));
    }
}

void unlock_mutex(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    const auto mutex = g_mutexes.find(uid);
    if (mutex == g_mutexes.end() || count <= 0 ||
        mutex->second.owner != g_scheduler.current_uid) {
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
            enqueue_thread(waiter.uid, context);
        }
    }
    ctx.set_gpr(2, 0u);
}

void delete_mutex(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto mutex = g_mutexes.find(uid);
    if (mutex == g_mutexes.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    for (MutexWaiter &waiter : mutex->second.waiters) {
        psprecomp::AllegrexContext context = waiter.context;
        context.set_gpr(2, 0x800201A7u); // WAIT_DELETE
        enqueue_thread(waiter.uid, context);
    }
    g_mutexes.erase(mutex);
    ctx.set_gpr(2, 0u);
}

void create_callback(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t name_pointer = ctx.gpr[4];
    const std::uint32_t function = ctx.gpr[6];
    const std::uint32_t argument = ctx.gpr[7];
    // A null function is legal: the object exists but notification is a no-op.
    std::string name = "callback";
    if (name_pointer != 0u && runtime.memory().contains(name_pointer, 1u)) {
        name = runtime.memory().read_c_string(name_pointer, 128u);
    }
    const std::int32_t uid = g_next_callback_uid++;
    g_callbacks.emplace(uid, CallbackRecord{std::move(name), function, argument,
                                            g_scheduler.current_uid});
    if (thread_diag()) {
        std::cerr << "[tow2] create callback uid=" << uid << " name=\""
                  << g_callbacks[uid].name << "\" function="
                  << psprecomp::hex32(function) << " arg="
                  << psprecomp::hex32(argument) << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

void delete_callback(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    ctx.set_gpr(2, g_callbacks.erase(uid) == 1u ? 0u : 0x80020198u);
}

void create_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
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
    const std::int32_t uid = g_next_semaphore_uid++;
    if (name == "SleepSema") g_sleep_semaphore_uid = uid;
    g_semaphores.emplace(uid, SemaphoreRecord{std::move(name), initial, maximum, {}});
    if (thread_diag()) {
        std::cerr << "[tow2] create sema uid=" << uid << " name=\""
                  << g_semaphores[uid].name << "\" value=" << initial
                  << " max=" << maximum << "\n";
    }
    ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
}

struct SemaEventRecord {
    bool wait{};
    std::int32_t sema{};
    std::int32_t thread{};
    std::int32_t count{};
    std::int32_t value{};
    std::size_t waiters{};
    std::uint32_t ra{};
};

SemaEventRecord g_sema_events[256];
std::size_t g_sema_event_count = 0u;

void record_sema_event(bool wait, std::int32_t sema, std::int32_t count,
                       std::uint32_t ra) {
    if (std::getenv("PSPRECOMP_TOW2_SEMA_DIAG") == nullptr) return;
    const auto found = g_semaphores.find(sema);
    SemaEventRecord &event = g_sema_events[g_sema_event_count % 256u];
    event.wait = wait;
    event.sema = sema;
    event.thread = g_scheduler.current_uid;
    event.count = count;
    event.value = found != g_semaphores.end() ? found->second.value : -1;
    event.waiters = found != g_semaphores.end() ? found->second.waiters.size() : 0u;
    event.ra = ra;
    ++g_sema_event_count;
}

void wait_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    record_sema_event(true, uid, count, ctx.gpr[31]);
    const auto semaphore = g_semaphores.find(uid);
    if (semaphore == g_semaphores.end() || count <= 0 || count > semaphore->second.maximum) {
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

    auto current = g_scheduler.threads.find(g_scheduler.current_uid);
    if (current == g_scheduler.threads.end()) {
        ctx.set_gpr(2, 0x80020198u);
        return;
    }
    current->second.state = ThreadState::Waiting;
    psprecomp::AllegrexContext suspended = ctx;
    suspended.set_gpr(2, 0u);
    suspended.pc = ctx.gpr[31];
    current->second.context = suspended;
    semaphore->second.waiters.push_back(
        SemaphoreWaiter{g_scheduler.current_uid, count, suspended});

    if (!activate_next_thread(ctx, "wait-sema")) {
        runtime.stop("PSP scheduler deadlock waiting for semaphore " + std::to_string(uid));
    }
}

void signal_semaphore(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    (void)runtime;
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    record_sema_event(false, uid, count, ctx.gpr[31]);
    const auto semaphore = g_semaphores.find(uid);
    if (semaphore == g_semaphores.end() || count <= 0) {
        ctx.set_gpr(2, 0x80020199u);
        return;
    }
    semaphore->second.value = std::min(semaphore->second.maximum,
                                       semaphore->second.value + count);

    // Diagnostic ordering: when the title mount thread ticks the sleep
    // semaphore, keep user_main asleep so the mount and its asset dispatch
    // complete first. The vblank model still wakes the highest-priority
    // sleeper, which is the mount thread.
    if (std::getenv("PSPRECOMP_TOW2_HOLD_MAIN_SEMA") != nullptr &&
        g_mount_thread_uid >= 0 &&
        uid == g_sleep_semaphore_uid &&
        g_scheduler.current_uid == g_mount_thread_uid) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::cerr << "[tow2-sched] hold user_main: mount thread signals "
                         "sleep semaphore\n";
        }
        ctx.set_gpr(2, 0u);
        return;
    }

    auto waiter = semaphore->second.waiters.begin();
    while (waiter != semaphore->second.waiters.end()) {
        // PSP semaphores wake the highest-priority waiter that fits.
        std::size_t best = semaphore->second.waiters.size();
        int best_priority = std::numeric_limits<int>::max();
        const bool hold_main = g_mount_thread_uid >= 0 &&
            std::getenv("PSPRECOMP_TOW2_HOLD_MAIN_SEMA") != nullptr;
        for (std::size_t i = 0; i < semaphore->second.waiters.size(); ++i) {
            const SemaphoreWaiter &candidate = semaphore->second.waiters[i];
            if (semaphore->second.value < candidate.count) continue;
            const auto thread = g_scheduler.threads.find(candidate.uid);
            if (hold_main && thread != g_scheduler.threads.end() &&
                thread->second.name == "user_main") {
                continue;
            }
            const int priority = thread == g_scheduler.threads.end()
                ? std::numeric_limits<int>::max()
                : static_cast<int>(thread->second.priority);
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
        enqueue_thread(selected.uid, context);
        semaphore->second.waiters.erase(
            semaphore->second.waiters.begin() +
            static_cast<std::ptrdiff_t>(best));
        waiter = semaphore->second.waiters.begin();
    }
    ctx.set_gpr(2, 0u);
}

void poll_semaphore(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const std::int32_t count = static_cast<std::int32_t>(ctx.gpr[5]);
    const auto semaphore = g_semaphores.find(uid);
    if (semaphore == g_semaphores.end() || count <= 0) {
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

void delete_semaphore(psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
    const std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
    const auto semaphore = g_semaphores.find(uid);
    if (semaphore == g_semaphores.end()) {
        ctx.set_gpr(2, 0x80020199u);
        return;
    }
    for (SemaphoreWaiter &waiter : semaphore->second.waiters) {
        psprecomp::AllegrexContext context = waiter.context;
        context.set_gpr(2, 0x800201A7u); // WAIT_DELETE
        enqueue_thread(waiter.uid, context);
    }
    g_semaphores.erase(semaphore);
    ctx.set_gpr(2, 0u);
}

std::uint64_t timeslice_interval() {
    const char *text = std::getenv("PSPRECOMP_TOW2_TIMESLICE");
    if (text == nullptr || *text == '\0') return 20000u;
    char *end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 0);
    return end != text && *end == '\0' ? value : 20000u;
}

void initialize_scheduler(psprecomp::Runtime &runtime) {
    g_scheduler = Scheduler{};
    g_scheduler.next_stack_top = kUserRamTop - kModuleStackSize;
    g_sleep_semaphore_uid = -1;
    g_mount_thread_uid = -1;
    g_next_vblank_us = 16683u;

    ThreadRecord module{};
    module.name = "module_start";
    module.priority = 32u;
    module.stack_size = kModuleStackSize;
    module.stack_top = kUserRamTop;
    module.stack_bottom = kUserRamTop - kModuleStackSize;
    module.kernel_context = kUserRamTop - 0x100u;
    module.state = ThreadState::Running;
    module.context = runtime.cpu();
    g_scheduler.threads.emplace(0, std::move(module));
    g_scheduler.current_uid = 0;

    psprecomp::set_runtime_thread_identity(0, "module_start");
    runtime.register_function(kThreadReturnPc, &thread_return_trampoline,
                              "tow2_thread_return");
}

const char *thread_state_name(ThreadState state) {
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

void report_movie_state() {
    if (std::getenv("PSPRECOMP_TOW2_MOVIE_STOP") == nullptr) return;
    const std::uint64_t decoded =
        g_mpeg_player != nullptr ? g_mpeg_player->decoded_frames() : 0u;
    std::cerr << "[tow2-movie-stop] video_eof=" << (g_mpeg_video_eof ? 1 : 0)
              << " decoded_frames=" << decoded
              << " vcount=" << g_movie_vcount
              << " fp=" << psprecomp::hex32(g_movie_fp)
              << " +18=" << psprecomp::hex32(g_movie_counter_18)
              << " +1C=" << psprecomp::hex32(g_movie_counter_1c)
              << " +30=" << psprecomp::hex32(g_movie_counter_30)
              << " +34=" << psprecomp::hex32(g_movie_counter_34);
    if (g_mpeg_memory != nullptr) {
        std::cerr << " task_state_08D0317C="
                  << psprecomp::hex32(g_mpeg_memory->load32(0x08D0317Cu))
                  << " task_state_08D03198="
                  << psprecomp::hex32(g_mpeg_memory->load32(0x08D03198u));
    }
    std::cerr << "\n";
    std::vector<std::uint32_t> seen;
    for (const auto &[key, state] : g_mpeg_states) {
        (void)key;
        const std::uint32_t ringbuffer = state.ringbuffer;
        if (ringbuffer == 0u ||
            std::find(seen.begin(), seen.end(), ringbuffer) != seen.end()) {
            continue;
        }
        seen.push_back(ringbuffer);
        if (g_mpeg_memory == nullptr ||
            !g_mpeg_memory->contains(ringbuffer, 48u)) {
            continue;
        }
        std::cerr << "[tow2-movie-stop] ring=" << psprecomp::hex32(ringbuffer)
                  << " packets=" << psprecomp::hex32(
                         g_mpeg_memory->load32(ringbuffer + 0u))
                  << " read=" << psprecomp::hex32(
                         g_mpeg_memory->load32(ringbuffer + 4u))
                  << " written=" << psprecomp::hex32(
                         g_mpeg_memory->load32(ringbuffer + 8u))
                  << " used=" << psprecomp::hex32(
                         g_mpeg_memory->load32(ringbuffer + 12u)) << "\n";
    }
}

} // namespace

void report_threads() {
    std::cerr << "[tow2] thread states:\n";    for (const auto &[uid, thread] : g_scheduler.threads) {
        std::cerr << "  uid=" << uid << " name=\"" << thread.name
                  << "\" state=" << thread_state_name(thread.state)
                  << " priority=" << thread.priority
                  << " pc=" << psprecomp::hex32(thread.context.pc)
                  << " sp=" << psprecomp::hex32(thread.context.gpr[29]) << "\n";
    }
    std::cerr << "[tow2] ready:";
    for (const ReadyEntry &entry : g_scheduler.ready) {
        std::cerr << " " << entry.uid;
    }
    std::cerr << "\n";
    if (g_mpeg_memory != nullptr &&
        g_mpeg_memory->contains(0x08D9B920u, 4u)) {
        const std::uint32_t manager = 0x08D9B920u;
        const std::uint32_t vtable = g_mpeg_memory->load32(manager);
        const std::uint32_t impl =
            g_mpeg_memory->contains(manager + 0x3BF4u, 4u)
                ? g_mpeg_memory->load32(manager + 0x3BF4u) : 0u;
        const std::uint32_t id =
            g_mpeg_memory->contains(manager + 0x3BF0u, 2u)
                ? g_mpeg_memory->load16(manager + 0x3BF0u) : 0u;
        std::cerr << "[tow2] quest manager vtable="
                  << psprecomp::hex32(vtable)
                  << " scene_impl=" << psprecomp::hex32(impl)
                  << " scene_id=" << id
                  << " callback=" << psprecomp::hex32(
                         g_mpeg_memory->contains(manager + 0x3BF8u, 4u)
                             ? g_mpeg_memory->load32(manager + 0x3BF8u) : 0u)
                  << "\n";
        if (impl != 0u && g_mpeg_memory->contains(impl, 8u)) {
            std::cerr << "[tow2] scene vtable="
                      << psprecomp::hex32(g_mpeg_memory->load32(impl))
                      << " id=" << g_mpeg_memory->load32(impl + 4u) << "\n";
        }
    }
    if (g_asset_owner != 0u && g_mpeg_memory != nullptr) {
        const std::uint32_t container = g_asset_owner + 12032u;
        std::cerr << "[tow2] title owner=" << psprecomp::hex32(g_asset_owner)
                  << " container=" << psprecomp::hex32(container);
        if (g_mpeg_memory->contains(container, 1236u)) {
            std::cerr << " vtable="
                      << psprecomp::hex32(g_mpeg_memory->load32(container))
                      << " frame=" << g_mpeg_memory->load32(container + 1228u)
                      << " anim=" << static_cast<unsigned>(
                             g_mpeg_memory->load8(container + 1232u));
        }
        std::cerr << "\n";
    }
    if (g_mpeg_memory != nullptr && g_mpeg_memory->contains(0x08D14F10u, 16u)) {
        const std::uint32_t manager = g_mpeg_memory->load32(0x08D14F10u);
        const std::uint32_t pump = g_mpeg_memory->load32(0x08D14F14u);
        const std::uint32_t fade = g_mpeg_memory->load32(0x08D14F18u);
        std::cerr << "[tow2] managers queue=" << psprecomp::hex32(manager)
                  << " pump=" << psprecomp::hex32(pump)
                  << " fade=" << psprecomp::hex32(fade);
        if (manager != 0u &&
            g_mpeg_memory->contains(manager + 520u, 0x30u)) {
            const std::uint32_t queue = manager + 520u;
            std::cerr << " queue_head="
                      << psprecomp::hex32(g_mpeg_memory->load32(queue + 0x24u))
                      << " queue_tail="
                      << psprecomp::hex32(g_mpeg_memory->load32(queue + 0x28u));
        }
        std::cerr << "\n";
    }
    std::cerr << "[tow2] callbacks:";
    if (g_callbacks.empty()) {
        std::cerr << " none";
    }
    for (const auto &[uid, callback] : g_callbacks) {
        std::cerr << " uid=" << uid << " name=\"" << callback.name
                  << "\" function=" << psprecomp::hex32(callback.function)
                  << " arg=" << psprecomp::hex32(callback.argument);
    }
    std::cerr << "\n";
    if (g_sema_event_count != 0u) {
        const std::size_t shown =
            std::min<std::size_t>(g_sema_event_count, 48u);
        std::cerr << "[tow2] sema trace (last " << shown << " of "
                  << g_sema_event_count << "):\n";
        for (std::size_t i = 0u; i < shown; ++i) {
            const std::size_t index =
                (g_sema_event_count - shown + i) % 256u;
            const SemaEventRecord &event = g_sema_events[index];
            std::cerr << "  " << (event.wait ? "wait  " : "signal")
                      << " sema=" << event.sema << " by=" << event.thread
                      << " count=" << event.count
                      << " value=" << event.value
                      << " waiters=" << event.waiters
                      << " ra=" << psprecomp::hex32(event.ra) << "\n";
        }
    }
    if (g_mpeg_memory != nullptr &&
        std::getenv("PSPRECOMP_TOW2_VFS_DUMP") != nullptr) {
        for (const std::uint32_t base : {0x08D4F0C0u, 0x08D4F120u}) {
            if (!g_mpeg_memory->contains(base, 0x260u)) continue;
            std::cerr << "[tow2-vfs] base=" << psprecomp::hex32(base)
                      << " head=" << psprecomp::hex32(g_mpeg_memory->load32(base))
                      << " sentinel=" << psprecomp::hex32(base + 4u)
                      << " sema="
                      << psprecomp::hex32(g_mpeg_memory->load32(base + 56u))
                      << " lock="
                      << psprecomp::hex32(g_mpeg_memory->load32(base + 576u))
                      << "\n";
        }
    }
    if (g_mpeg_memory != nullptr &&
        std::getenv("PSPRECOMP_TOW2_TITLE_VTABLE") != nullptr &&
        g_title_object != 0u &&
        g_mpeg_memory->contains(g_title_object + 12036u, 4u)) {
        const std::uint32_t container = g_title_object + 12032u;
        const std::uint32_t vtable = g_mpeg_memory->load32(container);
        std::cerr << "[tow2-vt] final container=" << psprecomp::hex32(container)
                  << " vtable=" << psprecomp::hex32(vtable)
                  << " state="
                  << psprecomp::hex32(g_mpeg_memory->load32(container + 1228u))
                  << "\n";
        for (std::uint32_t index = 0;
             index < 32u && vtable != 0u &&
             g_mpeg_memory->contains(vtable + index * 4u, 4u); ++index) {
            std::cerr << "[tow2-vt] +" << index * 4u << " = "
                      << psprecomp::hex32(
                             g_mpeg_memory->load32(vtable + index * 4u))
                      << "\n";
        }
    }
    if (g_mpeg_memory != nullptr &&
        std::getenv("PSPRECOMP_TOW2_TITLE_VTABLE") != nullptr &&
        g_asset_owner != 0u) {
        const std::uint32_t owner = g_asset_owner;
        const std::uint32_t container = owner + 12032u;
        std::cerr << "[tow2-owner] owner=" << psprecomp::hex32(owner)
                  << " vtable=" << psprecomp::hex32(
                         g_mpeg_memory->load32(owner))
                  << "\n";
        if (g_mpeg_memory->contains(container, 1300u)) {
            const std::uint32_t cvtable = g_mpeg_memory->load32(container);
            std::cerr << "[tow2-owner] container="
                      << psprecomp::hex32(container)
                      << " vtable=" << psprecomp::hex32(cvtable)
                      << " state="
                      << psprecomp::hex32(
                             g_mpeg_memory->load32(container + 1228u))
                      << " b1232="
                      << static_cast<unsigned>(
                             g_mpeg_memory->load8(container + 1232u))
                      << " b1233="
                      << static_cast<unsigned>(
                             g_mpeg_memory->load8(container + 1233u))
                      << " p560="
                      << psprecomp::hex32(
                             g_mpeg_memory->load32(container + 560u))
                      << " p568="
                      << psprecomp::hex32(
                             g_mpeg_memory->load32(container + 568u))
                      << "\n";
            for (std::uint32_t index = 0;
                 index < 24u && cvtable != 0u &&
                 g_mpeg_memory->contains(cvtable + index * 4u, 4u); ++index) {
                std::cerr << "[tow2-owner] +" << index * 4u << " = "
                          << psprecomp::hex32(
                                 g_mpeg_memory->load32(cvtable + index * 4u))
                          << "\n";
            }
        }
    }
    if (g_mpeg_memory != nullptr &&
        std::getenv("PSPRECOMP_TOW2_FIND_CONTAINER") != nullptr) {
        constexpr std::uint32_t kAssetContainerVtable = 0x08C44B08u;
        for (std::uint32_t address = 0x08D15000u; address < 0x0A000000u;
             address += 4u) {
            if (!g_mpeg_memory->contains(address, 4u)) continue;
            if (g_mpeg_memory->load32(address) != kAssetContainerVtable) continue;
            const std::uint32_t container = address;
            const std::uint32_t owner = address - 12032u;
            std::cerr << "[tow2-container] at=" << psprecomp::hex32(container)
                      << " owner=" << psprecomp::hex32(owner)
                      << " state="
                      << psprecomp::hex32(
                             g_mpeg_memory->load32(container + 1228u))
                      << " b1232="
                      << static_cast<unsigned>(
                             g_mpeg_memory->load8(container + 1232u))
                      << " b1233="
                      << static_cast<unsigned>(
                             g_mpeg_memory->load8(container + 1233u))
                      << " p1224="
                      << psprecomp::hex32(
                             g_mpeg_memory->load32(container + 1224u))
                      << "\n";
            for (std::uint32_t index = 0; index < 32u; ++index) {
                std::cerr << "[tow2-container] +" << index * 4u << " = "
                          << psprecomp::hex32(g_mpeg_memory->load32(
                                 kAssetContainerVtable + index * 4u))
                          << "\n";
            }
            break;
        }
    }
    if (g_mpeg_memory != nullptr &&
        std::getenv("PSPRECOMP_TOW2_PPT_SCAN") != nullptr) {
        struct Pattern {
            const char *name;
            std::uint32_t word0;
            std::uint32_t word1;
        };
        const Pattern patterns[] = {
            {"sky.ppt", 0x00747070u, 0x02000200u},
            {"titlelogo.ppt", 0x00747070u, 0x00800200u},
            {"bird.ppt", 0x00747070u, 0x00800100u},
            {"title.eai", 0x00494145u, 0x00000000u},
        };
        for (const Pattern &pattern : patterns) {
            int hits = 0;
            for (std::uint32_t address = 0x08800000u; address < 0x0A000000u;
                 address += 4u) {
                if (!g_mpeg_memory->contains(address + 8u, 8u)) break;
                if (g_mpeg_memory->load32(address) != pattern.word0) continue;
                if (g_mpeg_memory->load32(address + 4u) != pattern.word1) continue;
                std::cerr << "[tow2-ppt] found " << pattern.name << " at "
                          << psprecomp::hex32(address) << "\n";
                if (++hits >= 6) break;
            }
            if (hits == 0) {
                std::cerr << "[tow2-ppt] no " << pattern.name
                          << " in guest memory\n";
            }
        }
    }
    std::cerr << "[tow2] semaphores:\n";
    for (const auto &[uid, semaphore] : g_semaphores) {
        std::cerr << "  uid=" << uid << " name=\"" << semaphore.name
                  << "\" value=" << semaphore.value
                  << " waiters=" << semaphore.waiters.size() << "\n";
    }
    std::cerr << "[tow2] mutexes:\n";
    for (const auto &[uid, mutex] : g_mutexes) {
        std::cerr << "  uid=" << uid << " name=\"" << mutex.name
                  << "\" owner=" << mutex.owner << " count=" << mutex.count
                  << " waiters=" << mutex.waiters.size() << "\n";
    }
    std::cerr << "[tow2] mailboxes:\n";
    for (const auto &[uid, mbx] : g_mbxs) {
        std::cerr << "  uid=" << uid << " name=\"" << mbx.name
                  << "\" messages=" << mbx.messages.size()
                  << " waiters=" << mbx.waiters.size() << "\n";
    }
    std::cerr << "[tow2] event flags:\n";
    for (const auto &[uid, flag] : g_event_flags) {
        std::cerr << "  uid=" << uid << " name=\"" << flag.name
                  << "\" pattern=" << psprecomp::hex32(flag.pattern)
                  << " waiters=" << flag.waiters.size() << "\n";
    }
    report_movie_state();
}

// Diagnostic guard for the game's free() (0x08A7680C), which is the generated
// unit 313 entry 69. A block whose header pointer at block+0 is zero has never
// been linked into the allocator (the first block of a heap region that was not
// initialised), and the real free() dereferences it immediately. With
// PSPRECOMP_TOW2_SKIP_INVALID_FREE=1 the guard leaks that block instead of
// faulting so the caller can be traced further.
void free_guard(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    static const bool skip_invalid =
        std::getenv("PSPRECOMP_TOW2_SKIP_INVALID_FREE") != nullptr;
    static std::uint64_t skipped = 0;
    const std::uint32_t pointer = ctx.gpr[4];
    const bool header_ok =
        pointer != 0u && runtime.memory().contains(pointer - 64u, 8u);
    const bool invalid = header_ok && runtime.memory().load32(pointer - 64u) == 0u;
    if (skip_invalid && invalid) {
        if (skipped++ < 16u) {
            std::cerr << "[tow2-heap] skip invalid free("
                      << psprecomp::hex32(pointer) << ") block="
                      << psprecomp::hex32(pointer - 64u)
                      << " (header next=0)\n";
        }
        if (skipped == 1u && runtime.memory().contains(0x08D0460Cu, 4u)) {
            const std::uint32_t heap =
                runtime.memory().load32(0x08D0460Cu);
            const std::uint32_t region =
                (heap != 0u && runtime.memory().contains(heap + 8u, 4u))
                    ? runtime.memory().load32(heap + 8u) : 0u;
            std::cerr << "[tow2-heap] heap=" << psprecomp::hex32(heap)
                      << " region=" << psprecomp::hex32(region) << "\n";
            if (region != 0u && runtime.memory().contains(region, 0x20u)) {
                std::cerr << "[tow2-heap] region head:";
                for (std::uint32_t i = 0; i < 6u; ++i) {
                    std::cerr << " " << psprecomp::hex32(
                        runtime.memory().load32(region + i * 4u));
                }
                std::cerr << "\n";
            }
            for (std::uint32_t address = pointer - 0x80u;
                 address < pointer + 0x40u; address += 0x10u) {
                if (!runtime.memory().contains(address, 0x10u)) continue;
                std::cerr << "[tow2-heap] " << psprecomp::hex32(address) << ": "
                          << psprecomp::hex32(runtime.memory().load32(address))
                          << " " << psprecomp::hex32(runtime.memory().load32(address + 4u))
                          << " " << psprecomp::hex32(runtime.memory().load32(address + 8u))
                          << " " << psprecomp::hex32(runtime.memory().load32(address + 12u))
                          << "\n";
            }
        }
        ctx.set_gpr(2, 0u);
        return;
    }
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0313_entry(runtime, ctx, 69u, view);
}

void asset_start_trace(psprecomp::Runtime &runtime,
                       psprecomp::AllegrexContext &ctx) {
    static int logged = 0;
    const std::uint32_t self = ctx.gpr[4];
    if (logged < 8 && runtime.memory().contains(self, 4u)) {
        const std::uint32_t vtable = runtime.memory().load32(self);
        const std::uint32_t hook =
            runtime.memory().contains(vtable + 180u, 4u)
                ? runtime.memory().load32(vtable + 180u) : 0u;
        std::cerr << "[tow2-asset] self=" << psprecomp::hex32(self)
                  << " vtable=" << psprecomp::hex32(vtable)
                  << " hook=" << psprecomp::hex32(hook)
                  << " a1=" << psprecomp::hex32(ctx.gpr[5])
                  << " a2=" << psprecomp::hex32(ctx.gpr[6])
                  << " a3=" << psprecomp::hex32(ctx.gpr[7])
                  << " a4=" << psprecomp::hex32(ctx.gpr[8]) << "\n";
        ++logged;
    }
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0301_entry(runtime, ctx, 372u, view);
}

// Deterministic host pad mask: physical window keys plus the optional pad
// script and the legacy periodic Start+Cross helper. Shared by the sceCtrl
// HLE and the present-time traces so they report the same value.
std::uint32_t injected_pad_mask() {
    std::uint32_t buttons = window_buttons();
    // Deterministic pad script: "time_us:mask[:hold_us],...".
    // Times and masks accept decimal or 0x-prefixed values.
    if (const char *script_text = std::getenv("PSPRECOMP_TOW2_PAD_SCRIPT");
        script_text != nullptr && *script_text != '\0') {
        struct PadEvent {
            std::uint64_t time_us{};
            std::uint32_t mask{};
            std::uint64_t hold_us{250000u};
        };
        static bool loaded = false;
        static std::vector<PadEvent> events;
        if (!loaded) {
            loaded = true;
            const char *cursor = script_text;
            while (*cursor != '\0') {
                while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                    ++cursor;
                if (*cursor == '\0') break;
                char *end = nullptr;
                const unsigned long long time_value =
                    std::strtoull(cursor, &end, 0);
                if (end == cursor) break;
                cursor = end;
                if (*cursor != ':') break;
                ++cursor;
                const unsigned long long mask_value =
                    std::strtoull(cursor, &end, 0);
                if (end == cursor) break;
                cursor = end;
                PadEvent event;
                event.time_us = time_value;
                event.mask = static_cast<std::uint32_t>(mask_value);
                if (*cursor == ':') {
                    ++cursor;
                    const unsigned long long hold_value =
                        std::strtoull(cursor, &end, 0);
                    if (end != cursor && hold_value != 0u)
                        event.hold_us = hold_value;
                    cursor = end;
                }
                events.push_back(event);
                while (*cursor != '\0' && *cursor != ',') ++cursor;
            }
        }
        for (const PadEvent &event : events) {
            if (g_scheduler.now_us >= event.time_us &&
                g_scheduler.now_us < event.time_us + event.hold_us)
                buttons |= event.mask;
        }
    }
    if (std::getenv("PSPRECOMP_TOW2_PRESS_START") != nullptr) {
        // Press Start+Cross for 250 ms every 2 s of guest time.
        if ((g_scheduler.now_us % 2000000u) < 250000u) buttons |= 0x4008u;
    }
    return buttons;
}

// Deterministic analog-stick script: "time_us:lx:ly[:hold_us],...".
// lx/ly are 0..255; 0x80 is center. Y grows downward (0x00 up, 0xFF down).
std::uint32_t injected_analog() {
    std::uint32_t value = 0x80808080u;
    const char *script_text = std::getenv("PSPRECOMP_TOW2_PAD_ANALOG");
    if (script_text == nullptr || *script_text == '\0') return value;
    struct AnalogEvent {
        std::uint64_t time_us{};
        std::uint32_t lx{0x80u};
        std::uint32_t ly{0x80u};
        std::uint64_t hold_us{250000u};
    };
    static bool loaded = false;
    static std::vector<AnalogEvent> events;
    if (!loaded) {
        loaded = true;
        const char *cursor = script_text;
        while (*cursor != '\0') {
            while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                ++cursor;
            if (*cursor == '\0') break;
            char *end = nullptr;
            const unsigned long long time_value =
                std::strtoull(cursor, &end, 0);
            if (end == cursor) break;
            cursor = end;
            if (*cursor != ':') break;
            ++cursor;
            const unsigned long long lx_value =
                std::strtoull(cursor, &end, 0);
            if (end == cursor) break;
            cursor = end;
            if (*cursor != ':') break;
            ++cursor;
            const unsigned long long ly_value =
                std::strtoull(cursor, &end, 0);
            if (end == cursor) break;
            cursor = end;
            AnalogEvent event;
            event.time_us = time_value;
            event.lx = static_cast<std::uint32_t>(lx_value);
            event.ly = static_cast<std::uint32_t>(ly_value);
            if (*cursor == ':') {
                ++cursor;
                const unsigned long long hold_value =
                    std::strtoull(cursor, &end, 0);
                if (end != cursor && hold_value != 0u)
                    event.hold_us = hold_value;
                cursor = end;
            }
            events.push_back(event);
            while (*cursor != '\0' && *cursor != ',') ++cursor;
        }
    }
    for (const AnalogEvent &event : events) {
        if (g_scheduler.now_us >= event.time_us &&
            g_scheduler.now_us < event.time_us + event.hold_us) {
            value = (event.lx & 0xFFu) |
                    ((event.ly & 0xFFu) << 8) |
                    (0x80u << 16) | (0x80u << 24);
        }
    }
    return value;
}

// Snapshot a guest region at one guest time and print the 32-bit words that
// changed by a later guest time. Used to locate the class-grid selection
// fields without relying on a matching Ghidra build.
//   PSPRECOMP_TOW2_MEM_DIFF="start_us:end_us[:address[:length]]"
// Defaults: address 0x08D00000, length 0x00300000 (3 MiB).
void mem_diff_present(psprecomp::Runtime &runtime) {
    static bool parsed = false;
    static bool enabled = false;
    static std::uint64_t start_us = 0u;
    static std::uint64_t end_us = 0u;
    static std::uint32_t address = 0x08D00000u;
    static std::uint32_t length = 0x00300000u;
    static std::vector<std::uint8_t> snapshot;
    static bool done = false;

    if (!parsed) {
        parsed = true;
        const char *text = std::getenv("PSPRECOMP_TOW2_MEM_DIFF");
        if (text != nullptr && *text != '\0') {
            unsigned long long start = 0u;
            unsigned long long end = 0u;
            unsigned int addr = 0u;
            unsigned int len = 0u;
            const int fields = std::sscanf(text, "%llu:%llu:%i:%i",
                                           &start, &end, &addr, &len);
            if (fields >= 2) {
                start_us = start;
                end_us = end;
                if (fields >= 3 && addr != 0u) address = addr;
                if (fields >= 4 && len != 0u) length = len;
                enabled = end_us > start_us && (length & 3u) == 0u;
            }
            if (!enabled) {
                std::cerr << "[tow2-memdiff] ignored config \"" << text
                          << "\"\n";
            }
        }
    }
    if (!enabled || done) return;

    if (snapshot.empty()) {
        if (g_scheduler.now_us < start_us) return;
        if (!runtime.memory().contains(address, length)) {
            std::cerr << "[tow2-memdiff] range " << psprecomp::hex32(address)
                      << "+" << length << " not mapped\n";
            done = true;
            return;
        }
        snapshot.resize(length);
        runtime.memory().copy_out(
            address, std::span<std::uint8_t>(snapshot.data(), snapshot.size()));
        std::cerr << "[tow2-memdiff] snapshot t_us=" << g_scheduler.now_us
                  << " frame=" << g_present_count
                  << " addr=" << psprecomp::hex32(address)
                  << " len=" << length
                  << " pad=" << psprecomp::hex32(injected_pad_mask()) << "\n";
        return;
    }
    if (g_scheduler.now_us < end_us) return;
    done = true;
    std::uint32_t changes = 0u;
    std::uint32_t logged = 0u;
    for (std::uint32_t offset = 0u; offset + 4u <= length; offset += 4u) {
        std::uint32_t old_value = 0u;
        std::memcpy(&old_value, snapshot.data() + offset, 4u);
        const std::uint32_t new_value =
            runtime.memory().load32(address + offset);
        if (old_value == new_value) continue;
        ++changes;
        if (logged < 400u) {
            std::cerr << "[tow2-memdiff] " << psprecomp::hex32(address + offset)
                      << " " << psprecomp::hex32(old_value)
                      << " -> " << psprecomp::hex32(new_value) << "\n";
            ++logged;
        }
    }
    std::cerr << "[tow2-memdiff] diff t_us=" << g_scheduler.now_us
              << " frame=" << g_present_count
              << " changed_words=" << changes
              << " logged=" << logged
              << " pad=" << psprecomp::hex32(injected_pad_mask()) << "\n";
}

// Probe a guest global that holds the input-state pointer and log its cached
// button word at +0x20 when it changes.
//   PSPRECOMP_TOW2_INPUT_STATE=1        (default global 0x08B1F42C)
//   PSPRECOMP_TOW2_INPUT_STATE=0xADDR   (override the global)
void input_state_present(psprecomp::Runtime &runtime) {
    static bool parsed = false;
    static bool enabled = false;
    static std::uint32_t global = 0u;
    static std::uint32_t last_ptr = 0xFFFFFFFFu;
    static std::uint32_t last_mask = 0xFFFFFFFFu;

    if (!parsed) {
        parsed = true;
        const char *text = std::getenv("PSPRECOMP_TOW2_INPUT_STATE");
        if (text != nullptr && *text != '\0') {
            enabled = true;
            global = 0x08B1F42Cu;
            if (std::strcmp(text, "1") != 0) {
                const unsigned long value = std::strtoul(text, nullptr, 0);
                if (value != 0u) global = static_cast<std::uint32_t>(value);
            }
        }
    }
    if (!enabled || !runtime.memory().contains(global, 4u)) return;
    const std::uint32_t pointer = runtime.memory().load32(global);
    if (pointer == 0u || !runtime.memory().contains(pointer + 0x20u, 4u)) {
        if (pointer != last_ptr) {
            std::cerr << "[tow2-input] frame=" << g_present_count
                      << " global=" << psprecomp::hex32(global)
                      << " ptr=" << psprecomp::hex32(pointer)
                      << " (invalid)\n";
            last_ptr = pointer;
        }
        return;
    }
    const std::uint32_t mask = runtime.memory().load32(pointer + 0x20u);
    if (mask != last_mask || pointer != last_ptr) {
        std::cerr << "[tow2-input] frame=" << g_present_count
                  << " t_us=" << g_scheduler.now_us
                  << " ptr=" << psprecomp::hex32(pointer)
                  << " mask=" << psprecomp::hex32(mask) << "\n";
        last_mask = mask;
        last_ptr = pointer;
    }
}

// Watch a comma-separated list of guest 32-bit words and log every change.
//   PSPRECOMP_TOW2_WATCH32="0x08D4F6D0,0x08DA1F44"
void watch32_present(psprecomp::Runtime &runtime) {
    static bool parsed = false;
    static std::vector<std::uint32_t> addresses;
    static std::vector<std::uint32_t> last;
    if (!parsed) {
        parsed = true;
        const char *text = std::getenv("PSPRECOMP_TOW2_WATCH32");
        if (text != nullptr && *text != '\0') {
            const char *cursor = text;
            while (*cursor != '\0') {
                while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                    ++cursor;
                if (*cursor == '\0') break;
                char *end = nullptr;
                const unsigned long value = std::strtoul(cursor, &end, 0);
                if (end == cursor) break;
                addresses.push_back(static_cast<std::uint32_t>(value));
                last.push_back(0xFFFFFFFFu);
                cursor = end;
            }
        }
    }
    for (std::size_t index = 0u; index < addresses.size(); ++index) {
        const std::uint32_t address = addresses[index];
        if (!runtime.memory().contains(address, 4u)) continue;
        const std::uint32_t value = runtime.memory().load32(address);
        if (value == last[index]) continue;
        std::cerr << "[tow2-watch32] frame=" << g_present_count
                  << " t_us=" << g_scheduler.now_us
                  << " " << psprecomp::hex32(address)
                  << " " << psprecomp::hex32(last[index])
                  << " -> " << psprecomp::hex32(value) << "\n";
        last[index] = value;
    }
}

// One-shot present-time scan for 32-bit values in guest RAM. Unlike the
// startup SCAN_WORD pass this runs after the menu objects exist.
//   PSPRECOMP_TOW2_SCAN_WORD_AT="0x08D4F6B0,0x08D4F6D0"
//   PSPRECOMP_TOW2_SCAN_WORD_AT_US=12000000   (optional trigger time)
void scan_word_present(psprecomp::Runtime &runtime) {
    static bool parsed = false;
    static bool done = false;
    static std::uint64_t at_us = 12000000u;
    static std::vector<std::uint32_t> targets;
    if (!parsed) {
        parsed = true;
        if (const char *text = std::getenv("PSPRECOMP_TOW2_SCAN_WORD_AT");
            text != nullptr && *text != '\0') {
            const char *cursor = text;
            while (*cursor != '\0') {
                while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                    ++cursor;
                if (*cursor == '\0') break;
                char *end = nullptr;
                const unsigned long value = std::strtoul(cursor, &end, 0);
                if (end == cursor) break;
                targets.push_back(static_cast<std::uint32_t>(value));
                cursor = end;
            }
        }
        if (const char *at_text = std::getenv("PSPRECOMP_TOW2_SCAN_WORD_AT_US"))
            at_us = std::strtoull(at_text, nullptr, 0);
        done = targets.empty();
    }
    if (done || g_scheduler.now_us < at_us) return;
    done = true;
    std::uint32_t hits = 0u;
    for (std::uint32_t address = 0x08800000u; address + 4u < 0x0A000000u;
         address += 4u) {
        if (!runtime.memory().contains(address, 4u)) continue;
        const std::uint32_t value = runtime.memory().load32(address);
        bool match = false;
        for (const std::uint32_t target : targets) {
            if (value == target) {
                match = true;
                break;
            }
        }
        if (!match) continue;
        std::cerr << "[tow2-word] " << psprecomp::hex32(value) << " at "
                  << psprecomp::hex32(address) << " t_us="
                  << g_scheduler.now_us << "\n";
        ++hits;
    }
    std::cerr << "[tow2-word] scan done hits=" << hits
              << " t_us=" << g_scheduler.now_us << "\n";
}

// One-shot hex dump of guest regions at a guest time. Semicolon-separated
// specs share one run:
//   PSPRECOMP_TOW2_DUMP_AT="t_us:address:length[;t_us:address:length...]"
void dump_at_present(psprecomp::Runtime &runtime) {
    struct DumpSpec {
        std::uint64_t at_us;
        std::uint32_t address;
        std::uint32_t length;
        bool done;
    };
    static std::vector<DumpSpec> specs;
    static bool parsed = false;
    static bool all_done = false;
    if (!parsed) {
        parsed = true;
        const char *text = std::getenv("PSPRECOMP_TOW2_DUMP_AT");
        if (text != nullptr && *text != '\0') {
            const char *cursor = text;
            while (*cursor != '\0') {
                while (*cursor == ';' || *cursor == ' ' || *cursor == '\n')
                    ++cursor;
                if (*cursor == '\0') break;
                unsigned long long at = 0u;
                unsigned int addr = 0u;
                unsigned int len = 0u;
                int consumed = 0;
                if (std::sscanf(cursor, "%llu:%i:%i%n", &at, &addr, &len,
                                &consumed) >= 3 &&
                    len != 0u && consumed > 0) {
                    specs.push_back(DumpSpec{
                        at, addr, (len + 3u) & ~3u, false});
                    cursor += consumed;
                } else {
                    break;
                }
            }
        }
        all_done = specs.empty();
    }
    if (all_done) return;
    bool pending = false;
    for (DumpSpec &spec : specs) {
        if (spec.done) continue;
        if (g_scheduler.now_us < spec.at_us) { pending = true; continue; }
        spec.done = true;
        const std::uint32_t address = spec.address;
        const std::uint32_t length = spec.length;
        if (!runtime.memory().contains(address, length)) {
            std::cerr << "[tow2-dump] range " << psprecomp::hex32(address)
                      << "+" << length << " not mapped\n";
            continue;
        }
        std::cerr << "[tow2-dump] " << psprecomp::hex32(address) << "+" << length
                  << " t_us=" << g_scheduler.now_us << "\n";
        for (std::uint32_t offset = 0u; offset < length; offset += 16u) {
            std::cerr << "[tow2-dump] " << psprecomp::hex32(address + offset) << ":";
            for (std::uint32_t word = 0u; word < 16u && offset + word < length;
                 word += 4u) {
                std::cerr << " "
                          << psprecomp::hex32(
                                 runtime.memory().load32(address + offset + word));
            }
            std::cerr << "\n";
        }
    }
    all_done = !pending;
}

// Trace the charmake setup wait loop: 0x08A703D8 is the pump/sleep and
// 0x08A6FEC0 is the load-state query. Both are chained-direct targets, so
// they are overridden here rather than observed through the dispatch hooks.
void charmake_wait_pump(psprecomp::Runtime &runtime,
                        psprecomp::AllegrexContext &ctx) {
    static std::uint64_t seen = 0u;
    const std::uint32_t ra = ctx.gpr[31];
    // This pump is the game's per-frame sleep, so a time-gated log floods the
    // console for hours of emulated time. Keep the first few and then sample.
    if (seen++ < 5u || (g_scheduler.now_us >= 10000000u && seen % 2000000u == 0u)) {
        std::cerr << "[tow2-wait] pump ra=" << psprecomp::hex32(ra)
                  << " a0=" << psprecomp::hex32(ctx.gpr[4])
                  << " uid=" << g_scheduler.current_uid
                  << " t_us=" << g_scheduler.now_us << "\n";
    }
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0310_entry(runtime, ctx, 42u, view);
    // Modeled charmake completion: the wait loop at 0x089FB488 pumps with
    // s0 = the wait object and polls [s0+3168]. Once the 2.8 MB archive read
    // has landed, clear the loading bit so the setup can continue.
    const bool completion_enabled =
        std::getenv("PSPRECOMP_TOW2_CHARMAKE_WAIT") == nullptr ||
        std::getenv("PSPRECOMP_TOW2_CHARMAKE_COMPLETE") != nullptr;
    if (completion_enabled && ra == 0x089FB498u &&
        g_charmake_archive_loaded) {
        const std::uint32_t object = ctx.gpr[16];
        if (object != 0u && runtime.memory().contains(object + 3168u, 4u)) {
            const std::uint32_t word =
                runtime.memory().load32(object + 3168u);
            if ((word & 1u) != 0u) {
                runtime.memory().store32(object + 3168u, word & ~1u);
                std::cerr << "[tow2-charmake] cleared loading flag obj="
                          << psprecomp::hex32(object)
                          << " word=" << psprecomp::hex32(word)
                          << " -> " << psprecomp::hex32(word & ~1u)
                          << " t_us=" << g_scheduler.now_us << "\n";
            }
        }
    }
    if (std::getenv("PSPRECOMP_TOW2_MENU_DIAG") != nullptr &&
        ra == 0x089F5F50u) {
        static std::uint32_t last_buttons = 0xFFFFFFFFu;
        std::uint32_t buttons = 0u;
        if (runtime.memory().contains(0x08D4F6DCu, 4u))
            buttons = runtime.memory().load32(0x08D4F6DCu);
        if (buttons != last_buttons) {
            const std::uint32_t object = ctx.gpr[16];
            std::uint32_t fields[6]{};
            if (object != 0u &&
                runtime.memory().contains(object, 0x40u)) {
                for (std::uint32_t index = 0u; index < 6u; ++index)
                    fields[index] =
                        runtime.memory().load32(object + index * 4u);
            }
            std::uint32_t cursor = 0u;
            if (object != 0u &&
                runtime.memory().contains(object + 0x6394u, 4u))
                cursor = runtime.memory().load32(object + 0x6394u);
            std::cerr << "[tow2-menu] buttons="
                      << psprecomp::hex32(buttons)
                      << " obj=" << psprecomp::hex32(object)
                      << " f0=" << psprecomp::hex32(fields[0])
                      << " f1=" << psprecomp::hex32(fields[1])
                      << " f2=" << psprecomp::hex32(fields[2])
                      << " f3=" << psprecomp::hex32(fields[3])
                      << " f4=" << psprecomp::hex32(fields[4])
                      << " f5=" << psprecomp::hex32(fields[5])
                      << " +6394=" << psprecomp::hex32(cursor)
                      << " gpr19=" << psprecomp::hex32(ctx.gpr[19])
                      << " gpr20=" << psprecomp::hex32(ctx.gpr[20])
                      << " t_us=" << g_scheduler.now_us << "\n";
            last_buttons = buttons;
        }
    }
    if (std::getenv("PSPRECOMP_TOW2_CHARMAKE_WAIT_TRACE") != nullptr &&
        ra == 0x089F5F50u) {
        static std::uint32_t last_state = 0xFFFFFFFFu;
        const std::uint32_t manager = ctx.gpr[20];
        std::uint32_t state = 0u;
        if (manager != 0u &&
            runtime.memory().contains(manager + 0x1Cu, 4u))
            state = runtime.memory().load32(manager + 0x1Cu);
        if (state != last_state) {
            std::uint32_t pad = 0u;
            if (runtime.memory().contains(0x08D4F6D0u, 4u))
                pad = runtime.memory().load32(0x08D4F6D0u);
            std::cerr << "[tow2-ui] mgr=" << psprecomp::hex32(manager)
                      << " +1C=" << psprecomp::hex32(state)
                      << " pad=" << psprecomp::hex32(pad)
                      << " t_us=" << g_scheduler.now_us << "\n";
            last_state = state;
        }
    }
}

void charmake_wait_state(psprecomp::Runtime &runtime,
                         psprecomp::AllegrexContext &ctx) {
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0309_entry(runtime, ctx, 400u, view);
    static std::uint64_t seen = 0u;
    const std::uint32_t ra = ctx.gpr[31];
    if (seen++ < 5u || g_scheduler.now_us >= 10000000u) {
        std::cerr << "[tow2-wait] state ra=" << psprecomp::hex32(ra)
                  << " v0=" << psprecomp::hex32(ctx.gpr[2])
                  << " t_us=" << g_scheduler.now_us << "\n";
    }
}

void charmake_sound_trace(psprecomp::Runtime &runtime,
                          psprecomp::AllegrexContext &ctx) {
    std::cerr << "[tow2-wait] sound ra=" << psprecomp::hex32(ctx.gpr[31])
              << " a0=" << psprecomp::hex32(ctx.gpr[4])
              << " a1=" << psprecomp::hex32(ctx.gpr[5])
              << " t_us=" << g_scheduler.now_us << "\n";
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0291_entry(runtime, ctx, 158u, view);
    std::cerr << "[tow2-wait] sound-ret v0=" << psprecomp::hex32(ctx.gpr[2])
              << " t_us=" << g_scheduler.now_us << "\n";
}

void charmake_open_trace(psprecomp::Runtime &runtime,
                         psprecomp::AllegrexContext &ctx) {
    std::cerr << "[tow2-wait] open ra=" << psprecomp::hex32(ctx.gpr[31])
              << " a0=" << psprecomp::hex32(ctx.gpr[4])
              << " a1=" << psprecomp::hex32(ctx.gpr[5])
              << " a2=" << psprecomp::hex32(ctx.gpr[6])
              << " t_us=" << g_scheduler.now_us << "\n";
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0298_entry(runtime, ctx, 455u, view);
    std::cerr << "[tow2-wait] open-ret v0=" << psprecomp::hex32(ctx.gpr[2])
              << " t_us=" << g_scheduler.now_us << "\n";
}

// Trace the shared button-state getter used by the menus.
//   sceInputGet(manager, index) -> [manager + index*4 + 4]
void input_get_trace(psprecomp::Runtime &runtime,
                     psprecomp::AllegrexContext &ctx) {
    const std::uint32_t manager = ctx.gpr[4];
    const std::uint32_t index = ctx.gpr[5];
    const std::uint32_t caller = ctx.gpr[31];
    const std::uint32_t caller_object = ctx.gpr[16];
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0302_entry(runtime, ctx, 348u, view);
    static std::uint32_t last_mask = 0xFFFFFFFFu;
    const std::uint32_t mask = ctx.gpr[2];
    if (mask != last_mask) {
        std::cerr << "[tow2-input-get] mgr=" << psprecomp::hex32(manager)
                  << " index=" << index
                  << " mask=" << psprecomp::hex32(mask)
                  << " ra=" << psprecomp::hex32(caller)
                  << " t_us=" << g_scheduler.now_us << "\n";
        last_mask = mask;
    }
    // Field UI object: watch the message-window state on confirm/start.
    if ((caller == 0x08968E3Cu || caller == 0x08969234u) &&
        (mask & 0x2008u) != 0u) {
        const std::uint32_t object = caller_object;
        std::uint32_t fields[8]{};
        if (object != 0u) {
            static constexpr std::uint32_t offsets[8] = {
                276u, 292u, 301u, 304u, 308u, 328u, 1796u, 1953u};
            for (std::uint32_t index2 = 0u; index2 < 8u; ++index2) {
                const std::uint32_t address = object + offsets[index2];
                if (runtime.memory().contains(address, 4u))
                    fields[index2] = runtime.memory().load32(address);
            }
        }
        std::cerr << "[tow2-field-ui] mask=" << psprecomp::hex32(mask)
                  << " obj=" << psprecomp::hex32(object)
                  << " +276=" << psprecomp::hex32(fields[0])
                  << " +292=" << psprecomp::hex32(fields[1])
                  << " +301=" << psprecomp::hex32(fields[2] & 0xFFu)
                  << " +304=" << psprecomp::hex32(fields[3])
                  << " +308=" << psprecomp::hex32(fields[4] & 0xFFu)
                  << " +328=" << psprecomp::hex32(fields[5])
                  << " +1796=" << psprecomp::hex32(fields[6])
                  << " +1953=" << psprecomp::hex32(fields[7] & 0xFFu)
                  << " t_us=" << g_scheduler.now_us << "\n";
    }
}

// Capture the charmake confirm's 25520-byte character allocation.
void character_alloc_trace(psprecomp::Runtime &runtime,
                           psprecomp::AllegrexContext &ctx) {
    const std::uint32_t size = ctx.gpr[4];
    auto view = runtime.memory().aot_fast_view();
    recomp_unit_0313_entry(runtime, ctx, 86u, view);
    if (size == 25520u) {
        g_character_object = ctx.gpr[2];
        std::cerr << "[tow2-charmake] character object="
                  << psprecomp::hex32(g_character_object) << "\n";
    }
}

// Diagnostic for the SceLibsndp notify stub at 0x08AE9C38 (jump target of
// FUN_0026b348).  The stub is a no-op in the image; log the handle it receives
// so the real operation can be identified.
void sndp_stub_trace(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    static std::uint32_t logs = 0u;
    const std::uint32_t handle = ctx.gpr[4];
    const std::uint32_t value = ctx.gpr[5];
    std::uint32_t at_handle = 0u;
    if (handle != 0u && runtime.memory().contains(handle, 8u)) {
        at_handle = runtime.memory().load32(handle);
    }
    if (logs++ < 96u) {
        std::cerr << "[tow2-sndp] stub ra=" << psprecomp::hex32(ctx.gpr[31])
                  << " a0=" << psprecomp::hex32(handle)
                  << " [a0]=" << psprecomp::hex32(at_handle)
                  << " a1=" << psprecomp::hex32(value)
                  << " uid=" << g_scheduler.current_uid
                  << " t_us=" << g_scheduler.now_us << "\n";
    }
    ctx.set_gpr(2, 0u);
}

void register_overrides(psprecomp::Runtime &runtime) {
    if (std::getenv("PSPRECOMP_TOW2_INPUT_GET_DIAG") != nullptr) {
        runtime.register_function(0x08A61D94u, &input_get_trace,
                                  "tow2_input_get_trace");
    }
    if (std::getenv("PSPRECOMP_TOW2_FIELD_CONTROL") != nullptr) {
        runtime.register_function(0x08A76974u, &character_alloc_trace,
                                  "tow2_character_alloc_trace");
    }
    if (std::getenv("PSPRECOMP_TOW2_CHARMAKE_WAIT") == nullptr ||
        std::getenv("PSPRECOMP_TOW2_CHARMAKE_COMPLETE") != nullptr ||
        std::getenv("PSPRECOMP_TOW2_CHARMAKE_WAIT_TRACE") != nullptr) {
        runtime.register_function(0x08A703D8u, &charmake_wait_pump,
                                  "tow2_charmake_wait_pump");
    }
    if (std::getenv("PSPRECOMP_TOW2_CHARMAKE_WAIT_TRACE") != nullptr) {
        runtime.register_function(0x08A6FEC0u, &charmake_wait_state,
                                  "tow2_charmake_wait_state");
        runtime.register_function(0x08A4ADF8u, &charmake_sound_trace,
                                  "tow2_charmake_sound_trace");
        runtime.register_function(0x08A599C0u, &charmake_open_trace,
                                  "tow2_charmake_open_trace");
    }
    if (std::getenv("PSPRECOMP_TOW2_SKIP_INVALID_FREE") != nullptr) {
        runtime.register_function(0x08A7680Cu, &free_guard,
                                  "tow2_free_guard");
    }
    if (std::getenv("PSPRECOMP_TOW2_TRACE_ASSET_START") != nullptr) {
        runtime.register_function(0x08A5FA28u, &asset_start_trace,
                                  "tow2_asset_start_trace");
    }
    if (std::getenv("PSPRECOMP_TOW2_SNDP_STUB_DIAG") != nullptr) {
        runtime.register_function(0x08AE9C38u, &sndp_stub_trace,
                                  "tow2_sndp_stub_trace");
    }
}

void register_hle(psprecomp::Runtime &runtime, std::uint32_t user_arena_start) {
    g_mpeg_memory = &runtime.memory();
    if (std::getenv("PSPRECOMP_TOW2_SCENE_WATCH") != nullptr ||
        std::getenv("PSPRECOMP_TOW2_SCENE_TRACE") != nullptr ||
        std::getenv("PSPRECOMP_TOW2_TRACE_PCS") != nullptr ||
        std::getenv("PSPRECOMP_TOW2_TRACE_RET") != nullptr ||
        std::getenv("PSPRECOMP_TOW2_TRACE_UID") != nullptr ||
        std::getenv("PSPRECOMP_TOW2_TRACE_RA") != nullptr ||
        std::getenv("PSPRECOMP_TOW2_TRACE_A0") != nullptr) {
        psprecomp::set_runtime_pre_dispatch_hook(&scene_caller_hook);
        if (std::getenv("PSPRECOMP_TOW2_SCENE_WATCH") != nullptr ||
            std::getenv("PSPRECOMP_TOW2_SCENE_TRACE") != nullptr ||
            std::getenv("PSPRECOMP_TOW2_TRACE_RET") != nullptr)
            psprecomp::set_runtime_post_dispatch_hook(&scene_watch_hook);
    }
    if (std::getenv("PSPRECOMP_TOW2_TRACE_RET") != nullptr)
        psprecomp::set_runtime_post_chained_call_hook(&chained_call_return_hook);
    if (std::getenv("PSPRECOMP_TOW2_TRACE_PCS") != nullptr ||
        std::getenv("PSPRECOMP_TOW2_TRACE_CHAIN_FROM") != nullptr)
        psprecomp::set_runtime_pre_chained_call_hook(&chained_call_pre_hook);
    if (std::getenv("PSPRECOMP_TOW2_TITLE_TRIGGER") != nullptr) {
        runtime.register_function(kTitleCreatorThread,
                                  &title_creator_thread_entry,
                                  "tow2_title_creator_thread");
        runtime.register_function(kTitleStateThread,
                                  &title_state_thread_entry,
                                  "tow2_title_state_thread");
        runtime.register_function(kTitleThreadCreator,
                                  &title_thread_creator_entry,
                                  "tow2_title_thread_creator");
        runtime.register_function(kTitleState2Thread,
                                  &title_state2_thread_entry,
                                  "tow2_title_state2_thread");
        if (std::getenv("PSPRECOMP_TOW2_GE_DRAW_STUB") != nullptr) {
            runtime.register_function(0x08A76ED8u, &ge_draw_stub,
                                      "tow2_ge_draw_stub");
        }
    }
    if (std::getenv("PSPRECOMP_TOW2_EXIT_DIAG") != nullptr) {
        std::atexit([] {
            std::cerr << "[tow2-exit] t_us=" << g_scheduler.now_us
                      << " presents=" << g_present_count << "\n";
        });
    }
    g_partitions = PartitionTable{};
    g_partitions.next_address = (user_arena_start + 0xFFu) & ~0xFFu;
    g_module_end = user_arena_start;
    if (std::getenv("PSPRECOMP_TOW2_SCAN_POINTERS") != nullptr) {
        const std::array<std::uint32_t, 10> targets{
            0x088206D8u, 0x0896FEC4u, 0x08970A00u, 0x0881F5B0u, 0x08817298u,
            0x08813874u, 0x08814848u, 0x08817AD0u, 0x08814460u, 0x08818FB4u};
        for (std::uint32_t address = 0x08804000u;
             address + 4u <= user_arena_start; address += 4u) {
            if (!runtime.memory().contains(address, 4u)) continue;
            const std::uint32_t value = runtime.memory().load32(address);
            bool match = false;
            for (const std::uint32_t target : targets) {
                if (value == target) match = true;
            }
            if (!match) continue;
            std::cerr << "[tow2-ptr] " << psprecomp::hex32(value) << " at "
                      << psprecomp::hex32(address) << " words:";
            for (std::int32_t i = -4; i <= 4; ++i) {
                const std::uint32_t at = static_cast<std::uint32_t>(
                    static_cast<std::int32_t>(address) + i * 4);
                if (!runtime.memory().contains(at, 4u)) continue;
                std::cerr << " " << (i == 0 ? "*" : "")
                          << psprecomp::hex32(runtime.memory().load32(at));
            }
            std::cerr << "\n";
        }
        std::cerr << "[tow2-ptr] table 0x08C71E00..0x08C71F00:\n";
        for (std::uint32_t address = 0x08C71E00u; address < 0x08C71F00u;
             address += 0x10u) {
            std::cerr << "[tow2-ptr] " << psprecomp::hex32(address) << ":";
            for (std::uint32_t offset = 0; offset < 0x10u; offset += 4u) {
                std::cerr << " " << psprecomp::hex32(
                    runtime.memory().load32(address + offset));
            }
            std::cerr << "\n";
        }
    }
    if (const char *scan_text = std::getenv("PSPRECOMP_TOW2_SCAN_WORD");
        scan_text != nullptr && *scan_text != '\0') {
        std::vector<std::uint32_t> targets;
        const char *cursor = scan_text;
        while (*cursor != '\0') {
            while (*cursor == ',' || *cursor == ' ' || *cursor == '\n')
                ++cursor;
            if (*cursor == '\0') break;
            char *end = nullptr;
            const unsigned long value = std::strtoul(cursor, &end, 0);
            if (end == cursor) break;
            targets.push_back(static_cast<std::uint32_t>(value));
            cursor = end;
        }
        for (std::uint32_t address = 0x08804000u;
             address + 4u <= user_arena_start; address += 4u) {
            if (!runtime.memory().contains(address, 4u)) continue;
            const std::uint32_t value = runtime.memory().load32(address);
            bool match = false;
            for (const std::uint32_t target : targets) {
                if (value == target) {
                    match = true;
                    break;
                }
            }
            if (!match) continue;
            std::cerr << "[tow2-word] " << psprecomp::hex32(value) << " at "
                      << psprecomp::hex32(address) << "\n";
        }
    }
    load_libfile_module(runtime,
        runtime.game_root() / "PSP_GAME/USRDIR/module/libfile.prx");
    initialize_scheduler(runtime);

    runtime.register_hle("SysMemUserForUser", 0x7591C7DBu, // sceKernelSetCompiledSdkVersion
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("SysMemUserForUser", 0xEBD5C3E6u, // sceKernelSetCompiledSdkVersion395
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("SysMemUserForUser", 0xF77D77CBu, // sceKernelSetCompilerVersion
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("SysMemUserForUser", 0x13A5ABEFu, // sceKernelPrintf
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t format_pointer = ctx.gpr[4];
            if (format_pointer != 0u && rt.memory().contains(format_pointer, 1u)) {
                std::cerr << "[guest printf] "
                          << rt.memory().read_c_string(format_pointer, 512u) << "\n";
            }
            ctx.set_gpr(2, 0u);
        });

    // Coherent host memory makes cache maintenance a no-op.
    for (const std::uint32_t nid : {0x79D1C3FAu, 0xB435DEC5u, 0xBFA98062u,
                                    0x34B9FA9Eu, 0x3EE30821u}) {
        runtime.register_hle("UtilsForUser", nid,
            [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
                ctx.set_gpr(2, 0u);
            });
    }
    runtime.register_hle("UtilsForUser", 0x37FB5C42u, // sceKernelGetGPI
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("UtilsForUser", 0x91E4F6A7u, // sceKernelLibcClock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_scheduler.now_us));
        });
    runtime.register_hle("UtilsForUser", 0x27CC57F0u, // sceKernelLibcTime
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t seconds =
                static_cast<std::uint32_t>(g_scheduler.now_us / 1000000u);
            if (ctx.gpr[4] != 0u && rt.memory().contains(ctx.gpr[4], 4u))
                rt.memory().store32(ctx.gpr[4], seconds);
            ctx.set_gpr(2, seconds);
        });
    runtime.register_hle("UtilsForUser", 0x71EC4271u, // sceKernelLibcGettimeofday
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t seconds =
                static_cast<std::uint32_t>(g_scheduler.now_us / 1000000u);
            const std::uint32_t microseconds =
                static_cast<std::uint32_t>(g_scheduler.now_us % 1000000u);
            if (ctx.gpr[4] != 0u && rt.memory().contains(ctx.gpr[4], 8u)) {
                rt.memory().store32(ctx.gpr[4], seconds);
                rt.memory().store32(ctx.gpr[4] + 4u, microseconds);
            }
            ctx.set_gpr(2, 0u);
        });

    // Power/clock queries: the field scene polls battery and clock state.
    // Report a healthy, AC-powered PSP.
    runtime.register_hle("scePower", 0xEBD177D6u, // scePower_EBD177D6
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x87440F5Eu, // scePowerIsPowerOnline
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("scePower", 0x0AFD0D8Bu, // scePowerIsBatteryExist
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("scePower", 0x0AFD0D8Fu, // scePowerIsBatteryExist (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("scePower", 0x1E490401u, // scePowerIsBatteryCharging
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x2085D15Du, // scePowerGetBatteryLifePercent
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 100u); });
    runtime.register_hle("scePower", 0x8EFB3FA2u, // scePowerGetBatteryLifeTime
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0xFFFFu); });
    runtime.register_hle("scePower", 0xBD0F34C1u, // scePowerGetBatteryLifeTime (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0xFFFFu); });
    runtime.register_hle("scePower", 0x28E12023u, // scePowerGetBatteryTemp
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 25u); });
    runtime.register_hle("scePower", 0x7E0FC088u, // scePowerGetBatteryTemp (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 25u); });
    runtime.register_hle("scePower", 0x483CE86Bu, // scePowerGetBatteryVolt
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 4000u); });
    runtime.register_hle("scePower", 0x28626C43u, // scePowerGetBatteryVolt (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 4000u); });
    runtime.register_hle("scePower", 0xD3075926u, // scePowerIsLowBattery
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x94F5A53Fu, // scePowerGetBatteryRemainCapacity
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1800u); });
    runtime.register_hle("scePower", 0xFD18A0FFu, // scePowerGetBatteryFullCapacity
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1800u); });
    runtime.register_hle("scePower", 0x862AE1A6u, // scePowerGetBatteryElec
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x954A5C9Bu, // scePowerGetBatteryChargeStatus
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xB4432BC8u, // scePowerGetBatteryChargingStatus
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x0442D852u, // scePowerRequestColdReset
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x78A1A796u, // scePowerIsSuspendRequired
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xFDB5BFE9u, // scePowerGetCpuClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 333u); });
    runtime.register_hle("scePower", 0x478FE6F5u, // scePowerGetBusClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 166u); });
    runtime.register_hle("scePower", 0x342061E5u, // scePowerGetCpuClockFrequencyInt
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 333u); });
    runtime.register_hle("scePower", 0x9A26D2C4u, // scePowerGetBusClockFrequencyInt
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 166u); });
    runtime.register_hle("scePower", 0xADAC1E50u, // scePowerSetClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x737486F2u, // scePowerSetClockFrequency (alias)
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x843FBF43u, // scePowerSetCpuClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xB8D7B2E2u, // scePowerSetBusClockFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0x04B7766Eu, // scePowerRegisterCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("scePower", 0xDFA8BAF8u, // scePowerUnregisterCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

    runtime.register_hle("SysMemUserForUser", 0x237DBD4Fu, // sceKernelAllocPartitionMemory
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t name_pointer = ctx.gpr[5];
            const std::uint32_t size = ctx.gpr[7];
            constexpr std::uint32_t alignment = 0x100u;
            const std::uint32_t aligned_size = (size + alignment - 1u) & ~(alignment - 1u);
            const std::uint32_t address =
                (g_partitions.next_address + alignment - 1u) & ~(alignment - 1u);
            if (aligned_size == 0u ||
                !rt.memory().contains(address, aligned_size) ||
                address + aligned_size > g_scheduler.next_stack_top) {
                ctx.set_gpr(2, 0x80020190u); // NO_MEMORY
                return;
            }
            std::string name = "partition";
            if (name_pointer != 0u && rt.memory().contains(name_pointer, 1u)) {
                name = rt.memory().read_c_string(name_pointer, 128u);
            }
            rt.memory().zero(address, aligned_size);
            const std::int32_t uid = g_partitions.next_uid++;
            g_partitions.blocks.emplace(uid, PartitionBlock{name, address, aligned_size});
            g_partitions.next_address = address + aligned_size;
            if (thread_diag() || partition_diag()) {
                std::cerr << "[tow2] partition alloc uid=" << uid << " name=\"" << name
                          << "\" addr=" << psprecomp::hex32(address)
                          << " size=" << psprecomp::hex32(aligned_size)
                          << " next=" << psprecomp::hex32(g_partitions.next_address)
                          << " stack_top=" << psprecomp::hex32(g_scheduler.next_stack_top)
                          << "\n";
            }
            ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
        });
    runtime.register_hle("SysMemUserForUser", 0x9D9A5BA1u, // sceKernelGetBlockHeadAddr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            const auto block = g_partitions.blocks.find(uid);
            ctx.set_gpr(2, block == g_partitions.blocks.end() ? 0u : block->second.address);
        });
    runtime.register_hle("SysMemUserForUser", 0xB6D61D02u, // sceKernelFreePartitionMemory
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            ctx.set_gpr(2, g_partitions.blocks.erase(uid) == 1u ? 0u : 0x800200CBu);
        });
    runtime.register_hle("SysMemUserForUser", 0xA291F107u, // sceKernelMaxFreeMemSize
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t low = (g_partitions.next_address + 0xFFu) & ~0xFFu;
            const std::uint32_t high = g_scheduler.next_stack_top & ~0xFFu;
            ctx.set_gpr(2, high > low ? high - low : 0u);
        });

    // Raw block allocator: Alloc returns a UID; GetMemoryBlockAddr writes the
    // guest address to the caller's pointer. The game uses this for its heap.
    runtime.register_hle("SysMemUserForUser", 0xFE707FDFu, // sceKernelAllocMemoryBlock
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t name_pointer = ctx.gpr[4];
            const std::uint32_t size = ctx.gpr[6];
            const std::uint32_t params = ctx.gpr[7];
            constexpr std::uint32_t alignment = 0x100u;
            if (params != 0u && rt.memory().contains(params, 4u) &&
                rt.memory().load32(params) != 4u) {
                ctx.set_gpr(2, 0x800200D3u);
                return;
            }
            const std::uint32_t aligned_size = (size + alignment - 1u) & ~(alignment - 1u);
            const std::uint32_t address =
                (g_partitions.next_address + alignment - 1u) & ~(alignment - 1u);
            if (aligned_size == 0u ||
                !rt.memory().contains(address, aligned_size) ||
                address + aligned_size > g_scheduler.next_stack_top) {
                ctx.set_gpr(2, 0x80020190u); // NO_MEMORY
                return;
            }
            std::string name = "memblock";
            if (name_pointer != 0u && rt.memory().contains(name_pointer, 1u)) {
                name = rt.memory().read_c_string(name_pointer, 128u);
            }
            rt.memory().zero(address, aligned_size);
            const std::int32_t uid = g_partitions.next_uid++;
            g_partitions.blocks.emplace(uid, PartitionBlock{name, address, aligned_size});
            g_partitions.next_address = address + aligned_size;
            if (thread_diag() || partition_diag()) {
                std::cerr << "[tow2] memblock alloc uid=" << uid << " name=\"" << name
                          << "\" addr=" << psprecomp::hex32(address)
                          << " size=" << psprecomp::hex32(aligned_size) << "\n";
            }
            ctx.set_gpr(2, static_cast<std::uint32_t>(uid));
        });
    runtime.register_hle("SysMemUserForUser", 0xDB83A952u, // sceKernelGetMemoryBlockAddr
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            const std::uint32_t out_pointer = ctx.gpr[5];
            const auto block = g_partitions.blocks.find(uid);
            if (block == g_partitions.blocks.end()) {
                ctx.set_gpr(2, 0x800200D3u);
                return;
            }
            if (out_pointer != 0u && rt.memory().contains(out_pointer, 4u)) {
                rt.memory().store32(out_pointer, block->second.address);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("SysMemUserForUser", 0x50F61D8Au, // sceKernelFreeMemoryBlock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto uid = static_cast<std::int32_t>(ctx.gpr[4]);
            ctx.set_gpr(2, g_partitions.blocks.erase(uid) == 1u ? 0u : 0x800200D3u);
        });

    runtime.register_hle("Kernel_Library", 0x092968F4u, // sceKernelCpuSuspendIntr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("Kernel_Library", 0x5F10D406u, // sceKernelCpuResumeIntr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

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
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_scheduler.now_us));
        });
    runtime.register_hle("ThreadManForUser", 0x82BC5777u, // sceKernelGetSystemTimeWide
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_scheduler.now_us));
            ctx.set_gpr(3, static_cast<std::uint32_t>(g_scheduler.now_us >> 32u));
        });

    runtime.register_hle("ThreadManForUser", 0x9ACE131Eu, // sceKernelSleepThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { sleep_thread(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xD59EAD2Fu, // sceKernelWakeupThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { wakeup_thread(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x82826F70u, // sceKernelSleepThreadCB
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            // Spin only the title mount thread: it is created at the movie
            // handoff, so boot is unaffected. This keeps it runnable (priority
            // 17) and prevents the scheduler from resuming user_main (63)
            // before the mount and its asset dispatch have run.
            if (g_mount_thread_uid >= 0 &&
                g_scheduler.current_uid == g_mount_thread_uid &&
                std::getenv("PSPRECOMP_TOW2_MOUNT_SPIN") != nullptr) {
                ctx.set_gpr(2, 0u);
                return;
            }
            if (std::getenv("PSPRECOMP_TOW2_SLEEP_CB_NOW") != nullptr) {
                delay_current_thread(rt, ctx, 1000u);
                return;
            }
            // The module pump (0x08A6C3D8) signals SleepSema and then calls
            // SleepThreadCB from 0x08A70418, expecting the frame interrupt to
            // resume it. No guest WakeupThread ever targets that thread, and
            // the title has no alarm/vblank-handler imports, so the only
            // frame-paced source is the vblank tick. Model that wakeup here;
            // other SleepThreadCB users keep true indefinite-sleep semantics.
            if (ctx.gpr[31] == 0x08A70420u &&
                std::getenv("PSPRECOMP_TOW2_SLEEP_CB_INFINITE") == nullptr) {
                delay_current_thread(rt, ctx, 16683u);
                return;
            }
            sleep_thread(rt, ctx);
        });

    runtime.register_hle("ThreadManForUser", 0x8125221Du, // sceKernelCreateMbx
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { create_mbx(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xE9B3061Eu, // sceKernelSendMbx
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { send_mbx(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x18260574u, // sceKernelReceiveMbx
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { receive_mbx(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x0D81716Au, // sceKernelPollMbx
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { poll_mbx(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x86255ADAu, // sceKernelDeleteMbx
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { delete_mbx(rt, ctx); });

    runtime.register_hle("ThreadManForUser", 0x55C20A00u, // sceKernelCreateEventFlag
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { create_event_flag(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x1FB15A32u, // sceKernelSetEventFlag
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { set_event_flag(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x812346E4u, // sceKernelClearEventFlag
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { clear_event_flag(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x402FCF22u, // sceKernelWaitEventFlag
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { wait_event_flag(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x30FD48F0u, // sceKernelPollEventFlag
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { poll_event_flag(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xA66B0120u, // sceKernelReferEventFlagStatus
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { refer_event_flag_status(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xEF9E4C70u, // sceKernelDeleteEventFlag
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { delete_event_flag(rt, ctx); });

    runtime.register_hle("ThreadManForUser", 0xB7D098C6u, // sceKernelCreateMutex
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { create_mutex(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xB011B11Fu, // sceKernelLockMutex
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { lock_mutex(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x6B30100Fu, // sceKernelUnlockMutex
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { unlock_mutex(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xF8170FBEu, // sceKernelDeleteMutex
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { delete_mutex(rt, ctx); });

    runtime.register_hle("ThreadManForUser", 0xD6DA4BA1u, // sceKernelCreateSema
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { create_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x4E3A1105u, // sceKernelWaitSema
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { wait_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x6D212BACu, // sceKernelWaitSemaCB
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { wait_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x3F53E640u, // sceKernelSignalSema
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { signal_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x58B1F937u, // sceKernelPollSema
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { poll_semaphore(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x28B6489Cu, // sceKernelDeleteSema
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { delete_semaphore(rt, ctx); });

    runtime.register_hle("ThreadManForUser", 0xE81CAF8Fu, // sceKernelCreateCallback
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { create_callback(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xEDBA5844u, // sceKernelDeleteCallback
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { delete_callback(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x2A3D44FFu, // sceKernelGetCallbackCount
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("ThreadManForUser", 0x349D6D6Cu, // sceKernelCheckCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

    runtime.register_hle("ThreadManForUser", 0x446D8DE6u, // sceKernelCreateThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { create_thread(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xF475845Du, // sceKernelStartThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { start_thread(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0xAA73C935u, // sceKernelExitThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (auto current = g_scheduler.threads.find(g_scheduler.current_uid);
                current != g_scheduler.threads.end()) {
                current->second.exit_status = ctx.gpr[4];
            }
            complete_current_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x809CE29Bu, // sceKernelExitDeleteThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (auto current = g_scheduler.threads.find(g_scheduler.current_uid);
                current != g_scheduler.threads.end()) {
                current->second.exit_status = ctx.gpr[4];
            }
            complete_current_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x9FA03CD3u, // sceKernelDeleteThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            delete_thread(rt, ctx);
        });
    runtime.register_hle("ThreadManForUser", 0x293B45B8u, // sceKernelGetThreadId
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_scheduler.current_uid));
        });
    runtime.register_hle("ThreadManForUser", 0xCEADEB47u, // sceKernelDelayThread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            delay_current_thread(rt, ctx, ctx.gpr[4]);
        });
    runtime.register_hle("ThreadManForUser", 0x68DA9E36u, // sceKernelDelayThreadCB
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            delay_current_thread(rt, ctx, ctx.gpr[4]);
        });
    runtime.register_hle("ThreadManForUser", 0x278C0DF5u, // sceKernelWaitThreadEnd
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { wait_thread_end(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x840E8133u, // sceKernelWaitThreadEndCB
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { wait_thread_end(rt, ctx); });
    runtime.register_hle("ThreadManForUser", 0x71BC9871u, // sceKernelChangeThreadPriority
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            std::int32_t uid = static_cast<std::int32_t>(ctx.gpr[4]);
            if (uid == 0) uid = g_scheduler.current_uid;
            const auto thread = g_scheduler.threads.find(uid);
            if (thread == g_scheduler.threads.end()) {
                ctx.set_gpr(2, 0x80020198u);
                return;
            }
            thread->second.priority = ctx.gpr[5];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("ThreadManForUser", 0xEA748E31u, // sceKernelChangeCurrentThreadAttr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t attributes = ctx.gpr[4];
            const std::uint32_t mask = ctx.gpr[5];
            const auto current = g_scheduler.threads.find(g_scheduler.current_uid);
            if (current != g_scheduler.threads.end()) {
                current->second.attributes =
                    (current->second.attributes & ~mask) | (attributes & mask);
            }
            ctx.set_gpr(2, 0u);
        });

    runtime.register_hle("sceDmac", 0x617F3FE6u, // sceDmacMemcpy
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t destination = ctx.gpr[4];
            const std::uint32_t source = ctx.gpr[5];
            const std::uint32_t size = ctx.gpr[6];
            if (mpeg_diag()) {
                std::cerr << "[tow2-mpeg] dma dst=" << psprecomp::hex32(destination)
                          << " src=" << psprecomp::hex32(source)
                          << " size=" << size << "\n";
            }
            if (size == 0u) {
                ctx.set_gpr(2, 0u);
                return;
            }
            if (!rt.memory().contains(source, size) ||
                !rt.memory().contains(destination, size)) {
                ctx.set_gpr(2, 0x80020005u);
                return;
            }
            std::vector<std::uint8_t> copy(size);
            rt.memory().copy_out(source, std::span<std::uint8_t>(copy.data(), copy.size()));
            rt.memory().copy_in(destination,
                                std::span<const std::uint8_t>(copy.data(), copy.size()));
            // The movie path writes 512x272 ABGR8888 frames into VRAM before
            // the GE blits them to the 16-bit display buffer. Until the GE
            // interpreter is ported, present those movie buffers directly so
            // the decoded opening movie is visible.
            if ((destination == 0x04088000u || destination == 0x04110000u) &&
                size == 557056u) {
                window_present(rt.memory(), destination, 512u, 3u);
            }
            ctx.set_gpr(2, 0u);
        });

    // Minimal MPEG lifecycle contract. The title opens the opening-movie
    // stream during startup; decoding itself is not part of this profile yet.
    runtime.register_hle("sceMpeg", 0x682A619Bu, // sceMpegInit
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (mpeg_diag()) std::cerr << "[tow2-mpeg] init\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("StdioForUser", 0x172D316Eu, // sceKernelStdout
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 1u);
        });
    runtime.register_hle("StdioForUser", 0xA6BAB2E9u, // sceKernelStderr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 2u);
        });
    runtime.register_hle("StdioForUser", 0xBDBE0D60u, // sceKernelStdin
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x13407F13u, // sceMpegRingbufferDestruct
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x606A4649u, // sceMpegDelete
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (MpegState *state = mpeg_state_for(rt, ctx.gpr[4]); state != nullptr) {
                const std::uint32_t address = state->address;
                const std::uint32_t handle = state->work + 0x30u;
                g_mpeg_states.erase(address);
                g_mpeg_states.erase(handle);
            }
            if (g_mpeg_player) g_mpeg_player->close();
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x707B7629u, // sceMpegFlushAllStream
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x874624D6u, // sceMpegFinish
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (g_mpeg_player) g_mpeg_player->close();
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xD7A29F46u, // sceMpegRingbufferQueryMemSize
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            // One MPEG packet is 2048 bytes plus the 104-byte descriptor.
            ctx.set_gpr(2, ctx.gpr[4] * 2152u);
        });
    runtime.register_hle("sceMpeg", 0xC132E22Fu, // sceMpegQueryMemSize
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            // MPEG library 0x0105 and later require 64 KiB of work memory.
            ctx.set_gpr(2, 0x10000u);
        });
    runtime.register_hle("sceMpeg", 0x37295ED8u, // sceMpegRingbufferConstruct
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t ringbuffer = ctx.gpr[4];
            const std::uint32_t packets = ctx.gpr[5];
            const std::uint32_t data = ctx.gpr[6];
            const std::uint32_t size = ctx.gpr[7];
            const std::uint32_t callback = ctx.gpr[8];
            const std::uint32_t callback_arg = ctx.gpr[9];
            if (mpeg_diag()) {
                std::cerr << "[tow2-mpeg] ringbuffer-construct ring=" << psprecomp::hex32(ringbuffer)
                          << " packets=" << packets << " data=" << psprecomp::hex32(data)
                          << " size=" << size << " cb=" << psprecomp::hex32(callback)
                          << " arg=" << psprecomp::hex32(callback_arg) << "\n";
            }
            if (ringbuffer == 0u || !rt.memory().contains(ringbuffer, 48u)) {
                ctx.set_gpr(2, 0x80020005u);
                return;
            }
            if (size < packets * 2152u) {
                ctx.set_gpr(2, 0x80020005u);
                return;
            }
            rt.memory().zero(ringbuffer, 48u);
            rt.memory().store32(ringbuffer + 0u, packets);
            rt.memory().store32(ringbuffer + 4u, 0u);
            rt.memory().store32(ringbuffer + 8u, 0u);
            rt.memory().store32(ringbuffer + 12u, 0u);
            rt.memory().store32(ringbuffer + 16u, 2048u);
            rt.memory().store32(ringbuffer + 20u, data);
            rt.memory().store32(ringbuffer + 24u, callback);
            rt.memory().store32(ringbuffer + 28u, callback_arg);
            rt.memory().store32(ringbuffer + 32u, data + packets * 2048u);
            rt.memory().store32(ringbuffer + 36u, 0u);
            rt.memory().store32(ringbuffer + 40u, 0u);
            rt.memory().store32(ringbuffer + 44u, 0x08DBA950u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xD8C5F121u, // sceMpegCreate
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t mpeg_address = ctx.gpr[4];
            const std::uint32_t work = ctx.gpr[5];
            const std::uint32_t size = ctx.gpr[6];
            const std::uint32_t ringbuffer = ctx.gpr[7];
            const std::uint32_t frame_width = ctx.gpr[8];
            if (mpeg_diag()) {
                std::cerr << "[tow2-mpeg] create mpeg=" << psprecomp::hex32(mpeg_address)
                          << " work=" << psprecomp::hex32(work) << " size=" << size
                          << " ring=" << psprecomp::hex32(ringbuffer)
                          << " width=" << frame_width << " mode=" << ctx.gpr[9]
                          << " ddr=" << ctx.gpr[10] << "\n";
            }
            if (mpeg_address == 0u || work == 0u || size < 0x10000u) {
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            const std::uint32_t handle = work + 0x30u;
            if (!rt.memory().contains(handle, 0x40u)) {
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            // The MPEG handle lives in the caller's work buffer.  Store it
            // back through the caller's handle slot so later calls can find it.
            rt.memory().store32(mpeg_address, handle);
            rt.memory().zero(handle, 0x40u);
            rt.memory().copy_in(handle, std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t *>("LIBMPEG\0"), 8u));
            rt.memory().copy_in(handle + 8u, std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t *>("001\0"), 4u));
            rt.memory().store32(handle + 12u, 0xFFFFFFFFu);
            rt.memory().store32(handle + 16u, ringbuffer);
            const std::uint32_t upper_bound =
                ringbuffer != 0u && rt.memory().contains(ringbuffer, 48u)
                    ? rt.memory().load32(ringbuffer + 32u) : 0u;
            rt.memory().store32(handle + 20u, upper_bound);
            g_mpeg_video_eof = false;
            MpegState state{};
            state.address = mpeg_address;
            state.work = work;
            state.ringbuffer = ringbuffer;
            state.frame_width = frame_width;
            g_mpeg_states[handle] = state;
            g_mpeg_states[mpeg_address] = state;
            if (ringbuffer != 0u && rt.memory().contains(ringbuffer, 48u))
                rt.memory().store32(ringbuffer + 40u, mpeg_address);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x21FF80E4u, // sceMpegQueryStreamOffset
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t buffer = ctx.gpr[5];
            const std::uint32_t out = ctx.gpr[6];
            if (mpeg_diag()) {
                std::cerr << "[tow2-mpeg] query-offset mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " buf=" << psprecomp::hex32(buffer)
                          << " out=" << psprecomp::hex32(out) << "\n";
            }
            if (buffer == 0u || out == 0u ||
                !rt.memory().contains(buffer, 16u) ||
                !rt.memory().contains(out, 4u)) {
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            if (rt.memory().load32(buffer) != 0x464D5350u) {
                rt.memory().store32(out, 0u);
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            const std::uint32_t offset = byte_swap32(rt.memory().load32(buffer + 8u));
            rt.memory().store32(out, offset);
            if (MpegState *state = mpeg_state_for(rt, ctx.gpr[4]); state != nullptr)
                state->stream_offset = offset;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x611E9E11u, // sceMpegQueryStreamSize
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t buffer = ctx.gpr[4];
            const std::uint32_t out = ctx.gpr[5];
            if (buffer == 0u || out == 0u ||
                !rt.memory().contains(buffer, 16u) ||
                !rt.memory().contains(out, 4u)) {
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            if (rt.memory().load32(buffer) != 0x464D5350u) {
                rt.memory().store32(out, 0u);
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            const std::uint32_t size = byte_swap32(rt.memory().load32(buffer + 0x0Cu));
            rt.memory().store32(out, size);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xB5F6DC87u, // sceMpegRingbufferAvailableSize
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t ringbuffer = ctx.gpr[4];
            if (ringbuffer == 0u || !rt.memory().contains(ringbuffer, 48u)) {
                ctx.set_gpr(2, 0x80020005u);
                return;
            }
            const std::uint32_t packets = rt.memory().load32(ringbuffer + 0u);
            const std::uint32_t used = rt.memory().load32(ringbuffer + 12u);
            ctx.set_gpr(2, packets > used ? packets - used : 0u);
        });
    runtime.register_hle("sceMpeg", 0x42560F23u, // sceMpegRegistStream
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            static std::uint32_t next_stream = 1u;
            if (mpeg_diag()) {
                std::cerr << "[tow2-mpeg] regist mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " type=" << ctx.gpr[5] << " num=" << ctx.gpr[6] << "\n";
            }
            ctx.set_gpr(2, next_stream++);
        });
    runtime.register_hle("sceMpeg", 0x591A4AA2u, // sceMpegUnRegistStream
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xA780CF7Eu, // sceMpegMallocAvcEsBuf
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 1u);
        });
    runtime.register_hle("sceMpeg", 0xCEB870B1u, // sceMpegFreeAvcEsBuf
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x167AFD9Eu, // sceMpegInitAu
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t buffer = ctx.gpr[5];
            const std::uint32_t au = ctx.gpr[6];
            if (au == 0u || !rt.memory().contains(au, 0x18u)) {
                ctx.set_gpr(2, 0x80628002u);
                return;
            }
            const bool avc = buffer == 1u || buffer == 2u;
            rt.memory().store32(au + 0x00u, 0u); // pts low
            rt.memory().store32(au + 0x04u, 0u); // pts high
            rt.memory().store32(au + 0x08u, avc ? 0u : 0xFFFFFFFFu); // dts low
            rt.memory().store32(au + 0x0Cu, avc ? 0u : 0xFFFFFFFFu); // dts high
            rt.memory().store32(au + 0x10u, 0u); // esBuffer
            rt.memory().store32(au + 0x14u, avc ? 2048u : 2112u); // esSize
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xB240A59Eu, // sceMpegRingbufferPut
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t ringbuffer = ctx.gpr[4];
            if (ringbuffer == 0u || !rt.memory().contains(ringbuffer, 48u)) {
                ctx.set_gpr(2, 0x80020005u);
                return;
            }
            // Decoding is driven directly from the host stream; the guest
            // ringbuffer still needs plausible packet counts for its loop.
            if (mpeg_diag()) {
                std::cerr << "[tow2-mpeg] ringbuffer-put ring=" << psprecomp::hex32(ringbuffer)
                          << " num=" << ctx.gpr[5] << " avail=" << ctx.gpr[6] << "\n";
            }
            const std::uint32_t packets = rt.memory().load32(ringbuffer + 0u);
            const std::uint32_t written = rt.memory().load32(ringbuffer + 8u);
            const std::uint32_t used = rt.memory().load32(ringbuffer + 12u);
            const std::uint32_t requested = ctx.gpr[5];
            std::uint32_t num = requested;
            // The PMF's first 2048-byte packet is the PSMF header; the movie
            // worker's ring-buffer accounting must stop at the remaining data
            // packets or its byte counter overshoots the stream target and the
            // movie-player state machine never reaches its exit state.
            if (g_pmf_packet_count > 1u) {
                const std::uint32_t cap = g_pmf_packet_count - 1u;
                const std::uint32_t remaining = written < cap ? cap - written : 0u;
                num = std::min(num, remaining);
            }
            rt.memory().store32(ringbuffer + 8u, written + num);
            rt.memory().store32(ringbuffer + 12u, std::min(packets, used + num));
            ctx.set_gpr(2, num);
        });
    runtime.register_hle("sceMpeg", 0x800C44DFu, // sceMpegAtracDecode
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t init = ctx.gpr[7];
            if (mpeg_diag()) {
                std::cerr << "[tow2-mpeg] atrac-decode mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " au=" << psprecomp::hex32(ctx.gpr[5])
                          << " buffer=" << psprecomp::hex32(ctx.gpr[6])
                          << " init=" << psprecomp::hex32(init) << "\n";
            }
            const std::uint32_t audio_buffer = ctx.gpr[6];
            std::size_t decoded_bytes = 0u;
            if (audio_buffer != 0u && rt.memory().contains(audio_buffer, 8192u)) {
                std::string error;
                if (ensure_atrac_player(rt, error)) {
                    std::vector<std::uint8_t> pcm(8192u);
                    decoded_bytes = g_atrac_player->read_pcm(pcm.data(), pcm.size());
                    if (mpeg_diag()) {
                        static std::uint32_t reads = 0u;
                        if (reads < 8u) {
                            ++reads;
                            std::cerr << "[tow2-mpeg] atrac-pcm bytes="
                                      << decoded_bytes << " frames="
                                      << g_atrac_player->decoded_frames() << "\n";
                        }
                    }
                    rt.memory().copy_in(audio_buffer,
                        std::span<const std::uint8_t>(pcm.data(), pcm.size()));
                } else {
                    if (mpeg_diag()) std::cerr << "[tow2-mpeg] " << error << "\n";
                    rt.memory().zero(audio_buffer, 8192u);
                }
            }
            if (init != 0u && rt.memory().contains(init, 4u))
                rt.memory().store32(init, decoded_bytes != 0u ? 1u : 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xFE246728u, // sceMpegGetAvcAu
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t au = ctx.gpr[6];
            const std::uint32_t attr = ctx.gpr[7];
            if (mpeg_diag()) {
                std::cerr << "[tow2-mpeg] get-avc mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " stream=" << psprecomp::hex32(ctx.gpr[5])
                          << " au=" << psprecomp::hex32(au) << " attr=" << psprecomp::hex32(attr) << "\n";
            }
            if (au != 0u && rt.memory().contains(au, 0x18u)) {
                rt.memory().zero(au, 0x18u);
                rt.memory().store32(au + 0x14u, 2048u);
            }
            if (attr != 0u && rt.memory().contains(attr, 4u))
                rt.memory().store32(attr, 0u);
            if (g_mpeg_video_eof) {
                ctx.set_gpr(2, 0x80618001u); // SCE_MPEG_ERROR_NO_DATA
                return;
            }
            consume_mpeg_packet(rt, ctx.gpr[4]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xE1CE83A7u, // sceMpegGetAtracAu
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t au = ctx.gpr[6];
            const std::uint32_t attr = ctx.gpr[7];
            if (mpeg_diag()) {
                std::cerr << "[tow2-mpeg] get-atrac mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " stream=" << psprecomp::hex32(ctx.gpr[5])
                          << " au=" << psprecomp::hex32(au) << "\n";
            }
            if (au != 0u && rt.memory().contains(au, 0x18u)) {
                rt.memory().zero(au, 0x18u);
                rt.memory().store32(au + 0x14u, 0u);
            }
            if (attr != 0u && rt.memory().contains(attr, 4u))
                rt.memory().store32(attr, 0u);
            if (g_mpeg_video_eof) {
                ctx.set_gpr(2, 0x80618001u); // SCE_MPEG_ERROR_NO_DATA
                return;
            }
            consume_mpeg_packet(rt, ctx.gpr[4]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x0E3C2E9Du, // sceMpegAvcDecode
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t init = ctx.gpr[8];
            const std::uint32_t buffer_ptr = ctx.gpr[7];
            if (mpeg_diag()) {
                std::cerr << "[tow2-mpeg] avc-decode mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " au=" << psprecomp::hex32(ctx.gpr[5])
                          << " width=" << ctx.gpr[6]
                          << " buffer_ptr=" << psprecomp::hex32(buffer_ptr)
                          << " init=" << psprecomp::hex32(init)
                          << " frame=" << g_present_count
                          << " dest=" << (buffer_ptr != 0u && rt.memory().contains(buffer_ptr, 4u)
                                               ? psprecomp::hex32(rt.memory().load32(buffer_ptr)) : "?")
                          << "\n";
            }
            std::string error;
            if (!ensure_mpeg_player(rt, error)) {
                if (mpeg_diag()) std::cerr << "[tow2-mpeg] " << error << "\n";
                if (init != 0u && rt.memory().contains(init, 4u))
                    rt.memory().store32(init, 0u);
                ctx.set_gpr(2, 1u);
                return;
            }
            int decoded_width = 0;
            int decoded_height = 0;
            const bool decoded = g_mpeg_player->decode_next(
                g_mpeg_frame, decoded_width, decoded_height);
            if (!decoded) {
                g_mpeg_video_eof = true;
                if (mpeg_diag()) {
                    std::cerr << "[tow2-mpeg] end of video stream\n";
                    if (MpegState *eof_state = mpeg_state_for(rt, ctx.gpr[4]);
                        eof_state != nullptr && eof_state->ringbuffer != 0u &&
                        rt.memory().contains(eof_state->ringbuffer, 48u)) {
                        std::cerr << "[tow2-mpeg] eof ring packets="
                                  << rt.memory().load32(eof_state->ringbuffer + 0u)
                                  << " read=" << rt.memory().load32(eof_state->ringbuffer + 4u)
                                  << " written=" << rt.memory().load32(eof_state->ringbuffer + 8u)
                                  << " used=" << rt.memory().load32(eof_state->ringbuffer + 12u)
                                  << "\n";
                    }
                }
                if (init != 0u && rt.memory().contains(init, 4u))
                    rt.memory().store32(init, 0u);
                // Clear the stale "stream active" bit and publish the
                // completion event once so the file reader can drain.
                reset_named_event_flag(rt, "cOnMediaStream", 0x0Fu);
                // PPSSPP A/B: the real movie task ends with [fp+0x2C] == 0.
                // Treat end-of-stream as a successful no-frame decode.
                ctx.set_gpr(2, 0u);
                return;
            }
            const std::uint32_t destination =
                buffer_ptr != 0u && rt.memory().contains(buffer_ptr, 4u)
                    ? rt.memory().load32(buffer_ptr) : 0u;
            MpegState *state = mpeg_state_for(rt, ctx.gpr[4]);
            const std::uint32_t width = ctx.gpr[6] != 0u ? ctx.gpr[6]
                : (state != nullptr && state->frame_width != 0u ? state->frame_width : 480u);
            const std::uint32_t pixel_mode = state != nullptr ? state->pixel_mode : 3u;
            const bool wrote = write_mpeg_frame(
                rt, destination, width, pixel_mode, g_mpeg_frame,
                decoded_width, decoded_height);
            if (!wrote) {
                if (mpeg_diag()) {
                    std::cerr << "[tow2-mpeg] write failed dest="
                              << psprecomp::hex32(destination) << " width=" << width
                              << " pixel=" << pixel_mode << "\n";
                }
                if (init != 0u && rt.memory().contains(init, 4u))
                    rt.memory().store32(init, 0u);
                ctx.set_gpr(2, 1u);
                return;
            }
            if (state != nullptr) ++state->video_frames;
            if (init != 0u && rt.memory().contains(init, 4u))
                rt.memory().store32(init, 1u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x0F6C18D7u, // sceMpegAvcDecodeDetail
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t detail = ctx.gpr[5];
            if (detail != 0u && rt.memory().contains(detail, 36u)) {
                rt.memory().zero(detail, 36u);
                MpegState *state = mpeg_state_for(rt, ctx.gpr[4]);
                rt.memory().store32(detail + 0u, g_mpeg_video_eof ? 0u : 1u);
                rt.memory().store32(detail + 4u, state != nullptr ? state->video_frames : 0u);
                rt.memory().store32(detail + 8u, 480u);
                rt.memory().store32(detail + 12u, 272u);
                rt.memory().store32(detail + 32u, g_mpeg_video_eof ? 0u : 1u);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x740FCCD1u, // sceMpegAvcDecodeStop
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t status = ctx.gpr[7];
            if (status != 0u && rt.memory().contains(status, 4u))
                rt.memory().store32(status, 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xBE45C5A6u, // sceMpegAvcDecodeMode
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (mpeg_diag() && ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 8u)) {
                std::cerr << "[tow2-mpeg] decode-mode mpeg=" << psprecomp::hex32(ctx.gpr[4])
                          << " mode=" << rt.memory().load32(ctx.gpr[5])
                          << " pixel=" << rt.memory().load32(ctx.gpr[5] + 4u) << "\n";
            }
            if (MpegState *state = mpeg_state_for(rt, ctx.gpr[4]); state != nullptr &&
                ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 8u)) {
                state->pixel_mode = rt.memory().load32(ctx.gpr[5] + 4u);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0x4571CC64u, // sceMpegAvcDecodeFlush
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceMpeg", 0xF8DCB679u, // sceMpegQueryAtracEsSize
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t size_out = ctx.gpr[5];
            const std::uint32_t output_out = ctx.gpr[6];
            if (size_out != 0u && rt.memory().contains(size_out, 4u))
                rt.memory().store32(size_out, 2112u);
            if (output_out != 0u && rt.memory().contains(output_out, 4u))
                rt.memory().store32(output_out, 8192u);
            ctx.set_gpr(2, 0u);
        });
    // ---------------------------------------------------------------------
    // Boot-level GE/display contract.
    //
    // Lists are accepted and reported complete, but no command stream is
    // rasterized yet. Replace the enqueue stubs with the tow-2 GE interpreter
    // in the rendering phase; do not mistake this for working graphics.
    // ---------------------------------------------------------------------
    runtime.register_hle("sceGe_user", 0xE47E40E4u, // sceGeEdramGetAddr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0x04000000u);
        });
    runtime.register_hle("sceGe_user", 0x1F6752ADu, // sceGeEdramGetSize
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0x00200000u);
        });
    runtime.register_hle("sceGe_user", 0xAB49E76Au, // sceGeListEnQueue
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            dump_tow2_ge_list(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6],
                              "enqueue");
            ctx.set_gpr(2, tow2::ge_enqueue(rt, ctx.gpr[4], ctx.gpr[5],
                                            ctx.gpr[6]));
        });
    runtime.register_hle("sceGe_user", 0x1C0D95A6u, // sceGeListEnQueueHead
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            dump_tow2_ge_list(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6],
                              "enqueue-head");
            ctx.set_gpr(2, tow2::ge_enqueue_head(rt, ctx.gpr[4], ctx.gpr[5],
                                                 ctx.gpr[6]));
        });
    runtime.register_hle("sceGe_user", 0x03444EB4u, // sceGeListSync
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow2::ge_sync(rt, ctx.gpr[4]);
            fire_ge_callback(rt, ctx);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xB287BD61u, // sceGeDrawSync
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow2::ge_draw_sync(rt);
            fire_ge_callback(rt, ctx);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xE0D68148u, // sceGeListUpdateStallAddr
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            tow2::ge_update_stall(ctx.gpr[4], ctx.gpr[5]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0xA4FC06A4u, // sceGeSetCallback
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t descriptor = ctx.gpr[4];
            auto &memory = rt.memory();
            if (descriptor != 0u && memory.contains(descriptor, 8u)) {
                g_ge_callback_func = memory.load32(descriptor);
                g_ge_callback_arg = memory.load32(descriptor + 4u);
            }
            std::cerr << "[tow2-ge-cb] set func="
                      << psprecomp::hex32(g_ge_callback_func)
                      << " arg=" << psprecomp::hex32(g_ge_callback_arg)
                      << "\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceGe_user", 0x05DB22CEu, // sceGeUnsetCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceGe_user", 0xB448EC0Du, // sceGeBreak
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceGe_user", 0x4C06E472u, // sceGeContinue
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

    runtime.register_hle("sceDisplay", 0x0E20F177u, // sceDisplaySetMode
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_display_mode = ctx.gpr[4];
            g_display_width = ctx.gpr[5];
            g_display_height = ctx.gpr[6];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x289D82FEu, // sceDisplaySetFrameBuf
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            g_framebuffer = ctx.gpr[4];
            g_framebuffer_stride = ctx.gpr[5];
            g_framebuffer_format = ctx.gpr[6];
            static std::uint64_t presents = 0u;
            ++presents;
            ++g_present_count;
            mem_diff_present(rt);
            input_state_present(rt);
            watch32_present(rt);
            scan_word_present(rt);
            dump_at_present(rt);
            // The audio backend does not run the guest cSoundMusic mixer, so
            // the embedded music task at [0x08D14F10]+0x208 stays in state
            // 0x8000 with a requested target of 0. The title's exit path waits
            // for that transition before the boot loop can replay the intro
            // movie, so a silent port must retire the task. Only the exact
            // running->idle pair is cleared; PSPRECOMP_TOW2_SOUND_WAIT=1 keeps
            // the true wait for audio bring-up.
            if (std::getenv("PSPRECOMP_TOW2_SOUND_WAIT") == nullptr) {
                auto &memory = rt.memory();
                if (memory.contains(0x08D14F10u, 4u)) {
                    const std::uint32_t manager = memory.load32(0x08D14F10u);
                    const std::uint32_t sound = manager + 520u;
                    if (manager != 0u && memory.contains(sound + 0x28u, 4u)) {
                        const std::uint32_t state = memory.load32(sound + 0x24u);
                        const std::uint32_t target = memory.load32(sound + 0x28u);
                        if (state == 0x00008000u && target == 0u) {
                            memory.store32(sound + 0x24u, 0u);
                            static std::uint32_t retired = 0u;
                            if (retired++ < 8u) {
                                std::cerr << "[tow2-sound] retired music task"
                                          << " frame=" << g_present_count
                                          << " manager="
                                          << psprecomp::hex32(manager) << "\n";
                            }
                        }
                    }
                }
            }
            // Skit advance model: each skit line has a text object reached
            // through the skit controller's +0x08 pointer. The standard
            // message close path only consults fieldUI+0x704 (which the skit
            // leaves at zero), so the text position at +0x11C never becomes
            // -1. Once the object latches an advance request (+0x12D) and the
            // text is revealed, retire the text so the controller can run the
            // next command. PSPRECOMP_TOW2_SKIT_WAIT=1 keeps the true wait.
            if (std::getenv("PSPRECOMP_TOW2_SKIT_WAIT") == nullptr) {
                auto &memory = rt.memory();
                constexpr std::uint32_t kSkitController = 0x08DA0340u;
                if (memory.contains(kSkitController + 8u, 4u)) {
                    const std::uint32_t object =
                        memory.load32(kSkitController + 8u);
                    if (object != 0u) {
                        const std::uint32_t skitWindow = object + 0x74u;
                        const std::uint32_t textPosition = object + 0x11Cu;
                        const std::uint32_t advance = object + 0x12Du;
                        const std::uint32_t textComplete = object + 0x718u;
                        if (memory.contains(skitWindow, 4u) &&
                            memory.contains(textPosition, 4u)) {
                            const std::uint32_t skit =
                                memory.load32(skitWindow);
                            const std::uint32_t position =
                                memory.load32(textPosition);
                            const std::uint32_t advanceFlag =
                                memory.load8(advance);
                            if (skit != 0u && advanceFlag != 0u &&
                                position != 0u &&
                                position != 0xFFFFFFFFu) {
                                memory.store32(textPosition, 0xFFFFFFFFu);
                                memory.store8(advance, 0u);
                                memory.store8(object + 0x12Cu, 0u);
                                memory.store8(textComplete, 0u);
                                static std::uint32_t retired = 0u;
                                if (retired++ < 16u) {
                                    std::cerr << "[tow2-skit] advance object="
                                              << psprecomp::hex32(object)
                                              << " position="
                                              << psprecomp::hex32(position)
                                              << " frame=" << g_present_count
                                              << " t_us=" << g_scheduler.now_us
                                              << "\n";
                                }
                            }
                        }
                    }
                }
            }
            // Skit state diagnostic: the opening skit blocks the whole field
            // tick, so print the controller/line state periodically to see
            // which wait the dialogue is parked on.
            //   PSPRECOMP_TOW2_SKIT_DIAG=1
            if (std::getenv("PSPRECOMP_TOW2_SKIT_DIAG") != nullptr &&
                g_present_count % 30u == 0u) {
                auto &memory = rt.memory();
                constexpr std::uint32_t kSkitController = 0x08DA0340u;
                constexpr std::uint32_t kLeader = 0x09FA1100u;
                const std::uint32_t object =
                    memory.contains(kSkitController + 8u, 4u)
                        ? memory.load32(kSkitController + 8u) : 0u;
                std::cerr << "[tow2-skitdiag] frame=" << g_present_count
                          << " t_us=" << g_scheduler.now_us
                          << " ctrl+8=" << psprecomp::hex32(object)
                          << " ctrl+0C="
                          << psprecomp::hex32(memory.load32(kSkitController + 0x0Cu))
                          << " ctrl+10="
                          << psprecomp::hex32(memory.load32(kSkitController + 0x10u))
                          << " ctrl+14="
                          << psprecomp::hex32(memory.load32(kSkitController + 0x14u));
                if (object != 0u && memory.contains(object + 0x71Cu, 4u)) {
                    std::cerr << " obj+74="
                              << psprecomp::hex32(memory.load32(object + 0x74u))
                              << " obj+11C="
                              << psprecomp::hex32(memory.load32(object + 0x11Cu))
                              << " obj+12C="
                              << static_cast<unsigned>(memory.load8(object + 0x12Cu))
                              << " obj+12D="
                              << static_cast<unsigned>(memory.load8(object + 0x12Du))
                              << " obj+718="
                              << static_cast<unsigned>(memory.load8(object + 0x718u));
                }
                std::cerr << " leader+1151="
                          << static_cast<unsigned>(memory.load8(kLeader + 4433u))
                          << " leader+1174="
                          << psprecomp::hex32(memory.load32(kLeader + 4468u))
                          << "\n";
            }
            // Field control model: the charmake -> field transition zeroes
            // the scene manager and never attaches the player to the leader
            // (leader+0x1151 bit 0 stays set, leader+0x1174 is null). Reattach
            // the first field entity and leave event/camera mode so the field
            // accepts movement. PSPRECOMP_TOW2_FIELD_CONTROL=1 enables it.
            if (std::getenv("PSPRECOMP_TOW2_FIELD_CONTROL") != nullptr) {
                auto &memory = rt.memory();
                constexpr std::uint32_t kLeader = 0x09FA1100u;
                constexpr std::uint32_t kField = 0x09FA02F0u;
                if (memory.contains(kField + 4u, 4u) &&
                    memory.contains(kLeader + 4468u, 4u)) {
                    const std::uint32_t entities = memory.load32(kField + 4u);
                    const std::uint32_t player =
                        memory.contains(entities, 4u)
                            ? memory.load32(entities) : 0u;
                    const std::uint32_t trigger =
                        memory.load32(kLeader + 4404u);
                    if (player != 0u && trigger != 0xFFFFFFFFu) {
                        // Retire the opening-event trigger.
                        memory.store32(kLeader + 4404u, 0xFFFFFFFFu);
                        memory.store32(kLeader + 4408u, 0u);
                        static std::uint32_t retired = 0u;
                        if (retired++ < 8u) {
                            std::cerr << "[tow2-field] retire trigger="
                                      << psprecomp::hex32(trigger)
                                      << " frame=" << g_present_count
                                      << " t_us=" << g_scheduler.now_us << "\n";
                        }
                    }
                    // Model the scenario's actor spawn. The actor getter
                    // (0x08A0F9C4) reads the pointer array at scene+4 and the
                    // count at scene+8; the actor update (0x08A10A3C) walks
                    // the field actor list at field+0x0C and drives the
                    // controller at scene+708+id*32. Entity 0 is the player.
                    constexpr std::uint32_t kScene = 0x08D9B920u;
                    constexpr std::uint32_t kController = kScene + 708u;
                    if (player != 0u && memory.contains(kController, 0x20u)) {
                        memory.store32(kScene + 4u, entities);
                        memory.store32(kScene + 8u, 1u);
                        memory.store32(kController + 0u, player);
                        memory.store8(kController + 1u, 0u);
                        memory.store16(kController + 2u, 0u);
                        memory.store8(kController + 28u, 1u);
                        memory.store8(kField + 0x0Cu, 0u);
                        memory.store8(kField + 0x0Du, 0xFFu);
                        // Player-control movement list: 0x08DA0880+0xE4 is
                        // walked by 0x0882F650 and drives each actor through
                        // its vtable +68. The charmake confirm allocates the
                        // 25520-byte character object; use it as the movement
                        // actor once captured.
                        constexpr std::uint32_t kListBuffer = 0x09F80000u;
                        if (g_character_object != 0u &&
                            memory.contains(kListBuffer, 4u) &&
                            memory.contains(g_character_object + 0xA0u, 4u)) {
                            memory.store32(kListBuffer, g_character_object);
                            memory.store32(0x08DA0964u, kListBuffer);
                            memory.store32(g_character_object + 0xA0u, 0x80u);
                        } else {
                            memory.store32(0x08DA0964u, 0x08F37000u);
                            memory.store32(player + 0xA0u, 0x80u);
                        }
                        // The game itself installs the correct camera target
                        // node after the skit (0x08DA1E40), then clears it
                        // because the scenario is missing. Capture the last
                        // non-synthetic target and restore it once the skit
                        // controller has finished (state -1). The node's
                        // +0x08 actor list points at the player scene model.
                        static std::uint32_t capturedTarget = 0u;
                        const std::uint32_t currentTarget =
                            memory.load32(kLeader + 4468u);
                        if (currentTarget != 0u &&
                            currentTarget != 0x08DBC900u) {
                            capturedTarget = currentTarget;
                        }
                        const std::uint32_t skitState =
                            memory.contains(0x08DA0350u, 4u)
                                ? memory.load32(0x08DA0350u) : 0u;
                        if (skitState == 0xFFFFFFFFu) {
                            // 0x08A3AA98 expects the target-list node
                            // (0x08DA1DD0), not the leader target node
                            // (0x08DA1E40, which it would treat as a list
                            // with count 0).
                            memory.store8(kLeader + 4433u, 0x0Du);
                            memory.store32(kLeader + 4468u, 0x08DA1DD0u);
                        }
                    }
                }
            }
            // Restore the field-scene request the charmake return path never
            // issues, then let the game's own queue processor spawn actors.
            if (std::getenv("PSPRECOMP_TOW2_SCENE_RESTORE") != nullptr) {
                field_scenario_model(rt, ctx);
            }
            // Model the field's own actor-list producer with one extra slot.
            if (std::getenv("PSPRECOMP_TOW2_ACTOR_APPEND") != nullptr) {
                field_actor_append_model(rt, ctx);
            }
            if (std::getenv("PSPRECOMP_TOW2_PRESENT_DIAG") != nullptr &&
                (presents <= 3u || presents % 240u == 0u)) {
                auto &memory = rt.memory();
                static std::uint32_t container = 0u;
                if (container == 0u) {
                    for (std::uint32_t address = 0x08800000u;
                         address < 0x0A000000u; address += 4u) {
                        if (!memory.contains(address, 4u)) break;
                        if (memory.load32(address) == 0x08C44B08u) {
                            container = address;
                            break;
                        }
                    }
                    std::cerr << "[tow2-sprite] container="
                              << psprecomp::hex32(container) << "\n";
                }
                if (container != 0u &&
                    memory.contains(container + 576u, 5u * 128u)) {
                    std::cerr << "[tow2-sprite] container state +1228="
                              << memory.load32(container + 1228u)
                              << " +1232="
                              << static_cast<unsigned>(
                                     memory.load8(container + 1232u))
                              << " +1233="
                              << static_cast<unsigned>(
                                     memory.load8(container + 1233u))
                              << "\n";
                    for (std::uint32_t index = 0u; index < 5u; ++index) {
                        const std::uint32_t sprite = container + 576u +
                                                     index * 128u;
                        std::cerr << "[tow2-sprite] #" << index
                                  << " vtable="
                                  << psprecomp::hex32(memory.load32(sprite))
                                  << " +16="
                                  << psprecomp::hex32(memory.load32(sprite + 16u))
                                  << " +20="
                                  << psprecomp::hex32(memory.load32(sprite + 20u))
                                  << " +64="
                                  << psprecomp::hex32(memory.load32(sprite + 64u))
                                  << " +68="
                                  << psprecomp::hex32(memory.load32(sprite + 68u))
                                  << " +72="
                                  << psprecomp::hex32(memory.load32(sprite + 72u))
                                  << "\n";
                    }
                }
                const std::uint32_t draw_ctx =
                    memory.contains(0x08D03100u, 4u)
                        ? memory.load32(0x08D03100u) : 0u;
                const std::uint32_t draw_arg =
                    memory.contains(0x08D03194u, 4u)
                        ? memory.load32(0x08D03194u) : 0u;
                const std::uint32_t scene =
                    memory.contains(0x08D9B920u, 8u)
                        ? memory.load32(0x08D9B920u) : 0u;
                const std::uint32_t scene_id =
                    scene != 0u && memory.contains(scene + 4u, 4u)
                        ? memory.load32(scene + 4u) : 0u;
                std::cerr << "[tow2-present] n=" << presents
                          << " fb=" << psprecomp::hex32(g_framebuffer)
                          << " scene=" << psprecomp::hex32(scene)
                          << " id=" << scene_id
                          << " draw_ctx=" << psprecomp::hex32(draw_ctx)
                          << " draw_arg=" << psprecomp::hex32(draw_arg);
                if (draw_ctx != 0u && memory.contains(draw_ctx, 64u)) {
                    std::cerr << " ctx:";
                    for (std::uint32_t word = 0u; word < 8u; ++word) {
                        std::cerr << " "
                                  << psprecomp::hex32(
                                         memory.load32(draw_ctx + word * 4u));
                    }
                }
                std::cerr << "\n";
            }
            tow2::ge_set_framebuffer(rt, g_framebuffer, g_framebuffer_stride,
                                     g_framebuffer_format);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x36CDFADEu, // sceDisplayWaitVblankStart
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_scheduler.now_us += 16683u;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x46F186C3u, // sceDisplayWaitVblankStartCB
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_scheduler.now_us += 16683u;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x8EB9EC49u, // sceDisplayWaitVblankCB
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_scheduler.now_us += 16683u;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x984C27E7u, // sceDisplayWaitVblank
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_scheduler.now_us += 16683u;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0x9C6EAAD7u, // sceDisplayGetVcount
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t vcount =
                static_cast<std::uint32_t>(g_scheduler.now_us / 16683u);
            if ((std::getenv("PSPRECOMP_TOW2_MOVIE_STOP") != nullptr ||
                 std::getenv("PSPRECOMP_TOW2_MOVIE_COUNTERS") != nullptr) &&
                ctx.gpr[31] >= 0x08A63C00u && ctx.gpr[31] < 0x08A63D00u) {
                g_movie_vcount = vcount;
                g_movie_fp = ctx.gpr[30];
                if (g_movie_fp != 0u && rt.memory().contains(g_movie_fp, 0x38u)) {
                    g_movie_counter_18 =
                        rt.memory().load32(g_movie_fp + 0x18u);
                    g_movie_counter_1c =
                        rt.memory().load32(g_movie_fp + 0x1Cu);
                    g_movie_counter_30 =
                        rt.memory().load32(g_movie_fp + 0x30u);
                    g_movie_counter_34 =
                        rt.memory().load32(g_movie_fp + 0x34u);
                }
            }
            if (std::getenv("PSPRECOMP_TOW2_MOVIE_COUNTERS") != nullptr &&
                ctx.gpr[31] >= 0x08A63C00u && ctx.gpr[31] < 0x08A63D00u) {
                static std::uint32_t last_vcount = 0xFFFFFFFFu;
                static std::uint32_t logs = 0u;
                if (vcount != last_vcount && logs < 240u) {
                    const std::uint32_t fp = ctx.gpr[30];
                    if (fp != 0u && rt.memory().contains(fp, 0x34u)) {
                        std::cerr << "[movie-counters] ra="
                                  << psprecomp::hex32(ctx.gpr[31])
                                  << " fp=" << psprecomp::hex32(fp)
                                  << " +18=" << psprecomp::hex32(
                                         rt.memory().load32(fp + 0x18u))
                                  << " +1C=" << psprecomp::hex32(
                                         rt.memory().load32(fp + 0x1Cu))
                                  << " +30=" << psprecomp::hex32(
                                         rt.memory().load32(fp + 0x30u))
                                  << " vcount=" << vcount << "\n";
                        last_vcount = vcount;
                        ++logs;
                    }
                }
            }
            ctx.set_gpr(2, vcount);
        });
    runtime.register_hle("sceDisplay", 0xDBA6C4C4u, // sceDisplayGetFramePerSec
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.fpr[0] = 59.94f;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceDisplay", 0xEEDA2E54u, // sceDisplayGetFrameBuf
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[4] != 0u && rt.memory().contains(ctx.gpr[4], 4u))
                rt.memory().store32(ctx.gpr[4], g_framebuffer);
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], g_framebuffer_stride);
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(ctx.gpr[6], g_framebuffer_format);
            ctx.set_gpr(2, 0u);
        });

    runtime.register_hle("sceCtrl", 0x1F4011E6u, // sceCtrlSetSamplingMode
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceCtrl", 0x1F803938u, // sceCtrlReadBufferPositive
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t buffer = ctx.gpr[4];
            const std::uint32_t count = ctx.gpr[5];
            if (buffer == 0u || count == 0u ||
                !rt.memory().contains(buffer, static_cast<std::size_t>(count) * 16u)) {
                ctx.set_gpr(2, 0u);
                return;
            }
            std::uint32_t buttons = injected_pad_mask();
            if (std::getenv("PSPRECOMP_TOW2_CTRL_DIAG") != nullptr) {
                static std::uint64_t reads = 0u;
                ++reads;
                if (reads <= 16u || reads % 600u == 0u || buttons != 0u) {
                    static std::uint64_t logged = 0u;
                    if (logged++ < 240u) {
                        std::cerr << "[tow2-ctrl] reads=" << reads
                                  << " frame=" << g_present_count
                                  << " t_us=" << g_scheduler.now_us
                                  << " buttons=" << psprecomp::hex32(buttons)
                                  << " ra=" << psprecomp::hex32(ctx.gpr[31])
                                  << "\n";
                    }
                }
            }
            for (std::uint32_t index = 0; index < count; ++index) {
                const std::uint32_t at = buffer + index * 16u;
                rt.memory().zero(at, 16u);
                rt.memory().store32(at, static_cast<std::uint32_t>(g_scheduler.now_us));
                rt.memory().store32(at + 4u, buttons);
                rt.memory().store32(at + 8u, injected_analog());
                rt.memory().store32(at + 12u, 0u);
            }
            ctx.set_gpr(2, count);
        });

    runtime.register_hle("IoFileMgrForUser", 0x109F50BCu, // sceIoOpen
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_open(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x89AA9906u, // sceIoOpenAsync
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_open_async(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x810C4BC3u, // sceIoClose
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_close(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x6A638D83u, // sceIoRead
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_read(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xA0B5A7C2u, // sceIoReadAsync
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_read_async(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x35DBD746u, // sceIoWaitAsyncCB
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_wait_async_cb(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x27EB27B8u, // sceIoLseek
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_lseek(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xACE946E8u, // sceIoGetstat
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_getstat(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xB29DDF9Cu, // sceIoDopen
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_dopen(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xE3EB004Cu, // sceIoDread
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_dread(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0xEB092469u, // sceIoDclose
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_dclose(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x54F5FB11u, // sceIoDevctl
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_devctl(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x63632449u, // sceIoIoctl
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_ioctl(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x42EC03ACu, // sceIoWrite
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_write(rt, ctx); });
    runtime.register_hle("IoFileMgrForUser", 0x779103A0u, // sceIoRename
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { io_rename(rt, ctx); });

    runtime.register_hle("ModuleMgrForUser", 0x977DE386u, // sceKernelLoadModule
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { load_module(rt, ctx); });
    runtime.register_hle("ModuleMgrForUser", 0x50F0C1ECu, // sceKernelStartModule
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { start_module(rt, ctx); });
    runtime.register_hle("ModuleMgrForUser", 0xD1FF982Au, // sceKernelStopModule
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { stop_module(rt, ctx); });
    runtime.register_hle("ModuleMgrForUser", 0x2E0911AAu, // sceKernelUnloadModule
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { unload_module(rt, ctx); });
    runtime.register_hle("ModuleMgrForUser", 0x8F2DF740u, // sceKernelStopUnloadSelfModuleWithStatus
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            stop_unload_self_module_with_status(rt, ctx);
        });

    runtime.register_hle("sceSuspendForUser", 0xEADB1BD7u, // sceKernelPowerLock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, ctx.gpr[4] == 0u ? 0u : 0x80000107u);
        });
    runtime.register_hle("sceSuspendForUser", 0x3AEE7261u, // sceKernelPowerUnlock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, ctx.gpr[4] == 0u ? 0u : 0x80000107u);
        });
    runtime.register_hle("sceSuspendForUser", 0x090CCB3Fu, // sceKernelPowerTick
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceSuspendForUser", 0x3E0271D3u, // sceKernelVolatileMemLock
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            constexpr std::uint32_t volatile_base = 0x08400000u;
            constexpr std::uint32_t volatile_size = 0x00400000u;
            if (ctx.gpr[4] != 0u) {
                ctx.set_gpr(2, 0x80000107u);
                return;
            }
            if (g_volatile_memory_locked) {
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
            g_volatile_memory_locked = true;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSuspendForUser", 0xA569E425u, // sceKernelVolatileMemUnlock
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[4] != 0u) {
                ctx.set_gpr(2, 0x80000107u);
                return;
            }
            if (!g_volatile_memory_locked) {
                ctx.set_gpr(2, 0x800201AEu);
                return;
            }
            g_volatile_memory_locked = false;
            ctx.set_gpr(2, 0u);
        });

    // Real sceAtrac3plus playback for in-game BGM/voice.  The guest passes a
    // RIFF/AT3 image already in memory; FFmpeg demuxes it through an
    // AVIOContext over a host copy of the bytes.
    auto atrac_diag = []() {
        static const bool enabled =
            std::getenv("PSPRECOMP_TOW2_ATRAC_DIAG") != nullptr;
        return enabled;
    };
    auto find_atrac = [](std::uint32_t id) -> tow2::Atrac3Stream * {
        const auto slot = g_atrac_streams.find(static_cast<std::int32_t>(id));
        if (slot == g_atrac_streams.end() || !slot->second.stream) return nullptr;
        return slot->second.stream.get();
    };
    auto open_atrac = [atrac_diag](psprecomp::Runtime &rt, std::uint32_t address,
                                   std::uint32_t size, std::int32_t reuse_id,
                                   std::uint32_t *out_id) -> std::uint32_t {
        auto stream = std::make_unique<tow2::Atrac3Stream>();
        std::string error;
        const std::uint8_t *data =
            size >= 16u && rt.memory().contains(address, size)
            ? rt.memory().raw_pointer(address, size)
            : nullptr;
        if (data == nullptr || !stream->open(data, size, error)) {
            if (atrac_diag()) {
                std::cerr << "[tow2-atrac3] set-data failed addr=0x"
                          << std::hex << address << std::dec
                          << " size=" << size << " error=\"" << error
                          << "\"\n";
            }
            return 0x80630003u;
        }
        const std::int32_t id = reuse_id >= 0 ? reuse_id : g_next_atrac_id++;
        AtracSlot slot;
        slot.stream = std::move(stream);
        g_atrac_streams[id] = std::move(slot);
        if (atrac_diag()) {
            const tow2::Atrac3Stream &opened = *g_atrac_streams[id].stream;
            std::cerr << "[tow2-atrac3] set-data id=" << id
                      << " addr=0x" << std::hex << address << std::dec
                      << " size=" << size
                      << " rate=" << opened.sample_rate()
                      << " channels=" << opened.channels()
                      << " samples=" << opened.total_samples()
                      << " loop=[" << opened.loop_start_sample() << ","
                      << opened.loop_end_sample() << ")\n";
        }
        if (out_id != nullptr) *out_id = static_cast<std::uint32_t>(id);
        return 0u;
    };
    auto atrac_remaining_frames = [find_atrac](std::uint32_t id) {
        tow2::Atrac3Stream *stream = find_atrac(id);
        if (stream == nullptr) return 0u;
        const int total = stream->total_samples();
        if (total <= 0) return 0u;
        const int played = stream->position_samples();
        const int remaining = (total - played + 2047) / 2048;
        return static_cast<std::uint32_t>(remaining > 0 ? remaining : 0);
    };
    runtime.register_hle("sceAtrac3plus", 0x780F88D1u, // sceAtracGetAtracID
        [atrac_diag](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::int32_t id = g_next_atrac_id++;
            AtracSlot slot;
            g_atrac_streams[id] = std::move(slot);
            if (atrac_diag())
                std::cerr << "[tow2-atrac3] get-id id=" << id
                          << " codec=" << ctx.gpr[4] << "\n";
            ctx.set_gpr(2, static_cast<std::uint32_t>(id));
        });
    runtime.register_hle("sceAtrac3plus", 0x7A20E7AFu, // sceAtracSetDataAndGetID
        [open_atrac](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            std::uint32_t id = 0u;
            const std::uint32_t result =
                open_atrac(rt, ctx.gpr[4], ctx.gpr[5], -1, &id);
            ctx.set_gpr(2, result != 0u ? result : id);
        });
    runtime.register_hle("sceAtrac3plus", 0x6A8C3CD5u, // sceAtracDecodeData
        [find_atrac](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow2::Atrac3Stream *stream = find_atrac(ctx.gpr[4]);
            if (stream == nullptr) {
                if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                    rt.memory().store32(ctx.gpr[6], 0u);
                if (ctx.gpr[7] != 0u && rt.memory().contains(ctx.gpr[7], 4u))
                    rt.memory().store32(ctx.gpr[7], 1u);
                if (ctx.gpr[8] != 0u && rt.memory().contains(ctx.gpr[8], 4u))
                    rt.memory().store32(ctx.gpr[8], 0xFFFFFFFFu);
                ctx.set_gpr(2, 0x80630003u);
                return;
            }
            constexpr std::size_t kMaxFrames = 2048;
            std::int16_t scratch[kMaxFrames * 2u]{};
            const auto decoded = stream->decode(scratch, kMaxFrames);
            const std::uint32_t output = ctx.gpr[5];
            if (output != 0u && decoded.samples != 0u) {
                const bool stereo = stream->channels() > 1;
                const std::size_t frames = decoded.samples;
                if (stereo) {
                    const std::size_t bytes = frames * 4u;
                    auto *pointer = rt.memory().contains(output, bytes)
                        ? reinterpret_cast<std::int16_t *>(
                              rt.memory().raw_pointer(output, bytes))
                        : nullptr;
                    if (pointer != nullptr)
                        std::memcpy(pointer, scratch, bytes);
                } else {
                    const std::size_t bytes = frames * 2u;
                    auto *pointer = rt.memory().contains(output, bytes)
                        ? reinterpret_cast<std::int16_t *>(
                              rt.memory().raw_pointer(output, bytes))
                        : nullptr;
                    if (pointer != nullptr) {
                        for (std::size_t i = 0; i < frames; ++i)
                            pointer[i] = scratch[i * 2u];
                    }
                }
            }
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(
                    ctx.gpr[6], static_cast<std::uint32_t>(decoded.samples));
            if (ctx.gpr[7] != 0u && rt.memory().contains(ctx.gpr[7], 4u))
                rt.memory().store32(ctx.gpr[7], decoded.end ? 1u : 0u);
            // The whole AT3 image is resident (PSP_ATRAC_ALLDATA_IS_ON_MEMORY),
            // so the guest never has to stream more data into the buffer.
            if (ctx.gpr[8] != 0u && rt.memory().contains(ctx.gpr[8], 4u))
                rt.memory().store32(ctx.gpr[8], 0xFFFFFFFFu);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xA2BBA8BEu, // sceAtracGetSoundSample
        [atrac_diag, find_atrac](psprecomp::Runtime &rt,
                                 psprecomp::AllegrexContext &ctx) {
            tow2::Atrac3Stream *stream = find_atrac(ctx.gpr[4]);
            if (stream == nullptr) {
                ctx.set_gpr(2, 0x80630003u);
                return;
            }
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5],
                                    static_cast<std::uint32_t>(stream->total_samples()));
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(
                    ctx.gpr[6], static_cast<std::uint32_t>(stream->loop_start_sample()));
            if (ctx.gpr[7] != 0u && rt.memory().contains(ctx.gpr[7], 4u))
                rt.memory().store32(
                    ctx.gpr[7], static_cast<std::uint32_t>(stream->loop_end_sample()));
            if (atrac_diag()) {
                std::cerr << "[tow2-atrac3] sound-sample id=" << ctx.gpr[4]
                          << " end=" << stream->total_samples()
                          << " loop=[" << stream->loop_start_sample() << ","
                          << stream->loop_end_sample() << ")\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x868120B5u, // sceAtracSetLoopNum
        [atrac_diag, find_atrac](psprecomp::Runtime &,
                                 psprecomp::AllegrexContext &ctx) {
            if (tow2::Atrac3Stream *stream = find_atrac(ctx.gpr[4])) {
                const int loops = static_cast<int>(ctx.gpr[5]);
                stream->set_loop_count(loops);
                if (atrac_diag()) {
                    std::cerr << "[tow2-atrac3] loop-num id=" << ctx.gpr[4]
                              << " loops=" << loops << "\n";
                }
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x61EB33F5u, // sceAtracReleaseAtracID
        [atrac_diag](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const auto erased = g_atrac_streams.erase(
                static_cast<std::int32_t>(ctx.gpr[4]));
            if (atrac_diag()) {
                std::cerr << "[tow2-atrac3] release id=" << ctx.gpr[4]
                          << " found=" << (erased != 0u) << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x9AE849A7u, // sceAtracGetRemainFrame
        [atrac_remaining_frames](psprecomp::Runtime &rt,
                                 psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], atrac_remaining_frames(ctx.gpr[4]));
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x36FAABFBu, // sceAtracGetNextSample
        [find_atrac](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t samples = find_atrac(ctx.gpr[4]) != nullptr ? 2048u : 0u;
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], samples);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xD6A5F2F7u, // sceAtracGetMaxSample
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], 2048u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x31668BAAu, // sceAtracGetChannel
        [find_atrac](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow2::Atrac3Stream *stream = find_atrac(ctx.gpr[4]);
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(
                    ctx.gpr[5],
                    static_cast<std::uint32_t>(stream != nullptr ? stream->channels() : 0));
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xA554A158u, // sceAtracGetBitrate
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xFAA4F89Bu, // sceAtracGetLoopStatus
        [find_atrac](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow2::Atrac3Stream *stream = find_atrac(ctx.gpr[4]);
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(
                    ctx.gpr[5],
                    static_cast<std::uint32_t>(stream != nullptr ? stream->loop_count() : 0));
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(ctx.gpr[6], 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xE23E3A35u, // sceAtracGetNextDecodePosition
        [find_atrac](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            tow2::Atrac3Stream *stream = find_atrac(ctx.gpr[4]);
            if (stream == nullptr) {
                ctx.set_gpr(2, 0x80630003u);
                return;
            }
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(
                    ctx.gpr[5],
                    static_cast<std::uint32_t>(stream->position_samples()));
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xCA3CA3D2u, // sceAtracGetBufferInfoForReseting
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 16u))
                rt.memory().zero(ctx.gpr[6], 16u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x2DD3E298u, // ...ForResetting alias
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 16u))
                rt.memory().zero(ctx.gpr[6], 16u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x644E5607u, // sceAtracResetPlayPosition
        [atrac_diag](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (atrac_diag()) {
                std::cerr << "[tow2-atrac3] reset-position id=" << ctx.gpr[4]
                          << " sample=" << ctx.gpr[5] << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xE88F759Bu, // sceAtracGetInternalErrorInfo
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x5D268707u, // sceAtracGetStreamDataInfo
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            // Everything is already resident: no writable window, offset 0.
            for (int index = 5; index <= 7; ++index) {
                if (ctx.gpr[index] != 0u && rt.memory().contains(ctx.gpr[index], 4u))
                    rt.memory().store32(ctx.gpr[index], 0u);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x7DB31251u, // sceAtracAddStreamData
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x83E85EA0u, // sceAtracGetSecondBufferInfo
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (ctx.gpr[5] != 0u && rt.memory().contains(ctx.gpr[5], 4u))
                rt.memory().store32(ctx.gpr[5], 0u);
            if (ctx.gpr[6] != 0u && rt.memory().contains(ctx.gpr[6], 4u))
                rt.memory().store32(ctx.gpr[6], 0u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x83BF7AFDu, // sceAtracSetSecondBuffer
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0x0E2A73ABu, // sceAtracSetData
        [open_atrac](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            std::uint32_t ignored = 0u;
            ctx.set_gpr(2, open_atrac(rt, ctx.gpr[5], ctx.gpr[6], static_cast<std::int32_t>(ctx.gpr[4]), &ignored));
        });
    runtime.register_hle("sceAtrac3plus", 0x3F6E26B5u, // sceAtracSetHalfwayBuffer
        [open_atrac](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            std::uint32_t ignored = 0u;
            ctx.set_gpr(2, open_atrac(rt, ctx.gpr[5], ctx.gpr[6], static_cast<std::int32_t>(ctx.gpr[4]), &ignored));
        });
    runtime.register_hle("sceAtrac3plus", 0x0FAE370Eu, // sceAtracSetHalfwayBufferAndGetID
        [open_atrac](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            std::uint32_t id = 0u;
            const std::uint32_t result =
                open_atrac(rt, ctx.gpr[4], ctx.gpr[5], -1, &id);
            ctx.set_gpr(2, result != 0u ? result : id);
        });
    runtime.register_hle("sceAtrac3plus", 0xD1F59FDBu, // sceAtracStartEntry
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAtrac3plus", 0xD5C28CC0u, // sceAtracReleaseResources
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });

    runtime.register_hle("sceUtility", 0x2A2B3DE0u, // sceUtilityLoadModule
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUtility", 0xE49BFE92u, // sceUtilityUnloadModule
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUtility", 0xA5DA2406u, // sceUtilityGetSystemParamInt
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_system_param_int(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x34B78343u, // sceUtilityGetSystemParamString
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            get_system_param_string(rt, ctx);
        });
    runtime.register_hle("sceUtility", 0x50C4CD57u, // sceUtilitySavedataInitStart
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            // The loader treats SHUTDOWN (3) as the completed-dialog state.
            g_savedata_status = 3;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x8874DBE0u, // sceUtilitySavedataGetStatus
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_savedata_status));
        });
    runtime.register_hle("sceUtility", 0xD4B95FFBu, // sceUtilitySavedataUpdate
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_savedata_status = 0;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x9790B33Cu, // sceUtilitySavedataShutdownStart
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_savedata_status = 0;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0xF6269B82u, // sceUtilityOskInitStart
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            g_osk_params = ctx.gpr[4];
            g_osk_status = 2; // PSP_UTILITY_DIALOG_VISIBLE
            if (g_osk_params != 0u &&
                rt.memory().contains(g_osk_params, 0x40u)) {
                rt.memory().store32(g_osk_params + 0x1Cu, 0u); // base.result
                rt.memory().store32(g_osk_params + 0x38u, 3u); // visible
                const std::uint32_t data =
                    rt.memory().load32(g_osk_params + 0x34u);
                if (data != 0u && rt.memory().contains(data, 0x34u)) {
                    const std::uint32_t initial =
                        rt.memory().load32(data + 32u);
                    const std::uint32_t output =
                        rt.memory().load32(data + 40u);
                    const std::uint32_t limit =
                        rt.memory().load32(data + 48u);
                    std::uint32_t length = 0u;
                    if (initial != 0u && rt.memory().contains(initial, 2u)) {
                        while (length < 31u &&
                               rt.memory().contains(initial + length * 2u, 2u) &&
                               rt.memory().load16(initial + length * 2u) != 0u)
                            ++length;
                    }
                    if (length == 0u) {
                        const char default_name[] = "Radiant";
                        if (output != 0u && limit > 0u &&
                            rt.memory().contains(
                                output, static_cast<std::size_t>(limit) * 2u)) {
                            const std::uint32_t count = std::min<std::uint32_t>(
                                limit - 1u, sizeof(default_name) - 1u);
                            for (std::uint32_t index = 0u; index < count; ++index)
                                rt.memory().store16(
                                    output + index * 2u,
                                    static_cast<std::uint16_t>(default_name[index]));
                            rt.memory().store16(output + count * 2u, 0u);
                            length = count;
                        }
                    } else if (output != 0u && limit > 0u &&
                               rt.memory().contains(
                                   output, static_cast<std::size_t>(limit) * 2u)) {
                        length = std::min(length, limit - 1u);
                        for (std::uint32_t index = 0u; index < length; ++index)
                            rt.memory().store16(
                                output + index * 2u,
                                rt.memory().load16(initial + index * 2u));
                        rt.memory().store16(output + length * 2u, 0u);
                    }
                    rt.memory().store32(data + 44u, 2u); // OSK_RESULT_CHANGED
                }
            }
            if (std::getenv("PSPRECOMP_TOW2_OSK_DIAG") != nullptr)
                std::cerr << "[tow2-osk] init params="
                          << psprecomp::hex32(g_osk_params)
                          << " -> visible\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x4B85C861u, // sceUtilityOskUpdate
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            // The game's OSK loop handles QUIT (3), then ShutdownStart, then
            // NONE (0). FINISHED (4) does not advance that loop.
            g_osk_status = 3;
            if (g_osk_params != 0u &&
                rt.memory().contains(g_osk_params, 0x40u))
                rt.memory().store32(g_osk_params + 0x38u, 4u); // quit
            if (std::getenv("PSPRECOMP_TOW2_OSK_DIAG") != nullptr)
                std::cerr << "[tow2-osk] update -> quit\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0xF3F76017u, // sceUtilityOskGetStatus
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (std::getenv("PSPRECOMP_TOW2_OSK_DIAG") != nullptr) {
                static std::uint32_t gets = 0u;
                if (gets++ < 32u)
                    std::cerr << "[tow2-osk] status -> " << g_osk_status
                              << "\n";
            }
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_osk_status));
        });
    runtime.register_hle("sceUtility", 0x3DFAEBA9u, // sceUtilityOskShutdownStart
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (g_osk_params != 0u &&
                rt.memory().contains(g_osk_params, 0x40u))
                rt.memory().store32(g_osk_params + 0x38u, 5u); // finished
            g_osk_status = 0;
            if (std::getenv("PSPRECOMP_TOW2_OSK_DIAG") != nullptr)
                std::cerr << "[tow2-osk] shutdown\n";
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceUtility", 0x5D5FCB91u, // sceUtilityOskGetSize
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });

    // Host audio output.  sceAudio channels each own a mixer port, so several
    // channels are summed instead of replacing one another.
    auto enqueue_audio = [](psprecomp::Runtime &rt, std::uint32_t channel,
                            std::uint32_t left_vol, std::uint32_t right_vol,
                            std::uint32_t buffer) {
        if (channel >= 8u) return;
        const std::uint32_t frames = g_audio_channel_samples[channel];
        if (frames == 0u || buffer == 0u) return;
        const bool stereo = g_audio_channel_format[channel] == 0u;
        const std::size_t bytes =
            static_cast<std::size_t>(frames) * (stereo ? 4u : 2u);
        if (!rt.memory().contains(buffer, bytes)) return;
        for (const std::uint32_t recent : g_sas_output_history) {
            if (recent != 0u && recent == buffer) {
                // The guest is submitting a buffer that __sceSasCore just
                // mixed; let this sceAudio call be the single playback path.
                g_sas_guest_outputs = true;
                break;
            }
        }
        const auto *pcm = reinterpret_cast<const std::int16_t *>(
            rt.memory().raw_pointer(buffer, bytes));
        if (pcm == nullptr) return;
        const float gain_l =
            static_cast<float>(std::min<std::uint32_t>(left_vol, 0x8000u)) /
            32768.0f;
        const float gain_r =
            static_cast<float>(std::min<std::uint32_t>(right_vol, 0x8000u)) /
            32768.0f;
        const float channel_l =
            static_cast<float>(g_audio_channel_volume_l[channel]) / 32768.0f;
        const float channel_r =
            static_cast<float>(g_audio_channel_volume_r[channel]) / 32768.0f;
        static const bool audio_diag =
            std::getenv("PSPRECOMP_TOW2_AUDIO_DIAG") != nullptr;
        if (audio_diag) {
            static std::uint64_t probe = 0;
            if (probe++ < 24u) {
                std::cerr << "[tow2-audio] probe channel=" << channel
                          << " frames=" << frames
                          << " stereo=" << (stereo ? 1 : 0)
                          << " buffer=0x" << std::hex << buffer
                          << " sas_last=0x" << g_sas_last_output << std::dec
                          << " same=" << (buffer == g_sas_last_output ? 1 : 0)
                          << "\n";
            }
        }
        if (!audio_disabled())
            tow2::audio::submit(static_cast<int>(channel), pcm, frames, stereo,
                                gain_l * channel_l, gain_r * channel_r);
    };
    auto audio_output_blocking = [enqueue_audio](
        psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
        ensure_audio_started();
        const std::uint32_t channel = ctx.gpr[4];
        const std::uint32_t volume = ctx.gpr[5];
        const std::uint32_t buffer = ctx.gpr[6];
        enqueue_audio(rt, channel, volume, volume, buffer);
        const std::uint32_t frames =
            channel < 8u ? g_audio_channel_samples[channel] : 0u;
        delay_current_thread(rt, ctx, audio_pacing_us(
            static_cast<int>(std::min<std::uint32_t>(channel, 31u)), frames,
            200u));
    };
    auto audio_output_panned_blocking = [enqueue_audio](
        psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
        ensure_audio_started();
        const std::uint32_t channel = ctx.gpr[4];
        const std::uint32_t left = ctx.gpr[5];
        const std::uint32_t right = ctx.gpr[6];
        const std::uint32_t buffer = ctx.gpr[7];
        enqueue_audio(rt, channel, left, right, buffer);
        const std::uint32_t frames =
            channel < 8u ? g_audio_channel_samples[channel] : 0u;
        delay_current_thread(rt, ctx, audio_pacing_us(
            static_cast<int>(std::min<std::uint32_t>(channel, 31u)), frames,
            200u));
    };
    runtime.register_hle("sceAudio", 0x5EC81C55u, // sceAudioChReserve
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::int32_t requested = static_cast<std::int32_t>(ctx.gpr[4]);
            std::int32_t channel = requested;
            if (channel < 0) {
                channel = -1;
                for (std::int32_t candidate = 0; candidate < 8; ++candidate) {
                    if (!g_audio_channel_reserved[static_cast<std::size_t>(candidate)]) {
                        channel = candidate;
                        break;
                    }
                }
            }
            if (channel < 0 || channel >= 8 ||
                g_audio_channel_reserved[static_cast<std::size_t>(channel)]) {
                ctx.set_gpr(2, 0x80260001u);
                return;
            }
            ensure_audio_started();
            g_audio_channel_reserved[static_cast<std::size_t>(channel)] = true;
            g_audio_channel_samples[static_cast<std::size_t>(channel)] = ctx.gpr[5];
            g_audio_channel_format[static_cast<std::size_t>(channel)] =
                ctx.gpr[6];
            g_audio_channel_volume_l[static_cast<std::size_t>(channel)] = 0x8000u;
            g_audio_channel_volume_r[static_cast<std::size_t>(channel)] = 0x8000u;
            ctx.set_gpr(2, static_cast<std::uint32_t>(channel));
        });
    runtime.register_hle("sceAudio", 0x6FC46853u, // sceAudioChRelease
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t channel = ctx.gpr[4];
            if (channel < 8u) {
                g_audio_channel_reserved[channel] = false;
                g_audio_channel_samples[channel] = 0u;
                g_audio_channel_format[channel] = 0u;
                g_audio_channel_volume_l[channel] = 0x8000u;
                g_audio_channel_volume_r[channel] = 0x8000u;
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0x136CAF51u, audio_output_blocking); // OutputBlocking
    runtime.register_hle("sceAudio", 0x13F592BCu,
                         audio_output_panned_blocking); // OutputPannedBlocking
    runtime.register_hle("sceAudio", 0x8C1009B2u, // Output (non-blocking)
        [enqueue_audio](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            ensure_audio_started();
            enqueue_audio(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[5], ctx.gpr[6]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xE2D56B2Du, // OutputPanned (non-blocking)
        [enqueue_audio](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            ensure_audio_started();
            enqueue_audio(rt, ctx.gpr[4], ctx.gpr[5], ctx.gpr[6], ctx.gpr[7]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0x95FD0C2Du, // sceAudioChangeChannelConfig
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t channel = ctx.gpr[4];
            if (channel < 8u)
                g_audio_channel_format[channel] = ctx.gpr[5];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xCB2E439Eu, // sceAudioSetChannelDataLen
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t channel = ctx.gpr[4];
            if (channel < 8u) g_audio_channel_samples[channel] = ctx.gpr[5];
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xB7E1D8E7u, // sceAudioChangeChannelVolume
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t channel = ctx.gpr[4];
            if (channel < 8u) {
                g_audio_channel_volume_l[channel] =
                    std::min<std::uint32_t>(ctx.gpr[5], 0x8000u);
                g_audio_channel_volume_r[channel] =
                    std::min<std::uint32_t>(ctx.gpr[6], 0x8000u);
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xB011922Fu, // sceAudioGetChannelRestLength
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0xA2BEAA6Cu, // sceAudioSetFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t rate = ctx.gpr[4];
            if (rate >= 8000u && rate <= 192000u) g_audio_rate = rate;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceAudio", 0x91EF91BDu, // sceAudioGetFrequency
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, g_audio_rate);
        });

    // Real sceSasCore mixer: VAG (PS-ADPCM) voices with pitch, volume, loop
    // and a simple ADSR envelope.  Each grain is also enqueued to the host
    // output so SFX/voice are audible.
    runtime.register_hle("sceSasCore", 0x42778A9Fu, // __sceSasInit
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ensure_audio_started();
            g_sas.core = ctx.gpr[4];
            g_sas.grain = static_cast<std::int32_t>(ctx.gpr[5]);
            g_sas.max_voices = static_cast<std::int32_t>(ctx.gpr[6]);
            g_sas.output_mode = static_cast<std::int32_t>(ctx.gpr[7]);
            g_sas.sample_rate = static_cast<std::int32_t>(ctx.gpr[8]);
            if (std::getenv("PSPRECOMP_TOW2_SAS_DIAG") != nullptr) {
                std::cerr << "[tow2-sas] init grain=" << g_sas.grain
                          << " max_voices=" << g_sas.max_voices
                          << " mode=" << g_sas.output_mode
                          << " rate=" << g_sas.sample_rate << "\n";
            }
            for (SasVoice &voice : g_sas.voices) voice = SasVoice{};
            g_sas.voice_mask = 0u;
            g_sas.end_mask = 0u;
            g_sas.pause_mask = 0u;
            g_sas_guest_outputs = false;
            g_sas_last_output = 0u;
            g_sas_output_history.fill(0u);
            g_sas_output_history_index = 0u;
            ctx.set_gpr(2, 0u);
        });
    auto sas_render = [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx,
                         bool with_mix) {
        ensure_audio_started();
        int grain = g_sas.grain > 0 ? g_sas.grain : 256;
        if (grain > 2048) grain = 2048;
        const std::size_t frames = static_cast<std::size_t>(grain);
        const bool stereo_output = g_sas.output_mode == 0;
        static const bool sas_diag =
            std::getenv("PSPRECOMP_TOW2_SAS_DIAG") != nullptr;
        if (sas_diag && g_sas.voice_mask != 0u) {
            static std::uint64_t render_log = 0;
            if (render_log++ < 12u) {
                std::cerr << "[tow2-sas] core mix=" << (with_mix ? 1 : 0)
                          << " out=0x" << std::hex << ctx.gpr[5] << std::dec
                          << " grain=" << frames << " keyed=0x" << std::hex
                          << g_sas.voice_mask << std::dec;
                for (std::size_t i = 0; i < g_sas.voices.size(); ++i) {
                    const SasVoice &voice = g_sas.voices[i];
                    if (!voice.keyed) continue;
                    std::cerr << " v" << i << "[pitch=0x" << std::hex
                              << voice.pitch << std::dec << " vol="
                              << voice.volume_l << "/" << voice.volume_r
                              << " env=" << static_cast<long long>(voice.envelope)
                              << " state=" << voice.envelope_state << " pos="
                              << static_cast<long long>(voice.position) << "/"
                              << voice.samples.size() << " loop="
                              << voice.loop_start << "-" << voice.loop_end << "]";
                }
                std::cerr << "\n";
            }
        }

        static thread_local std::vector<float> mix;
        mix.assign(frames * 2u, 0.0f);

        for (std::size_t voice_index = 0; voice_index < g_sas.voices.size();
             ++voice_index) {
            SasVoice &voice = g_sas.voices[voice_index];
            if (!voice.keyed || voice.paused) continue;
            const bool have_samples = !voice.samples.empty();
            if (!have_samples && !voice.noise) continue;
            const std::size_t total = voice.samples.size();
            const double step =
                static_cast<double>(std::clamp(voice.pitch, 1, 0x4000)) / 4096.0;
            const double gain_l = static_cast<double>(voice.volume_l) /
                                  static_cast<double>(kSasVolumeMax);
            const double gain_r = static_cast<double>(voice.volume_r) /
                                  static_cast<double>(kSasVolumeMax);
            for (std::size_t frame = 0; frame < frames; ++frame) {
                if (voice.warmup > 0) {
                    --voice.warmup;
                    sas_advance_envelope(voice);
                    if (voice.envelope_state == 0) {
                        sas_finish_voice(voice_index);
                        break;
                    }
                    continue;
                }
                const std::size_t boundary = voice.loop ? voice.loop_end : total;
                double sample = 0.0;
                if (!voice.noise && have_samples) {
                    if (voice.position >= static_cast<double>(boundary)) {
                        if (voice.loop) {
                            const double region =
                                static_cast<double>(voice.loop_end) -
                                static_cast<double>(voice.loop_start);
                            if (region <= 0.0) {
                                sas_finish_voice(voice_index);
                                break;
                            }
                            voice.position = static_cast<double>(voice.loop_start) +
                                std::fmod(voice.position -
                                              static_cast<double>(voice.loop_end),
                                          region);
                        } else {
                            sas_finish_voice(voice_index);
                            break;
                        }
                    }
                    const std::size_t index = std::min<std::size_t>(
                        static_cast<std::size_t>(voice.position), total - 1u);
                    const double fraction =
                        voice.position - static_cast<double>(index);
                    std::size_t next = index + 1u;
                    if (voice.loop && next >= voice.loop_end)
                        next = voice.loop_start;
                    if (next >= total) next = total - 1u;
                    sample = static_cast<double>(voice.samples[index]) +
                        (static_cast<double>(voice.samples[next]) -
                         static_cast<double>(voice.samples[index])) * fraction;
                }
                if (voice.noise) {
                    const int period =
                        voice.noise_clock > 0 ? std::max(1, 64 - voice.noise_clock) : 1;
                    if (frame % static_cast<std::size_t>(period) == 0u) {
                        const std::uint32_t bit = voice.lfsr & 1u;
                        voice.lfsr >>= 1u;
                        if (bit != 0u) voice.lfsr ^= 0x80200003u;
                    }
                    sample = static_cast<double>(voice.lfsr & 0xFFFFu) - 32768.0;
                }
                const double envelope =
                    voice.envelope / static_cast<double>(kSasEnvelopeMax);
                mix[frame * 2u] += static_cast<float>(sample * gain_l * envelope);
                mix[frame * 2u + 1u] +=
                    static_cast<float>(sample * gain_r * envelope);
                if (!voice.noise && have_samples) voice.position += step;
                sas_advance_envelope(voice);
                if (voice.envelope_state == 0) {
                    sas_finish_voice(voice_index);
                    break;
                }
            }
        }

        const float global_l = with_mix
            ? static_cast<float>(std::min<std::uint32_t>(ctx.gpr[6], 0x1000u)) /
                  4096.0f
            : 1.0f;
        const float global_r = with_mix
            ? static_cast<float>(std::min<std::uint32_t>(ctx.gpr[7], 0x1000u)) /
                  4096.0f
            : 1.0f;
        static thread_local std::vector<std::int16_t> pcm;
        pcm.resize(frames * 2u);
        for (std::size_t i = 0; i < frames * 2u; ++i) {
            float value = mix[i] * (i % 2u == 0u ? global_l : global_r);
            value = std::clamp(value, -32768.0f, 32767.0f);
            pcm[i] = static_cast<std::int16_t>(value);
        }

        const std::uint32_t output = ctx.gpr[5];
        g_sas_last_output = output;
        if (output != 0u) {
            g_sas_output_history[g_sas_output_history_index] = output;
            g_sas_output_history_index =
                (g_sas_output_history_index + 1u) % g_sas_output_history.size();
        }
        const std::size_t bytes = frames * (stereo_output ? 4u : 8u);
        if (output != 0u && rt.memory().contains(output, bytes)) {
            auto *destination = reinterpret_cast<std::int16_t *>(
                rt.memory().raw_pointer(output, bytes));
            if (destination != nullptr) {
                if (stereo_output) {
                    if (with_mix) {
                        for (std::size_t i = 0; i < frames * 2u; ++i) {
                            const std::int32_t sum = destination[i] + pcm[i];
                            destination[i] = static_cast<std::int16_t>(
                                std::clamp<std::int32_t>(sum, -32768, 32767));
                        }
                    } else {
                        std::memcpy(destination, pcm.data(), bytes);
                    }
                } else {
                    for (std::size_t i = 0; i < frames; ++i) {
                        destination[i] = pcm[i * 2u];
                        destination[frames + i] = pcm[i * 2u + 1u];
                        if (!with_mix) {
                            destination[frames * 2u + i] = 0;
                            destination[frames * 3u + i] = 0;
                        }
                    }
                }
            }
        }

        if (!g_sas_guest_outputs)
            if (!audio_disabled())
                tow2::audio::submit(8, pcm.data(), frames, true, 1.0f, 1.0f);

        // Model the grain duration so the sound thread yields instead of
        // spinning and starving the file/title threads.  The queue-aware
        // variant slows the guest when it has already outrun the device.
        delay_current_thread(rt, ctx, audio_pacing_us(
            8, static_cast<std::uint32_t>(frames), 80u));
        ctx.set_gpr(2, 0u);
    };
    runtime.register_hle("sceSasCore", 0xA3589D81u, // __sceSasCore
        [sas_render](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            sas_render(rt, ctx, false);
        });
    runtime.register_hle("sceSasCore", 0x50A14DFCu, // __sceSasCoreWithMix
        [sas_render](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            sas_render(rt, ctx, true);
        });
    runtime.register_hle("sceSasCore", 0xBD11B7C2u, // __sceSasGetGrain
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_sas.grain));
        });
    runtime.register_hle("sceSasCore", 0xD1E0A01Eu, // __sceSasSetGrain
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_sas.grain = static_cast<std::int32_t>(ctx.gpr[5]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xE175EF66u, // __sceSasGetOutputmode
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, static_cast<std::uint32_t>(g_sas.output_mode));
        });
    runtime.register_hle("sceSasCore", 0xE855BF76u, // __sceSasSetOutputmode
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            g_sas.output_mode = static_cast<std::int32_t>(ctx.gpr[5]);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x68A46B95u, // __sceSasGetEndFlag
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, g_sas.end_mask);
        });
    runtime.register_hle("sceSasCore", 0x2C8E6AB3u, // __sceSasGetPauseFlag
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, g_sas.pause_mask);
        });
    runtime.register_hle("sceSasCore", 0x74AE582Au, // __sceSasGetEnvelopeHeight
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const double height = g_sas.voices[voice].envelope;
            ctx.set_gpr(2, static_cast<std::uint32_t>(
                std::clamp(height, 0.0, static_cast<double>(kSasEnvelopeMax))));
        });
    runtime.register_hle("sceSasCore", 0x76F01ACAu, // __sceSasSetKeyOn
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (std::getenv("PSPRECOMP_TOW2_SAS_DIAG") != nullptr) {
                static std::uint64_t log = 0;
                if (log++ < 64u)
                    std::cerr << "[tow2-sas] key-on voice=" << (ctx.gpr[5] & 31u)
                              << "\n";
            }
            sas_start_voice(ctx.gpr[5] & 31u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xA0CF2FA4u, // __sceSasSetKeyOff
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (std::getenv("PSPRECOMP_TOW2_SAS_DIAG") != nullptr) {
                static std::uint64_t log = 0;
                if (log++ < 64u)
                    std::cerr << "[tow2-sas] key-off voice=" << (ctx.gpr[5] & 31u)
                              << "\n";
            }
            sas_key_off_voice(ctx.gpr[5] & 31u);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x99944089u, // __sceSasSetVoice
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice_index = ctx.gpr[5] & 31u;
            const std::uint32_t address = ctx.gpr[6];
            const std::uint32_t size = ctx.gpr[7];
            SasVoice &voice = g_sas.voices[voice_index];
            voice.vag_addr = address;
            voice.vag_size = size;
            voice.loop = ctx.gpr[8] != 0u;
            const bool ok = decode_vag_sample(rt.memory(), address, size, voice);
            static std::uint64_t voice_log = 0;
            if (std::getenv("PSPRECOMP_TOW2_SAS_DIAG") != nullptr &&
                voice_log++ < 64u) {
                std::cerr << "[tow2-sas] set-voice index=" << voice_index
                          << " addr=0x" << std::hex << address << std::dec
                          << " size=" << size << " loop=" << voice.loop
                          << " samples=" << voice.samples.size()
                          << " loop=[" << voice.loop_start << ","
                          << voice.loop_end << ") ok=" << ok << "\n";
            }
            ctx.set_gpr(2, ok ? 0u : 0x80420014u);
        });
    runtime.register_hle("sceSasCore", 0xAD84D37Fu, // __sceSasSetPitch
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const int pitch = static_cast<int>(ctx.gpr[6]);
            g_sas.voices[voice].pitch = std::clamp(pitch, 1, 0x4000);
            if (std::getenv("PSPRECOMP_TOW2_SAS_DIAG") != nullptr) {
                static std::uint64_t log = 0;
                if (log++ < 64u)
                    std::cerr << "[tow2-sas] pitch voice=" << voice
                              << " value=0x" << std::hex << ctx.gpr[6] << std::dec
                              << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x440CA7D8u, // __sceSasSetVolume
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            g_sas.voices[voice].volume_l = static_cast<int>(
                std::min<std::uint32_t>(ctx.gpr[6], kSasVolumeMax));
            g_sas.voices[voice].volume_r = static_cast<int>(
                std::min<std::uint32_t>(ctx.gpr[7], kSasVolumeMax));
            if (std::getenv("PSPRECOMP_TOW2_SAS_DIAG") != nullptr) {
                static std::uint64_t log = 0;
                if (log++ < 64u)
                    std::cerr << "[tow2-sas] volume voice=" << voice
                              << " l=" << ctx.gpr[6] << " r=" << ctx.gpr[7]
                              << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x9EC3676Au, // __sceSasSetADSRmode
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const std::uint32_t mask = ctx.gpr[6];
            SasVoice &target = g_sas.voices[voice];
            if ((mask & 0x01u) != 0u) target.attack_type = ctx.gpr[7];
            if ((mask & 0x02u) != 0u) target.decay_type = ctx.gpr[8];
            if ((mask & 0x04u) != 0u) target.sustain_type = ctx.gpr[9];
            if ((mask & 0x08u) != 0u) target.release_type = ctx.gpr[10];
            target.configured = true;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x019B25EBu, // __sceSasSetADSR
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const std::uint32_t mask = ctx.gpr[6];
            SasVoice &target = g_sas.voices[voice];
            if ((mask & 0x01u) != 0u)
                target.attack_rate = ctx.gpr[7] & 0x7FFFFFFFu;
            if ((mask & 0x02u) != 0u)
                target.decay_rate = ctx.gpr[8] & 0x7FFFFFFFu;
            if ((mask & 0x04u) != 0u)
                target.sustain_rate = ctx.gpr[9] & 0x7FFFFFFFu;
            if ((mask & 0x08u) != 0u)
                target.release_rate = ctx.gpr[10] & 0x7FFFFFFFu;
            target.configured = true;
            if (std::getenv("PSPRECOMP_TOW2_SAS_DIAG") != nullptr) {
                static std::uint64_t log = 0;
                if (log++ < 40u)
                    std::cerr << "[tow2-sas] adsr voice=" << voice
                              << " mask=" << mask << " rates=" << ctx.gpr[7]
                              << "," << ctx.gpr[8] << "," << ctx.gpr[9]
                              << "," << ctx.gpr[10] << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xCBCD4F79u, // __sceSasSetSimpleADSR
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const std::uint32_t envelope1 = ctx.gpr[6];
            const std::uint32_t envelope2 = ctx.gpr[7];
            SasVoice &target = g_sas.voices[voice];
            const int attack = static_cast<int>((envelope1 >> 8u) & 0x7Fu);
            const int decay = static_cast<int>((envelope1 >> 4u) & 0x0Fu);
            const int sustain = static_cast<int>(envelope1 & 0x0Fu);
            const int release = static_cast<int>(envelope2 & 0x1Fu);
            target.attack_rate = sas_simple_rate(static_cast<int>(envelope1 >> 8u));
            target.attack_type = (envelope1 & 0x8000u) == 0u ? 0u : 2u;
            target.decay_rate = sas_decay_rate((envelope1 >> 4u) & 0x0Fu);
            target.decay_type = 3u; // exponential decrease
            target.sustain_rate = sas_simple_sustain_rate(envelope2);
            target.sustain_type = (envelope2 >> 14u) & 3u;
            target.release_rate = sas_release_rate(envelope2);
            target.release_type = (envelope2 & 0x20u) == 0u ? 1u : 3u;
            target.sustain_level = std::min<std::uint32_t>(
                ((envelope1 & 0x0Fu) + 1u) << 26u, kSasEnvelopeMax);
            target.configured = true;
            if (std::getenv("PSPRECOMP_TOW2_SAS_DIAG") != nullptr) {
                static std::uint64_t log = 0;
                if (log++ < 40u)
                    std::cerr << "[tow2-sas] simple-adsr voice=" << voice
                              << " env1=0x" << std::hex << envelope1
                              << " env2=0x" << envelope2 << std::dec
                              << " attack=" << attack << " decay=" << decay
                              << " sustain=" << sustain << " release=" << release
                              << "\n";
            }
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x5F9529F6u, // __sceSasSetSL
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            g_sas.voices[voice].sustain_level =
                std::min<std::uint32_t>(ctx.gpr[6], kSasEnvelopeMax);
            g_sas.voices[voice].configured = true;
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0xB7660A23u, // __sceSasSetNoise
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t voice = ctx.gpr[5] & 31u;
            const std::uint32_t clock =
                std::min<std::uint32_t>(ctx.gpr[6], 0x3Fu);
            g_sas.voices[voice].noise = clock != 0u;
            g_sas.voices[voice].noise_clock = static_cast<int>(clock);
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("sceSasCore", 0x787D04D5u, // __sceSasSetPause
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t mask = ctx.gpr[5];
            const bool pause = ctx.gpr[6] != 0u;
            for (std::size_t index = 0; index < g_sas.voices.size(); ++index) {
                if ((mask & (1u << index)) == 0u) continue;
                g_sas.voices[index].paused = pause;
                if (pause)
                    g_sas.pause_mask |= 1u << index;
                else
                    g_sas.pause_mask &= ~(1u << index);
            }
            ctx.set_gpr(2, 0u);
        });
    for (const std::uint32_t nid : {0x33D4AB37u, 0x267A6DD2u, 0xF983B186u,
                                    0xD5A229C9u}) {
        runtime.register_hle("sceSasCore", nid, // reverb type/param/send
            [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
                ctx.set_gpr(2, 0u);
            });
    }
    runtime.register_hle("sceSasCore", 0x07F58C24u, // __sceSasGetAllEnvelopeHeights
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t pointer = ctx.gpr[5];
            constexpr std::uint32_t kVoicesMax = 32u;
            if (pointer != 0u && rt.memory().contains(pointer, kVoicesMax * 4u)) {
                for (std::uint32_t voice = 0; voice < kVoicesMax; ++voice) {
                    const double height =
                        g_sas.voices[voice].envelope;
                    rt.memory().store32(
                        pointer + voice * 4u,
                        static_cast<std::uint32_t>(std::clamp(
                            height, 0.0, static_cast<double>(kSasEnvelopeMax))));
                }
            }
            ctx.set_gpr(2, 0u);
        });

    runtime.register_hle("sceOpenPSID", 0xC69BEBCEu, // sceOpenPSIDGetOpenPSID
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t pointer = ctx.gpr[4];
            if (pointer != 0u && rt.memory().contains(pointer, 16u)) {
                rt.memory().zero(pointer, 16u);
            }
            ctx.set_gpr(2, 0u);
        });

    runtime.register_hle("libfile", 0xD8E69C7Du, // tow-2 libfile export
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            if (!g_libfile_loaded) {
                ctx.set_gpr(2, 0xFFFFFFFFu);
                return;
            }
            // Call the real libfile export in an isolated context. The module
            // is loaded at kLibfileBase; its export is at base+0x10.
            psprecomp::AllegrexContext module_ctx = ctx;
            module_ctx.pc = kLibfileBase + 0x10u;
            module_ctx.set_gpr(28, g_libfile_gp);
            const std::uint32_t stack = g_libfile_stack_top - 0x100u;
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
        });

    runtime.register_hle("sceLibFont", 0x67F17ED7u, // sceFontNewLib
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { font_new_lib(rt, ctx); });
    runtime.register_hle("sceLibFont", 0xA834319Du, // sceFontOpen
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { font_open(rt, ctx); });
    runtime.register_hle("sceLibFont", 0x099EF33Cu, // sceFontFindOptimumFont
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { font_find_optimum(rt, ctx); });
    runtime.register_hle("sceLibFont", 0x0DA7535Eu, // sceFontGetFontInfo
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { font_get_info(rt, ctx); });
    runtime.register_hle("sceLibFont", 0xDCC80C2Fu, // sceFontGetCharInfo
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { font_get_char_info(rt, ctx); });
    runtime.register_hle("sceLibFont", 0x980F4895u, // sceFontGetCharGlyphImage
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { font_get_glyph(rt, ctx); });
    runtime.register_hle("sceLibFont", 0x3AEA8CB6u, // sceFontClose
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { font_close(rt, ctx); });
    runtime.register_hle("sceLibFont", 0x574B6FBCu, // sceFontDoneLib
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { font_done(rt, ctx); });
    runtime.register_hle("sceLibFont", 0xEE232411u, // sceFontSetAltCharacterCode
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { font_set_alt(rt, ctx); });
    runtime.register_hle("sceLibFont", 0x02D7F94Bu, // sceFontFlush
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceLibFont", 0x5C3E4A9Eu, // sceFontGetCharImageRect
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            font_get_char_image_rect(rt, ctx);
        });

    runtime.register_hle("scePower", 0x04B7766Eu, // scePowerRegisterCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("scePower", 0xDFA8BAF8u, // scePowerUnregisterCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });

    // The disc is modelled as permanently present/ready/readable.
    runtime.register_hle("sceUmdUser", 0xAEE7404Du, // sceUmdRegisterUMDCallBack
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUmdUser", 0x46EBB729u, // sceUmdCheckMedium
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 1u); });
    runtime.register_hle("sceUmdUser", 0x6B4A146Cu, // sceUmdGetDriveStat
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0x32u); });
    runtime.register_hle("sceUmdUser", 0x8EF08FCEu, // sceUmdWaitDriveStat
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUmdUser", 0x4A9E5E29u, // sceUmdWaitDriveStatCB
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUmdUser", 0x6AF9B50Au, // sceUmdWaitDriveStatWithTimer
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });
    runtime.register_hle("sceUmdUser", 0xC6183D47u, // sceUmdActivate
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2, 0u); });

    runtime.register_hle("LoadExecForUser", 0x4AC57943u, // sceKernelRegisterExitCallback
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 0u);
        });
    runtime.register_hle("LoadExecForUser", 0x05572A5Fu, // sceKernelExitGame
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &) {
            rt.stop("sceKernelExitGame");
        });

    runtime.register_hle("ModuleMgrForUser", 0xF0A26395u, // sceKernelGetModuleId
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            ctx.set_gpr(2, 1u);
        });
    runtime.register_hle("ModuleMgrForUser", 0xD8B73127u, // sceKernelGetModuleIdByAddress
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t address = ctx.gpr[4];
            const bool in_main_module =
                address >= psprecomp::kDefaultPspUserLoadBase && address < g_module_end;
            ctx.set_gpr(2, in_main_module ? 1u : 0x80020130u);
        });

    const std::uint64_t interval = timeslice_interval();
    if (interval != 0u) {
        psprecomp::set_runtime_starvation_hook(&starvation_preempt, interval);
    }

    std::cout << "[tow2] scheduler and kernel objects initialized"
              << " (timeslice=" << interval << ")\n";
}

} // namespace tow2
