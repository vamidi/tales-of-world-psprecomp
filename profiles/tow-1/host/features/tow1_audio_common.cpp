// Shared host audio start/pacing helper for the ToW1 audio feature modules.
#include "tow1_audio_common.hpp"

#include "tow1_audio.hpp"
#include "tow1_env.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace tow1::features::audio_common {

AudioHost::AudioHost()
    : disabled_(tow1::env_present("PSPRECOMP_TOW1_AUDIO_DISABLE")),
      max_delay_us_([] {
          const char *text =
              tow1::env_value("PSPRECOMP_TOW1_AUDIO_MAX_DELAY_US");
          if (text == nullptr || *text == '\0') return 250000u;
          return static_cast<std::uint32_t>(std::strtoul(text, nullptr, 0));
      }()) {}

bool AudioHost::disabled() const {
    return disabled_;
}

void AudioHost::ensure_started() {
    if (started_) return;
    started_ = true;
    // Diagnostic: run the guest audio state machine without the host device or
    // pacing. Used to isolate real-audout timing on the console.
    if (disabled_) return;
    tow1::audio::start(static_cast<int>(rate_), 2);
}

void AudioHost::set_rate(std::uint32_t rate) {
    rate_ = rate;
}

std::uint32_t AudioHost::rate() const {
    return rate_;
}

std::uint32_t AudioHost::pacing_us(int port, std::uint32_t frames,
                                   std::uint32_t target_ms) const {
    if (disabled_) return 0u;
    const std::uint32_t rate = rate_ != 0u ? rate_ : 44100u;
    const std::uint32_t base = (frames * 1000000u) / rate;
    const std::size_t backlog = tow1::audio::detail::queued(port);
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
    return std::min(std::max<std::uint32_t>(microseconds, 100u), max_delay_us_);
}

} // namespace tow1::features::audio_common
