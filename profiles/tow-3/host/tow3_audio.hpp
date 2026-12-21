// Host audio output for the ToW3 profile.
//
// The guest thread only ever enqueues PCM here; a dedicated output thread owns
// the platform device (waveOut on Windows, audout on Switch) and mixes the
// independent PSP audio channels (sceAudio hardware channels plus the SAS
// mixer) before feeding the device.
//
// The interface is deliberately game-agnostic: other profiles can reuse this file with
// only a platform backend added.
#pragma once

#include <cstddef>
#include <cstdint>

namespace tow3::audio {

// Starts the output thread if it is not running yet.  `sample_rate` is the
// guest mix rate (the PSP uses 44100).  Returns true once the output thread is
// running; if the platform device cannot be opened the backend still consumes
// the mixer in real time so the WAV dump remains usable.
bool start(int sample_rate, int channels);

// Enqueues interleaved stereo 16-bit PCM on port 0.  Never blocks.
void submit(const std::int16_t *interleaved, std::size_t frames);

// Enqueues PCM on an independent port so several PSP channels are mixed
// instead of replacing one another.  `stereo` selects interleaved L/R input;
// mono input is duplicated to both speakers.  The gains are linear (1.0 = no
// attenuation), normally vol/0x8000 for sceAudio and vol/0x1000 for SAS.
void submit(int port, const std::int16_t *interleaved, std::size_t frames,
            bool stereo, float gain_left, float gain_right);

void stop();

// True once start() has been attempted (even if the device failed).
bool running();

namespace detail {

// Shared mixer used by the platform output threads.
void mixer_init(int sample_rate);
void mixer_shutdown();
void mixer_pull(std::int16_t *interleaved_stereo, std::size_t frames);

// Frames currently queued on a port (accepted but not yet consumed).
std::size_t queued(int port);

} // namespace detail
} // namespace tow3::audio
